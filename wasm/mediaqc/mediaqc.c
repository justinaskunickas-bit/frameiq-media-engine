/*
 * FrameIQ media QC engine ("mediaqc"; audio since Phase 3.1, video since Phase 3.2) —
 * WebAssembly core. The exported functions keep their historical `aq_` prefix.
 *
 * Demuxes and decodes audio and video in ONE pass with an LGPL-configured FFmpeg build
 * (libavformat / libavcodec / libavutil only) and measures audio with libebur128 1.2.6
 * (unmodified, MIT). Media is read
 * on demand through a custom AVIOContext whose read callback is implemented in JavaScript
 * (`aq_js_read`), so the file is never copied into WebAssembly memory as a whole.
 *
 * Measurements
 *  - per source channel: sample peak, mean square (RMS), silence intervals, peak envelope
 *    (bounded number of bins);
 *  - per programme (user-defined group of source channels with explicit BS.1770 roles):
 *    integrated loudness (libebur128), momentary and short-term loudness every 100 ms
 *    (libebur128 windows), their maxima, Loudness Range computed from the 10 Hz short-term
 *    series with the EBU Tech 3342 algorithm, true peak per channel (libebur128, 4× oversampling
 *    below 96 kHz), programme silence intervals and a bounded loudness history.
 *
 * Threading: with -pthread (FRAMEIQ_MT) programmes are measured on worker threads while the
 * calling thread demuxes and decodes. Each programme is processed sequentially by exactly one
 * thread in sample order, so results are identical to the single-thread build.
 *
 * All time positions are absolute sample positions on the stream's own timeline derived from
 * the first decoded frame's timestamp; seconds = position / sample rate (media time).
 *
 * Video (one selected stream, see the "Video" section): every frame is decoded (frame threading in
 * the multithread build) and analysed on the calling thread in presentation order: black frames
 * (luma, range- and bit-depth-aware), freeze (mean absolute frame difference to a reference
 * picture), exact repeats, decode integrity counters and timestamp continuity. Presentation
 * timestamps are recovered from packet timestamps when the container stores none (pts == dts);
 * see docs/VIDEO_TIMESTAMP_MODEL.md. Decoded pictures are never retained beyond the reference
 * frames the detectors need; thumbnails are small RGB images made during the same pass.
 */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <emscripten.h>

#include "libavcodec/avcodec.h"
#include "libavfilter/avfilter.h"
#include "libavfilter/buffersink.h"
#include "libavfilter/buffersrc.h"
#include "libavformat/avformat.h"
#include "libavutil/audio_fifo.h"
#include "libavutil/avutil.h"
#include "libavutil/channel_layout.h"
#include "libavutil/opt.h"
#include "libavutil/parseutils.h"
#include "libswresample/swresample.h"
#include "libavutil/pixdesc.h"

#include "ebur128.h"

#ifdef FRAMEIQ_MT
#include <pthread.h>
#endif

#define AQ_ENGINE_VERSION "2.5.1"
#define AQ_MAX_CH 64
#define AQ_MAX_PROG 64
#define AQ_MAX_THREADS 16
#define AQ_ENVELOPE_BINS 2048
#define AQ_HISTORY_POINTS 4096
#define AQ_MAX_INTERVALS 10000
#define AQ_MAX_DISCONTINUITIES 10000
#define AQ_MAX_LOG 64
#define AQ_FIFO_LIMIT_SECONDS 60

/* Implemented in audioqc_lib.js. */
extern int aq_js_read(double pos, uint8_t* buf, int len);
extern void aq_js_progress(double media_time, double bytes_read);
extern void aq_js_thumb(int id, const uint8_t* rgb, int len);
extern int aq_js_write(double pos, const uint8_t* buf, int len);

/* ------------------------------------------------------------------------------------------ */
/* JSON output                                                                                 */

typedef struct {
  char* p;
  size_t len, cap;
} Buf;

static void buf_reserve(Buf* b, size_t extra) {
  if (b->len + extra + 1 <= b->cap) return;
  size_t cap = b->cap ? b->cap : 4096;
  while (cap < b->len + extra + 1) cap *= 2;
  b->p = realloc(b->p, cap);
  b->cap = cap;
}
static void bput(Buf* b, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  va_list ap2;
  va_copy(ap2, ap);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  buf_reserve(b, (size_t) n);
  vsnprintf(b->p + b->len, (size_t) n + 1, fmt, ap2);
  va_end(ap2);
  b->len += (size_t) n;
}
static void bnum(Buf* b, double v) {
  if (isfinite(v)) bput(b, "%.10g", v);
  else bput(b, "null");
}
/* Loudness values: -inf (digital silence / gated out) is written as -999, NaN (not available) as null. */
static void bnum_db(Buf* b, double v) {
  if (isinf(v) && v < 0) bput(b, "-999");
  else bnum(b, v);
}
static void bstr(Buf* b, const char* s) {
  bput(b, "\"");
  for (; s && *s; s++) {
    unsigned char c = (unsigned char) *s;
    if (c == '"' || c == '\\') bput(b, "\\%c", c);
    else if (c < 0x20) bput(b, "\\u%04x", c);
    else bput(b, "%c", c);
  }
  bput(b, "\"");
}

/* ------------------------------------------------------------------------------------------ */
/* Bounded series                                                                              */

typedef struct {
  int64_t start;      /* first sample position covered */
  int64_t bin;        /* samples per bin */
  int64_t fill;       /* samples accumulated in the current (last) bin */
  int count;          /* number of bins, the last may be partial */
  float min[AQ_ENVELOPE_BINS];
  float max[AQ_ENVELOPE_BINS];
} Envelope;

static void env_init(Envelope* e, int64_t start, int64_t est_samples) {
  e->start = start;
  e->bin = est_samples > 0 ? (est_samples + AQ_ENVELOPE_BINS - 1) / AQ_ENVELOPE_BINS : 256;
  if (e->bin < 1) e->bin = 1;
  e->fill = 0;
  e->count = 0;
}
static void env_halve(Envelope* e) {
  int n = 0;
  for (int i = 0; i < e->count; i += 2) {
    float mn = e->min[i], mx = e->max[i];
    if (i + 1 < e->count) {
      if (e->min[i + 1] < mn) mn = e->min[i + 1];
      if (e->max[i + 1] > mx) mx = e->max[i + 1];
    }
    e->min[n] = mn;
    e->max[n] = mx;
    n++;
  }
  /* The new last bin holds the old last pair; recompute its fill. */
  int64_t covered = (int64_t) (e->count - 1) * e->bin + e->fill;
  e->bin *= 2;
  e->count = n;
  e->fill = covered - (int64_t) (n - 1) * e->bin;
}
static inline void env_push(Envelope* e, float v) {
  if (e->count == 0 || e->fill == e->bin) {
    if (e->count == AQ_ENVELOPE_BINS) env_halve(e);
    if (e->count == 0 || e->fill == e->bin) {
      e->min[e->count] = v;
      e->max[e->count] = v;
      e->count++;
      e->fill = 1;
      return;
    }
  }
  int i = e->count - 1;
  if (v < e->min[i]) e->min[i] = v;
  if (v > e->max[i]) e->max[i] = v;
  e->fill++;
}

typedef struct {
  int64_t start, end; /* sample positions, end exclusive */
  int at_end;         /* still silent when the audio ended */
} Interval;

typedef struct {
  double threshold;   /* linear amplitude */
  int64_t min_len;    /* samples */
  int64_t run_start;  /* -1 when not in a run */
  Interval* items;
  int count, cap, dropped;
} Silence;

static void sil_init(Silence* s, double threshold, int64_t min_len) {
  memset(s, 0, sizeof(*s));
  s->threshold = threshold;
  s->min_len = min_len < 1 ? 1 : min_len;
  s->run_start = -1;
}
static void sil_emit(Silence* s, int64_t start, int64_t end, int at_end) {
  if (end - start < s->min_len) return;
  if (s->count == AQ_MAX_INTERVALS) {
    s->dropped++;
    return;
  }
  if (s->count == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 16;
    s->items = realloc(s->items, sizeof(Interval) * (size_t) s->cap);
  }
  s->items[s->count++] = (Interval){ start, end, at_end };
}
/* `silent` for the sample at absolute position `pos`. */
static inline void sil_step(Silence* s, int silent, int64_t pos) {
  if (silent) {
    if (s->run_start < 0) s->run_start = pos;
  } else if (s->run_start >= 0) {
    sil_emit(s, s->run_start, pos, 0);
    s->run_start = -1;
  }
}
static void sil_finish(Silence* s, int64_t end) {
  if (s->run_start >= 0) sil_emit(s, s->run_start, end, 1);
  s->run_start = -1;
}

typedef struct {
  int64_t start;  /* sample position at the end of the first tick */
  int64_t bin;    /* ticks per point */
  int64_t fill;   /* ticks in the last point */
  int count;
  float m[AQ_HISTORY_POINTS];
  float s[AQ_HISTORY_POINTS];
} History;

static void hist_halve(History* h) {
  int n = 0;
  for (int i = 0; i < h->count; i += 2) {
    float m = h->m[i], s = h->s[i];
    if (i + 1 < h->count) {
      if (!(m >= h->m[i + 1])) m = h->m[i + 1];
      if (!(s >= h->s[i + 1])) s = h->s[i + 1];
    }
    h->m[n] = m;
    h->s[n] = s;
    n++;
  }
  int64_t covered = (int64_t) (h->count - 1) * h->bin + h->fill;
  h->bin *= 2;
  h->count = n;
  h->fill = covered - (int64_t) (n - 1) * h->bin;
}
/* NaN = not available (window not yet filled). Points keep the maximum of their ticks. */
static void hist_push(History* h, float m, float s) {
  if (h->count == 0 || h->fill == h->bin) {
    if (h->count == AQ_HISTORY_POINTS) hist_halve(h);
    if (h->count == 0 || h->fill == h->bin) {
      h->m[h->count] = m;
      h->s[h->count] = s;
      h->count++;
      h->fill = 1;
      return;
    }
  }
  int i = h->count - 1;
  if (!(h->m[i] >= m)) h->m[i] = m;
  if (!(h->s[i] >= s)) h->s[i] = s;
  h->fill++;
}

/* ------------------------------------------------------------------------------------------ */
/* State                                                                                       */

typedef struct {
  double peak;
  double sumsq;
  int64_t n;
  Silence sil;
  Envelope env;
} ChanStats;

typedef struct {
  int index;            /* AVStream index */
  int decodable;
  AVCodecContext* dec;
  int channels, rate;
  int64_t first_pos;    /* -1 until the first frame */
  int64_t next_pos;     /* position after the last decoded sample */
  int64_t samples;
  int decode_errors, corrupt_frames;
  int discontinuities;
  double max_discontinuity; /* seconds, absolute */
  double first_discontinuity_at;
  /* Phase 3.4: expected timestamp of the next frame (time base 1/rate), re-anchored on every
   * frame that carries a timestamp, so one jump is counted once; and the position of every jump
   * (bounded, the rest counted). */
  int64_t ts_next;
  struct {
    int64_t expected, actual, sample;
  }* disc;
  int disc_count, disc_cap, disc_dropped;
  float** planes;       /* scratch for one frame */
  int planes_cap;
  ChanStats* ch;
  /* FIFO for programmes (planar), base = absolute position of fifo[c][0] */
  int users;
  float** fifo;
  int64_t fifo_base;
  int fifo_len, fifo_cap;
  int eof;
} Stream;

typedef struct {
  int nch;
  int src_stream[AQ_MAX_CH]; /* index into g.streams */
  int src_ch[AQ_MAX_CH];
  int role[AQ_MAX_CH];
  int rate;
  int failed;
  char error[256];
  /* scheduling (main thread) */
  int64_t start_pos, pos, end_pos;
  int started;
  int thread;
  /* measurement (owning thread) */
  ebur128_state* st;
  int64_t fed, next_tick, hop, next_mtick, mhop;
  double max_m, max_s;
  float* st_series;
  int st_count, st_cap;
  History hist;
  Silence sil;
  int ebur_error;
} Programme;

/* ------------------------------------------------------------------------------------------ */
/* Video state                                                                                 */

#define VQ_MAX_EVENTS 10000
#define VQ_MAX_THUMBS 64
#define VQ_HEAP_LIMIT 512

/* An interval in presentation order. Times are in the stream time base; `end` is exclusive (the
 * presentation timestamp of the first frame after the interval, or last pts + frame duration at
 * the end of the stream). Frames are 0-based presentation-order indices, `f1` inclusive. */
typedef struct {
  int64_t start, end;
  int64_t f0, f1;
  int at_end;
  int thumb; /* thumbnail id or -1 */
} VEvent;

typedef struct {
  VEvent* items;
  int count, cap, dropped;
} VEvents;

typedef struct {
  int64_t pts, frame;
  int w, h;
} ThumbMeta;

#define VQ_STEP_BUCKETS 32

/* Presentation-time steps between consecutive pictures, grouped within ±max(1 tick, 0.5 %). */
typedef struct {
  int64_t value, count;
} StepBucket;

typedef struct {
  int stream;               /* AVStream index, -1 = video analysis off */
  AVCodecContext* dec;
  AVRational tb;
  int fatal;
  char error[256];
  /* detection parameters */
  double black_pix, black_ratio, black_min, freeze_noise, freeze_min;
  int max_thumbs, thumb_w, thumb_h;
  /* picture format of the analysed frames */
  int w, h, fmt, depth, bytes, full_range, range_assumed, supported, nplanes;
  int plane_samples[4], plane_rows[4]; /* samples per row and rows of each plane */
  int64_t total_samples;
  unsigned black_thr_raw;
  int format_changes;
  /* timestamps */
  int ts_mode;               /* 0 undecided, 1 container, 2 recovered, 3 recovered → container */
  int saw_reordered_pkt;     /* any packet with pts != dts (both set) */
  int64_t *heap;
  int heap_n, heap_cap;
  int64_t heap_leftover;
  int64_t packets, packets_sent, packets_no_ts, packet_errors, receive_errors, corrupt_packets;
  /* Packets the demuxer marked AV_PKT_FLAG_DISCARD (outside an edit list): decoded as references,
   * but their pictures are dropped by libavcodec and never presented. */
  int64_t packets_discard;
  int64_t frames, corrupt_frames, missing_pts;
  int64_t first_pts, last_pts, last_dur, prev_dur;
  int64_t nonmono, dup_pts;
  int64_t min_delta, max_delta, prev_delta;
  StepBucket steps[VQ_STEP_BUCKETS];
  int nsteps;
  int64_t steps_overflow;
  VEvents step_changes; /* steps that differ from the previous step: [prev pts, pts, idx-1, idx] */
  int64_t interlaced, tff, bff;
  int log_errors, log_warnings;
  int64_t last_pkt_ts;
  int threads;
  /* black */
  int in_black;
  int64_t black_start, black_f0, black_frames;
  AVFrame* black_first;
  VEvents black;
  /* freeze */
  AVFrame* ref;
  int64_t ref_pts, ref_f, frozen_after_ref;
  VEvents freeze;
  /* exact repeats of the previous picture */
  AVFrame* prev;
  int prev_is_ref;
  int64_t exact_repeats, rep_f0, rep_start, rep_len;
  VEvents repeats;
  /* decode errors (frames flagged corrupt; packets the decoder rejected) */
  VEvents corrupt;
  VEvents errors;
  /* thumbnails (RGB24, thumb_w × thumb_h maximum each) */
  uint8_t* thumbs;
  ThumbMeta tmeta[VQ_MAX_THUMBS];
  int nthumbs, thumbs_dropped;
} Video;

static struct {
  AVFormatContext* fmt;
  AVIOContext* avio;
  double size, pos, bytes_read;
  Stream* streams;
  int nstreams;
  Programme progs[AQ_MAX_PROG];
  int nprogs;
  double silence_db, silence_min;
  int threads;
  Buf out;
  char* log_text[AQ_MAX_LOG];
  int log_count[AQ_MAX_LOG];
  int log_level[AQ_MAX_LOG];
  int log_source[AQ_MAX_LOG]; /* 0 container / other, 1 audio decoder, 2 video decoder */
  int nlog, log_dropped;
  double last_progress;
  int audio;                /* audio analysis enabled */
  int read_error;
  Video v;
} g = { .silence_db = -60.0, .silence_min = 1.0, .threads = 1, .audio = 1,
        .v = { .stream = -1, .black_pix = 0.10, .black_ratio = 0.98, .black_min = 0.5, .freeze_noise = 0.001,
               .freeze_min = 1.0, .max_thumbs = 24, .thumb_w = 192, .thumb_h = 108 } };

/* ------------------------------------------------------------------------------------------ */
/* Logging                                                                                     */

#ifdef FRAMEIQ_MT
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
#endif

/* Removes " @ 0x…" context addresses so that identical messages from different (thread) contexts
 * are counted together. */
