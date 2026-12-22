#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
JOBS="${JOBS:-$(nproc)}"

if [ ! -f "$ROOT/generated/funcs.h" ]; then
    echo "Error: generated/funcs.h not found."
    echo "Run: python3 -c \"import build; build.extract('<disc.cue>'); build.recompile(False)\""
    exit 1
fi

# the icon and HOME menu banner, from the player's disc (never in the repository)
if [ -f "$ROOT/extract-pt/A_FILE.BIN" ] && [ ! -f "$ROOT/runtime/3ds/cia/icon.png" -o "$ROOT/tools/make_art_3ds.py" -nt "$ROOT/runtime/3ds/cia/icon.png" ]; then
    python3 "$ROOT/tools/make_art_3ds.py" "$ROOT/extract-pt" "$ROOT/runtime/3ds/cia" || echo "make_art_3ds: the icon was not made"
fi

docker run --rm --user "$(id -u):$(id -g)" \
    -v "$ROOT:/source" \
    devkitpro/devkitarm:latest \
    bash -c "export DEVKITPRO=/opt/devkitpro DEVKITARM=/opt/devkitpro/devkitARM HOME=/tmp; \
             cd /source/runtime/3ds && make -j${JOBS} $*"
