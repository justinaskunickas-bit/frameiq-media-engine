# Modifications to FFmpeg

FFmpeg 7.1.6 is used **unmodified**: the official release tarball `ffmpeg-7.1.6.tar.xz`
(sha256 `d1406dea139dba8b99409d78222272fe25fe30cc5dad7e11c70874f45e4ed17f`). The changes diff is empty.

Evidence, checked automatically when this package was generated:

- `scripts/build-mediaqc-wasm.sh` verifies the tarball's sha256, extracts it and runs FFmpeg's
  own `configure` and `make`. It contains no patch, `git apply`, `sed -i` or similar step.
- Build cache: the extracted tree the engine was built from is identical to the tarball (tar -d) and has no extra files.

Everything that differs from a default FFmpeg build is the configure line, in
`build-info/ffmpeg-configuration-{st,mt}.txt`. libebur128 1.2.6 (MIT) is included unmodified.