static void strip_addresses(char* line) {
  char* p;
  while ((p = strstr(line, " @ 0x"))) {
    char* q = p + 5;
    while ((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f')) q++;
    memmove(p, q, strlen(q) + 1);
  }
}

static void log_add_locked(int level, int source, char* line) {
  strip_addresses(line);
  size_t l = strlen(line);
  while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
  if (!l) return;
  for (int i = 0; i < g.nlog; i++)
    if (g.log_source[i] == source && !strcmp(g.log_text[i], line)) {
      g.log_count[i]++;
      return;
    }
  if (g.nlog == AQ_MAX_LOG) {
    g.log_dropped++;
    return;
  }
  g.log_text[g.nlog] = strdup(line);
  g.log_count[g.nlog] = 1;
  g.log_level[g.nlog] = level;
  g.log_source[g.nlog] = source;
  g.nlog++;
}

static void log_add(int level, int source, char* line) {
#ifdef FRAMEIQ_MT
  pthread_mutex_lock(&log_mu);
#endif
  log_add_locked(level, source, line);
#ifdef FRAMEIQ_MT
  pthread_mutex_unlock(&log_mu);
#endif
}

static void log_cb(void* avcl, int level, const char* fmt, va_list vl) {
  if (level > AV_LOG_WARNING) return;
  char line[512];
  int print_prefix = 1;
  av_log_format_line2(avcl, level, fmt, vl, line, sizeof(line), &print_prefix);
#ifdef FRAMEIQ_MT
  pthread_mutex_lock(&log_mu);
#endif
  /* Messages of the video decoder (any of its frame-thread contexts) are counted for integrity;
   * every message records whether a video decoder, an audio decoder or something else (demuxer,
   * parser) wrote it, so that audio results are not affected by video decoding messages. */
  const AVClass* cls = avcl ? *(const AVClass**) avcl : NULL;
  int source = 0;
  if (cls && !strcmp(cls->class_name, "AVCodecContext")) {
    const enum AVMediaType t = ((const AVCodecContext*) avcl)->codec_type;
    source = t == AVMEDIA_TYPE_VIDEO ? 2 : t == AVMEDIA_TYPE_AUDIO ? 1 : 0;
  }
  if (source == 2 && g.v.dec) {
    if (level <= AV_LOG_ERROR) g.v.log_errors++;
    else g.v.log_warnings++;
  }
  log_add_locked(level, source, line);
#ifdef FRAMEIQ_MT
  pthread_mutex_unlock(&log_mu);
#endif
}

/* ------------------------------------------------------------------------------------------ */
/* I/O                                                                                         */

static int io_read(void* opaque, uint8_t* buf, int size) {
  (void) opaque;
  if (g.pos >= g.size) return AVERROR_EOF;
  int n = aq_js_read(g.pos, buf, size);
  if (n < 0) return AVERROR(EIO);
  if (n == 0) return AVERROR_EOF;
  g.pos += n;
  g.bytes_read += n;
  return n;
}
static int64_t io_seek(void* opaque, int64_t offset, int whence) {
  (void) opaque;
  whence &= ~AVSEEK_FORCE;
  if (whence == AVSEEK_SIZE) return (int64_t) g.size;
  double np = whence == SEEK_SET ? (double) offset
            : whence == SEEK_CUR ? g.pos + (double) offset
            : whence == SEEK_END ? g.size + (double) offset
                                 : -1;
  if (np < 0) return AVERROR(EINVAL);
  g.pos = np;
  return (int64_t) np;
}

/* ------------------------------------------------------------------------------------------ */
/* Programme measurement (runs on the programme's thread)                                      */

static void prog_measure(Programme* p, const float* x, int64_t n, int64_t pos) {
  if (p->failed) return;
  const int nch = p->nch;
  while (n > 0) {
    int64_t k = (p->next_mtick < p->next_tick ? p->next_mtick : p->next_tick) - p->fed;
    if (k > n) k = n;
    int e = ebur128_add_frames_float(p->st, x, (size_t) k);
    if (e && !p->ebur_error) p->ebur_error = e;
    for (int64_t i = 0; i < k; i++) {
      int silent = 1;
      for (int c = 0; c < nch; c++)
        if (fabsf(x[i * nch + c]) > p->sil.threshold) {
          silent = 0;
          break;
        }
      sil_step(&p->sil, silent, pos + i);
    }
    x += k * nch;
    n -= k;
    pos += k;
    p->fed += k;
    double m = NAN;
    int mdone = 0;
    if (p->fed == p->next_mtick) {
      mdone = 1;
      /* Max momentary is searched every 10 ms (a 400 ms burst is then never more than 5 ms
       * off a window position: < 0.06 dB); the 10 Hz history uses the same values. */
      if (p->fed >= p->hop * 4 && ebur128_loudness_momentary(p->st, &m) == EBUR128_SUCCESS) {
        if (!(p->max_m >= m)) p->max_m = m;
      } else m = NAN;
      p->next_mtick += p->mhop;
    }
    if (p->fed == p->next_tick) {
      double s = NAN;
      /* Rates where 100 ms is not a multiple of 10 ms (e.g. 22.05 kHz): evaluate here too. */
      if (!mdone && p->fed >= p->hop * 4 && ebur128_loudness_momentary(p->st, &m) == EBUR128_SUCCESS) {
        if (!(p->max_m >= m)) p->max_m = m;
      }
      /* Windows are evaluated only once completely filled with programme audio. */
      if (p->fed >= p->hop * 30 && ebur128_loudness_shortterm(p->st, &s) == EBUR128_SUCCESS) {
        if (!(p->max_s >= s)) p->max_s = s;
        if (p->st_count == p->st_cap) {
          p->st_cap = p->st_cap ? p->st_cap * 2 : 1024;
          p->st_series = realloc(p->st_series, sizeof(float) * (size_t) p->st_cap);
        }
        p->st_series[p->st_count++] = (float) s;
      } else s = NAN;
      if (p->hist.count == 0) p->hist.start = pos;
      hist_push(&p->hist, (float) m, (float) s);
      p->next_tick += p->hop;
    }
  }
}

#ifdef FRAMEIQ_MT
typedef struct Job {
  Programme* p;
  float* data;
  int64_t n, pos;
  struct Job* next;
} Job;

typedef struct {
  pthread_t tid;
  pthread_mutex_t mu;
  pthread_cond_t cv_put, cv_get;
  Job *head, *tail;
  int queued, done;
} Worker;

#define AQ_QUEUE_MAX 16
static Worker workers[AQ_MAX_THREADS];
static int nworkers;

static void* worker_main(void* arg) {
  Worker* w = arg;
  for (;;) {
    pthread_mutex_lock(&w->mu);
    while (!w->head && !w->done) pthread_cond_wait(&w->cv_get, &w->mu);
    Job* j = w->head;
    if (!j) {
      pthread_mutex_unlock(&w->mu);
      break;
    }
    w->head = j->next;
    if (!w->head) w->tail = NULL;
    w->queued--;
    pthread_cond_signal(&w->cv_put);
    pthread_mutex_unlock(&w->mu);
    prog_measure(j->p, j->data, j->n, j->pos);
    free(j->data);
    free(j);
  }
  return NULL;
}
#endif

/* Hands `n` interleaved frames starting at `pos` to the programme's thread (or measures inline). */
static void prog_submit(Programme* p, float* data, int64_t n, int64_t pos) {
#ifdef FRAMEIQ_MT
  if (nworkers > 0) {
    Worker* w = &workers[p->thread];
    Job* j = malloc(sizeof(Job));
    *j = (Job){ p, data, n, pos, NULL };
    pthread_mutex_lock(&w->mu);
    while (w->queued >= AQ_QUEUE_MAX) pthread_cond_wait(&w->cv_put, &w->mu);
    if (w->tail) w->tail->next = j;
    else w->head = j;
    w->tail = j;
    w->queued++;
    pthread_cond_signal(&w->cv_get);
    pthread_mutex_unlock(&w->mu);
    return;
  }
#endif
  prog_measure(p, data, n, pos);
  free(data);
}

/* ------------------------------------------------------------------------------------------ */
/* Programme scheduling (main thread)                                                          */

static void fifo_append(Stream* s, float** planes, int n) {
  if (s->fifo_len + n > s->fifo_cap) {
    int cap = s->fifo_cap ? s->fifo_cap : 65536;
    while (cap < s->fifo_len + n) cap *= 2;
    for (int c = 0; c < s->channels; c++) s->fifo[c] = realloc(s->fifo[c], sizeof(float) * (size_t) cap);
    s->fifo_cap = cap;
  }
  for (int c = 0; c < s->channels; c++) memcpy(s->fifo[c] + s->fifo_len, planes[c], sizeof(float) * (size_t) n);
  s->fifo_len += n;
}

static void fifo_drop(Stream* s, int64_t upto) {
  int64_t d = upto - s->fifo_base;
  if (d <= 0) return;
  if (d > s->fifo_len) d = s->fifo_len;
  for (int c = 0; c < s->channels; c++)
    memmove(s->fifo[c], s->fifo[c] + d, sizeof(float) * (size_t) (s->fifo_len - d));
  s->fifo_len -= (int) d;
  s->fifo_base += d;
}

static void prog_fail(Programme* p, const char* msg) {
  if (p->failed) return;
  p->failed = 1;
  snprintf(p->error, sizeof(p->error), "%s", msg);
}

/* Feeds every programme whatever all of its sources have available; then trims the FIFOs. */
static void schedule(int final) {
  for (int i = 0; i < g.nprogs; i++) {
    Programme* p = &g.progs[i];
    if (p->failed) continue;
    if (!p->started) {
      int64_t start = INT64_MIN;
      int ready = 1;
      for (int c = 0; c < p->nch; c++) {
        Stream* s = &g.streams[p->src_stream[c]];
        if (s->first_pos < 0) {
          ready = 0;
          if (s->eof) prog_fail(p, "A source stream produced no decodable audio.");
          break;
        }
        if (s->first_pos > start) start = s->first_pos;
      }
      if (p->failed || !ready) continue;
      p->started = 1;
      p->start_pos = p->pos = start;
    }
    int64_t avail = INT64_MAX;
    for (int c = 0; c < p->nch; c++) {
      Stream* s = &g.streams[p->src_stream[c]];
      int64_t a = s->fifo_base + s->fifo_len - p->pos;
      if (a < avail) avail = a;
    }
    if (avail <= 0) continue;
    const int nch = p->nch;
    float* data = malloc(sizeof(float) * (size_t) (avail * nch));
    for (int c = 0; c < nch; c++) {
      Stream* s = &g.streams[p->src_stream[c]];
      const float* src = s->fifo[p->src_ch[c]] + (p->pos - s->fifo_base);
      for (int64_t k = 0; k < avail; k++) data[k * nch + c] = src[k];
    }
    prog_submit(p, data, avail, p->pos);
    p->pos += avail;
  }
  /* Trim each FIFO to the slowest programme that reads it. */
  for (int si = 0; si < g.nstreams; si++) {
    Stream* s = &g.streams[si];
    if (!s->users || !s->fifo_len) continue;
    int64_t low = INT64_MAX;
    for (int i = 0; i < g.nprogs; i++) {
      Programme* p = &g.progs[i];
      if (p->failed) continue;
      for (int c = 0; c < p->nch; c++)
        if (p->src_stream[c] == si) {
          int64_t need = p->started ? p->pos : s->fifo_base; /* not started: keep everything */
          if (need < low) low = need;
        }
    }
    if (low == INT64_MAX) low = s->fifo_base + s->fifo_len;
    fifo_drop(s, low);
    if (!final && s->fifo_len > (int64_t) s->rate * AQ_FIFO_LIMIT_SECONDS) {
      for (int i = 0; i < g.nprogs; i++) {
        Programme* p = &g.progs[i];
        for (int c = 0; c < p->nch; c++)
          if (p->src_stream[c] == si)
            prog_fail(p, "Source streams are stored more than 60 s apart in the file; "
                         "combining them into one programme is not supported.");
      }
      fifo_drop(s, s->fifo_base + s->fifo_len);
    }
  }
}

/* ------------------------------------------------------------------------------------------ */
/* Decoding                                                                                    */

static int to_planar_float(Stream* s, const AVFrame* f) {
  const int ch = s->channels, n = f->nb_samples;
  if (n > s->planes_cap) {
    for (int c = 0; c < ch; c++) s->planes[c] = realloc(s->planes[c], sizeof(float) * (size_t) n);
    s->planes_cap = n;
  }
  const enum AVSampleFormat fmt = f->format;
  const int planar = av_sample_fmt_is_planar(fmt);
  for (int c = 0; c < ch; c++) {
    float* o = s->planes[c];
    const uint8_t* base = planar ? f->extended_data[c] : f->extended_data[0];
    const int stride = planar ? 1 : ch, off = planar ? 0 : c;
    switch (av_get_packed_sample_fmt(fmt)) {
      case AV_SAMPLE_FMT_U8:
        for (int i = 0; i < n; i++) o[i] = ((int) base[i * stride + off] - 128) / 128.0f;
        break;
      case AV_SAMPLE_FMT_S16:
        for (int i = 0; i < n; i++) o[i] = ((const int16_t*) base)[i * stride + off] / 32768.0f;
        break;
      case AV_SAMPLE_FMT_S32:
        for (int i = 0; i < n; i++) o[i] = (float) (((const int32_t*) base)[i * stride + off] / 2147483648.0);
        break;
      case AV_SAMPLE_FMT_S64:
        for (int i = 0; i < n; i++) o[i] = (float) (((const int64_t*) base)[i * stride + off] / 9223372036854775808.0);
        break;
      case AV_SAMPLE_FMT_FLT:
        for (int i = 0; i < n; i++) o[i] = ((const float*) base)[i * stride + off];
        break;
      case AV_SAMPLE_FMT_DBL:
        for (int i = 0; i < n; i++) o[i] = (float) ((const double*) base)[i * stride + off];
        break;
      default:
        return -1;
    }
  }
  return 0;
}

static void on_frame(Stream* s, AVFrame* f) {
  if (f->ch_layout.nb_channels != s->channels || f->sample_rate != s->rate) {
    s->decode_errors++;
    char msg[160];
    snprintf(msg, sizeof(msg), "Audio stream %d changed channel count or sample rate mid-stream; frames skipped.", s->index);
    log_add(AV_LOG_ERROR, 1, msg);
    return;
  }
  if (f->flags & AV_FRAME_FLAG_CORRUPT || f->decode_error_flags) s->corrupt_frames++;
  if (to_planar_float(s, f) < 0) {
    s->decode_errors++;
    return;
  }
  const AVStream* st = g.fmt->streams[s->index];
  int64_t ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
  int64_t p = ts != AV_NOPTS_VALUE ? av_rescale_q(ts, st->time_base, (AVRational){ 1, s->rate }) : AV_NOPTS_VALUE;
  if (s->first_pos < 0) {
    if (p == AV_NOPTS_VALUE)
      p = st->start_time != AV_NOPTS_VALUE ? av_rescale_q(st->start_time, st->time_base, (AVRational){ 1, s->rate }) : 0;
    s->first_pos = s->next_pos = p;
    s->ts_next = p;
    s->fifo_base = p;
    for (int c = 0; c < s->channels; c++) {
      double est = st->duration != AV_NOPTS_VALUE ? st->duration * av_q2d(st->time_base) * s->rate
                 : g.fmt->duration != AV_NOPTS_VALUE ? g.fmt->duration / (double) AV_TIME_BASE * s->rate
                                                     : 0;
      env_init(&s->ch[c].env, p, (int64_t) est);
    }
  } else if (p != AV_NOPTS_VALUE) {
    /* Samples are kept contiguous; timestamp jumps are reported, not applied. A jump is measured
     * against the timestamp expected from the previous frame (its timestamp + its samples), so
     * each jump is counted once. (Before Phase 3.4 it was measured against the contiguous sample
     * position, which counted every later frame again after a single jump.) */
    int64_t d = p - s->ts_next;
    int64_t tol = s->rate / 1000 + 1;
    if (d > tol || d < -tol) {
      double sec = fabs((double) d / s->rate);
      if (!s->discontinuities) s->first_discontinuity_at = (double) s->ts_next / s->rate;
      s->discontinuities++;
      if (sec > s->max_discontinuity) s->max_discontinuity = sec;
      if (s->disc_count == AQ_MAX_DISCONTINUITIES) s->disc_dropped++;
      else {
        if (s->disc_count == s->disc_cap) {
          s->disc_cap = s->disc_cap ? s->disc_cap * 2 : 16;
          s->disc = realloc(s->disc, sizeof(*s->disc) * (size_t) s->disc_cap);
        }
        s->disc[s->disc_count].expected = s->ts_next;
        s->disc[s->disc_count].actual = p;
        s->disc[s->disc_count].sample = s->next_pos;
        s->disc_count++;
      }
    }
  }
  const int n = f->nb_samples;
  s->ts_next = (p != AV_NOPTS_VALUE ? p : s->ts_next) + n;
  const int64_t pos0 = s->next_pos;
  for (int c = 0; c < s->channels; c++) {
    ChanStats* cs = &s->ch[c];
    const float* x = s->planes[c];
    double pk = cs->peak, sq = 0;
    for (int i = 0; i < n; i++) {
      float v = x[i];
      float a = fabsf(v);
      if (a > pk) pk = a;
      sq += (double) v * v;
      sil_step(&cs->sil, a <= cs->sil.threshold, pos0 + i);
      env_push(&cs->env, v);
    }
    cs->peak = pk;
    cs->sumsq += sq;
    cs->n += n;
  }
  if (s->users) fifo_append(s, s->planes, n);
  s->next_pos += n;
  s->samples += n;
}

static void drain(Stream* s, AVFrame* f) {
  for (;;) {
    int r = avcodec_receive_frame(s->dec, f);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
    if (r < 0) {
      s->decode_errors++;
      return;
    }
    on_frame(s, f);
    av_frame_unref(f);
  }
}

/* ------------------------------------------------------------------------------------------ */
/* Video                                                                                       */
/*
 * Timestamps (docs/VIDEO_TIMESTAMP_MODEL.md). A decoder returns pictures in presentation order
 * but labels each with the timestamp of the packet it was coded in. When the container stores
 * presentation timestamps (some packet has pts != dts, e.g. MP4 ctts, MPEG-TS PES PTS/DTS, MXF
 * index temporal offsets), those labels are the true presentation times ("container" mode).
 * When every packet has pts == dts although the codec reorders pictures (observed: H.264 in MXF
 * written without temporal offsets), the labels are decode-order times. The presentation time of
 * the k-th output picture is then the k-th smallest packet timestamp: every packet timestamp is
 * pushed into a min-heap and each output picture takes the smallest ("recovered" mode). This
 * holds when each packet carries exactly one picture; if the heap grows beyond VQ_HEAP_LIMIT
 * (pictures split over several packets) the engine falls back to the decoder's labels and the
 * timestamps are reported as unreliable. Nothing is ever derived from frame index x rate.
 */

static void ev_add(VEvents* e, VEvent ev) {
  if (e->count == VQ_MAX_EVENTS) {
    e->dropped++;
    return;
  }
  if (e->count == e->cap) {
    e->cap = e->cap ? e->cap * 2 : 16;
    e->items = realloc(e->items, sizeof(VEvent) * (size_t) e->cap);
  }
  e->items[e->count++] = ev;
}

static void heap_push(Video* v, int64_t x) {
  if (v->heap_n == v->heap_cap) {
    v->heap_cap = v->heap_cap ? v->heap_cap * 2 : 64;
    v->heap = realloc(v->heap, sizeof(int64_t) * (size_t) v->heap_cap);
  }
  int i = v->heap_n++;
  while (i > 0) {
    int pa = (i - 1) / 2;
    if (v->heap[pa] <= x) break;
    v->heap[i] = v->heap[pa];
    i = pa;
  }
  v->heap[i] = x;
}

static int64_t heap_pop(Video* v) {
  int64_t top = v->heap[0];
  int64_t x = v->heap[--v->heap_n];
  int i = 0;
  for (;;) {
    int c = 2 * i + 1;
    if (c >= v->heap_n) break;
    if (c + 1 < v->heap_n && v->heap[c + 1] < v->heap[c]) c++;
    if (v->heap[c] >= x) break;
    v->heap[i] = v->heap[c];
    i = c;
  }
  if (v->heap_n) v->heap[i] = x;
  return top;
}

/* (end - start) in the stream time base is at least `seconds` (1 ns slack for rounding). */
static int long_enough(const Video* v, int64_t start, int64_t end, double seconds) {
  return (double) (end - start) * v->tb.num >= (seconds - 1e-9) * v->tb.den;
}

static int is_yuvj(int fmt) {
  return fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_YUVJ422P || fmt == AV_PIX_FMT_YUVJ444P ||
         fmt == AV_PIX_FMT_YUVJ440P || fmt == AV_PIX_FMT_YUVJ411P;
}

/* Analysis parameters for the frame's picture format. Supported: planar / semi-planar YUV and
 * grey, 8 to 16 bit, native little-endian samples without bit shift (every format the enabled
 * software decoders produce). RGB, palette, packed and float formats are reported unsupported. */
static void video_setup_format(Video* v, const AVFrame* f) {
  const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(f->format);
  v->w = f->width;
  v->h = f->height;
  v->fmt = f->format;
  v->supported = 0;
  if (!d || f->width <= 0 || f->height <= 0) return;
  if (d->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_HWACCEL |
                  AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_FLOAT))
    return;
  if (d->nb_components > 1 && !(d->flags & AV_PIX_FMT_FLAG_PLANAR)) return;
  for (int c = 0; c < d->nb_components; c++)
    if (d->comp[c].shift || d->comp[c].depth != d->comp[0].depth) return;
  if (d->comp[0].plane != 0 || d->comp[0].offset != 0) return;
  v->depth = d->comp[0].depth;
  v->bytes = d->comp[0].step;
  if (v->depth < 8 || v->depth > 16 || v->bytes != (v->depth > 8 ? 2 : 1)) return;
  v->nplanes = av_pix_fmt_count_planes(f->format);
  v->total_samples = 0;
  for (int p = 0; p < v->nplanes && p < 4; p++) {
    int comps = 0;
    for (int c = 0; c < d->nb_components; c++) comps += d->comp[c].plane == p;
    const int chroma = d->nb_components >= 3 && (d->comp[1].plane == p || d->comp[2].plane == p);
    v->plane_samples[p] = AV_CEIL_RSHIFT(f->width, chroma ? d->log2_chroma_w : 0) * comps;
    v->plane_rows[p] = AV_CEIL_RSHIFT(f->height, chroma ? d->log2_chroma_h : 0);
    v->total_samples += (int64_t) v->plane_samples[p] * v->plane_rows[p];
  }
  v->full_range = f->color_range == AVCOL_RANGE_JPEG || is_yuvj(f->format);
  v->range_assumed = f->color_range == AVCOL_RANGE_UNSPECIFIED && !is_yuvj(f->format);
  /* Same rule as FFmpeg blackdetect: black level + threshold x nominal range, truncated. */
  const int factor = 1 << (v->depth - 8);
  const double thr =
      v->full_range ? v->black_pix * ((1 << v->depth) - 1) : 16.0 * factor + v->black_pix * (235 - 16) * factor;
  v->black_thr_raw = thr < 0 ? 0 : (unsigned) thr;
  v->supported = 1;
}

/* Fraction of luma samples at or below the black threshold >= black_ratio. Stops early once the
 * ratio can no longer be reached (the decision is unaffected). */
static int frame_black(const Video* v, const AVFrame* f) {
  const int64_t total = (int64_t) v->w * v->h;
  const unsigned thr = v->black_thr_raw;
  int64_t black = 0;
  for (int y = 0; y < v->h; y++) {
    int n = 0;
    const uint8_t* row = f->data[0] + (ptrdiff_t) y * f->linesize[0];
    if (v->bytes == 1)
      for (int x = 0; x < v->w; x++) n += row[x] <= thr;
    else
      for (int x = 0; x < v->w; x++) n += ((const uint16_t*) row)[x] <= thr;
    black += n;
    const int64_t remaining = (int64_t) (v->h - y - 1) * v->w;
    if ((double) (black + remaining) / (double) total < v->black_ratio) return 0;
  }
  return (double) black / (double) total >= v->black_ratio;
}

/* Sum of absolute sample differences over all planes. Returns 1 as soon as it exceeds `limit`. */
static int frame_sad(const Video* v, const AVFrame* a, const AVFrame* b, uint64_t limit, uint64_t* out) {
  uint64_t sad = 0;
  for (int p = 0; p < v->nplanes; p++) {
    const int n = v->plane_samples[p];
    for (int y = 0; y < v->plane_rows[p]; y++) {
      const uint8_t* ra = a->data[p] + (ptrdiff_t) y * a->linesize[p];
      const uint8_t* rb = b->data[p] + (ptrdiff_t) y * b->linesize[p];
      uint32_t s = 0;
      if (v->bytes == 1)
        for (int x = 0; x < n; x++) s += (uint32_t) abs((int) ra[x] - (int) rb[x]);
      else
        for (int x = 0; x < n; x++)
          s += (uint32_t) abs((int) ((const uint16_t*) ra)[x] - (int) ((const uint16_t*) rb)[x]);
      sad += s;
      if (sad > limit) {
        *out = sad;
        return 1;
      }
    }
  }
  *out = sad;
  return 0;
}

static double sample_at(const AVFrame* f, const AVPixFmtDescriptor* d, int c, int x, int y) {
  const AVComponentDescriptor* k = &d->comp[c];
  const uint8_t* p = f->data[k->plane] + (ptrdiff_t) y * f->linesize[k->plane] + (ptrdiff_t) x * k->step + k->offset;
  return k->depth <= 8 ? (double) p[0] : (double) *(const uint16_t*) p;
}

/* Small RGB picture of the frame (display aspect ratio, box-sampled, BT.601/709/2020 matrix by
 * the frame's colour space). SDR conversion only: no tone mapping for PQ / HLG material. */
static int thumb_make(Video* v, const AVFrame* f, int64_t pts, int64_t frame) {
  if (!v->supported || !v->thumbs) return -1;
  if (v->nthumbs >= v->max_thumbs) {
    v->thumbs_dropped++;
    return -1;
  }
  const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(f->format);
  const double sar =
      f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0 ? av_q2d(f->sample_aspect_ratio) : 1.0;
  const double dar = (double) v->w * sar / v->h;
  int ow = v->thumb_w, oh = (int) lround(ow / dar);
  if (oh > v->thumb_h) {
    oh = v->thumb_h;
    ow = (int) lround(oh * dar);
  }
  if (ow > v->w) ow = v->w;
  if (oh > v->h) oh = v->h;
  if (ow < 1) ow = 1;
  if (oh < 1) oh = 1;
  double kr = 0.299, kb = 0.114;
  const enum AVColorSpace cs = f->colorspace;
  if (cs == AVCOL_SPC_BT709 || (cs == AVCOL_SPC_UNSPECIFIED && v->h > 576)) kr = 0.2126, kb = 0.0722;
  else if (cs == AVCOL_SPC_BT2020_NCL || cs == AVCOL_SPC_BT2020_CL) kr = 0.2627, kb = 0.0593;
  const int chroma = d->nb_components >= 3;
  const double max = (double) ((1 << v->depth) - 1), fac = (double) (1 << (v->depth - 8));
  uint8_t* out = v->thumbs + (size_t) v->nthumbs * (size_t) v->thumb_w * (size_t) v->thumb_h * 3;
  for (int oy = 0; oy < oh; oy++)
    for (int ox = 0; ox < ow; ox++) {
      double Y = 0, U = 0, V = 0;
      for (int sy = 0; sy < 2; sy++)
        for (int sx = 0; sx < 2; sx++) {
          int x = (int) (((double) ox + 0.25 + 0.5 * sx) * v->w / ow);
          int y = (int) (((double) oy + 0.25 + 0.5 * sy) * v->h / oh);
          if (x >= v->w) x = v->w - 1;
          if (y >= v->h) y = v->h - 1;
          Y += sample_at(f, d, 0, x, y);
          if (chroma) {
            U += sample_at(f, d, 1, x >> d->log2_chroma_w, y >> d->log2_chroma_h);
            V += sample_at(f, d, 2, x >> d->log2_chroma_w, y >> d->log2_chroma_h);
          }
        }
      Y /= 4, U /= 4, V /= 4;
      double yn, cb = 0, cr = 0;
      if (v->full_range) {
        yn = Y / max;
        if (chroma) cb = (U - (max + 1) / 2) / max, cr = (V - (max + 1) / 2) / max;
      } else {
        yn = (Y - 16 * fac) / (219 * fac);
        if (chroma) cb = (U - 128 * fac) / (224 * fac), cr = (V - 128 * fac) / (224 * fac);
      }
      const double r = yn + 2 * (1 - kr) * cr, b = yn + 2 * (1 - kb) * cb;
      const double gg = (yn - kr * r - kb * b) / (1 - kr - kb);
      const double rgb[3] = { r, gg, b };
      for (int k = 0; k < 3; k++) {
        double c = rgb[k] < 0 ? 0 : rgb[k] > 1 ? 1 : rgb[k];
        out[((size_t) oy * ow + ox) * 3 + k] = (uint8_t) lround(c * 255);
      }
    }
  v->tmeta[v->nthumbs] = (ThumbMeta){ pts, frame, ow, oh };
  return v->nthumbs++;
}

static void drop_ref(AVFrame** f) {
  if (*f) av_frame_free(f);
}

static void close_black(Video* v, int64_t end, int64_t f1, int at_end) {
  if (!v->in_black) return;
  if (long_enough(v, v->black_start, end, v->black_min)) {
    int t = v->black_first ? thumb_make(v, v->black_first, v->black_start, v->black_f0) : -1;
    ev_add(&v->black, (VEvent){ v->black_start, end, v->black_f0, f1, at_end, t });
  }
  v->in_black = 0;
  drop_ref(&v->black_first);
}

static void close_freeze(Video* v, int64_t end, int64_t f1, int at_end) {
  if (v->ref && v->frozen_after_ref > 0 && long_enough(v, v->ref_pts, end, v->freeze_min)) {
    int t = thumb_make(v, v->ref, v->ref_pts, v->ref_f);
    ev_add(&v->freeze, (VEvent){ v->ref_pts, end, v->ref_f, f1, at_end, t });
  }
  v->frozen_after_ref = 0;
}

static void close_repeats(Video* v, int64_t end, int64_t f1, int at_end) {
  if (v->rep_len) ev_add(&v->repeats, (VEvent){ v->rep_start, end, v->rep_f0, f1, at_end, -1 });
  v->rep_len = 0;
}

/* Ends every open interval at `end` (exclusive) and drops the reference pictures. */
static void video_close_all(Video* v, int64_t end, int at_end) {
  const int64_t f1 = v->frames - 1;
  close_black(v, end, f1, at_end);
  close_freeze(v, end, f1, at_end);
  close_repeats(v, end, f1, at_end);
  if (!v->prev_is_ref) drop_ref(&v->prev);
  v->prev = NULL;
  v->prev_is_ref = 0;
  drop_ref(&v->ref);
}

static int64_t nominal_duration(const Video* v) {
  const AVStream* st = g.fmt->streams[v->stream];
  AVRational fr = st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0 ? st->avg_frame_rate : st->r_frame_rate;
  if (fr.num <= 0 || fr.den <= 0) return 0;
  return av_rescale_q(1, av_inv_q(fr), v->tb);
}

static void on_video_frame(Video* v, AVFrame* f) {
  /* Presentation timestamp. */
  if (v->ts_mode == 0) {
    v->ts_mode = v->saw_reordered_pkt ? 1 : 2;
    if (v->ts_mode == 1) v->heap_n = 0;
  }
  if (v->ts_mode == 2 && v->heap_n > VQ_HEAP_LIMIT) {
    v->ts_mode = 3;
    v->heap_n = 0;
    char msg[] = "Video packets do not carry one picture each; presentation timestamps could not be "
                 "recovered and decoder timestamps are used.";
    log_add(AV_LOG_WARNING, 2, msg);
  }
  int64_t pts = AV_NOPTS_VALUE;
  if (v->ts_mode == 2 && v->heap_n > 0) pts = heap_pop(v);
  else if (v->ts_mode != 2) pts = f->pts != AV_NOPTS_VALUE ? f->pts : f->best_effort_timestamp;
  int64_t dur = f->duration > 0 ? f->duration : nominal_duration(v);
  if (pts == AV_NOPTS_VALUE) {
    v->missing_pts++;
    pts = v->frames ? v->last_pts + (v->last_dur > 0 ? v->last_dur : 1) : 0;
  }
  const int64_t idx = v->frames;

  /* Continuity in presentation order. */
  if (idx > 0) {
    const int64_t d = pts - v->last_pts;
    if (d <= 0) {
      v->nonmono++;
      if (d == 0) v->dup_pts++;
    } else {
      if (!v->min_delta || d < v->min_delta) v->min_delta = d;
      if (d > v->max_delta) v->max_delta = d;
      /* Step statistics. Container packet durations are not used: some files store a constant
       * duration although the picture rate varies. Whether a step is a gap or a frame-rate change
       * is decided from the whole histogram (normalize.ts): a dominant step means constant frame
       * rate and every other step is a gap. */
      int k = 0;
      for (; k < v->nsteps; k++) {
        const int64_t tol = v->steps[k].value / 200 > 1 ? v->steps[k].value / 200 : 1;
        if (llabs(d - v->steps[k].value) <= tol) break;
      }
      if (k < v->nsteps) v->steps[k].count++;
      else if (v->nsteps < VQ_STEP_BUCKETS) v->steps[v->nsteps++] = (StepBucket){ d, 1 };
      else v->steps_overflow++;
      if (v->prev_delta) {
        const int64_t tol = v->prev_delta / 200 > 1 ? v->prev_delta / 200 : 1;
        if (llabs(d - v->prev_delta) > tol) ev_add(&v->step_changes, (VEvent){ v->last_pts, pts, idx - 1, idx, 0, -1 });
      }
      v->prev_delta = d;
    }
  } else {
    v->first_pts = pts;
  }
  if (dur <= 0) dur = v->last_dur > 0 ? v->last_dur : 0;

  if (f->flags & AV_FRAME_FLAG_INTERLACED) {
    v->interlaced++;
    if (f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) v->tff++;
    else v->bff++;
  }

  /* Picture format (first frame or mid-stream change). */
  const int range_full = f->color_range == AVCOL_RANGE_JPEG || is_yuvj(f->format);
  if (f->width != v->w || f->height != v->h || f->format != v->fmt || (v->supported && range_full != v->full_range)) {
    if (idx > 0) {
      v->format_changes++;
      video_close_all(v, pts, 0);
    }
    video_setup_format(v, f);
  }

  if ((f->flags & AV_FRAME_FLAG_CORRUPT) || f->decode_error_flags) {
    v->corrupt_frames++;
    int t = v->corrupt.count < 4 ? thumb_make(v, f, pts, idx) : -1;
    ev_add(&v->corrupt, (VEvent){ pts, pts + dur, idx, idx, 0, t });
  }

  if (v->supported) {
    /* Black. */
    if (frame_black(v, f)) {
      v->black_frames++;
      if (!v->in_black) {
        v->in_black = 1;
        v->black_start = pts;
        v->black_f0 = idx;
        v->black_first = av_frame_clone(f);
      }
    } else if (v->in_black) {
      close_black(v, pts, idx - 1, 0);
    }
    /* Freeze (difference to the reference picture) and exact repeats (difference to the previous
     * picture). The reference is the first picture of the current run of similar pictures. */
    if (!v->ref) {
      v->ref = av_frame_clone(f);
      v->ref_pts = pts;
      v->ref_f = idx;
      v->frozen_after_ref = 0;
      v->prev = v->ref;
      v->prev_is_ref = 1;
    } else {
      const uint64_t limit = (uint64_t) floor(v->freeze_noise * (double) v->total_samples * (double) (1 << v->depth));
      uint64_t sad = 0, sad_prev = 0;
      const int differs = frame_sad(v, v->ref, f, limit, &sad);
      int exact;
      if (v->prev_is_ref) exact = !differs && sad == 0;
      else exact = !frame_sad(v, v->prev, f, 0, &sad_prev);
      if (exact) {
        v->exact_repeats++;
        if (!v->rep_len) {
          v->rep_f0 = idx - 1;
          v->rep_start = v->last_pts;
        }
        v->rep_len++;
      } else {
        close_repeats(v, pts, idx - 1, 0);
      }
      if (!v->prev_is_ref) drop_ref(&v->prev);
      if (differs) {
        close_freeze(v, pts, idx - 1, 0);
        drop_ref(&v->ref);
        v->ref = av_frame_clone(f);
        v->ref_pts = pts;
        v->ref_f = idx;
        v->prev = v->ref;
        v->prev_is_ref = 1;
      } else {
        v->frozen_after_ref++;
        v->prev = av_frame_clone(f);
        v->prev_is_ref = 0;
      }
    }
  }

  v->last_pts = pts;
  v->last_dur = dur;
  v->frames++;
}

static void video_drain(Video* v, AVFrame* f) {
  for (int errors = 0;;) {
    int r = avcodec_receive_frame(v->dec, f);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
    if (r < 0) {
      v->receive_errors++;
      ev_add(&v->errors, (VEvent){ v->last_pkt_ts, v->last_pkt_ts, -1, -1, 0, -1 });
      if (++errors > 64) return;
      continue;
    }
    on_video_frame(v, f);
    av_frame_unref(f);
  }
}

static void video_packet(Video* v, AVPacket* pkt, AVFrame* f) {
  v->packets++;
  if (pkt->flags & AV_PKT_FLAG_CORRUPT) v->corrupt_packets++;
  const int discard = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
  if (discard) v->packets_discard++;
  if (pkt->pts != AV_NOPTS_VALUE && pkt->dts != AV_NOPTS_VALUE && pkt->pts != pkt->dts) v->saw_reordered_pkt = 1;
  const int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
  if (ts != AV_NOPTS_VALUE) v->last_pkt_ts = ts;
  int e;
  for (int tries = 0;; tries++) {
    e = avcodec_send_packet(v->dec, pkt);
    if (e != AVERROR(EAGAIN) || tries > 1000) break;
    video_drain(v, f);
  }
  if (e < 0) {
    v->packet_errors++;
    ev_add(&v->errors, (VEvent){ ts, ts, -1, -1, 0, -1 });
  } else {
    v->packets_sent++;
    /* A discarded packet produces no picture, so its timestamp must not enter the recovery heap
     * (a leading one would otherwise shift every recovered presentation time by one frame). */
    if ((v->ts_mode == 0 || v->ts_mode == 2) && !discard) {
      if (ts != AV_NOPTS_VALUE) heap_push(v, ts);
      else v->packets_no_ts++;
    }
  }
  video_drain(v, f);
}

static void video_finish(Video* v, AVFrame* f) {
  avcodec_send_packet(v->dec, NULL);
  video_drain(v, f);
  if (v->ts_mode == 2) v->heap_leftover = v->heap_n;
  if (v->frames) video_close_all(v, v->last_pts + v->last_dur, 1);
}

/* ------------------------------------------------------------------------------------------ */
/* Exports                                                                                     */

EMSCRIPTEN_KEEPALIVE int aq_open(double size) {
  /* Re-opening (rewrap compatibility checks) closes the previous input first. */
  if (g.fmt) avformat_close_input(&g.fmt);
  if (g.avio) {
    av_freep(&g.avio->buffer);
    avio_context_free(&g.avio);
  }
  free(g.streams);
  g.streams = NULL;
  g.bytes_read = 0;
  av_log_set_level(AV_LOG_WARNING);
  av_log_set_callback(log_cb);
  g.size = size;
  g.pos = 0;
  const int bufsize = 1 << 20;
  uint8_t* iobuf = av_malloc(bufsize);
  g.avio = avio_alloc_context(iobuf, bufsize, 0, NULL, io_read, NULL, io_seek);
  if (!g.avio) return AVERROR(ENOMEM);
  g.fmt = avformat_alloc_context();
  g.fmt->pb = g.avio;
  g.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
  int r = avformat_open_input(&g.fmt, "", NULL, NULL);
  if (r < 0) return r;
  r = avformat_find_stream_info(g.fmt, NULL);
  if (r < 0) return r;
  g.nstreams = (int) g.fmt->nb_streams;
  g.streams = calloc((size_t) g.nstreams, sizeof(Stream));
  for (int i = 0; i < g.nstreams; i++) {
    AVStream* st = g.fmt->streams[i];
    Stream* s = &g.streams[i];
    s->index = i;
    s->first_pos = -1;
    if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
      const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
      s->decodable = codec != NULL && st->codecpar->ch_layout.nb_channels > 0 &&
                     st->codecpar->ch_layout.nb_channels <= AQ_MAX_CH && st->codecpar->sample_rate > 0;
      s->channels = st->codecpar->ch_layout.nb_channels;
      s->rate = st->codecpar->sample_rate;
    }
  }
  return 0;
}

