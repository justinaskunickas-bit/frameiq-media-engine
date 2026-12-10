#!/usr/bin/env bash
# Reproducible build of the FrameIQ media QC engine (audio: Phase 3.1, video: Phase 3.2).
#
# Produces public/engines/mediaqc/mediaqc-{st,mt}.{js,wasm}: FFmpeg (LGPL-2.1-or-later
# configuration: no --enable-gpl, no --enable-nonfree, no --enable-version3, no external
# libraries) + libebur128 1.2.6 (MIT, wasm/libebur128, unmodified) + wasm/mediaqc/mediaqc.c.
#
# Requirements: Linux (or WSL) with bash, make, git, curl, xz, python3. Nothing needs root.
#   bash scripts/build-mediaqc-wasm.sh
# Work directory (emsdk, FFmpeg sources and objects): $MEDIAQC_WORK, default ~/frameiq-build.
set -euo pipefail

EMSDK_VERSION=4.0.10
FFMPEG_VERSION=7.1.6
FFMPEG_SHA256=d1406dea139dba8b99409d78222272fe25fe30cc5dad7e11c70874f45e4ed17f

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${MEDIAQC_WORK:-$HOME/frameiq-build}"
OUT="$ROOT/public/engines/mediaqc"
JOBS="${JOBS:-$(nproc)}"
mkdir -p "$WORK" "$OUT"

# --- toolchain ------------------------------------------------------------------------------
if [ ! -d "$WORK/emsdk" ]; then git clone --quiet https://github.com/emscripten-core/emsdk.git "$WORK/emsdk"; fi
(cd "$WORK/emsdk" && git fetch --quiet --tags && git checkout --quiet "$EMSDK_VERSION" &&
  ./emsdk install "$EMSDK_VERSION" >/dev/null && ./emsdk activate "$EMSDK_VERSION" >/dev/null)
# shellcheck disable=SC1091
source "$WORK/emsdk/emsdk_env.sh" >/dev/null 2>&1
echo "[mediaqc] $(emcc --version | head -1)"

# Compiler wrapper that maps the work and repository directories to neutral paths
# (-ffile-prefix-map), so no local path (and no user name) ends up in the binaries through
# __FILE__ in assertions, and a rebuild in another directory produces identical artefacts. It is
# found through PATH: only its name appears in FFmpeg's configuration string (embedded in the
# binary), never the work directory.
mkdir -p "$WORK/bin"
cat >"$WORK/bin/frameiq-emcc" <<EOF
#!/usr/bin/env bash
exec emcc -ffile-prefix-map="$WORK"=/frameiq/work -ffile-prefix-map="$ROOT"=/frameiq/src "\$@"
EOF
chmod +x "$WORK/bin/frameiq-emcc"
export PATH="$WORK/bin:$PATH"

# --- FFmpeg source (verified) -----------------------------------------------------------------
TARBALL="$WORK/ffmpeg-$FFMPEG_VERSION.tar.xz"
[ -f "$TARBALL" ] || curl -sSfL -o "$TARBALL" "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz"
echo "$FFMPEG_SHA256  $TARBALL" | sha256sum -c --quiet
SRC="$WORK/ffmpeg-$FFMPEG_VERSION"
[ -d "$SRC" ] || tar -C "$WORK" -xf "$TARBALL"

