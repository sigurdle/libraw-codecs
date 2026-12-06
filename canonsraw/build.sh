#!/usr/bin/env bash
#
# Build the Canon sRAW / mRAW (CR2) decoder WASM from sraw_decode.cpp -- a port of LibRaw's
# canon_sraw_load_raw and its lossless-JPEG reader (LGPL-2.1 / CDDL-1.0; see PROVENANCE.md and LICENSE.CDDL alongside). Kept in its
# OWN wasm binary (the canoncrx precedent), which keeps the license boundary clean: the module is
# separately built and replaceable.
#
# -fno-exceptions: upstream's throws on a corrupt stream are negative returns here.
#
# ALLOW_MEMORY_GROWTH is required: a 5D Mark III mRAW (3840x2560) is 79 MB of 4-short pixels plus its compressed strip.
#
# Outputs:
#   ./sraw_decode.{mjs,wasm}                shipped decoder (web,worker)
#   ../../tests/wasm/sraw_codec.{mjs,wasm}  node build for the vitest conformance test
#
# Usage: ./build.sh   (OPT=-Oz ./build.sh for a size build)
set -euo pipefail

HERE_W="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -W)"
EMSDK_DIR="${EMSDK_DIR:-/d/dev/tools/emsdk}"
OPT="${OPT:--O3}"
LINK_OPT="${LINK_OPT:--O3}"

EMSDK_W="$(cd "$EMSDK_DIR" && pwd -W)"
PYBIN="$(ls "$EMSDK_DIR"/python/*/python.exe | head -1)"
export EM_CONFIG="$EMSDK_W/.emscripten"
export EMSDK_PYTHON="$(cd "$(dirname "$PYBIN")" && pwd -W)/python.exe"
EMCC="$EMSDK_W/upstream/emscripten/emcc.py"
emcc() { "$PYBIN" "$EMCC" "$@"; }

SRC="$HERE_W/sraw_decode.cpp"
OBJ="$HERE_W/sraw_decode.o"

echo "compiling canon sraw ($OPT)..."
emcc $OPT -ffunction-sections -fdata-sections -fno-exceptions -c "$SRC" -o "$OBJ"

EXPORTS=_sraw_decode,_malloc,_free

LINK_COMMON=( $LINK_OPT -Wl,--gc-sections -sMALLOC=emmalloc -sFILESYSTEM=0
              -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=4GB
              -sMODULARIZE=1 -sEXPORT_ES6=1
              -sEXPORTED_RUNTIME_METHODS=HEAPU8 --no-entry )

echo "=== link: shipped decoder (web,worker) ==="
emcc "${LINK_COMMON[@]}" -sENVIRONMENT=web,worker -sEXPORT_NAME=SrawDecodeModule \
	-sEXPORTED_FUNCTIONS=$EXPORTS "$OBJ" -o "$HERE_W/sraw_decode.mjs"

TESTDIR_W="$(cd "$HERE_W/../../tests" && pwd -W)/wasm"
mkdir -p "$TESTDIR_W"
echo "=== link: node test build ==="
emcc "${LINK_COMMON[@]}" -sENVIRONMENT=web,worker,node -sEXPORT_NAME=SrawCodecModule \
	-sEXPORTED_FUNCTIONS=$EXPORTS "$OBJ" -o "$TESTDIR_W/sraw_codec.mjs"

echo "BUILD_OK"
ls -la "$HERE_W"/sraw_decode.wasm "$TESTDIR_W"/sraw_codec.wasm