static const char* media_type(enum AVMediaType t) {
  const char* s = av_get_media_type_string(t);
  return s ? s : "unknown";
}

EMSCRIPTEN_KEEPALIVE const char* aq_probe_json(void) {
  Buf* b = &g.out;
  b->len = 0;
  bput(b, "{\"format\":");
  bstr(b, g.fmt->iformat->name);
  bput(b, ",\"formatLong\":");
  bstr(b, g.fmt->iformat->long_name ? g.fmt->iformat->long_name : "");
  bput(b, ",\"duration\":");
  bnum(b, g.fmt->duration != AV_NOPTS_VALUE ? g.fmt->duration / (double) AV_TIME_BASE : NAN);
  bput(b, ",\"durationSource\":\"%s\"",
       g.fmt->duration_estimation_method == AVFMT_DURATION_FROM_PTS      ? "pts"
       : g.fmt->duration_estimation_method == AVFMT_DURATION_FROM_STREAM ? "stream"
       : g.fmt->duration_estimation_method == AVFMT_DURATION_FROM_BITRATE ? "bitrate"
                                                                           : "unknown");
  bput(b, ",\"startTime\":");
  bnum(b, g.fmt->start_time != AV_NOPTS_VALUE ? g.fmt->start_time / (double) AV_TIME_BASE : NAN);
  AVDictionaryEntry* ftc = av_dict_get(g.fmt->metadata, "timecode", NULL, 0);
  bput(b, ",\"timecode\":");
  if (ftc) bstr(b, ftc->value);
  else bput(b, "null");
  bput(b, ",\"streams\":[");
  for (int i = 0; i < g.nstreams; i++) {
    AVStream* st = g.fmt->streams[i];
    AVCodecParameters* cp = st->codecpar;
    if (i) bput(b, ",");
    bput(b, "{\"index\":%d,\"type\":", i);
    bstr(b, media_type(cp->codec_type));
    bput(b, ",\"codec\":");
    bstr(b, avcodec_get_name(cp->codec_id));
    const AVCodecDescriptor* d = avcodec_descriptor_get(cp->codec_id);
    bput(b, ",\"codecLong\":");
    bstr(b, d && d->long_name ? d->long_name : "");
    bput(b, ",\"id\":%d", st->id);
    bput(b, ",\"startTime\":");
    bnum(b, st->start_time != AV_NOPTS_VALUE ? st->start_time * av_q2d(st->time_base) : NAN);
    bput(b, ",\"duration\":");
    bnum(b, st->duration != AV_NOPTS_VALUE ? st->duration * av_q2d(st->time_base) : NAN);
    AVDictionaryEntry* lang = av_dict_get(st->metadata, "language", NULL, 0);
    AVDictionaryEntry* title = av_dict_get(st->metadata, "title", NULL, 0);
    bput(b, ",\"language\":");
    if (lang) bstr(b, lang->value);
    else bput(b, "null");
    bput(b, ",\"title\":");
    if (title) bstr(b, title->value);
    else bput(b, "null");
    AVDictionaryEntry* tc = av_dict_get(st->metadata, "timecode", NULL, 0);
    bput(b, ",\"timecode\":");
    if (tc) bstr(b, tc->value);
    else bput(b, "null");
    if (cp->codec_type == AVMEDIA_TYPE_VIDEO) {
      const int attached = (st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
      const AVPixFmtDescriptor* pd = av_pix_fmt_desc_get(cp->format);
      bput(b, ",\"decodable\":%s,\"attachedPicture\":%s,\"width\":%d,\"height\":%d,\"pixFmt\":",
           avcodec_find_decoder(cp->codec_id) && !attached ? "true" : "false", attached ? "true" : "false", cp->width,
           cp->height);
      if (pd) bstr(b, pd->name);
      else bput(b, "null");
      bput(b, ",\"bitDepth\":");
      bnum(b, pd ? pd->comp[0].depth : cp->bits_per_raw_sample ? cp->bits_per_raw_sample : NAN);
      bput(b, ",\"colorRange\":");
      bstr(b, cp->color_range == AVCOL_RANGE_JPEG ? "full" : cp->color_range == AVCOL_RANGE_MPEG ? "limited" : "unknown");
      const char* csn = av_color_space_name(cp->color_space);
      const char* cpn = av_color_primaries_name(cp->color_primaries);
      const char* ctn = av_color_transfer_name(cp->color_trc);
      bput(b, ",\"colorSpace\":");
      bstr(b, csn ? csn : "unknown");
      bput(b, ",\"colorPrimaries\":");
      bstr(b, cpn ? cpn : "unknown");
      bput(b, ",\"colorTransfer\":");
      bstr(b, ctn ? ctn : "unknown");
      const char* fo = cp->field_order == AV_FIELD_PROGRESSIVE ? "progressive"
                     : cp->field_order == AV_FIELD_TT          ? "tt"
                     : cp->field_order == AV_FIELD_BB          ? "bb"
                     : cp->field_order == AV_FIELD_TB          ? "tb"
                     : cp->field_order == AV_FIELD_BT          ? "bt"
                                                               : "unknown";
      bput(b, ",\"fieldOrder\":\"%s\"", fo);
      bput(b, ",\"avgFrameRate\":[%d,%d],\"rFrameRate\":[%d,%d],\"timeBase\":[%d,%d],\"sar\":[%d,%d]",
           st->avg_frame_rate.num, st->avg_frame_rate.den, st->r_frame_rate.num, st->r_frame_rate.den, st->time_base.num,
           st->time_base.den, cp->sample_aspect_ratio.num, cp->sample_aspect_ratio.den);
      bput(b, ",\"nbFrames\":");
      bnum(b, st->nb_frames > 0 ? (double) st->nb_frames : NAN);
      const char* prof = avcodec_profile_name(cp->codec_id, cp->profile);
      bput(b, ",\"profile\":");
      if (prof) bstr(b, prof);
      else bput(b, "null");
      bput(b, ",\"level\":");
      bnum(b, cp->level > 0 ? cp->level : NAN);
      bput(b, ",\"videoDelay\":%d,\"bitRate\":", cp->video_delay);
      bnum(b, cp->bit_rate > 0 ? (double) cp->bit_rate : NAN);
    }
    if (cp->codec_type == AVMEDIA_TYPE_AUDIO) {
      char layout[128] = "";
      av_channel_layout_describe(&cp->ch_layout, layout, sizeof(layout));
      bput(b, ",\"decodable\":%s,\"sampleRate\":%d,\"channels\":%d,\"layout\":",
           g.streams[i].decodable ? "true" : "false", cp->sample_rate, cp->ch_layout.nb_channels);
      bstr(b, layout);
      bput(b, ",\"layoutDeclared\":%s", cp->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC ? "false" : "true");
      bput(b, ",\"channelNames\":[");
      for (int c = 0; c < cp->ch_layout.nb_channels; c++) {
        char name[32] = "";
        if (c) bput(b, ",");
        if (cp->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC &&
            av_channel_name(name, sizeof(name), av_channel_layout_channel_from_index(&cp->ch_layout, (unsigned) c)) > 0)
          bstr(b, name);
        else
          bput(b, "null");
      }
      bput(b, "],\"bitsPerSample\":%d,\"sampleFormat\":", cp->bits_per_raw_sample ? cp->bits_per_raw_sample : cp->bits_per_coded_sample);
      const char* sf = av_get_sample_fmt_name(cp->format);
      if (sf) bstr(b, sf);
      else bput(b, "null");
      bput(b, ",\"bitRate\":");
      bnum(b, cp->bit_rate > 0 ? (double) cp->bit_rate : NAN);
    }
    bput(b, "}");
  }
  bput(b, "]}");
  return b->p;
}

EMSCRIPTEN_KEEPALIVE void aq_set_options(double silence_db, double silence_min, int threads) {
  g.silence_db = silence_db;
  g.silence_min = silence_min;
  g.threads = threads < 1 ? 1 : threads > AQ_MAX_THREADS ? AQ_MAX_THREADS : threads;
}

/* audio: 0 = audio streams are not decoded. video_stream: index of the video stream to analyse,
 * -1 = none. Returns 0, or -1 when the stream is not a decodable video stream. */
EMSCRIPTEN_KEEPALIVE int aq_set_mode(int audio, int video_stream) {
  g.audio = audio != 0;
  g.v.stream = -1;
  if (video_stream < 0) return 0;
  if (video_stream >= g.nstreams) return -1;
  AVStream* st = g.fmt->streams[video_stream];
  if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO || (st->disposition & AV_DISPOSITION_ATTACHED_PIC) ||
      !avcodec_find_decoder(st->codecpar->codec_id))
    return -1;
  g.v.stream = video_stream;
  return 0;
}

