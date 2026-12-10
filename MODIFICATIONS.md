# Modifications to FFmpeg

FFmpeg 7.1.1 is used **unmodified**: the official release tarball `ffmpeg-7.1.1.tar.xz`
(sha256 `733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1`). The changes diff is empty.

Evidence, checked automatically when this package was generated:

- `scripts/build-mediaqc-wasm.sh` verifies the tarball's sha256, extracts it and runs FFmpeg's
  own `configure` and `make`. It contains no patch, `git apply`, `sed -i` or similar step.
- Build cache: the extracted tree the engine was built from is identical to the tarball (tar -d) and has no extra files.

Everything that differs from a default FFmpeg build is the configure line, in
`build-info/ffmpeg-configuration-{st,mt}.txt`. libebur128 1.2.6 (MIT) is included unmodified.
