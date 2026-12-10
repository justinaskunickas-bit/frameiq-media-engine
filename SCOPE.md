# What this repository contains, and what it does not

**Open source (this repository, LGPL-2.1-or-later as a whole):** the FrameIQ Media Engine, a
WebAssembly build of a minimal FFmpeg (libavformat, libavcodec, libavfilter, libavutil, libswscale,
libswresample) plus libebur128 and the engine glue code (`wasm/mediaqc/`). It contains:

- the glue source;
- the build scripts and the exact FFmpeg configuration;
- the expected build output (checksums);
- the licences of every component linked into the binaries;
- the instructions to rebuild the engine and to replace it with a modified version (`REPLACING.md`).

The FFmpeg source itself is the unmodified upstream release, linked and checksummed in
`FFMPEG-SOURCE.md` and attached to each GitHub release.

**Not in this repository (proprietary):** the FrameIQ web application: the user interface, QC
logic and reports, delivery profiles, accounts, billing and the website. The application loads the engine
binaries (`mediaqc-st.wasm` / `mediaqc-mt.wasm` and their JavaScript loaders) as separate files over a
documented interface (`LICENSE-INTEGRATION.md`); nothing of the application is linked into the
engine. Other third-party components of the application (for example MediaInfoLib) are listed in the
application's own licence notices at `https://frameiqtools.com/licenses/`, not here.

Each version's `README.md`, `NOTICE.md` and `MODIFICATIONS.md` describe that version in detail.