EMSCRIPTEN_KEEPALIVE void aq_set_video_options(double black_pix, double black_ratio, double black_min,
                                               double freeze_noise, double freeze_min, int max_thumbs, int thumb_w,
                                               int thumb_h) {
  g.v.black_pix = black_pix;
  g.v.black_ratio = black_ratio;
  g.v.black_min = black_min;
  g.v.freeze_noise = freeze_noise;
  g.v.freeze_min = freeze_min;
  g.v.max_thumbs = max_thumbs < 0 ? 0 : max_thumbs > VQ_MAX_THUMBS ? VQ_MAX_THUMBS : max_thumbs;
  g.v.thumb_w = thumb_w < 16 ? 16 : thumb_w > 480 ? 480 : thumb_w;
  g.v.thumb_h = thumb_h < 16 ? 16 : thumb_h > 270 ? 270 : thumb_h;
}

EMSCRIPTEN_KEEPALIVE int aq_add_programme(int nch) {
  if (g.nprogs == AQ_MAX_PROG || nch < 1 || nch > AQ_MAX_CH) return -1;
  Programme* p = &g.progs[g.nprogs];
  memset(p, 0, sizeof(*p));
  p->nch = nch;
  return g.nprogs++;
}

/* role: libebur128 `enum channel` value (0 = excluded from loudness, e.g. LFE). */
EMSCRIPTEN_KEEPALIVE int aq_set_programme_channel(int prog, int slot, int stream, int channel, int role) {
  if (prog < 0 || prog >= g.nprogs) return -1;
  Programme* p = &g.progs[prog];
  if (slot < 0 || slot >= p->nch || stream < 0 || stream >= g.nstreams) return -2;
  Stream* s = &g.streams[stream];
  if (!s->decodable || channel < 0 || channel >= s->channels) return -3;
  if (role < 0 || role > EBUR128_Bm045) return -4;
  p->src_stream[slot] = stream;
  p->src_ch[slot] = channel;
  p->role[slot] = role;
  return 0;
}

