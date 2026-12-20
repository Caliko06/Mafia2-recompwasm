#!/bin/bash
# Play on another computer on this network:  tools/share.sh            (the build the play server is running)
#                                            tools/share.sh <name|build dir>
# Prints the address to open there. The first visit shows a certificate warning (the certificate is this machine's own,
# made in ~/.mafia2-share): choose Advanced, then Proceed (Safari: Show Details, visit this website). Needed once.
# LAN only while this runs; Ctrl+C stops it. Saves stay in that browser. PORT=8843, WEB=<web dir> override.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/m2env.sh"   # where this machine keeps the game and the builds (tools/m2env.py)
BUILDS=${BUILDS:-$M2_BUILDS}
PORT=${PORT:-8843}
GAME=${GAME:-$M2_GAME}
SPL=${1:-}
if [ -z "$SPL" ]; then
    pid=$(lsof -t -iTCP:"$M2_PORT" -sTCP:LISTEN 2>/dev/null | head -1 || true)
    [ -z "$pid" ] || SPL=$(ps -o command= -p "$pid" | sed -n 's/.*--build \([^ ]*\).*/\1/p')
    [ -n "$SPL" ] || { echo "share: no play server on $M2_PORT; name a build: tools/share.sh <name>"; exit 1; }
fi
[ -d "$SPL" ] || SPL=$BUILDS/${SPL}_split
[ -f "$SPL/wasm/mafia2.wasm" ] || { echo "share: no build at $SPL"; exit 1; }
WEB=${WEB:-$SPL/web}; [ -d "$WEB" ] || WEB=$ROOT/web
args=(--https --bind 0.0.0.0 --port "$PORT" --build "$SPL" --web-dir "$WEB" --dir "$GAME" --save-dir "$HOME/.mafia2-share/saves")
for p in "physx-dir:$M2_PHYSX" "movies-dir:$M2_MOVIES" "snap-dir:$HOME/.mafia2-share/snap"; do
    d=${p#*:}; [ "${p%%:*}" != snap-dir ] || mkdir -p "$d"; [ ! -d "$d" ] || args+=("--${p%%:*}" "$d")
done
host=$(hostname -s); ip=$(ipconfig getifaddr en0 2>/dev/null || ipconfig getifaddr en1 2>/dev/null || true)
echo "share: on the other computer open   https://${host}.local:$PORT/${ip:+   or   https://$ip:$PORT/}"
exec python3 "$ROOT/tools/serve_demo.py" "${args[@]}"
