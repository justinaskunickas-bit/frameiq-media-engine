# Building a modified engine and using it with FrameIQ

LGPL-2.1 §6 lets you modify the Library (FFmpeg) and relink it with the work that uses it. This
package gives you the complete source of both, so "relinking" here means rebuilding the engine
module from source with your modified FFmpeg.

## 1. Modify FFmpeg and rebuild

```sh
export MEDIAQC_WORK=$HOME/frameiq-engine-work      # any empty directory
mkdir -p "$MEDIAQC_WORK"
cp ../ffmpeg-7.1.1.tar.xz "$MEDIAQC_WORK/" # the verified, unmodified release tarball
tar -C "$MEDIAQC_WORK" -xf "$MEDIAQC_WORK/ffmpeg-7.1.1.tar.xz"
# ... edit any file under $MEDIAQC_WORK/ffmpeg-7.1.1/ ...
bash scripts/build-mediaqc-wasm.sh
```

The build script verifies the checksum of the **tarball** and then builds from the extracted tree
`$MEDIAQC_WORK/ffmpeg-7.1.1/`, including your changes. If you change the configure line
(for example to enable another component), keep it LGPL-only, or the script will stop. The result is
written to `public/engines/mediaqc/`:

- `mediaqc-st.js` and `mediaqc-st.wasm` (single-threaded);
- `mediaqc-mt.js` and `mediaqc-mt.wasm` (multithreaded);
- `BUILD-INFO.txt`.

You can also change the FrameIQ integration code in `wasm/mediaqc/` and rebuild the same way.

## 2. Use the rebuilt engine with FrameIQ

FrameIQ loads the engine at runtime from `/engines/mediaqc/mediaqc-<st|mt>.js`. That script then
loads its `.wasm` from the same directory. The application:

- does not pin the engine by hash or Subresource Integrity;
- talks to it only through the exported `aq_*` functions;
- reads the engine and FFmpeg versions from `aq_version_json()`.

Always replace the `.js` and `.wasm` of a flavour **together**, because Emscripten generates the
`.js` for its own `.wasm`.

**In your browser, on the FrameIQ website.** Use your browser's local overrides. In Chrome or Edge:

1. Open DevTools → Sources → Overrides.
2. Select a local folder and allow access.
3. Open the FrameIQ application, then under Network right-click `mediaqc-mt.js` → Override content.
4. Place your four rebuilt files in the override folder under `engines/mediaqc/`, keeping the file
   names.
5. Reload. The browser now runs your engine in place of the distributed one.

The multithreaded flavour is used when the page is cross-origin isolated, which the FrameIQ site
always is. Overriding both flavours covers every case.

**Check which engine is running.** Open the browser console on the FrameIQ application and run:

```js
const { default: create } = await import('/engines/mediaqc/mediaqc-st.js');
const m = await create();
JSON.parse(m.UTF8ToString(m._aq_version_json()));
```

It returns the engine version, the FFmpeg version string (`av_version_info()`), the library versions,
the licence and the configure line, so a modified FFmpeg is visible here.

**Compatibility.** The engine interface is the set of `aq_*` exports listed in
`scripts/build-mediaqc-wasm.sh`. A replacement that keeps these exports and their behaviour works
with the FrameIQ version it was built for. Changing them is possible, but FrameIQ may then report
errors for the affected functions.