# Components: demuxers, parsers and decoders; one encoder (AAC, Phase 5.1); a few filters (Phase 5.2); no video encoders, swscale or protocols (input
# and output go through custom AVIOContexts), no network, no external libraries. Phase 4 (Rewrap,
# stream copy only) adds the mov/mp4, matroska and mxf muxers and the bitstream filters they
# insert automatically for stream copy (e.g. AAC ADTS -> MP4).
# Phase 3.2 adds the video decoders h264, hevc, mpeg2video and prores (all LGPL-2.1+ in FFmpeg;
# see docs/QC_LICENSING.md for the patent-licensing question they raise) and their parsers.
DEMUXERS=aac,ac3,aiff,avi,caf,eac3,flac,matroska,mov,mp3,mpegps,mpegts,mxf,ogg,w64,wav
PARSERS=aac,aac_latm,ac3,flac,mlp,mpegaudio,opus,vorbis,h264,hevc,mpegvideo
DECODERS=aac,aac_latm,ac3,alac,eac3,flac,mp2,mp2float,mp3,mp3float,opus,vorbis,s302m
DECODERS+=,pcm_s8,pcm_u8,pcm_s16le,pcm_s16be,pcm_s16le_planar,pcm_s24le,pcm_s24be,pcm_s24daud
DECODERS+=,pcm_s32le,pcm_s32be,pcm_f32le,pcm_f32be,pcm_f64le,pcm_f64be,pcm_bluray,pcm_dvd,pcm_alaw,pcm_mulaw
DECODERS+=,h264,hevc,mpeg2video,prores
MUXERS=mov,mp4,matroska,mxf
# Phase 5.1 (Convert): FFmpeg's native AAC encoder (LGPL). Video is encoded by the browser (WebCodecs).
ENCODERS=aac
# Phase 5.2 (Convert): libavfilter (bwdif deinterlacing, fps, scale, format, setsar — all LGPL),
# libswscale (scaling, pixel formats) and libswresample (sample rates, sample formats).
FILTERS=buffer,buffersink,bwdif,fps,scale,format,setsar,abuffer,abuffersink,loudnorm,aresample,aformat
BSFS=aac_adtstoasc,vp9_superframe,pgs_frame_merge

configure_ffmpeg() { # $1 = flavour (st|mt)  $2 = thread cflags  $3 = threading option
  # A neutral --prefix keeps local paths out of the configuration string embedded in the binary;
  # the libraries are staged under $WORK with DESTDIR. The multithread flavour enables FFmpeg's
  # pthreads (frame-threaded video decoding); the single-thread flavour disables them.
  local build="$WORK/ffmpeg-build-$1" stage="$WORK/ffmpeg-stage-$1"
  local key
  key="$(printf '%s|' "$FFMPEG_VERSION" "$DEMUXERS" "$PARSERS" "$DECODERS" "$MUXERS" "$BSFS" "$ENCODERS" "$FILTERS" "$2" "$3" pathmap1 | sha256sum | cut -c1-16)"
  if [ -f "$stage/.done-$key" ]; then return; fi
  rm -rf "$build" "$stage" && mkdir -p "$build"
  (cd "$build" && emconfigure "$SRC/configure" \
    --prefix="/frameiq/ffmpeg-$1" --target-os=none --arch=x86_32 --enable-cross-compile \
    --cc=frameiq-emcc --cxx=em++ --ar=emar --ranlib=emranlib --nm=emnm \
    --disable-everything --disable-programs --disable-doc --disable-network --disable-autodetect \
    --disable-asm --disable-inline-asm --disable-x86asm --disable-runtime-cpudetect \
    "$3" --disable-w32threads --disable-os2threads \
    --disable-avdevice --disable-postproc \
    --disable-debug --disable-stripping \
    --enable-demuxer="$DEMUXERS" --enable-parser="$PARSERS" --enable-decoder="$DECODERS" \
    --enable-muxer="$MUXERS" --enable-bsf="$BSFS" --enable-encoder="$ENCODERS" --enable-filter="$FILTERS" \
    --extra-cflags="-O3 -msimd128 $2" --extra-ldflags="$2" >"$build/configure.log" 2>&1 ||
    { tail -40 "$build/configure.log"; exit 1; })
  (cd "$build" && emmake make -j"$JOBS" >"$build/make.log" 2>&1 && emmake make install DESTDIR="$stage" >>"$build/make.log" 2>&1) ||
    { tail -40 "$build/make.log"; exit 1; }
  # Refuse anything but the LGPL 2.1+ configuration.
  grep -q '#define FFMPEG_LICENSE "LGPL version 2.1 or later"' "$build/config.h" ||
    { echo "[mediaqc] unexpected FFmpeg licence: $(grep FFMPEG_LICENSE "$build/config.h")"; exit 1; }
  touch "$stage/.done-$key"
}

