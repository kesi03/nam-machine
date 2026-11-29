#!/bin/sh
# Build and validate NAM MACHINE locally. The SDK stays untouched:
#   - scripts/shims/python3 maps python3 -> python (Windows Store stub workaround)
#   - HOME is set for vibe-check, which looks for WABT there on Windows
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
export PATH="$ROOT/scripts/shims:$PATH"
if [ -z "${HOME:-}" ]; then HOME="${USERPROFILE:-$ROOT}"; export HOME; fi

sh sdk/tools/build.sh ../firmware/nam-machine
python3 scripts/package.py
node sdk/tools/vibe-check.mjs sdk/build/nam-machine.wasm \
  --manifest firmware/nam-machine/firmware.json --seconds 5
