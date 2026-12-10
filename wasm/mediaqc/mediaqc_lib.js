// Emscripten JS library for the FrameIQ media QC engine. The host (Web Worker or Node test
// harness) provides Module.aqRead(position, length) -> Uint8Array | null and, optionally,
// Module.aqProgress(mediaTime, bytesRead) and Module.aqThumb(id, rgbBytes). All are only ever called from the thread that calls
// aq_run(), never from programme worker threads.
addToLibrary({
  aq_js_thumb__sig: 'vipi',
  aq_js_thumb: function (id, ptr, len) {
    if (Module['aqThumb']) Module['aqThumb'](id, HEAPU8.slice(ptr, ptr + len));
  },
  aq_js_read__sig: 'idpi',
  aq_js_read: function (pos, buf, len) {
    var bytes = Module['aqRead'](pos, len);
    if (!bytes) return -1;
    HEAPU8.set(bytes, buf);
    return bytes.length;
  },
  // Rewrap output: Module.aqWrite(position, bytes) -> true on success.
  aq_js_write__sig: 'idpi',
  aq_js_write: function (pos, buf, len) {
    return Module['aqWrite'] && Module['aqWrite'](pos, HEAPU8.subarray(buf, buf + len)) ? 0 : -1;
  },
  aq_js_progress__sig: 'vdd',
  aq_js_progress: function (t, bytes) {
    if (Module['aqProgress']) Module['aqProgress'](t, bytes);
  },
});
