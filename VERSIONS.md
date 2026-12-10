# Distributed engine versions

Every FrameIQ Media Engine version that FrameIQ has distributed, with its corresponding source.
Each version is a tag (`v<version>`) whose tree is identical to the source archive FrameIQ
serves next to the engine at `https://frameiqtools.com/engines/mediaqc/source/`.

| Engine | Tag | FFmpeg | Source archive (SHA-256) | FFmpeg tarball (SHA-256) |
| ------ | --- | ------ | ------------------------ | ------------------------ |
| 2.5.2 | `v2.5.2` | 7.1.6 | `frameiq-media-engine-2.5.2-source.tar.gz` `156c9de942cdc6640a91ab34022b766bdd265b103e239e5a46f01d41223c99ee` | `ffmpeg-7.1.6.tar.xz` `d1406dea139dba8b99409d78222272fe25fe30cc5dad7e11c70874f45e4ed17f` |
| 2.5.1 | `v2.5.1` | 7.1.1 | `frameiq-media-engine-2.5.1-source.tar.gz` `debfd696a03c71c0fd4a8608bbf0f709e5e949f9c0620b64cef2364fdf0cd940` | `ffmpeg-7.1.1.tar.xz` `733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1` |

Distributed build artefacts (SHA-256; `expected/SHA256SUMS` in each version):

- **2.5.2**
  - `mediaqc-mt.js` `e6de514b2e00c8011f77ed0c2d4bdc3a5da7250cbd7bb11e9c501f9bf1be3fd0`
  - `mediaqc-mt.wasm` `a9a045bddf990633cbfb48a4b01f1233b4857edf158b0a93ed39f3d25273ccab`
  - `mediaqc-st.js` `804122a3d106ac51c45ab1f56e5175858bf6b9605da779352c9eccc5bbdcd42a`
  - `mediaqc-st.wasm` `884c9a6bef9977db6ef746a86507bb18903bb13a66395e8a740a7928263a388b`
- **2.5.1**
  - `mediaqc-mt.js` `105ee295894990be6004adab996d25cc57a84d08754fc1018fa0ba1c2ad4bd9d`
  - `mediaqc-mt.wasm` `784779711a874591e707412cc7cddfe961ecfbbf127c3876feff16b29c3b19ad`
  - `mediaqc-st.js` `8cad4830ba07a39ca9cfcc0c1788af0cb79ed3f5d889523c2767e7aaf1f5a3f6`
  - `mediaqc-st.wasm` `9bf7c17c7bc3c5da83be29d0c32b4385fe4c6ddfd023cb981fda1a7e7cfec313`

Toolchain and component versions of each release are recorded in `expected/BUILD-INFO.txt`
(Emscripten SDK, FFmpeg configure lines, libebur128) and `build-info/`.
