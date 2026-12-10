# Publishing versioned engine source releases

Applies to every engine version FrameIQ distributes (FrameIQ maintainers).

## Rule

Every engine binary that is served to users must have its corresponding source available **from the
same place**: the same website, at `/engines/mediaqc/source/`. It must stay available for as long as
that binary is distributed, and for at least **three years** after the last distribution of that
version. The deployment check (`npm run check:deploy`) fails if the deployed engine files have no
matching source release in `/engines/mediaqc/source/index.json`.

## Procedure (in the FrameIQ repository, after an engine change)

1. Build the engine: `bash scripts/build-mediaqc-wasm.sh` (Linux/WSL). Commit the engine files and
   `BUILD-INFO.txt` together with the source changes.
2. Generate the source release:

   ```sh
   bash scripts/make-engine-source.sh --stage-hosting
   ```

   This writes `frameiq-media-engine-<version>-source.tar.gz` (deterministic: sorted, fixed mtime
   and owner) and, if not yet present, the FFmpeg tarball into `public/engines/mediaqc/source/`. It
   then adds the version to `index.json` and `SHA256SUMS`. Earlier versions are kept.

3. Verify: extract the archive in an empty directory, run `bash build.sh`, and confirm "bit-identical".
4. Commit the new files under `public/engines/mediaqc/source/`. Never delete earlier versions while
   the retention period above is running.
5. Optional, once approved: tag `v<version>` in the public FrameIQ Media Engine repository and attach
   the same archive and the FFmpeg tarball to the release. The archive's contents are the repository
   tree for that version.

## Public repository layout (prepared, not published)

The extracted archive _is_ the repository tree for that version:

```text
README.md  NOTICE.md  MODIFICATIONS.md  FFMPEG-SOURCE.md  LICENSE-INTEGRATION.md
REPLACING.md  RELEASING.md  VERSION  build.sh  MANIFEST.sha256
scripts/build-mediaqc-wasm.sh
wasm/mediaqc/       mediaqc.c  mediaqc_lib.js  THIRD-PARTY-NOTICES.txt
wasm/libebur128/    ebur128.c  ebur128.h  COPYING  queue/sys/queue.h
build-info/         ffmpeg-configuration-{st,mt}.txt  ffmpeg-enabled-components-{st,mt}.txt
expected/           BUILD-INFO.txt  SHA256SUMS
licenses/           FFmpeg, libebur128, sys/queue.h, Emscripten, musl, compiler-rt, dlmalloc
```

The FFmpeg source is **not** committed to that repository. Each release links the verified
`ffmpeg-<version>.tar.xz` and attaches a copy of it. Creating or publishing the repository requires
the owner's approval.
