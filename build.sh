#!/usr/bin/env bash
# Rebuild the FrameIQ Media Engine from this source package and compare the result with the
# distributed engine (expected/SHA256SUMS). Linux or WSL. See README.md.
#
#   bash build.sh            build st + mt, then compare
#   MEDIAQC_WORK=<dir>       work directory (default ~/frameiq-build); emsdk and FFmpeg objects go here
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FFMPEG_TARBALL="ffmpeg-7.1.1.tar.xz"
WORK="${MEDIAQC_WORK:-$HOME/frameiq-build}"
mkdir -p "$WORK"

# Use the FFmpeg tarball offered with this package (inside it or next to it) instead of downloading.
if [ ! -f "$WORK/$FFMPEG_TARBALL" ]; then
  for c in "$HERE/$FFMPEG_TARBALL" "$HERE/../$FFMPEG_TARBALL"; do
    if [ -f "$c" ]; then cp "$c" "$WORK/$FFMPEG_TARBALL" && break; fi
  done
fi
echo "733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1  $WORK/$FFMPEG_TARBALL" | sha256sum -c --quiet 2>/dev/null ||
  echo "[build] FFmpeg tarball not found locally or not verified; the build script downloads it from ffmpeg.org"

MEDIAQC_WORK="$WORK" bash "$HERE/scripts/build-mediaqc-wasm.sh"

echo "[build] comparing with the distributed engine (expected/SHA256SUMS):"
if (cd "$HERE/public/engines/mediaqc" && sha256sum -c "$HERE/expected/SHA256SUMS"); then
  echo "[build] RESULT: bit-identical to the distributed FrameIQ Media Engine 2.5.1"
else
  echo "[build] RESULT: differs from the distributed engine (expected if you modified the sources)"
  exit 3
fi