link_engine() { # $1 = flavour  $2 = thread cflags  $3 = extra link flags
  local prefix="$WORK/ffmpeg-stage-$1/frameiq/ffmpeg-$1"
  frameiq-emcc -O3 -msimd128 -ffp-contract=off $2 \
    -DFRAMEIQ_MEDIAQC_FLAVOUR="\"$1\"" ${4:-} \
    -I"$prefix/include" -I"$ROOT/wasm/libebur128" -I"$ROOT/wasm/libebur128/queue" \
    "$ROOT/wasm/mediaqc/mediaqc.c" "$ROOT/wasm/libebur128/ebur128.c" \
    "$prefix/lib/libavfilter.a" "$prefix/lib/libavformat.a" "$prefix/lib/libavcodec.a" \
    "$prefix/lib/libswscale.a" "$prefix/lib/libswresample.a" "$prefix/lib/libavutil.a" \
    --js-library "$ROOT/wasm/mediaqc/mediaqc_lib.js" \
    -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createMediaQc -sENVIRONMENT=web,worker,node \
    -sALLOW_MEMORY_GROWTH=1 -sABORTING_MALLOC=1 -sINITIAL_MEMORY=33554432 -sMAXIMUM_MEMORY=2147483648 -sSTACK_SIZE=1048576 \
    -sFILESYSTEM=0 -sEXIT_RUNTIME=0 \
    -sEXPORTED_FUNCTIONS=_aq_open,_aq_probe_json,_aq_set_options,_aq_set_mode,_aq_set_video_options,_aq_add_programme,_aq_set_programme_channel,_aq_run,_aq_result_json,_aq_emit_thumbs,_aq_version_json,_aq_rewrap_check,_aq_rewrap,_aq_conv_setup,_aq_conv_step,_aq_conv_frame_ptr,_aq_conv_frame_pts,_aq_conv_frame_dur,_aq_conv_buf,_aq_conv_put_video,_aq_conv_finish,_aq_conv_loudness \
    -sEXPORTED_RUNTIME_METHODS=UTF8ToString,wasmMemory \
    $3 -o "$OUT/mediaqc-$1.js"
}

configure_ffmpeg st "" --disable-pthreads
configure_ffmpeg mt "-pthread" --enable-pthreads
link_engine st "" ""
link_engine mt "-pthread -DFRAMEIQ_MT" \
  "-sPTHREAD_POOL_SIZE=Math.max(1,Math.min(12,(globalThis.navigator?.hardwareConcurrency||4)-1))"

cp "$ROOT/wasm/libebur128/COPYING" "$OUT/LICENSE.libebur128.txt"
cp "$SRC/COPYING.LGPLv2.1" "$OUT/LICENSE.FFmpeg-LGPL-2.1.txt"
cp "$ROOT/wasm/mediaqc/THIRD-PARTY-NOTICES.txt" "$OUT/THIRD-PARTY-NOTICES.txt"
{
  echo "FrameIQ media QC engine build"
  echo "emsdk $EMSDK_VERSION"
  echo "FFmpeg $FFMPEG_VERSION sha256=$FFMPEG_SHA256 (https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz)"
  echo "FFmpeg configuration (st): $(grep -m1 FFMPEG_CONFIGURATION "$WORK/ffmpeg-build-st/config.h" | cut -d'"' -f2)"
  echo "FFmpeg configuration (mt): $(grep -m1 FFMPEG_CONFIGURATION "$WORK/ffmpeg-build-mt/config.h" | cut -d'"' -f2)"
  echo "FFmpeg license: $(grep -m1 FFMPEG_LICENSE "$WORK/ffmpeg-build-st/config.h" | cut -d'"' -f2)"
  echo "libebur128 1.2.6 (wasm/libebur128, MIT)"
  (cd "$OUT" && sha256sum mediaqc-st.js mediaqc-st.wasm mediaqc-mt.js mediaqc-mt.wasm)
} >"$OUT/BUILD-INFO.txt"
cat "$OUT/BUILD-INFO.txt"