EMSCRIPTEN_KEEPALIVE int aq_run(void) {
  const double thr = pow(10.0, g.silence_db / 20.0);
  /* Validate programmes and create their meters. */
  for (int i = 0; i < g.nprogs; i++) {
    Programme* p = &g.progs[i];
    if (!g.audio) prog_fail(p, "Audio analysis is not enabled for this job.");
    p->rate = g.streams[p->src_stream[0]].rate;
    for (int c = 1; c < p->nch; c++)
      if (g.streams[p->src_stream[c]].rate != p->rate)
        prog_fail(p, "Source channels have different sample rates; resampling is not performed, so this "
                     "combination is not supported.");
    p->max_m = p->max_s = NAN;
    sil_init(&p->sil, thr, (int64_t) llround(g.silence_min * p->rate));
    if (p->failed) continue;
    p->st = ebur128_init((unsigned) p->nch, (unsigned long) p->rate,
                         EBUR128_MODE_M | EBUR128_MODE_S | EBUR128_MODE_I | EBUR128_MODE_TRUE_PEAK |
                             EBUR128_MODE_SAMPLE_PEAK);
    if (!p->st) {
      prog_fail(p, "libebur128 could not be initialised for this channel count / sample rate.");
      continue;
    }
    for (int c = 0; c < p->nch; c++) ebur128_set_channel(p->st, (unsigned) c, p->role[c]);
    p->hop = (p->rate + 5) / 10; /* libebur128's 100 ms block */
    p->next_tick = p->hop;
    p->mhop = (p->rate + 50) / 100;
    if (p->mhop < 1) p->mhop = 1;
    p->next_mtick = p->mhop;
    p->hist.bin = 1;
    for (int c = 0; c < p->nch; c++) g.streams[p->src_stream[c]].users++;
  }
  /* Open decoders for every decodable audio stream; discard everything else. */
  for (int i = 0; i < g.nstreams; i++) {
    Stream* s = &g.streams[i];
    AVStream* st = g.fmt->streams[i];
    if (i == g.v.stream) continue;
    if (!s->decodable || !g.audio) {
      st->discard = AVDISCARD_ALL;
      continue;
    }
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    s->dec = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(s->dec, st->codecpar);
    s->dec->pkt_timebase = st->time_base;
    if (avcodec_open2(s->dec, codec, NULL) < 0) {
      s->decodable = 0;
      st->discard = AVDISCARD_ALL;
      continue;
    }
    s->planes = calloc((size_t) s->channels, sizeof(float*));
    s->fifo = calloc((size_t) s->channels, sizeof(float*));
    s->ch = calloc((size_t) s->channels, sizeof(ChanStats));
    for (int c = 0; c < s->channels; c++) sil_init(&s->ch[c].sil, thr, (int64_t) llround(g.silence_min * s->rate));
  }
  Video* v = &g.v;
  int want_video_threads = 1;
#ifdef FRAMEIQ_MT
  nworkers = 0;
  int live = 0;
  for (int i = 0; i < g.nprogs; i++) live += !g.progs[i].failed;
  int want = g.threads < live ? g.threads : live;
  if (v->stream >= 0) {
    /* Thread budget (g.threads never exceeds the preloaded pthread pool, so no thread creation has
     * to wait for a new Web Worker): programme workers only when there are several programmes,
     * the rest for frame-threaded video decoding. Large pictures get fewer decoding threads to
     * keep the number of pictures in flight (memory) bounded. */
    want = live > 1 ? (g.threads / 4 > 2 ? g.threads / 4 : 2) : 0;
    if (want > live) want = live;
    if (want > g.threads - 1) want = 0;
    want_video_threads = g.threads - want;
    const AVCodecParameters* vp = g.fmt->streams[v->stream]->codecpar;
    if ((int64_t) vp->width * vp->height > 1920 * 1088 && want_video_threads > 6) want_video_threads = 6;
    if (want_video_threads < 1) want_video_threads = 1;
  }
  if (want > 1) {
    nworkers = want;
    for (int w = 0; w < nworkers; w++) {
      memset(&workers[w], 0, sizeof(Worker));
      pthread_mutex_init(&workers[w].mu, NULL);
      pthread_cond_init(&workers[w].cv_put, NULL);
      pthread_cond_init(&workers[w].cv_get, NULL);
      if (pthread_create(&workers[w].tid, NULL, worker_main, &workers[w]) != 0) {
        nworkers = w; /* run with the threads that started */
        break;
      }
    }
  }
  for (int i = 0, k = 0; i < g.nprogs; i++)
    if (!g.progs[i].failed) g.progs[i].thread = nworkers ? (k++ % nworkers) : 0;
#endif
  /* Video decoder. */
  if (v->stream >= 0) {
    AVStream* st = g.fmt->streams[v->stream];
    st->discard = AVDISCARD_DEFAULT;
    v->tb = st->time_base;
    v->first_pts = v->last_pts = AV_NOPTS_VALUE;
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    v->dec = codec ? avcodec_alloc_context3(codec) : NULL;
    if (v->dec) {
      avcodec_parameters_to_context(v->dec, st->codecpar);
      v->dec->pkt_timebase = st->time_base;
      /* Damaged pictures are returned (flagged) instead of silently dropped, so that they are
       * counted and the timestamp bookkeeping stays one picture per packet. */
      v->dec->flags |= AV_CODEC_FLAG_OUTPUT_CORRUPT;
#ifdef FRAMEIQ_MT
      v->dec->thread_count = want_video_threads;
      v->dec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
#endif
      if (avcodec_open2(v->dec, codec, NULL) < 0) avcodec_free_context(&v->dec);
    }
    if (!v->dec) {
      v->fatal = 1;
      snprintf(v->error, sizeof(v->error), "The %s video decoder could not be opened.",
               avcodec_get_name(st->codecpar->codec_id));
    } else {
      v->threads = v->dec->thread_count > 0 ? v->dec->thread_count : 1;
      if (v->max_thumbs > 0) v->thumbs = malloc((size_t) v->max_thumbs * v->thumb_w * v->thumb_h * 3);
    }
  }
  for (int i = 0; i < g.nstreams; i++)
    if (i != v->stream && g.fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
      g.fmt->streams[i]->discard = AVDISCARD_ALL;
  (void) want_video_threads;
  AVPacket* pkt = av_packet_alloc();
  AVFrame* f = av_frame_alloc();
  int read_error = 0;
  for (;;) {
    int r = av_read_frame(g.fmt, pkt);
    if (r == AVERROR(EAGAIN)) continue;
    if (r < 0) {
      if (r != AVERROR_EOF) read_error = r;
      break;
    }
    Stream* s = &g.streams[pkt->stream_index];
    if (pkt->stream_index == v->stream && v->dec) {
      video_packet(v, pkt, f);
    } else if (s->dec) {
      int e = avcodec_send_packet(s->dec, pkt);
      if (e < 0 && e != AVERROR(EAGAIN)) s->decode_errors++;
      drain(s, f);
      schedule(0);
    }
    av_packet_unref(pkt);
    double now = emscripten_get_now();
    if (now - g.last_progress > 200) {
      g.last_progress = now;
      double t = -INFINITY;
      for (int i = 0; i < g.nstreams; i++)
        if (g.streams[i].dec && g.streams[i].first_pos >= 0) {
          double ts = (double) g.streams[i].next_pos / g.streams[i].rate;
          if (ts > t) t = ts;
        }
      if (v->dec && v->frames) {
        double ts = (double) v->last_pts * av_q2d(v->tb);
        if (ts > t) t = ts;
      }
      aq_js_progress(t, g.bytes_read);
    }
  }
  for (int i = 0; i < g.nstreams; i++) {
    Stream* s = &g.streams[i];
    if (!s->dec) continue;
    avcodec_send_packet(s->dec, NULL);
    drain(s, f);
    s->eof = 1;
  }
  if (v->dec) video_finish(v, f);
  schedule(1);
  /* End positions and finishing of silence runs. */
  for (int i = 0; i < g.nstreams; i++) {
    Stream* s = &g.streams[i];
    if (!s->dec) continue;
    for (int c = 0; c < s->channels; c++) sil_finish(&s->ch[c].sil, s->next_pos);
  }
#ifdef FRAMEIQ_MT
  for (int w = 0; w < nworkers; w++) {
    pthread_mutex_lock(&workers[w].mu);
    workers[w].done = 1;
    pthread_cond_signal(&workers[w].cv_get);
    pthread_mutex_unlock(&workers[w].mu);
  }
  for (int w = 0; w < nworkers; w++) pthread_join(workers[w].tid, NULL);
#endif
  for (int i = 0; i < g.nprogs; i++) {
    Programme* p = &g.progs[i];
    p->end_pos = p->started ? p->pos : 0;
    if (!p->failed && p->started) sil_finish(&p->sil, p->pos);
    if (!p->failed && !p->started) prog_fail(p, "No audio was decoded for this programme.");
  }
  av_frame_free(&f);
  av_packet_free(&pkt);
  aq_js_progress(INFINITY, g.bytes_read);
  g.read_error = read_error;
  return read_error;
}

static int cmp(const void* a, const void* b) {
  double x = *(const double*) a, y = *(const double*) b;
  return x < y ? -1 : x > y;
}

/* Tech 3342 §5 (MATLAB reference algorithm) on the 10 Hz short-term series. */
static int lra_compute(const float* stl, int n, double* lra, double* low, double* high) {
  double* v = malloc(sizeof(double) * (size_t) (n ? n : 1));
  int m = 0;
  double power = 0;
  for (int i = 0; i < n; i++)
    if (isfinite(stl[i]) && stl[i] >= -70.0) {
      v[m++] = stl[i];
      power += pow(10.0, stl[i] / 10.0);
    }
  if (!m) {
    free(v);
    return 0;
  }
  double integrated = 10.0 * log10(power / m);
  int k = 0;
  for (int i = 0; i < m; i++)
    if (v[i] >= integrated - 20.0) v[k++] = v[i];
  if (!k) {
    free(v);
    return 0;
  }
  qsort(v, (size_t) k, sizeof(double), cmp);
  /* MATLAB: round((n-1)*p/100 + 1), 1-based; round() is half away from zero. */
  int il = (int) floor((k - 1) * 10.0 / 100.0 + 1 + 0.5) - 1;
  int ih = (int) floor((k - 1) * 95.0 / 100.0 + 1 + 0.5) - 1;
  *low = v[il];
  *high = v[ih];
  *lra = *high - *low;
  free(v);
  return 1;
}

static void emit_intervals(Buf* b, const Silence* s, double rate) {
  bput(b, "{\"intervals\":[");
  for (int i = 0; i < s->count; i++) {
    if (i) bput(b, ",");
    bput(b, "[");
    bnum(b, s->items[i].start / rate);
    bput(b, ",");
    bnum(b, s->items[i].end / rate);
    bput(b, ",%d]", s->items[i].at_end);
  }
  bput(b, "],\"dropped\":%d}", s->dropped);
}

static void bts(Buf* b, int64_t t) {
  if (t == AV_NOPTS_VALUE) bput(b, "null");
  else bput(b, "%lld", (long long) t);
}

static void emit_vevents(Buf* b, const char* name, const VEvents* e) {
  bput(b, ",\"%s\":{\"events\":[", name);
  for (int i = 0; i < e->count; i++) {
    const VEvent* x = &e->items[i];
    if (i) bput(b, ",");
    bput(b, "[");
    bts(b, x->start);
    bput(b, ",");
    bts(b, x->end);
    bput(b, ",%lld,%lld,%d,%d]", (long long) x->f0, (long long) x->f1, x->at_end, x->thumb);
  }
  bput(b, "],\"dropped\":%d}", e->dropped);
}

static void emit_video(Buf* b) {
  const Video* v = &g.v;
  if (v->stream < 0) {
    bput(b, "null");
    return;
  }
  const AVStream* st = g.fmt->streams[v->stream];
  bput(b, "{\"stream\":%d,\"codec\":", v->stream);
  bstr(b, avcodec_get_name(st->codecpar->codec_id));
  bput(b, ",\"fatal\":%s,\"error\":", v->fatal ? "true" : "false");
  if (v->fatal) bstr(b, v->error);
  else bput(b, "null");
  const AVPixFmtDescriptor* pd = v->w ? av_pix_fmt_desc_get(v->fmt) : NULL;
  bput(b, ",\"timeBase\":[%d,%d],\"threads\":%d,\"width\":%d,\"height\":%d,\"pixFmt\":", v->tb.num, v->tb.den,
       v->threads, v->w, v->h);
  if (pd) bstr(b, pd->name);
  else bput(b, "null");
  bput(b, ",\"bitDepth\":%d,\"range\":%s,\"rangeAssumed\":%s,\"lumaSupported\":%s,\"formatChanges\":%d",
       v->depth, !v->supported ? "null" : v->full_range ? "\"full\"" : "\"limited\"", v->range_assumed ? "true" : "false",
       v->supported ? "true" : "false", v->format_changes);
  bput(b, ",\"timestampMode\":\"%s\",\"reorderDepth\":%d,\"heapLeftover\":%lld,\"packetsWithoutTimestamp\":%lld",
       v->ts_mode == 1 ? "container" : v->ts_mode == 2 ? "recovered" : v->ts_mode == 3 ? "recovered-fallback" : "none",
       v->dec ? v->dec->has_b_frames : 0, (long long) v->heap_leftover, (long long) v->packets_no_ts);
  bput(b, ",\"packets\":%lld,\"packetsDecoded\":%lld,\"packetErrors\":%lld,\"receiveErrors\":%lld,"
          "\"corruptPackets\":%lld,\"corruptFrames\":%lld,\"frames\":%lld,\"missingPts\":%lld,"
          "\"logErrors\":%d,\"logWarnings\":%d,\"packetsDiscarded\":%lld",
       (long long) v->packets, (long long) v->packets_sent, (long long) v->packet_errors, (long long) v->receive_errors,
       (long long) v->corrupt_packets, (long long) v->corrupt_frames, (long long) v->frames, (long long) v->missing_pts,
       v->log_errors, v->log_warnings, (long long) v->packets_discard);
  bput(b, ",\"firstPts\":");
  bts(b, v->frames ? v->first_pts : AV_NOPTS_VALUE);
  bput(b, ",\"lastPts\":");
  bts(b, v->frames ? v->last_pts : AV_NOPTS_VALUE);
  bput(b, ",\"endPts\":");
  bts(b, v->frames ? v->last_pts + v->last_dur : AV_NOPTS_VALUE);
  bput(b, ",\"lastDuration\":%lld,\"nonMonotonic\":%lld,\"duplicatePts\":%lld,\"steps\":[",
       (long long) v->last_dur, (long long) v->nonmono, (long long) v->dup_pts);
  for (int k = 0; k < v->nsteps; k++)
    bput(b, "%s[%lld,%lld]", k ? "," : "", (long long) v->steps[k].value, (long long) v->steps[k].count);
  bput(b, "],\"stepsOverflow\":%lld", (long long) v->steps_overflow);
  emit_vevents(b, "stepChanges", &v->step_changes);
  bput(b, ",\"minDelta\":%lld,\"maxDelta\":%lld,\"interlacedFrames\":%lld,\"tffFrames\":%lld,\"bffFrames\":%lld,"
          "\"blackFrames\":%lld,\"exactRepeats\":%lld",
       (long long) v->min_delta, (long long) v->max_delta, (long long) v->interlaced, (long long) v->tff,
       (long long) v->bff, (long long) v->black_frames, (long long) v->exact_repeats);
  emit_vevents(b, "black", &v->black);
  emit_vevents(b, "freeze", &v->freeze);
  emit_vevents(b, "repeats", &v->repeats);
  emit_vevents(b, "corrupt", &v->corrupt);
  emit_vevents(b, "errors", &v->errors);
  bput(b, ",\"thumbnails\":[");
  for (int i = 0; i < v->nthumbs; i++) {
    if (i) bput(b, ",");
    bput(b, "{\"id\":%d,\"pts\":%lld,\"frame\":%lld,\"width\":%d,\"height\":%d}", i, (long long) v->tmeta[i].pts,
         (long long) v->tmeta[i].frame, v->tmeta[i].w, v->tmeta[i].h);
  }
  bput(b, "],\"thumbnailsDropped\":%d,\"config\":{\"blackPixelThreshold\":", v->thumbs_dropped);
  bnum(b, v->black_pix);
  bput(b, ",\"blackPictureRatio\":");
  bnum(b, v->black_ratio);
  bput(b, ",\"blackMinDuration\":");
  bnum(b, v->black_min);
  bput(b, ",\"freezeNoise\":");
  bnum(b, v->freeze_noise);
  bput(b, ",\"freezeMinDuration\":");
  bnum(b, v->freeze_min);
  bput(b, ",\"maxThumbnails\":%d,\"thumbnailWidth\":%d,\"thumbnailHeight\":%d,\"blackThresholdRaw\":%u}}",
       v->max_thumbs, v->thumb_w, v->thumb_h, v->black_thr_raw);
}

/* Hands every thumbnail's RGB24 pixels to the host (Module.aqThumb(id, bytes)). */
EMSCRIPTEN_KEEPALIVE int aq_emit_thumbs(void) {
  const Video* v = &g.v;
  for (int i = 0; i < v->nthumbs; i++)
    aq_js_thumb(i, v->thumbs + (size_t) i * v->thumb_w * v->thumb_h * 3, v->tmeta[i].w * v->tmeta[i].h * 3);
  return v->nthumbs;
}

EMSCRIPTEN_KEEPALIVE const char* aq_result_json(void) {
  Buf* b = &g.out;
  b->len = 0;
  bput(b, "{\"bytesRead\":%.0f,\"readError\":%d,\"audioEnabled\":%s,\"video\":", g.bytes_read, g.read_error,
       g.audio ? "true" : "false");
  emit_video(b);
  bput(b, ",\"streams\":[");
  int first = 1;
  for (int i = 0; i < g.nstreams; i++) {
    Stream* s = &g.streams[i];
    if (g.fmt->streams[i]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO || !g.audio) continue;
    if (!first) bput(b, ",");
    first = 0;
    bput(b, "{\"index\":%d,\"decoded\":%s,\"sampleRate\":%d,\"channels\":%d,\"samples\":%lld,", i,
         s->dec ? "true" : "false", s->rate, s->channels, (long long) s->samples);
    bput(b, "\"start\":");
    bnum(b, s->first_pos >= 0 ? (double) s->first_pos / s->rate : NAN);
    bput(b, ",\"end\":");
    bnum(b, s->first_pos >= 0 ? (double) s->next_pos / s->rate : NAN);
    bput(b, ",\"decodeErrors\":%d,\"corruptFrames\":%d,\"discontinuities\":%d,\"maxDiscontinuity\":",
         s->decode_errors, s->corrupt_frames, s->discontinuities);
    bnum(b, s->discontinuities ? s->max_discontinuity : NAN);
    bput(b, ",\"firstDiscontinuityAt\":");
    bnum(b, s->discontinuities ? s->first_discontinuity_at : NAN);
    /* [expected timestamp, actual timestamp, contiguous sample position] in seconds. */
    bput(b, ",\"discontinuityEvents\":[");
    for (int k = 0; k < s->disc_count; k++) {
      bput(b, "%s[", k ? "," : "");
      bnum(b, (double) s->disc[k].expected / s->rate);
      bput(b, ",");
      bnum(b, (double) s->disc[k].actual / s->rate);
      bput(b, ",");
      bnum(b, (double) s->disc[k].sample / s->rate);
      bput(b, "]");
    }
    bput(b, "],\"discontinuitiesDropped\":%d", s->disc_dropped);
    bput(b, ",\"channelStats\":[");
    for (int c = 0; s->dec && c < s->channels; c++) {
      ChanStats* cs = &s->ch[c];
      if (c) bput(b, ",");
      bput(b, "{\"peak\":");
      bnum(b, cs->n ? cs->peak : NAN);
      bput(b, ",\"meanSquare\":");
      bnum(b, cs->n ? cs->sumsq / (double) cs->n : NAN);
      bput(b, ",\"silence\":");
      emit_intervals(b, &cs->sil, s->rate);
      bput(b, ",\"envelope\":{\"start\":");
      bnum(b, (double) cs->env.start / s->rate);
      bput(b, ",\"binSeconds\":");
      bnum(b, (double) cs->env.bin / s->rate);
      bput(b, ",\"min\":[");
      for (int k = 0; k < cs->env.count; k++) {
        if (k) bput(b, ",");
        bput(b, "%.5g", cs->env.min[k]);
      }
      bput(b, "],\"max\":[");
      for (int k = 0; k < cs->env.count; k++) {
        if (k) bput(b, ",");
        bput(b, "%.5g", cs->env.max[k]);
      }
      bput(b, "]}}");
    }
    bput(b, "]}");
  }
  bput(b, "],\"programmes\":[");
  for (int i = 0; i < g.nprogs; i++) {
    Programme* p = &g.progs[i];
    if (i) bput(b, ",");
    bput(b, "{\"index\":%d,\"failed\":%s,\"error\":", i, p->failed ? "true" : "false");
    if (p->failed) bstr(b, p->error);
    else bput(b, "null");
    bput(b, ",\"sampleRate\":%d,\"start\":", p->rate);
    bnum(b, p->started ? (double) p->start_pos / p->rate : NAN);
    bput(b, ",\"end\":");
    bnum(b, p->started ? (double) p->end_pos / p->rate : NAN);
    bput(b, ",\"samples\":%lld", (long long) p->fed);
    double I = NAN, lra = NAN, lo = NAN, hi = NAN;
    if (!p->failed && p->st) {
      double v;
      if (ebur128_loudness_global(p->st, &v) == EBUR128_SUCCESS) I = v; /* -inf when gated out */
      lra_compute(p->st_series, p->st_count, &lra, &lo, &hi);
    }
    bput(b, ",\"integrated\":");
    bnum_db(b, I);
    bput(b, ",\"integratedGatedOut\":%s", (!p->failed && p->st && isinf(I)) ? "true" : "false");
    bput(b, ",\"lra\":");
    bnum(b, lra);
    bput(b, ",\"lraLow\":");
    bnum_db(b, lo);
    bput(b, ",\"lraHigh\":");
    bnum_db(b, hi);
    bput(b, ",\"shortTermValues\":%d", p->st_count);
    bput(b, ",\"maxMomentary\":");
    bnum_db(b, p->max_m);
    bput(b, ",\"maxShortTerm\":");
    bnum_db(b, p->max_s);
    bput(b, ",\"ebur128Error\":%d,\"channels\":[", p->ebur_error);
    for (int c = 0; c < p->nch; c++) {
      double tp = NAN, sp = NAN;
      if (!p->failed && p->st) {
        ebur128_true_peak(p->st, (unsigned) c, &tp);
        ebur128_sample_peak(p->st, (unsigned) c, &sp);
      }
      if (c) bput(b, ",");
      bput(b, "{\"stream\":%d,\"channel\":%d,\"role\":%d,\"truePeak\":", p->src_stream[c], p->src_ch[c], p->role[c]);
      bnum(b, p->fed ? tp : NAN);
      bput(b, ",\"samplePeak\":");
      bnum(b, p->fed ? sp : NAN);
      bput(b, "}");
    }
    bput(b, "],\"silence\":");
    emit_intervals(b, &p->sil, p->rate ? p->rate : 1);
    bput(b, ",\"history\":{\"start\":");
    bnum(b, p->hist.count ? (double) p->hist.start / p->rate : NAN);
    bput(b, ",\"binSeconds\":");
    bnum(b, p->hop ? (double) (p->hist.bin * p->hop) / p->rate : NAN);
    bput(b, ",\"momentary\":[");
    for (int k = 0; k < p->hist.count; k++) {
      if (k) bput(b, ",");
      bnum_db(b, p->hist.m[k]);
    }
    bput(b, "],\"shortTerm\":[");
    for (int k = 0; k < p->hist.count; k++) {
      if (k) bput(b, ",");
      bnum_db(b, p->hist.s[k]);
    }
    bput(b, "]}}");
  }
  bput(b, "],\"log\":[");
  for (int i = 0; i < g.nlog; i++) {
    if (i) bput(b, ",");
    bput(b, "{\"level\":\"%s\",\"source\":\"%s\",\"count\":%d,\"message\":",
         g.log_level[i] <= AV_LOG_ERROR ? "error" : "warning",
         g.log_source[i] == 2 ? "video" : g.log_source[i] == 1 ? "audio" : "container", g.log_count[i]);
    bstr(b, g.log_text[i]);
    bput(b, "}");
  }
  bput(b, "],\"logDropped\":%d}", g.log_dropped);
  return b->p;
}

/* ------------------------------------------------------------------------------------------ */
/* Rewrap (Phase 4): stream copy into another container. No decoding, no encoding.             */
/* Output goes through a seekable custom AVIOContext to Module.aqWrite(position, bytes).       */
/* aq_rewrap_check() writes the header and the first packets to a discarding sink, so muxer    */
/* restrictions that only show on packets (e.g. MXF codec profiles) are found before a run.    */

static struct {
  int discard;
  double pos, size;
} w;

static int io_write(void* opaque, const uint8_t* buf, int size) {
  (void) opaque;
  if (!w.discard && aq_js_write(w.pos, buf, size) < 0) return AVERROR(EIO);
  w.pos += size;
  if (w.pos > w.size) w.size = w.pos;
  return size;
}
static int64_t io_wseek(void* opaque, int64_t offset, int whence) {
  (void) opaque;
  whence &= ~AVSEEK_FORCE;
  if (whence == AVSEEK_SIZE) return (int64_t) w.size;
  double np = whence == SEEK_SET ? (double) offset
            : whence == SEEK_CUR ? w.pos + (double) offset
            : whence == SEEK_END ? w.size + (double) offset
                                 : -1;
  if (np < 0) return AVERROR(EINVAL);
  w.pos = np;
  return (int64_t) np;
}

/* The MXF muxer has no codec query: its essence-container table (libavformat/mxfenc.c, 7.1). */
static int mxf_codec_ok(const AVCodecParameters* p, const char** reason) {
  switch (p->codec_id) {
  case AV_CODEC_ID_MPEG2VIDEO: case AV_CODEC_ID_DVVIDEO: case AV_CODEC_ID_DNXHD: case AV_CODEC_ID_JPEG2000:
  case AV_CODEC_ID_H264: case AV_CODEC_ID_PRORES:
    return 1;
  case AV_CODEC_ID_FFV1:
    /* FFmpeg's MXF muxer aborts on FFV1 without the FFV1 decoder (not built): rejected, not crashed. */
    *reason = "FFV1 in MXF is not supported in this version";
    return 0;
  case AV_CODEC_ID_PCM_S16LE: case AV_CODEC_ID_PCM_S24LE:
    if (p->sample_rate == 48000) return 1;
    *reason = "MXF audio must be 48 kHz";
    return 0;
  default:
    *reason = p->codec_type == AVMEDIA_TYPE_AUDIO ? "MXF carries only 16- or 24-bit PCM audio"
                                                  : "codec not supported by the MXF muxer";
    return 0;
  }
}

static const char* rw_timecode(void) {
  AVDictionaryEntry* t = av_dict_get(g.fmt->metadata, "timecode", NULL, 0);
  for (unsigned i = 0; !t && i < g.fmt->nb_streams; i++)
    t = av_dict_get(g.fmt->streams[i]->metadata, "timecode", NULL, 0);
  return t ? t->value : NULL;
}

/* One rewrap into `muxer` (mov, mp4, matroska, mxf). check != 0: discarding sink, stops after the
 * first packets. Writes a JSON report to g.out and returns it. */
static const char* rewrap(const char* muxer, int check) {
  Buf* b = &g.out;
  b->len = 0;
  const AVOutputFormat* of = av_guess_format(muxer, NULL, NULL);
  bput(b, "{\"muxer\":");
  bstr(b, muxer);
  if (!of || !g.fmt) {
    bput(b, ",\"ok\":false,\"error\":\"output format not available in this engine\",\"streams\":[]}");
    return b->p;
  }
  AVFormatContext* oc = NULL;
  int r = avformat_alloc_output_context2(&oc, of, NULL, NULL);
  int* map = calloc(g.fmt->nb_streams ? g.fmt->nb_streams : 1, sizeof(int));
  int rejected = 0;
  bput(b, ",\"streams\":[");
  for (unsigned i = 0; r >= 0 && i < g.fmt->nb_streams; i++) {
    AVStream* is = g.fmt->streams[i];
    AVCodecParameters* ip = is->codecpar;
    const char* action = "copy";
    const char* reason = NULL;
    map[i] = -1;
    int av = ip->codec_type == AVMEDIA_TYPE_VIDEO || ip->codec_type == AVMEDIA_TYPE_AUDIO;
    if (is->disposition & AV_DISPOSITION_ATTACHED_PIC) {
      action = "drop";
      reason = "attached picture (cover art) is not carried over";
    } else if (!av) {
      action = "drop";
      reason = av_dict_get(is->metadata, "timecode", NULL, 0) || ip->codec_tag == MKTAG('t', 'm', 'c', 'd')
                   ? "timecode track: the start timecode is written as container timecode where supported"
                   : "only video and audio streams are rewrapped";
    } else if (ip->codec_id == AV_CODEC_ID_NONE) {
      action = "reject";
      reason = "unknown codec";
    } else if (!strcmp(muxer, "mxf") ? !mxf_codec_ok(ip, &reason)
                                     : avformat_query_codec(of, ip->codec_id, FF_COMPLIANCE_NORMAL) == 0) {
      action = "reject";
      if (!reason) reason = "codec not supported by this container";
    }
    if (!strcmp(action, "copy")) {
      AVStream* os = avformat_new_stream(oc, NULL);
      if (!os) {
        r = AVERROR(ENOMEM);
        break;
      }
      if ((r = avcodec_parameters_copy(os->codecpar, ip)) < 0) break;
      unsigned tmp;
      if (of->codec_tag && av_codec_get_id(of->codec_tag, ip->codec_tag) != ip->codec_id &&
          av_codec_get_tag2(of->codec_tag, ip->codec_id, &tmp))
        os->codecpar->codec_tag = 0;
      os->time_base = is->time_base;
      os->avg_frame_rate = is->avg_frame_rate;
      os->r_frame_rate = is->r_frame_rate;
      os->sample_aspect_ratio = is->sample_aspect_ratio;
      os->disposition = is->disposition;
      av_dict_copy(&os->metadata, is->metadata, 0);
      map[i] = os->index;
    } else if (!strcmp(action, "reject")) {
      rejected = 1;
    }
    bput(b, "%s{\"index\":%u,\"type\":", i ? "," : "", i);
    bstr(b, media_type(ip->codec_type));
    bput(b, ",\"codec\":");
    bstr(b, avcodec_get_name(ip->codec_id));
    bput(b, ",\"action\":\"%s\",\"reason\":", action);
    if (reason) bstr(b, reason);
    else bput(b, "null");
    bput(b, "}");
  }
  bput(b, "]");
  const char* tc = rw_timecode();
  bput(b, ",\"timecode\":");
  if (tc) bstr(b, tc);
  else bput(b, "null");
  bput(b, ",\"chapters\":%u", g.fmt->nb_chapters);
  int64_t packets = 0;
  int empty = r >= 0 && oc->nb_streams == 0;
  if (r >= 0 && !rejected && !empty) {
    av_dict_copy(&oc->metadata, g.fmt->metadata, 0);
    if (tc) {
      av_dict_set(&oc->metadata, "timecode", tc, 0);
      for (unsigned i = 0; i < oc->nb_streams; i++)
        if (oc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
          av_dict_set(&oc->streams[i]->metadata, "timecode", tc, 0);
    }
    w.discard = check;
    w.pos = w.size = 0;
    const int bufsize = 1 << 20;
    uint8_t* obuf = av_malloc(bufsize);
    oc->pb = obuf ? avio_alloc_context(obuf, bufsize, 1, NULL, NULL, io_write, io_wseek) : NULL;
    oc->flags |= AVFMT_FLAG_CUSTOM_IO;
    r = oc->pb ? avformat_write_header(oc, NULL) : AVERROR(ENOMEM);
    int64_t start = g.fmt->start_time == AV_NOPTS_VALUE ? 0 : g.fmt->start_time;
    AVPacket* pkt = av_packet_alloc();
    const int64_t limit = check ? 64 + 8 * (int64_t) oc->nb_streams : INT64_MAX;
    double t = 0;
    while (r >= 0 && packets < limit) {
      int rr = av_read_frame(g.fmt, pkt);
      if (rr == AVERROR_EOF) break;
      if (rr < 0) {
        r = rr;
        break;
      }
      int o = map[pkt->stream_index];
      if (o < 0) {
        av_packet_unref(pkt);
        continue;
      }
      AVRational itb = g.fmt->streams[pkt->stream_index]->time_base;
      int64_t off = av_rescale_q(start, AV_TIME_BASE_Q, itb);
      if (pkt->pts != AV_NOPTS_VALUE) pkt->pts -= off;
      if (pkt->dts != AV_NOPTS_VALUE) pkt->dts -= off;
      if (pkt->pts != AV_NOPTS_VALUE) t = pkt->pts * av_q2d(itb);
      av_packet_rescale_ts(pkt, itb, oc->streams[o]->time_base);
      pkt->stream_index = o;
      pkt->pos = -1;
      r = av_interleaved_write_frame(oc, pkt);
      packets++;
      if (!check && (packets & 63) == 0) aq_js_progress(t, g.bytes_read);
    }
    av_packet_free(&pkt);
    if (r >= 0 && !check) r = av_write_trailer(oc);
    if (oc->pb) {
      avio_flush(oc->pb);
      if (r >= 0 && oc->pb->error < 0) r = oc->pb->error;
      av_freep(&oc->pb->buffer);
      avio_context_free(&oc->pb);
    }
    bput(b, ",\"bytes\":%.0f", w.size);
  }
  bput(b, ",\"packets\":%lld,\"ok\":%s,\"error\":", (long long) packets,
       r >= 0 && !rejected && !empty ? "true" : "false");
  if (r < 0) {
    char e[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(r, e, sizeof e);
    bstr(b, e);
  } else if (rejected) bstr(b, "a video or audio stream is not supported by this container");
  else if (empty) bstr(b, "no video or audio stream to rewrap");
  else bput(b, "null");
  bput(b, ",\"log\":[");
  for (int i = 0; i < g.nlog && i < 8; i++) {
    if (i) bput(b, ",");
    bstr(b, g.log_text[i]);
  }
  bput(b, "]}");
  avformat_free_context(oc);
  free(map);
  return b->p;
}

static const char* const MUXERS[] = {"mov", "mp4", "matroska", "mxf"};
/* kind: 0 mov, 1 mp4, 2 matroska, 3 mxf. */
EMSCRIPTEN_KEEPALIVE const char* aq_rewrap_check(int kind) { return rewrap(MUXERS[kind & 3], 1); }
EMSCRIPTEN_KEEPALIVE const char* aq_rewrap(int kind) { return rewrap(MUXERS[kind & 3], 0); }

/* ------------------------------------------------------------------------------------------ */
/* Convert (Phase 5.1, extended in 5.2). FFmpeg demuxes and decodes. Video goes through a       */
/* libavfilter graph (bwdif deinterlacing, fps drop/duplicate, scale, yuv420p) and is handed to  */
/* the host (WebCodecs H.264), whose Annex B packets come back through aq_conv_put_video().      */
/* Audio: each used source stream is resampled (swresample) to planar float at the output rate  */
/* into one FIFO per used channel; output tracks take channels from those FIFOs in the order     */
/* the user mapped them, and are encoded (AAC) or written as PCM. Either stream type can be      */
/* copied instead. Configuration: "key=value;…" (see aq_conv_setup).                            */

#define CV_MAX_TRK 32
#define CV_MAX_IN 64
typedef struct {
  int in;                    /* source stream */
  AVCodecContext* dec;
  SwrContext* swr;
  int nch;
  AVAudioFifo* ch[AQ_MAX_CH]; /* per used channel, NULL when unused */
  int started;
} CvIn;
typedef struct {
  int out;
  int nch;
  int src_in[AQ_MAX_CH], src_ch[AQ_MAX_CH]; /* CvIn index, channel */
  AVCodecContext* enc;       /* AAC, else PCM */
  AVFrame* ef;
  int64_t next;
  /* Loudness normalisation (loudnorm graph -> FIFO -> encoder-sized frames), or measurement. */
  AVFilterGraph* lg;
  AVFilterContext *lsrc, *lsink;
  AVAudioFifo* of;
  int64_t onext;
  ebur128_state* m;
} CvTrk;

static struct {
  AVFormatContext* oc;
  int* map;          /* input stream -> output stream (copied streams), else -1 */
  int vin, vout;     /* encoded video stream, -1 when none */
  int vcopy, amode, rate;
  int measure;       /* loudness measurement pass: no video, audio into ebur128, nothing muxed */
  float* il;         /* interleaving buffer for the measurement */
  size_t iln;
  AVCodecContext* vdec;
  AVFilterGraph* graph;
  AVFilterContext *src, *sink;
  CvIn ins[CV_MAX_IN];
  int nin;
  CvTrk trk[CV_MAX_TRK];
  int ntrk;
  AVPacket* pkt;
  AVFrame* frame;
  AVFrame* ff;       /* filtered frame */
  uint8_t* i420;
  int w, h;          /* output picture size */
  double fpts, fdur;
  int64_t start, last_vdts;
  int eof, vdone, adone, gflushed;
  uint8_t* buf;
  int bufsize;
  int64_t vframes, next_vpts;
  float* tmp;
  size_t tmpn;
} cv = { .vin = -1, .vout = -1, .last_vdts = INT64_MIN };

static const int AAC_RATES[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350, 0};

static int aac_rate_ok(int r) {
  for (int i = 0; AAC_RATES[i]; i++) if (AAC_RATES[i] == r) return 1;
  return 0;
}

static int64_t start_in(AVRational tb) { return av_rescale_q(cv.start, AV_TIME_BASE_Q, tb); }

/* Copied stream packet. */
static int cv_copy(AVPacket* p) {
  int o = cv.map[p->stream_index];
  AVRational itb = g.fmt->streams[p->stream_index]->time_base;
  int64_t off = start_in(itb);
  if (p->pts != AV_NOPTS_VALUE) p->pts -= off;
  if (p->dts != AV_NOPTS_VALUE) p->dts -= off;
  av_packet_rescale_ts(p, itb, cv.oc->streams[o]->time_base);
  p->stream_index = o;
  p->pos = -1;
  return av_interleaved_write_frame(cv.oc, p);
}

/* ---- audio ---- */

static float* cv_tmp(size_t n) {
  if (n > cv.tmpn) {
    free(cv.tmp);
    cv.tmp = malloc(n * sizeof(float));
    cv.tmpn = cv.tmp ? n : 0;
  }
  return cv.tmp;
}

static int cv_trk_write(CvTrk* t, AVFrame* in) {
  int r;
  if (t->enc) {
    r = avcodec_send_frame(t->enc, in);
    if (r < 0 && r != AVERROR_EOF) return r;
    while ((r = avcodec_receive_packet(t->enc, cv.pkt)) >= 0) {
      av_packet_rescale_ts(cv.pkt, t->enc->time_base, cv.oc->streams[t->out]->time_base);
      cv.pkt->stream_index = t->out;
      if ((r = av_interleaved_write_frame(cv.oc, cv.pkt)) < 0) return r;
    }
    return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 0 : r;
  }
  if (!in) return 0;
  /* PCM: interleaved little-endian 16- or 24-bit. */
  int bps = cv.amode == 1 ? 2 : 3, n = in->nb_samples;
  if ((r = av_new_packet(cv.pkt, n * t->nch * bps)) < 0) return r;
  uint8_t* o = cv.pkt->data;
  for (int i = 0; i < n; i++)
    for (int c = 0; c < t->nch; c++) {
      double v = ((const float*) in->extended_data[c])[i];
      v = v > 1 ? 1 : v < -1 ? -1 : v;
      int s = (int) lrint(v * (bps == 2 ? 32767.0 : 8388607.0));
      *o++ = (uint8_t) s;
      *o++ = (uint8_t) (s >> 8);
      if (bps == 3) *o++ = (uint8_t) (s >> 16);
    }
  cv.pkt->pts = cv.pkt->dts = in->pts;
  cv.pkt->duration = n;
  cv.pkt->stream_index = t->out;
  av_packet_rescale_ts(cv.pkt, (AVRational){1, cv.rate}, cv.oc->streams[t->out]->time_base);
  return av_interleaved_write_frame(cv.oc, cv.pkt);
}

/* Normalised track: graph output -> FIFO -> encoder-sized frames (final: everything left). */
static int cv_trk_drain(CvTrk* t, int final) {
  int r;
  for (;;) {
    r = av_buffersink_get_frame(t->lsink, cv.ff);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
    if (r < 0) return r;
    r = av_audio_fifo_write(t->of, (void**) cv.ff->extended_data, cv.ff->nb_samples);
    av_frame_unref(cv.ff);
    if (r < 0) return r;
  }
  int fs = t->enc ? t->enc->frame_size : 1024;
  for (;;) {
    int have = av_audio_fifo_size(t->of);
    int n = final ? FFMIN(fs, have) : (have >= fs ? fs : 0);
    if (n <= 0) break;
    av_frame_unref(t->ef);
    t->ef->nb_samples = n;
    t->ef->format = AV_SAMPLE_FMT_FLTP;
    t->ef->sample_rate = cv.rate;
    if (t->enc) av_channel_layout_copy(&t->ef->ch_layout, &t->enc->ch_layout);
    else av_channel_layout_default(&t->ef->ch_layout, t->nch);
    if ((r = av_frame_get_buffer(t->ef, 0)) < 0) return r;
    if (av_audio_fifo_read(t->of, (void**) t->ef->extended_data, n) < n) return AVERROR_BUG;
    t->ef->pts = t->onext;
    t->onext += n;
    if ((r = cv_trk_write(t, t->ef)) < 0) return r;
  }
  return 0;
}

static int cv_trk_feed(CvTrk* t, AVFrame* f) {
  if (cv.measure) {
    size_t need = (size_t) f->nb_samples * (size_t) t->nch;
    if (need > cv.iln) {
      free(cv.il);
      cv.il = malloc(need * sizeof(float));
      cv.iln = cv.il ? need : 0;
      if (!cv.il) return AVERROR(ENOMEM);
    }
    for (int i = 0; i < f->nb_samples; i++)
      for (int c = 0; c < t->nch; c++) cv.il[(size_t) i * t->nch + c] = ((const float*) f->extended_data[c])[i];
    return ebur128_add_frames_float(t->m, cv.il, (size_t) f->nb_samples) == EBUR128_SUCCESS ? 0 : AVERROR(ENOMEM);
  }
  if (!t->lg) return cv_trk_write(t, f);
  int r = av_buffersrc_add_frame_flags(t->lsrc, f, AV_BUFFERSRC_FLAG_KEEP_REF);
  return r < 0 ? r : cv_trk_drain(t, 0);
}

/* loudnorm (two-pass: measured values from the measurement pass; linear gain when the target true
 * peak allows it, else FFmpeg's dynamic mode with true-peak limiting), back to the track rate. */
static int cv_loudnorm(CvTrk* k, const AVChannelLayout* lay, const double* v) {
  char ld[64], args[256], chain[640];
  av_channel_layout_describe(lay, ld, sizeof ld);
  k->lg = avfilter_graph_alloc();
  if (!k->lg) return AVERROR(ENOMEM);
  k->lg->nb_threads = 1;
  snprintf(args, sizeof args, "sample_rate=%d:sample_fmt=fltp:channel_layout=%s:time_base=1/%d", cv.rate, ld, cv.rate);
  int r = avfilter_graph_create_filter(&k->lsrc, avfilter_get_by_name("abuffer"), "in", args, NULL, k->lg);
  if (r < 0) return r;
  if ((r = avfilter_graph_create_filter(&k->lsink, avfilter_get_by_name("abuffersink"), "out", NULL, NULL, k->lg)) < 0)
    return r;
  snprintf(chain, sizeof chain,
           "loudnorm=I=%.2f:TP=%.2f:LRA=%.2f:measured_I=%.2f:measured_TP=%.2f:measured_LRA=%.2f:"
           "measured_thresh=%.2f:linear=true,aresample=%d,aformat=sample_fmts=fltp:sample_rates=%d:channel_layouts=%s",
           v[0], v[1], v[2], v[3], v[4], v[5], v[6], cv.rate, cv.rate, ld);
  AVFilterInOut* outs = avfilter_inout_alloc();
  AVFilterInOut* ins = avfilter_inout_alloc();
  outs->name = av_strdup("in");
  outs->filter_ctx = k->lsrc;
  ins->name = av_strdup("out");
  ins->filter_ctx = k->lsink;
  r = avfilter_graph_parse_ptr(k->lg, chain, &ins, &outs, NULL);
  avfilter_inout_free(&ins);
  avfilter_inout_free(&outs);
  if (r < 0) return r;
  if ((r = avfilter_graph_config(k->lg, NULL)) < 0) return r;
  k->of = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, k->nch, 4096);
  return k->of ? 0 : AVERROR(ENOMEM);
}

/* Emits complete frames of every output track (final: everything left, shorter channels padded). */
static int cv_tracks_emit(int final) {
  for (int k = 0; k < cv.ntrk; k++) {
    CvTrk* t = &cv.trk[k];
    int fs = t->enc ? t->enc->frame_size : 1024;
    for (;;) {
      int lo = INT32_MAX, hi = 0;
      for (int c = 0; c < t->nch; c++) {
        int s = av_audio_fifo_size(cv.ins[t->src_in[c]].ch[t->src_ch[c]]);
        lo = FFMIN(lo, s);
        hi = FFMAX(hi, s);
      }
      int n = final ? FFMIN(fs, hi) : (lo >= fs ? fs : 0);
      if (n <= 0) break;
      av_frame_unref(t->ef);
      t->ef->nb_samples = n;
      t->ef->format = AV_SAMPLE_FMT_FLTP;
      t->ef->sample_rate = cv.rate;
      if (t->enc) av_channel_layout_copy(&t->ef->ch_layout, &t->enc->ch_layout);
      else av_channel_layout_default(&t->ef->ch_layout, t->nch);
      int r = av_frame_get_buffer(t->ef, 0);
      if (r < 0) return r;
      for (int c = 0; c < t->nch; c++) {
        float* d = (float*) t->ef->extended_data[c];
        int got = av_audio_fifo_read(cv.ins[t->src_in[c]].ch[t->src_ch[c]], (void**) &d, n);
        if (got < n) memset(d + FFMAX(got, 0), 0, sizeof(float) * (size_t) (n - FFMAX(got, 0)));
      }
      t->ef->pts = t->next;
      t->next += n;
      if ((r = cv_trk_feed(t, t->ef)) < 0) return r;
    }
  }
  return 0;
}

/* Resampled planar float -> per-channel FIFOs. */
static int cv_in_push(CvIn* a, float** planes, int n) {
  for (int c = 0; c < a->nch; c++)
    if (a->ch[c] && av_audio_fifo_write(a->ch[c], (void**) &planes[c], n) < n) return AVERROR(ENOMEM);
  return 0;
}

static int cv_in_frame(CvIn* a, AVFrame* f) {
  if (f->ch_layout.nb_channels != a->nch) return AVERROR_INPUT_CHANGED;
  AVStream* is = g.fmt->streams[a->in];
  if (!a->started) {
    a->started = 1;
    /* Align with the file start: silence before a late stream, samples before the start dropped. */
    int64_t p = f->best_effort_timestamp;
    int64_t off = p == AV_NOPTS_VALUE ? 0 : av_rescale_q(p - start_in(is->time_base), is->time_base, (AVRational){1, cv.rate});
    if (off > 0) {
      float* z = cv_tmp((size_t) off);
      if (!z) return AVERROR(ENOMEM);
      memset(z, 0, sizeof(float) * (size_t) off);
      for (int c = 0; c < a->nch; c++)
        if (a->ch[c]) av_audio_fifo_write(a->ch[c], (void**) &z, (int) off);
    } else if (off < 0) {
      swr_drop_output(a->swr, (int) -off);
    }
  }
  int max = swr_get_out_samples(a->swr, f->nb_samples);
  float* buf = cv_tmp((size_t) max * a->nch);
  if (!buf) return AVERROR(ENOMEM);
  float* planes[AQ_MAX_CH];
  for (int c = 0; c < a->nch; c++) planes[c] = buf + (size_t) c * max;
  int n = swr_convert(a->swr, (uint8_t**) planes, max, (const uint8_t**) f->extended_data, f->nb_samples);
  if (n < 0) return n;
  int r = cv_in_push(a, planes, n);
  return r < 0 ? r : cv_tracks_emit(0);
}

static int cv_in_receive(CvIn* a) {
  int r;
  while ((r = avcodec_receive_frame(a->dec, cv.frame)) >= 0) {
    r = cv_in_frame(a, cv.frame);
    av_frame_unref(cv.frame);
    if (r < 0) return r;
  }
  return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 0 : r;
}

static int cv_audio_finish(void) {
  for (int i = 0; i < cv.nin; i++) {
    CvIn* a = &cv.ins[i];
    avcodec_send_packet(a->dec, NULL);
    int r = cv_in_receive(a);
    if (r < 0) return r;
    for (;;) { /* resampler tail */
      int max = 4096;
      float* buf = cv_tmp((size_t) max * a->nch);
      float* planes[AQ_MAX_CH];
      for (int c = 0; c < a->nch; c++) planes[c] = buf + (size_t) c * max;
      int n = swr_convert(a->swr, (uint8_t**) planes, max, NULL, 0);
      if (n <= 0) break;
      if ((r = cv_in_push(a, planes, n)) < 0) return r;
    }
  }
  int r = cv_tracks_emit(1);
  if (r < 0) return r;
  for (int k = 0; k < cv.ntrk; k++)
    if (cv.trk[k].lg) {
      if ((r = av_buffersrc_add_frame_flags(cv.trk[k].lsrc, NULL, 0)) < 0) return r;
      if ((r = cv_trk_drain(&cv.trk[k], 1)) < 0) return r;
    }
  for (int k = 0; k < cv.ntrk; k++)
    if (cv.trk[k].enc && (r = cv_trk_write(&cv.trk[k], NULL)) < 0) return r;
  return 0;
}

/* ---- video ---- */

static int cv_graph(AVStream* is, int deint, AVRational fps, int scaled) {
  AVCodecParameters* ip = is->codecpar;
  char args[256], chain[512];
  cv.graph = avfilter_graph_alloc();
  if (!cv.graph) return AVERROR(ENOMEM);
  /* No filter thread pool: the WebAssembly pthread pool is fixed and already used by the decoder. */
  cv.graph->nb_threads = 1;
  AVRational sar = ip->sample_aspect_ratio.num ? ip->sample_aspect_ratio : (AVRational){1, 1};
  snprintf(args, sizeof args, "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d", ip->width,
           ip->height, cv.vdec->pix_fmt != AV_PIX_FMT_NONE ? cv.vdec->pix_fmt : ip->format, is->time_base.num, is->time_base.den, sar.num, sar.den);
  int r = avfilter_graph_create_filter(&cv.src, avfilter_get_by_name("buffer"), "in", args, NULL, cv.graph);
  if (r < 0) return r;
  if ((r = avfilter_graph_create_filter(&cv.sink, avfilter_get_by_name("buffersink"), "out", NULL, NULL, cv.graph)) < 0)
    return r;
  int len = 0;
  chain[0] = 0;
  if (deint) len += snprintf(chain + len, sizeof chain - len, "bwdif=mode=%s:parity=auto:deint=all,", deint == 2 ? "send_field" : "send_frame");
  if (fps.num) len += snprintf(chain + len, sizeof chain - len, "fps=fps=%d/%d,", fps.num, fps.den);
  if (scaled) len += snprintf(chain + len, sizeof chain - len, "scale=w=%d:h=%d:flags=bicubic,setsar=1,", cv.w, cv.h);
  snprintf(chain + len, sizeof chain - len, "format=pix_fmts=yuv420p");
  AVFilterInOut* outs = avfilter_inout_alloc();
  AVFilterInOut* ins = avfilter_inout_alloc();
  outs->name = av_strdup("in");
  outs->filter_ctx = cv.src;
  ins->name = av_strdup("out");
  ins->filter_ctx = cv.sink;
  r = avfilter_graph_parse_ptr(cv.graph, chain, &ins, &outs, NULL);
  avfilter_inout_free(&ins);
  avfilter_inout_free(&outs);
  if (r < 0) return r;
  return avfilter_graph_config(cv.graph, NULL);
}

/* Filtered frame -> contiguous I420 for the host. */
static int cv_emit(AVFrame* f) {
  if (f->width != cv.w || f->height != cv.h || f->format != AV_PIX_FMT_YUV420P) return AVERROR_INPUT_CHANGED;
  uint8_t* o = cv.i420;
  for (int p = 0; p < 3; p++) {
    int pw = p ? cv.w / 2 : cv.w, ph = p ? cv.h / 2 : cv.h;
    for (int y = 0; y < ph; y++, o += pw) memcpy(o, f->data[p] + (size_t) y * f->linesize[p], (size_t) pw);
  }
  AVRational tb = av_buffersink_get_time_base(cv.sink);
  AVRational fr = av_buffersink_get_frame_rate(cv.sink);
  cv.fpts = (double) av_rescale_q(f->pts, tb, (AVRational){1, 1000000});
  cv.fdur = f->duration > 0 ? (double) av_rescale_q(f->duration, tb, (AVRational){1, 1000000})
            : fr.num ? 1e6 * fr.den / fr.num : 40000;
  cv.vframes++;
  return 1;
}

/* Scan of the first decoded picture: 0 progressive, 1 TFF, 2 BFF, -1 unknown. Consumes input
 * (dry runs only). */
static int cv_probe_scan(AVStream* is, const AVCodec* dec) {
  AVCodecContext* c = avcodec_alloc_context3(dec);
  AVPacket* p = av_packet_alloc();
  AVFrame* f = av_frame_alloc();
  int res = -1;
  avcodec_parameters_to_context(c, is->codecpar);
  c->pkt_timebase = is->time_base;
  if (avcodec_open2(c, dec, NULL) >= 0)
    for (int n = 0; n < 600 && res < 0; n++) {
      int r = av_read_frame(g.fmt, p);
      if (r < 0) avcodec_send_packet(c, NULL);
      else if (p->stream_index == is->index) avcodec_send_packet(c, p);
      av_packet_unref(p);
      if (avcodec_receive_frame(c, f) == 0)
        res = !(f->flags & AV_FRAME_FLAG_INTERLACED) ? 0 : (f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) ? 1 : 2;
      if (r < 0) break;
    }
  av_frame_free(&f);
  av_packet_free(&p);
  avcodec_free_context(&c);
  return res;
}

/* Integer option from the configuration. */
static int cfg_int(AVDictionary* d, const char* k, int def) {
  AVDictionaryEntry* e = av_dict_get(d, k, NULL, 0);
  return e ? atoi(e->value) : def;
}

/* Configuration (all optional except kind):
 *   kind=0|1 (mp4|mov)  vcopy=0|1  amode=0 AAC|1 PCM16|2 PCM24|3 copy  abitrate=  threads=
 *   w= h= (output size, 0 = source)  fps=num/den (0 = source)  deint=0|1 single|2 double
 *   rate= (0 = source; all encoded tracks share one rate)
 *   map=s.c+s.c|s.c…  output audio tracks: source stream.channel, '+' between channels,
 *       '|' between tracks (encode modes); in copy mode the first stream of each track is copied.
 *       Absent: every audio stream, all its channels, in order.
 *   dry=1  validate only. */
EMSCRIPTEN_KEEPALIVE const char* aq_conv_setup(const char* cfgstr) {
  Buf* b = &g.out;
  b->len = 0;
  AVDictionary* cfg = NULL;
  av_dict_parse_string(&cfg, cfgstr, "=", ";", 0);
  int kind = cfg_int(cfg, "kind", 0), dry = cfg_int(cfg, "dry", 0), threads = cfg_int(cfg, "threads", 1);
  int ow = cfg_int(cfg, "w", 0), oh = cfg_int(cfg, "h", 0), deint = cfg_int(cfg, "deint", 0);
  int abitrate = cfg_int(cfg, "abitrate", 192000), rate = cfg_int(cfg, "rate", 0);
  AVRational fps = {0, 1};
  AVDictionaryEntry* fe = av_dict_get(cfg, "fps", NULL, 0);
  if (fe && strcmp(fe->value, "0")) av_parse_video_rate(&fps, fe->value);
  cv.vcopy = cfg_int(cfg, "vcopy", 0);
  cv.amode = cfg_int(cfg, "amode", 0);
  cv.measure = cfg_int(cfg, "measure", 0);
  /* ln=track,I,TP,LRA,measuredI,measuredTP,measuredLRA,measuredThresh|... (normalised tracks) */
  double lnv[CV_MAX_TRK][7];
  int lnon[CV_MAX_TRK] = {0};
  AVDictionaryEntry* lne = av_dict_get(cfg, "ln", NULL, 0);
  for (const char* q = lne ? lne->value : NULL; q && *q;) {
    int tk;
    double x[7];
    if (sscanf(q, "%d,%lf,%lf,%lf,%lf,%lf,%lf,%lf", &tk, &x[0], &x[1], &x[2], &x[3], &x[4], &x[5], &x[6]) == 8 &&
        tk >= 0 && tk < CV_MAX_TRK) {
      memcpy(lnv[tk], x, sizeof x);
      lnon[tk] = 1;
    }
    q = strchr(q, '|');
    if (q) q++;
  }
  const char* muxer = kind == 1 ? "mov" : "mp4";
  const AVOutputFormat* of = av_guess_format(muxer, NULL, NULL);
  const char* problem = NULL; /* configuration-level rejection */

  /* Audio map: tracks of (stream, channel). */
  int nt = 0, tn[CV_MAX_TRK] = {0}, ts[CV_MAX_TRK][AQ_MAX_CH], tc[CV_MAX_TRK][AQ_MAX_CH];
  AVDictionaryEntry* me = av_dict_get(cfg, "map", NULL, 0);
  int used[CV_MAX_IN * 2] = {0};
  if (me) {
    const char* p = me->value;
    while (*p && nt < CV_MAX_TRK) {
      int s, c, k;
      if (sscanf(p, "%d.%d%n", &s, &c, &k) != 2) { problem = "invalid audio map"; break; }
      p += k;
      if (s < 0 || s >= (int) g.fmt->nb_streams || g.fmt->streams[s]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO ||
          c < 0 || c >= g.fmt->streams[s]->codecpar->ch_layout.nb_channels) { problem = "audio map refers to a missing channel"; break; }
      if (tn[nt] >= AQ_MAX_CH) { problem = "too many channels in a track"; break; }
      ts[nt][tn[nt]] = s;
      tc[nt][tn[nt]++] = c;
      if (*p == '+') p++;
      else if (*p == '|' || !*p) { nt++; if (*p) p++; }
      else { problem = "invalid audio map"; break; }
    }
  } else {
    for (unsigned i = 0; i < g.fmt->nb_streams && nt < CV_MAX_TRK; i++) {
      AVCodecParameters* ip = g.fmt->streams[i]->codecpar;
      if (ip->codec_type != AVMEDIA_TYPE_AUDIO) continue;
      for (int c = 0; c < ip->ch_layout.nb_channels && c < AQ_MAX_CH; c++) ts[nt][c] = (int) i, tc[nt][c] = c;
      tn[nt++] = FFMIN(ip->ch_layout.nb_channels, AQ_MAX_CH);
    }
  }
  /* A source channel may be used once (encode modes). */
  for (int t = 0; !problem && cv.amode != 3 && t < nt; t++)
    for (int c = 0; c < tn[t]; c++)
      for (int t2 = 0; t2 <= t; t2++)
        for (int c2 = 0; c2 < (t2 == t ? c : tn[t2]); c2++)
          if (ts[t][c] == ts[t2][c2] && tc[t][c] == tc[t2][c2]) problem = "a source channel is used more than once";
  (void) used;

  bput(b, "{\"muxer\":\"%s\",\"streams\":[", muxer);
  int r = of ? avformat_alloc_output_context2(&cv.oc, of, NULL, NULL) : AVERROR_MUXER_NOT_FOUND;
  int rejected = problem != NULL;
  cv.map = calloc(g.fmt->nb_streams ? g.fmt->nb_streams : 1, sizeof(int));
  int src_rate = 0;
  for (unsigned i = 0; r >= 0 && i < g.fmt->nb_streams; i++) {
    AVStream* is = g.fmt->streams[i];
    AVCodecParameters* ip = is->codecpar;
    const char* action = "copy";
    const char* reason = NULL;
    cv.map[i] = -1;
    int video = ip->codec_type == AVMEDIA_TYPE_VIDEO && !(is->disposition & AV_DISPOSITION_ATTACHED_PIC);
    int audio = ip->codec_type == AVMEDIA_TYPE_AUDIO;
    const AVCodec* dec = avcodec_find_decoder(ip->codec_id);
    int referenced = 0;
    for (int t = 0; t < nt; t++)
      for (int c = 0; c < tn[t]; c++) if (ts[t][c] == (int) i) referenced = 1;
    if (!video && !audio) {
      action = "drop";
      reason = is->disposition & AV_DISPOSITION_ATTACHED_PIC ? "attached picture (cover art) is not carried over"
               : av_dict_get(is->metadata, "timecode", NULL, 0) || ip->codec_tag == MKTAG('t', 'm', 'c', 'd')
                   ? "timecode track: the start timecode is written as container timecode"
                   : "only video and audio streams are converted";
    } else if (video && cv.measure) {
      action = "drop", reason = "not read while measuring loudness";
    } else if (video && cv.vin >= 0) {
      action = "reject", reason = "only one video stream is supported in this version";
    } else if (video && cv.vcopy) {
      if (avformat_query_codec(of, ip->codec_id, FF_COMPLIANCE_NORMAL) == 0)
        action = "reject", reason = "codec not supported by this container for stream copy";
    } else if (video) {
      action = "encode";
      if (!dec) action = "reject", reason = "no decoder for this video codec in the engine";
      else if (ip->width <= 0 || ip->height <= 0) action = "reject", reason = "unknown picture size";
    } else if (!referenced) {
      action = "drop", reason = "removed by your selection";
    } else if (cv.amode == 3) {
      if (avformat_query_codec(of, ip->codec_id, FF_COMPLIANCE_NORMAL) == 0)
        action = "reject", reason = "codec not supported by this container for stream copy";
    } else {
      action = "encode";
      if (!dec || ip->ch_layout.nb_channels <= 0 || ip->sample_rate <= 0) action = "reject", reason = "no decoder for this audio codec in the engine";
      else if (ip->ch_layout.nb_channels > AQ_MAX_CH) action = "reject", reason = "too many channels";
      else if (cv.nin >= CV_MAX_IN) action = "reject", reason = "too many audio streams";
      else if (!src_rate) src_rate = ip->sample_rate;
      else if (!rate && ip->sample_rate != src_rate) action = "reject", reason = "tracks have different sample rates: choose an output sample rate";
    }
    if (!strcmp(action, "reject")) rejected = 1;
    else if (!strcmp(action, "copy") || (video && !strcmp(action, "encode"))) {
      AVStream* os = avformat_new_stream(cv.oc, NULL);
      if (!os) { r = AVERROR(ENOMEM); break; }
      av_dict_copy(&os->metadata, is->metadata, 0);
      os->disposition = is->disposition;
      if (!strcmp(action, "copy")) {
        avcodec_parameters_copy(os->codecpar, ip);
        unsigned tmp;
        if (of->codec_tag && av_codec_get_id(of->codec_tag, ip->codec_tag) != ip->codec_id &&
            av_codec_get_tag2(of->codec_tag, ip->codec_id, &tmp))
          os->codecpar->codec_tag = 0;
        os->time_base = is->time_base;
        os->avg_frame_rate = is->avg_frame_rate;
        os->sample_aspect_ratio = is->sample_aspect_ratio;
        cv.map[i] = os->index;
      } else {
        cv.vin = (int) i;
        cv.vout = os->index;
        int scaled = (ow && ow != ip->width) || (oh && oh != ip->height);
        cv.w = scaled ? (ow ? ow : ip->width) : ip->width;
        cv.h = scaled ? (oh ? oh : ip->height) : ip->height;
        if ((cv.w & 1) || (cv.h & 1) || cv.w < 16 || cv.h < 16 || cv.w > 4096 || cv.h > 4096)
          action = "reject", reason = "output size must be even and between 16 and 4096", rejected = 1;
        else if (scaled && !deint && ip->field_order > AV_FIELD_PROGRESSIVE)
          action = "reject", reason = "resizing interlaced video requires deinterlacing", rejected = 1;
        AVCodecParameters* op = os->codecpar;
        op->codec_type = AVMEDIA_TYPE_VIDEO;
        op->codec_id = AV_CODEC_ID_H264;
        op->width = cv.w;
        op->height = cv.h;
        op->sample_aspect_ratio = scaled ? (AVRational){1, 1} : ip->sample_aspect_ratio;
        os->sample_aspect_ratio = op->sample_aspect_ratio;
        op->color_primaries = ip->color_primaries;
        op->color_trc = ip->color_trc;
        op->color_space = ip->color_space;
        op->color_range = AVCOL_RANGE_MPEG;
        op->field_order = AV_FIELD_PROGRESSIVE;
        if (!dry && !rejected) {
          cv.vdec = avcodec_alloc_context3(dec);
          avcodec_parameters_to_context(cv.vdec, ip);
          cv.vdec->pkt_timebase = is->time_base;
          cv.vdec->thread_count = threads > 0 ? threads : 1;
          if ((r = avcodec_open2(cv.vdec, dec, NULL)) < 0) break;
          if ((r = cv_graph(is, deint, fps, scaled)) < 0) break;
          os->time_base = av_buffersink_get_time_base(cv.sink);
          os->avg_frame_rate = av_buffersink_get_frame_rate(cv.sink);
          cv.i420 = malloc((size_t) cv.w * cv.h * 3 / 2);
        }
      }
    } else if (audio && !strcmp(action, "encode") && !dry && !rejected) { /* encoded audio source */
      CvIn* a = &cv.ins[cv.nin++];
      a->in = (int) i;
      a->nch = ip->ch_layout.nb_channels;
      a->dec = avcodec_alloc_context3(dec);
      avcodec_parameters_to_context(a->dec, ip);
      a->dec->pkt_timebase = is->time_base;
      if ((r = avcodec_open2(a->dec, dec, NULL)) < 0) break;
    }
    bput(b, "%s{\"index\":%u,\"type\":", i ? "," : "", i);
    bstr(b, media_type(ip->codec_type));
    bput(b, ",\"codec\":");
    bstr(b, avcodec_get_name(ip->codec_id));
    bput(b, ",\"action\":\"%s\",\"reason\":", action);
    if (reason) bstr(b, reason);
    else bput(b, "null");
    char lay[64] = "";
    av_channel_layout_describe(&ip->ch_layout, lay, sizeof lay);
    bput(b, ",\"bitRate\":%lld,\"channels\":%d,\"sampleRate\":%d,\"layout\":", (long long) ip->bit_rate,
         ip->ch_layout.nb_channels, ip->sample_rate);
    bstr(b, lay);
    bput(b, "}");
  }
  bput(b, "]");
  cv.rate = rate ? rate : src_rate;

  /* Output audio tracks (encode modes). */
  bput(b, ",\"tracks\":[");
  for (int t = 0; r >= 0 && !rejected && cv.amode != 3 && t < nt && cv.rate; t++) {
    int nch = tn[t];
    if (cv.amode == 0 && nch > 8) { problem = "an AAC track carries at most 8 channels"; rejected = 1; break; }
    if (cv.amode == 0 && !aac_rate_ok(cv.rate)) { problem = "sample rate not supported by AAC"; rejected = 1; break; }
    if (cv.amode != 0 && kind == 0) { problem = "PCM in MP4 is not widely supported: choose MOV"; rejected = 1; break; }
    /* Layout: the source layout when the track is one whole source stream in order, else default. */
    AVChannelLayout lay = {0};
    AVCodecParameters* sp = g.fmt->streams[ts[t][0]]->codecpar;
    int whole = sp->ch_layout.nb_channels == nch && sp->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC;
    for (int c = 0; whole && c < nch; c++) whole = ts[t][c] == ts[t][0] && tc[t][c] == c;
    if (whole) av_channel_layout_copy(&lay, &sp->ch_layout);
    else av_channel_layout_default(&lay, nch);
    char ld[64] = "";
    av_channel_layout_describe(&lay, ld, sizeof ld);
    bput(b, "%s{\"channels\":%d,\"layout\":", t ? "," : "", nch);
    bstr(b, ld);
    bput(b, ",\"sampleRate\":%d,\"sources\":[", cv.rate);
    for (int c = 0; c < nch; c++) bput(b, "%s[%d,%d]", c ? "," : "", ts[t][c], tc[t][c]);
    bput(b, "]}");
    if (dry) { av_channel_layout_uninit(&lay); continue; }
    AVStream* os = avformat_new_stream(cv.oc, NULL);
    CvTrk* k = &cv.trk[cv.ntrk++];
    k->out = os->index;
    k->nch = nch;
    av_dict_copy(&os->metadata, g.fmt->streams[ts[t][0]]->metadata, 0);
    for (int c = 0; c < nch; c++) {
      int ii = -1;
      for (int j = 0; j < cv.nin; j++) if (cv.ins[j].in == ts[t][c]) ii = j;
      k->src_in[c] = ii;
      k->src_ch[c] = tc[t][c];
      CvIn* a = &cv.ins[ii];
      if (!a->ch[tc[t][c]]) a->ch[tc[t][c]] = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, 1, 4096);
    }
    os->time_base = (AVRational){1, cv.rate};
    k->ef = av_frame_alloc();
    if (cv.amode == 0) {
      const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_AAC);
      k->enc = avcodec_alloc_context3(enc);
      k->enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
      k->enc->sample_rate = cv.rate;
      av_channel_layout_copy(&k->enc->ch_layout, &lay);
      k->enc->bit_rate = abitrate;
      k->enc->time_base = (AVRational){1, cv.rate};
      if (of->flags & AVFMT_GLOBALHEADER) k->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
      if ((r = avcodec_open2(k->enc, enc, NULL)) < 0) { av_channel_layout_uninit(&lay); break; }
      avcodec_parameters_from_context(os->codecpar, k->enc);
    } else {
      AVCodecParameters* op = os->codecpar;
      op->codec_type = AVMEDIA_TYPE_AUDIO;
      op->codec_id = cv.amode == 1 ? AV_CODEC_ID_PCM_S16LE : AV_CODEC_ID_PCM_S24LE;
      av_channel_layout_copy(&op->ch_layout, &lay);
      op->sample_rate = cv.rate;
      op->bits_per_coded_sample = cv.amode == 1 ? 16 : 24;
      op->block_align = nch * (cv.amode == 1 ? 2 : 3);
      op->bit_rate = (int64_t) op->block_align * 8 * cv.rate;
    }
    if (cv.measure) {
      k->m = ebur128_init((unsigned) nch, (unsigned long) cv.rate,
                          EBUR128_MODE_I | EBUR128_MODE_LRA | EBUR128_MODE_TRUE_PEAK);
      if (!k->m) r = AVERROR(ENOMEM);
    } else if (lnon[t])
      r = cv_loudnorm(k, &lay, lnv[t]);
    av_channel_layout_uninit(&lay);
    if (r < 0) break;
  }
  bput(b, "]");
  /* Resamplers for used sources (to planar float at the output rate, same channels). */
  for (int j = 0; r >= 0 && !rejected && !dry && j < cv.nin; j++) {
    CvIn* a = &cv.ins[j];
    AVChannelLayout in = {0};
    if (a->dec->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) av_channel_layout_default(&in, a->nch);
    else av_channel_layout_copy(&in, &a->dec->ch_layout);
    r = swr_alloc_set_opts2(&a->swr, &in, AV_SAMPLE_FMT_FLTP, cv.rate, &in, a->dec->sample_fmt, a->dec->sample_rate, 0, NULL);
    if (r >= 0) r = swr_init(a->swr);
    av_channel_layout_uninit(&in);
  }

  const char* tc_ = rw_timecode();
  bput(b, ",\"timecode\":");
  if (tc_) bstr(b, tc_);
  else bput(b, "null");
  bput(b, ",\"duration\":");
  bnum(b, g.fmt->duration > 0 ? g.fmt->duration / 1e6 : NAN);
  if (cv.vin >= 0) {
    AVStream* vs = g.fmt->streams[cv.vin];
    AVCodecParameters* vp = vs->codecpar;
    AVRational fr = vs->avg_frame_rate.num ? vs->avg_frame_rate : vs->r_frame_rate;
    AVRational sar = vp->sample_aspect_ratio.num ? vp->sample_aspect_ratio : (AVRational){1, 1};
    bput(b, ",\"video\":{\"width\":%d,\"height\":%d,\"fps\":", vp->width, vp->height);
    bnum(b, fr.num ? av_q2d(fr) : NAN);
    bput(b, ",\"fpsNum\":%d,\"fpsDen\":%d,\"sarNum\":%d,\"sarDen\":%d", fr.num, fr.den ? fr.den : 1, sar.num, sar.den);
    int scan = vp->field_order > AV_FIELD_PROGRESSIVE ? 1 : vp->field_order == AV_FIELD_PROGRESSIVE ? 0 : -1;
    if (dry && !cv.vcopy) {
      const AVCodec* vd = avcodec_find_decoder(vp->codec_id);
      int ps = vd ? cv_probe_scan(vs, vd) : -1;
      if (ps >= 0) scan = ps > 0 ? 1 : (scan == 1 ? 1 : 0);
    }
    bput(b, ",\"interlaced\":%s,\"fieldOrder\":\"%s\",\"pixFmt\":", scan == 1 ? "true" : "false",
         vp->field_order == AV_FIELD_TT || vp->field_order == AV_FIELD_TB ? "tff"
         : vp->field_order == AV_FIELD_BB || vp->field_order == AV_FIELD_BT ? "bff" : "progressive");
    bstr(b, av_get_pix_fmt_name(vp->format) ? av_get_pix_fmt_name(vp->format) : "unknown");
    bput(b, ",\"matrix\":");
    bstr(b, av_color_space_name(vp->color_space) ? av_color_space_name(vp->color_space) : "unknown");
    bput(b, "}");
  }
  int empty = r >= 0 && cv.oc && cv.oc->nb_streams == 0 && !dry;
  if (r >= 0 && !rejected && !empty && !dry) {
    av_dict_copy(&cv.oc->metadata, g.fmt->metadata, 0);
    if (tc_) av_dict_set(&cv.oc->metadata, "timecode", tc_, 0);
    if (tc_ && cv.vout >= 0) av_dict_set(&cv.oc->streams[cv.vout]->metadata, "timecode", tc_, 0);
    w.discard = 0;
    w.pos = w.size = 0;
    uint8_t* obuf = av_malloc(1 << 20);
    cv.oc->pb = obuf ? avio_alloc_context(obuf, 1 << 20, 1, NULL, NULL, io_write, io_wseek) : NULL;
    cv.oc->flags |= AVFMT_FLAG_CUSTOM_IO;
    r = cv.oc->pb ? avformat_write_header(cv.oc, NULL) : AVERROR(ENOMEM);
    cv.start = g.fmt->start_time == AV_NOPTS_VALUE ? 0 : g.fmt->start_time;
    cv.pkt = av_packet_alloc();
    cv.frame = av_frame_alloc();
    cv.ff = av_frame_alloc();
  }
  bput(b, ",\"ok\":%s,\"error\":", r >= 0 && !rejected && !empty ? "true" : "false");
  if (r < 0) {
    char e[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(r, e, sizeof e);
    bstr(b, e);
  } else if (problem) bstr(b, problem);
  else if (rejected) bstr(b, "a stream cannot be converted with these settings");
  else if (empty) bstr(b, "no video or audio stream");
  else bput(b, "null");
  bput(b, "}");
  av_dict_free(&cfg);
  return b->p;
}

/* Pulls filtered pictures; 1 when one is ready. */
static int cv_pull(void) {
  int r = av_buffersink_get_frame(cv.sink, cv.ff);
  if (r >= 0) {
    r = cv_emit(cv.ff);
    av_frame_unref(cv.ff);
    return r;
  }
  if (r == AVERROR_EOF) { cv.vdone = 1; return 0; }
  return r == AVERROR(EAGAIN) ? 0 : r;
}

/* Advances the conversion. 1: a picture is ready (aq_conv_frame*), 2: progress without a
 * picture, 0: input finished (audio flushed; the host flushes its encoder, then aq_conv_finish),
 * < 0: FFmpeg error. */
EMSCRIPTEN_KEEPALIVE int aq_conv_step(void) {
  for (int budget = 0; budget < 512; budget++) {
    if (cv.vdec && !cv.vdone) {
      int r = cv_pull();
      if (r) return r;
      if (!cv.vdone) {
        r = avcodec_receive_frame(cv.vdec, cv.frame);
        if (r == 0) {
          AVStream* is = g.fmt->streams[cv.vin];
          int64_t p = cv.frame->best_effort_timestamp;
          cv.frame->pts = p == AV_NOPTS_VALUE ? cv.next_vpts : p - start_in(is->time_base);
          cv.next_vpts = cv.frame->pts + (cv.frame->duration > 0 ? cv.frame->duration : 1);
          r = av_buffersrc_add_frame_flags(cv.src, cv.frame, 0);
          av_frame_unref(cv.frame);
          if (r < 0) return r;
          continue;
        }
        if (r == AVERROR_EOF || (r == AVERROR(EAGAIN) && cv.eof)) {
          if (!cv.gflushed) {
            cv.gflushed = 1;
            if ((r = av_buffersrc_add_frame_flags(cv.src, NULL, 0)) < 0) return r;
          }
          continue;
        }
        if (r != AVERROR(EAGAIN)) return r;
      }
    }
    if (cv.eof) {
      if (!cv.adone) {
        cv.adone = 1;
        int r = cv_audio_finish();
        if (r < 0) return r;
      }
      return 0;
    }
    int r = av_read_frame(g.fmt, cv.pkt);
    if (r == AVERROR_EOF) {
      cv.eof = 1;
      if (cv.vdec) avcodec_send_packet(cv.vdec, NULL);
      continue;
    }
    if (r < 0) return r;
    int si = cv.pkt->stream_index;
    if (cv.map[si] >= 0) {
      if ((r = cv_copy(cv.pkt)) < 0) return r;
    } else if (si == cv.vin && cv.vdec) {
      avcodec_send_packet(cv.vdec, cv.pkt); /* damaged packets are skipped (decoder logs them) */
      av_packet_unref(cv.pkt);
    } else {
      CvIn* a = NULL;
      for (int i = 0; i < cv.nin; i++) if (cv.ins[i].in == si) a = &cv.ins[i];
      if (a) {
        avcodec_send_packet(a->dec, cv.pkt);
        av_packet_unref(cv.pkt);
        if ((r = cv_in_receive(a)) < 0) return r;
      } else av_packet_unref(cv.pkt);
    }
    if ((budget & 31) == 0) aq_js_progress(0, g.bytes_read);
  }
  return 2;
}

EMSCRIPTEN_KEEPALIVE uint8_t* aq_conv_frame_ptr(void) { return cv.i420; }
EMSCRIPTEN_KEEPALIVE double aq_conv_frame_pts(void) { return cv.fpts; }
EMSCRIPTEN_KEEPALIVE double aq_conv_frame_dur(void) { return cv.fdur; }

/* Buffer for one encoded video packet, or the configuration string, from the host. */
EMSCRIPTEN_KEEPALIVE uint8_t* aq_conv_buf(int size) {
  if (size > cv.bufsize) {
    free(cv.buf);
    cv.buf = malloc((size_t) size);
    cv.bufsize = cv.buf ? size : 0;
  }
  return cv.buf;
}

/* One encoded H.264 packet (Annex B, decode order = presentation order: no B-frames). */
EMSCRIPTEN_KEEPALIVE int aq_conv_put_video(int size, double pts_us, double dur_us, int key) {
  if (cv.vout < 0 || size > cv.bufsize) return AVERROR(EINVAL);
  AVRational tb = cv.oc->streams[cv.vout]->time_base;
  int r = av_new_packet(cv.pkt, size);
  if (r < 0) return r;
  memcpy(cv.pkt->data, cv.buf, (size_t) size);
  cv.pkt->pts = cv.pkt->dts = av_rescale_q((int64_t) llround(pts_us), (AVRational){1, 1000000}, tb);
  if (cv.pkt->dts <= cv.last_vdts) {
    av_packet_unref(cv.pkt);
    return -1000; /* reordered output (B-frames): not supported */
  }
  cv.last_vdts = cv.pkt->dts;
  cv.pkt->duration = av_rescale_q((int64_t) llround(dur_us), (AVRational){1, 1000000}, tb);
  if (key) cv.pkt->flags |= AV_PKT_FLAG_KEY;
  cv.pkt->stream_index = cv.vout;
  return av_interleaved_write_frame(cv.oc, cv.pkt);
}

/* Loudness of every output track after a measurement pass (dB; null when silent / not available). */
EMSCRIPTEN_KEEPALIVE const char* aq_conv_loudness(void) {
  Buf* b = &g.out;
  b->len = 0;
  bput(b, "[");
  for (int k = 0; k < cv.ntrk; k++) {
    ebur128_state* m = cv.trk[k].m;
    double i = NAN, lra = NAN, thr = NAN, tp = 0, p;
    if (m) {
      ebur128_loudness_global(m, &i);
      ebur128_loudness_range(m, &lra);
      if (ebur128_relative_threshold(m, &thr) != EBUR128_SUCCESS) thr = NAN;
      for (unsigned c = 0; c < (unsigned) cv.trk[k].nch; c++)
        if (ebur128_true_peak(m, c, &p) == EBUR128_SUCCESS && p > tp) tp = p;
    }
    bput(b, "%s{\"i\":", k ? "," : "");
    bnum(b, i);
    bput(b, ",\"tp\":");
    bnum(b, tp > 0 ? 20 * log10(tp) : NAN);
    bput(b, ",\"lra\":");
    bnum(b, lra);
    bput(b, ",\"thresh\":");
    bnum(b, thr);
    bput(b, "}");
  }
  bput(b, "]");
  return b->p;
}

EMSCRIPTEN_KEEPALIVE const char* aq_conv_finish(void) {
  Buf* b = &g.out;
  b->len = 0;
  int r = av_write_trailer(cv.oc);
  if (cv.oc->pb) {
    avio_flush(cv.oc->pb);
    if (r >= 0 && cv.oc->pb->error < 0) r = cv.oc->pb->error;
  }
  bput(b, "{\"ok\":%s,\"bytes\":%.0f,\"videoFrames\":%lld,\"error\":", r >= 0 ? "true" : "false", w.size,
       (long long) cv.vframes);
  if (r < 0) {
    char e[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(r, e, sizeof e);
    bstr(b, e);
  } else bput(b, "null");
  bput(b, "}");
  return b->p;
}

EMSCRIPTEN_KEEPALIVE const char* aq_version_json(void) {
  Buf* b = &g.out;
  b->len = 0;
  int ma, mi, pa;
  ebur128_get_version(&ma, &mi, &pa);
  bput(b, "{\"engine\":\"%s\",\"ffmpeg\":", AQ_ENGINE_VERSION);
  bstr(b, av_version_info());
  bput(b, ",\"libavformat\":\"%s\",\"libavcodec\":\"%s\",\"libavutil\":\"%s\",\"license\":",
       AV_STRINGIFY(LIBAVFORMAT_VERSION), AV_STRINGIFY(LIBAVCODEC_VERSION), AV_STRINGIFY(LIBAVUTIL_VERSION));
  bstr(b, avcodec_license());
  bput(b, ",\"configuration\":");
  bstr(b, avcodec_configuration());
  bput(b, ",\"libebur128\":\"%d.%d.%d\",\"threads\":%s}", ma, mi, pa,
#ifdef FRAMEIQ_MT
       "true"
#else
       "false"
#endif
  );
  return b->p;
}
