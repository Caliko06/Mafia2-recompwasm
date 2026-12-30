#!/bin/bash
# tools/epoch/epoch.c -> web/epoch.wasm (reader + portable writer)
set -euo pipefail; cd "$(dirname "$0")/../.."
B=$(dirname "$(find -L "$(dirname "$(readlink -f "$(command -v emcc)")")/.." -name wasm-ld -path '*bin*' 2>/dev/null | head -1)")
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
build() {
  "$B/clang" --target=wasm32 -O3 -msimd128 -matomics -mbulk-memory -nostdlib -ffreestanding -isystem "$("$B/clang" -print-resource-dir)/include" "$@" -c tools/epoch/epoch.c -o "$d/epoch.o"
  "$B/wasm-ld" --no-entry --import-memory --shared-memory --max-memory=4294967296 --strip-all --gc-sections "$d/epoch.o" -o "$d/epoch.wasm"
  wasm2wat --enable-all --generate-names "$d/epoch.wasm" > "$d/epoch.wat"
  ! grep -qE '\(data|global\.(get|set)' "$d/epoch.wat" || { echo "epoch.wasm touches a stack or static data"; exit 1; }
}
build
cp "$d/epoch.wasm" web/epoch.wasm
# Clang only targets memory 0. Give the writer read-only access to the game via
# explicit load intrinsics. No stores or implicit C pointer arithmetic target it.
build -DISOLATED
grep -q 'call \$game.word$' "$d/epoch.wat"
grep -q 'call \$game.vector$' "$d/epoch.wat"
sed -e 's/.*(import "game" "word".*/  (import "env" "game" (memory $game 1 65536 shared))/' \
    -e '/(import "game" "vector"/d' \
    -e 's/call \$game.word$/i32.load $game/' \
    -e 's/call \$game.vector$/v128.load $game align=1/' "$d/epoch.wat" > "$d/writer.wat"
wat2wasm --enable-threads "$d/writer.wat" -o web/epoch_writer.wasm
ls -l web/epoch*.wasm
