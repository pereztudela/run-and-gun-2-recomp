#!/usr/bin/env bash
# Compila Run and Gun 2 Recomp con RIFE (GPU / Vulkan) en Windows con MSYS2 UCRT64.
#
# Antes de ejecutarlo por primera vez hay que generar el codigo traducido del juego
# (carpeta work/rungun2) con tu propia ROM, desde MSYS2 UCRT64:
#
#   make GAME=rungun2 ROM=/ruta/a/tu/rom/rungun2 NO_APP=1
#
# (la primera pasada construye el interprete y extrae el programa; la segunda ya
# traduce y compila el juego). Despues:
#
#   ./compilar.sh        (resultado: build/rungun2.exe)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd -W 2>/dev/null)"
export PATH="/c/msys64/ucrt64/bin:$PATH"

cmake -S "$ROOT" -B "$ROOT/build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DGAME=rungun2 \
  -DRG_RIFE=ON \
  -DRG_NCNN_DIR="$ROOT/deps/ncnn/lib/cmake/ncnn"

cmake --build "$ROOT/build" --target rungun2 --parallel
echo "OK: $ROOT/build/rungun2.exe"
