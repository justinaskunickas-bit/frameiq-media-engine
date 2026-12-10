# FrameIQ Media Engine 2.5.1 — corresponding source

This is the complete corresponding source of the **FrameIQ Media Engine** WebAssembly modules,
`mediaqc-st.{js,wasm}` (single-threaded) and `mediaqc-mt.{js,wasm}` (multithreaded). FrameIQ
serves them from `/engines/mediaqc/`. The engine is a separately loaded, replaceable component of the
FrameIQ web application.

It is provided to meet the GNU Lesser General Public License version 2.1 (LGPL-2.1) for the FFmpeg
libraries the engine contains. The FrameIQ application itself (user interface, accounts and
reports) is a separate, proprietary work and is not part of this package.

| Item             | Value                                                                                                 |
| ---------------- | ----------------------------------------------------------------------------------------------------- |
| Engine version   | 2.5.1 (`aq_version_json().engine`)                                                         |
| FFmpeg           | 7.1.1, **unmodified**: `ffmpeg-7.1.1.tar.xz`, sha256 `733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1` (see FFMPEG-SOURCE.md) |
| FFmpeg libraries | libavformat, libavcodec, libavutil, libavfilter, libswscale, libswresample (static)                   |
| FFmpeg licence   | "LGPL version 2.1 or later"; no `--enable-gpl`, `--enable-version3` or `--enable-nonfree`             |
| Other components | libebur128 1.2.6 (MIT, unmodified), `sys/queue.h` (BSD-3-Clause), Emscripten 4.0.10 runtime  |
| Toolchain        | Emscripten SDK 4.0.10 (installed by the build script)                                        |
| Expected outputs | `expected/SHA256SUMS` (the hashes of the engine files FrameIQ distributes)                            |

## Contents

| Path                            | Content                                                                                                                |
| ------------------------------- | ---------------------------------------------------------------------------------------------------------------------- |
| `scripts/build-mediaqc-wasm.sh` | the exact build script used for the distributed engine (unmodified copy)                                               |
| `wasm/mediaqc/`                 | FrameIQ integration code linked with the libraries (`mediaqc.c`, `mediaqc_lib.js`) and the engine's runtime notices    |
| `wasm/libebur128/`              | libebur128 1.2.6 and `sys/queue.h`, unmodified                                                                         |
| `build.sh`                      | convenience wrapper: uses the FFmpeg tarball next to this package, builds, compares with `expected/`                   |
| `build-info/`                   | FFmpeg configure lines and enabled components (st and mt)                                                              |
| `expected/`                     | `BUILD-INFO.txt` and `SHA256SUMS` of the distributed engine                                                            |
| `licenses/`                     | FFmpeg `COPYING.LGPLv2.1`, `LICENSE.md`, `CREDITS`; libebur128; `sys/queue.h`; Emscripten, musl, compiler-rt, dlmalloc |
| `NOTICE.md`                     | copyright notices                                                                                                      |
| `MODIFICATIONS.md`              | statement and evidence that FFmpeg is unmodified                                                                       |
| `FFMPEG-SOURCE.md`              | where the FFmpeg source tarball is and how to verify it                                                                |
| `LICENSE-INTEGRATION.md`        | the terms for the FrameIQ integration code                                                                             |
| `REPLACING.md`                  | how to build a modified engine (for example with a modified FFmpeg) and use it with FrameIQ                            |
| `RELEASING.md`                  | how versioned source releases are published                                                                            |
| `MANIFEST.sha256`               | sha256 of every file in this package                                                                                   |

## Rebuild

Requirements: Linux, or WSL on Windows, with bash, make, git, curl, xz, python3 and about 3 GB of
free disk space. No root is needed. The first build installs emsdk and takes roughly 10–20 minutes.

```sh
# 1. Put ffmpeg-7.1.1.tar.xz next to this directory (or inside it). It is offered from the
#    same place as this archive. Without it the build script downloads it from ffmpeg.org.
# 2. Build both flavours and compare them with the distributed files:
bash build.sh
```

The outputs are written to `public/engines/mediaqc/`. With the same Emscripten version and the
unmodified sources, the four engine files are expected to be **bit-identical** to
`expected/SHA256SUMS`. `build.sh` reports the comparison.

To build with a modified FFmpeg, or to use a rebuilt engine with FrameIQ, see **REPLACING.md**.
