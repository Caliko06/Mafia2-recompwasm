#!/bin/bash
# First step after cloning: check the tools the build needs and prepare the inputs it reads from your own game.
#   tools/setup.sh [game folder] [--movies]
# The game folder is your GOG install of Mafia II (it holds pc/mafia2.exe and 3rd/). Given here, it is remembered in
# tools/local.env (never in git); without it, M2_GAME or <repo>/.downloads/gog/game is used. Nothing is installed for
# you: each missing tool is named with the command that installs it. Nothing is written outside build/ and
# tools/local.env unless tools/local.env says so (tools/m2env.py lists the variables).
#   --movies   also convert the game's 25 Bink movies (pc/sds/video/*.bik, 2.2 GB) to the .bkm files the page plays;
#              needs ffmpeg and takes a while. Without them the game runs and skips its movies.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
movies=0 game=
for a in "$@"; do case $a in --movies) movies=1 ;; -h|--help) sed -n '2,10p' "$0"; exit 0 ;; *) game=$a ;; esac; done
command -v python3 >/dev/null || { echo "setup: python3 is missing: brew install python"; exit 1; }
if [ -n "$game" ]; then
    game=$(cd "$game" 2>/dev/null && pwd) || { echo "setup: no such folder: $game"; exit 1; }
    f=$ROOT/tools/local.env; touch "$f"
    grep -v '^M2_GAME=' "$f" > "$f.tmp" || true; echo "M2_GAME=$game" >> "$f.tmp"; mv "$f.tmp" "$f"
    export M2_GAME=$game
fi
. "$ROOT/tools/m2env.sh"

miss=0
need() {   # need <what> <test command> <how to install> [optional]
    if eval "$2" >/dev/null 2>&1; then printf '  ok       %s\n' "$1"
    elif [ -n "${4:-}" ]; then printf '  optional %-22s %s  (%s)\n' "$1" "$3" "$4"
    else printf '  MISSING  %-22s %s\n' "$1" "$3"; miss=$((miss + 1)); fi
}
echo "setup: tools"
need "emscripten (emcc)"   "command -v emcc"                 "brew install emscripten"
need "rust (cargo)"        "command -v cargo"                "brew install rust"
need "node"                "command -v node"                 "brew install node"
need "wabt"                "command -v wat2wasm"             "brew install wabt"
need "zstd"                "command -v zstd"                 "brew install zstd"
need "7z"                  "command -v 7zz || command -v 7z" "brew install sevenzip"
need "python: pefile"      "python3 -c 'import pefile'"      "python3 -m pip install pefile"
need "python: capstone"    "python3 -c 'import capstone'"    "python3 -m pip install capstone"
need "playwright (node)"   "node --input-type=module -e \"import('$ROOT/tools/m2env.mjs').then(m => m.loadPlaywright())\"" \
                           "(cd $ROOT && npm install playwright && npx playwright install chromium)" "only the browser tests need it"
need "ffmpeg"              "command -v ffmpeg"               "brew install ffmpeg" "loading-screen art and --movies"
need "python: numpy"       "python3 -c 'import numpy'"       "python3 -m pip install numpy" "loading-screen art"
need "brotli"              "command -v brotli"               "brew install brotli" "only publishing a site needs it"
need "re-rsi"              "command -v re-rsi"               "not public yet" "the x87 contract gate of the build is skipped without it"
[ $miss -eq 0 ] || { echo "setup: install the $miss missing tool(s) above, then run this again"; exit 1; }

echo "setup: game folder $M2_GAME"
python3 "$ROOT/tools/setup_images.py"

if [ $movies = 1 ]; then
    command -v ffmpeg >/dev/null || { echo "setup: --movies needs ffmpeg: brew install ffmpeg"; exit 1; }
    mkdir -p "$M2_MOVIES"; n=0
    while IFS= read -r -d '' b; do
        o=$M2_MOVIES/$(basename "${b%.*}" | tr '[:upper:]' '[:lower:]').bkm
        [ -s "$o" ] || { python3 "$ROOT/tools/audio/bink_pack.py" -f "$M2_MOVIES" "$b"; n=$((n + 1)); }
    done < <(find "$M2_GAME/" -iname '*.bik' -print0)
    echo "setup: $n movie(s) converted into $M2_MOVIES"
elif ! ls "$M2_MOVIES"/*.bkm >/dev/null 2>&1; then
    echo "setup: no converted movies in $M2_MOVIES: the game will skip its movies (tools/setup.sh --movies converts them)"
fi

echo
echo "setup: done. Next:"
echo "  tools/ship.sh play          # build, then serve on http://127.0.0.1:$M2_PORT/ (open it in Chrome or Safari)"
echo "  tools/ship.sh smoke play    # optional: a headless run of Chapter 2 with screenshots under $M2_RUNS"
