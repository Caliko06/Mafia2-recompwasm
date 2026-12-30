#!/bin/bash
# The whole loop in one command: build -> smoke -> deploy. Run tools/setup.sh once first.
#   tools/ship.sh play   [name]                 build (only when there is no build of this commit) and serve it: prints
#                                               the address to open. name defaults to "play".
#   tools/ship.sh build  <name>                 GOG full direct-wasm build + split + frozen web/ copy -> $BUILDS/<name>_split
#                                               (fails if tools/recomp/x87gate.py finds a new x87 contract mismatch)
#                                               RN_MOBILE_MEM=704: DS6 phone build, 704 MiB guest + 384 MiB host = 1,088 MiB (--mobile-mem)
#   tools/ship.sh small  <name>                 add the 1,088 MiB DS6 engine (704+384 MiB; phones, 4 GB computers) to that build as wasm/small/;
#                                               (override window with RN_MOBILE_MEM=<MiB>); refuses when the checkout is not the build's commit
#   tools/ship.sh smoke  <name> [fast_test args] free port + per-host game lock; default: Chapter 2, 75 s, shot every 25 s
#                                               (with args: URL query from QS, default ?chapter=2; QS= for the menu;
#                                                TAG=x keeps runs/<name>_smoke_x apart; prints frame pacing p95/max;
#                                                PROFILE=<dir> reuses one Chrome profile on fixed port 8836, so OPFS saves
#                                                and settings survive between smokes: new-profile vs returning-player tests)
#   tools/ship.sh deploy <name>                 restart the play server on <name>_split; fails unless served wasm md5 == build
#   tools/ship.sh all    <name>                 build, smoke, deploy (stops at the first failure)
#   tools/ship.sh ab     <nameA> <nameB|=> [fast_test args]   N (default 2) interleaved smokes per arm, then the
#                                               re-rsi ab verdict (SEPARATED / NOT PROVEN / INVALID) on METRIC
#                                               (default result.json:avg_fps). '=' = same build, QS_A vs QS_B.
# The play port never changes (browser saves are per origin). Where things live on this machine: the M2_* variables of
# tools/m2env.py (environment, then the untracked tools/local.env, then defaults under build/). BUILDS, RUNS, GAME,
# SAVES, PORT, REF and X2W in the environment still override them for one call.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/m2env.sh"
A=$M2_WORK   # keep it on APFS: exFAT gives every small file 256 KB (2,000 files of 5 KB: 523 MB there, 16 MB on APFS)
BUILDS=${BUILDS:-$M2_BUILDS}
RUNS=${RUNS:-$M2_RUNS}
X=${X2W:-}                                         # default: the lifter built from THIS checkout (lifter_bin)
SEED=${REF:+$REF/wasm}; SEED=${SEED:-$M2_SEED_REF}   # optional pipe_seed*.json for the split loader
GAME=${GAME:-$M2_GAME}
SAVES=${SAVES:-$M2_SAVES}
PORT=${PORT:-$M2_PORT}
LOCK=/tmp/mafia_chrome_$(hostname -s).lock
mkdir -p "$A" "$BUILDS" "$RUNS"

cmd=${1:-}; name=${2:-}
[ "$cmd" != play ] || name=${name:-play}
[ -n "$cmd" ] && [ -n "$name" ] || { sed -n '2,11p' "$0"; exit 2; }
MONO=$A/mono/$name SPL=$BUILDS/${name}_split
shift; [ $# -eq 0 ] || shift

# What tools/serve_demo.py serves: the game folder, and each optional input only when it is there.
serve_args() {
    [ -f "$GAME/pc/mafia2.exe" ] || { echo "ship: no game at $GAME: run tools/setup.sh <your GOG Mafia II folder>"; exit 1; }
    SERVE=(--dir "$GAME")
    if [ -d "$M2_PHYSX/Engine" ]; then SERVE+=(--physx-dir "$M2_PHYSX")
    else echo "ship: no PhysX runtime at $M2_PHYSX (run tools/setup.sh): the game will stop when it loads physics"; fi
    if ls "$M2_MOVIES"/*.bkm >/dev/null 2>&1; then SERVE+=(--movies-dir "$M2_MOVIES")
    else NOMOVIES=1; echo "ship: no movies in $M2_MOVIES: serving without them (tools/setup.sh --movies converts them)"; fi
    local pack; pack=$(cd "$ROOT" && python3 tools/boot_pack.py --ensure) || pack=
    [ -z "$pack" ] || SERVE+=(--pack "$pack")
}

wait_port() { python3 -c "import socket,sys,time
for i in range(80):
    try: socket.create_connection(('127.0.0.1',$1),0.3).close(); sys.exit(0)
    except OSError: time.sleep(0.25)
sys.exit(1)"; }
lock_note() {   # who holds the game lock (runs queue silently behind it otherwise)
    local h; h=$(lsof -t "$LOCK" 2>/dev/null | head -3 | xargs -I{} ps -o pid=,etime=,command= -p {} 2>/dev/null | cut -c1-140 || true)
    [ -z "$h" ] || { echo "ship: game lock held, waiting behind:"; echo "$h"; }
}

# The x2w_rs binary must match this checkout's lifter source: lanes used to build into one shared cargo target and
# silently ship each other's lifters. Key the binary by the git tree of tools/recomp/x2w_rs (+ uncommitted diff).
lifter_bin() {
    cd "$ROOT"
    local key; key=$(git rev-parse HEAD:tools/recomp/x2w_rs)
    git diff --quiet HEAD -- tools/recomp/x2w_rs || key=$key-dirty-$(git diff HEAD -- tools/recomp/x2w_rs | md5 -q)
    X=$M2_LIFTERS/$key/x2w_rs
    [ -x "$X" ] && return
    command -v cargo >/dev/null || { echo "ship: cargo is missing (run tools/setup.sh)"; exit 1; }
    CARGO_TARGET_DIR=$M2_CARGO_TARGET cargo build --release -q \
        --manifest-path tools/recomp/x2w_rs/Cargo.toml > "$BUILDS/cargo_$key.log" 2>&1 || { tail -20 "$BUILDS/cargo_$key.log"; exit 1; }
    mkdir -p "${X%/*}"; cp "$M2_CARGO_TARGET/release/x2w_rs" "$X.tmp" && mv "$X.tmp" "$X"
    echo "ship: lifter $key built"
}

build() {
    [ -f "$M2_PE_DIR/mafia2.exe" ] || { echo "ship: no program images in $M2_PE_DIR: run tools/setup.sh <your GOG Mafia II folder>"; exit 1; }
    [ -n "$X" ] || lifter_bin
    cd "$ROOT"; local t0=$SECONDS gate
    mkdir -p "$A/mono" "$A/obj_cache"
    if ! command -v re-rsi >/dev/null; then
        echo "ship: x87 contract gate skipped (it needs the re-rsi tool, not installed here)"; true &
    else X2W="$X" python3 tools/recomp/x87gate.py --cache "$A/x87gate" > "$MONO.x87gate.log" 2>&1 & fi; gate=$!
    # Over 2 GB, first the old lifter outputs go (170 MB each, 5 s to redo), so the compiled C (13 s and more) survives.
    # A build from an empty cache gives the same bytes, so what is still overgrown is dropped, not curated.
    [ "$(du -sm "$A/obj_cache" | cut -f1)" -lt 2000 ] || { ls -dt "$A/obj_cache"/x2w/* 2>/dev/null || true; } | tail -n +4 | tr '\n' '\0' | xargs -0 rm -rf
    [ "$(du -sm "$A/obj_cache" | cut -f1)" -lt 2000 ] || rm -rf "$A/obj_cache"/*
    python3 tools/recomp/build_wasm.py --mode full --direct-wasm --superopt --fast-nan --branch-hints --fold --compact-mem ${RN_MOBILE_MEM:+--mobile-mem $RN_MOBILE_MEM} \
        --names --split-loader --out-dir "$MONO" --pe-dir "$M2_PE_DIR" \
        --obj-cache "$A/obj_cache" --link-cache "$A/link_cache" --x2w-bin "$X" > "$MONO.log" 2>&1 || { tail -20 "$MONO.log"; exit 1; }
    rm -rf "$SPL"; mkdir -p "$SPL/wasm"
    cp -R "$MONO/img" "$SPL/img"
    cp "$MONO/wasm/mafia2.js" "$MONO/wasm/images.json" "$MONO/wasm/mafia2.wasm" "$SPL/wasm/"
    if ls "$SEED"/pipe_seed*.json >/dev/null 2>&1; then cp "$SEED"/pipe_seed*.json "$SPL/wasm/"
    else echo "ship: no pipe seed (M2_SEED_REF unset): the page compiles its GPU pipelines as it meets them"; fi
    # serve_demo.py sends this one: the plain 110 MB do not fit Chrome's HTTP cache, and without a cached response it throws
    # away the optimized code it stored on the last visit. mafia2.cc serves Brotli.
    local z; z=$A/link_cache/$(cat "$MONO/wasm/mafia2.link.sha256")/mafia2.wasm.zst
    { [ -s "$z" ] || { zstd -q -f -T0 -9 "$MONO/wasm/mafia2.wasm" -o "$z.$$" && mv "$z.$$" "$z"; }; } 2>/dev/null && cp "$z" "$SPL/wasm/" ||
        zstd -q -f -T0 -9 "$SPL/wasm/mafia2.wasm"     # the cache entry was pruned by another build
    wait $gate || { cat "$MONO.x87gate.log"; echo "ship: x87 contract gate failed (lifter miscompile class)"; exit 1; }
    [ -s web/epoch_writer.wasm ] || bash tools/epoch/build.sh >/dev/null
    cp -R web "$SPL/web"                          # frozen: later web/ edits never change a shipped build
    # /ui/* loading screen art from the game's own files, as the publisher builds it (0.5 s)
    python3 tools/site/loading_assets.py "$GAME" -o "$SPL/web/ui" >/dev/null 2>"$MONO.ui.log" ||
        echo "ship: loading-screen art not built (needs ffmpeg and numpy, see tools/setup.sh): $(tail -1 "$MONO.ui.log" | cut -c1-120)"
    echo "$(git rev-parse --short HEAD)$(git diff --quiet HEAD -- host web tools census || echo '+dirty')" > "$SPL/COMMIT"
    echo "ship: built $SPL from $(cat "$SPL/COMMIT") in $((SECONDS - t0)) s; $(tail -1 "$MONO.log" | cut -c1-120)"
    rm -rf "$MONO" "$MONO.ui.log"                 # the split is the build; the monolith is 150 MB of scratch
}

small() {   # the same commit with the DS6 704+384 = 1,088 MiB window (or RN_MOBILE_MEM override); web/boot.js picks the engine before it downloads one
    [ -f "$SPL/wasm/mafia2.wasm" ] || { echo "ship: no build at $SPL"; exit 1; }
    local full=$SPL want mm=${RN_MOBILE_MEM:-704}; want=$(cat "$SPL/COMMIT")
    (MONO=$A/mono/${name}-small SPL=$BUILDS/${name}-small_split name=${name}-small RN_MOBILE_MEM=$mm
     [ -f "$SPL/wasm/mafia2.wasm" ] || build     # RN_MOBILE_MEM=704 air build <name>-small leaves it here
     [ "$(cat "$SPL/COMMIT")" = "$want" ] || { echo "ship: $full is $want, this checkout is $(cat "$SPL/COMMIT")"; exit 1; }
     mkdir -p "$full/wasm/small"; cp "$SPL"/wasm/mafia2.js "$SPL"/wasm/mafia2.wasm "$SPL"/wasm/mafia2.wasm.zst "$full/wasm/small/"
     rm -rf "$SPL") || exit 1
    echo "ship: $full/wasm/small (${mm}+384 = $((mm + 384)) MiB) ready"
}

smoke() {
    [ -f "$SPL/wasm/mafia2.wasm" ] || { echo "ship: no build at $SPL"; exit 1; }
    local out=$RUNS/${name}_smoke${TAG:+_$TAG} p sp rc=0
    rm -rf "$out" "$out.save"; mkdir -p "$out.save"
    serve_args
    p=$(python3 -c "import socket; s=socket.socket(); s.bind(('127.0.0.1',0)); print(s.getsockname()[1]); s.close()")
    [ -z "${PROFILE:-}" ] || { p=8836; set -- "$@" --profile "$PROFILE"; }   # OPFS is per origin: same port, same saves
    cd "$ROOT"
    python3 tools/serve_demo.py --port "$p" --build "$SPL" --web-dir "$SPL/web" --save-dir "$out.save" "${SERVE[@]}" \
        > "$out.server.log" 2>&1 & sp=$!
    trap 'kill $sp 2>/dev/null || true' RETURN
    wait_port "$p" || { echo "ship: server on $p did not start"; tail -5 "$out.server.log"; exit 1; }
    # Without its menu movie the title screen waits for a key: the test presses it.
    case "${NOMOVIES:-} $* " in "1 "*" --auto-enter "*|"1 "*" --chapter "*) ;; "1 "*) set -- "$@" --auto-enter;; esac
    # Without movies the chapter's intro film costs ~10 s of black screen (five 404 tries): run long enough to see play.
    case " $* " in *" --timeout "*) ;; *) [ "${NOMOVIES:-}" = 1 ] && set -- "$@" --timeout 110 --shot-every 35 || set -- "$@" --timeout 75;; esac
    case " $* " in *" --url "*) ;; *) set -- --url "http://127.0.0.1:$p/${QS-?chapter=2}" "$@";; esac
    case " $* " in *" --probe "*) ;; *) set -- "$@" --probe "$ROOT/tools/probes/pace.js";; esac   # frame pacing per shot
    case " $* " in *" --shot-every "*) ;; *) set -- "$@" --shot-every 25;; esac
    set -- "$@" --build "$SPL"                    # stamps provenance and fails if the server serves other bytes
    lock_note
    /usr/bin/lockf -k "$LOCK" node tools/fast_test.mjs --no-filelog --out "$out" "$@" > "$out.fast_test.log" 2>&1 || rc=$?
    grep FAST_TEST "$out.fast_test.log" | cut -c1-260 || true
    grep -o 'probe=.*' "$out/shots.log" 2>/dev/null | tail -1 | sed 's/^probe=/pace (last shot): /' || true
    grep -E "guest memory|STOP|RuntimeError" "$out/console.log" 2>/dev/null | head -4 | cut -c1-160 || true
    echo "ship: smoke $name -> $out (exit $rc)"; [ $rc -eq 0 ] && grep -q "status=ok" "$out.fast_test.log"
}

deploy() {
    [ -f "$SPL/wasm/mafia2.wasm" ] && [ -d "$SPL/web" ] || { echo "ship: no build+web at $SPL"; exit 1; }
    serve_args; mkdir -p "$SAVES"
    local old; old=$(lsof -t -iTCP:"$PORT" -sTCP:LISTEN 2>/dev/null || true)
    if [ -n "$old" ]; then
        ps -o command= -p "$old" | grep -q serve_demo.py || { echo "ship: port $PORT is not a serve_demo.py, refusing"; exit 1; }
        kill "$old"; python3 -c "import time; time.sleep(0.5)"
    fi
    cd "$ROOT"
    python3 - "$PORT" "$SPL" "$SAVES" "$BUILDS/serve_$PORT.log" "${SERVE[@]}" <<'EOF'
import subprocess, sys
port, spl, saves, log, *rest = sys.argv[1:]
p = subprocess.Popen(["python3", "tools/serve_demo.py", "--port", port, "--build", spl, "--web-dir", spl + "/web",
                      "--save-dir", saves, *rest], stdout=open(log, "a"), stderr=subprocess.STDOUT, start_new_session=True)
print(p.pid)
EOF
    wait_port "$PORT" || { echo "ship: server did not come up on $PORT"; exit 1; }
    local a b; a=$(curl -s "http://127.0.0.1:$PORT/out/mafia2.wasm" | md5 -q); b=$(md5 -q "$SPL/wasm/mafia2.wasm")
    [ "$a" = "$b" ] || { echo "ship: port $PORT serves $a, build is $b"; exit 1; }
    echo "ship: http://127.0.0.1:$PORT/ serves $name ($(cat "$SPL/COMMIT" 2>/dev/null || echo '?')), wasm md5 $a"
    # Builds reproduce from their commit, so of the ones M2_PRUNE names only the one served and the two before it stay.
    [ -n "$M2_PRUNE" ] || return 0
    # shellcheck disable=SC2086
    ls -dt "$BUILDS"/$M2_PRUNE | tail -n +4 | while read -r d; do
        printf '%s\t%s\n' "$(basename "$d")" "$(cat "$d/COMMIT" 2>/dev/null)" >> "$BUILDS/deleted.tsv"; rm -rf "$d"; done
}

ab() {   # never quote a single run: 2026-12-14 had >= 6 verdicts that were noise, the wrong build or the wrong profile
    local nb=${1:?usage: ship.sh ab <nameA> <nameB|=> [fast_test args]}; shift
    command -v re-rsi >/dev/null || { echo "ship: ab needs the re-rsi tool for its verdict (not installed here)"; exit 1; }
    [ "$nb" = "=" ] && nb=$name
    local qa=${QS_A-${QS-?chapter=2}} qb=${QS_B-${QS-?chapter=2}} n=${N:-2} i arm runs_a=() runs_b=() keys
    local sa sb; sa=$(shasum -a 256 "$BUILDS/${name}_split/wasm/mafia2.wasm" | cut -c1-64); sb=$(shasum -a 256 "$BUILDS/${nb}_split/wasm/mafia2.wasm" | cut -c1-64)
    [ "$sa" != "$sb" ] || [ "$qa" != "$qb" ] || { echo "ship: ab INVALID before running: same wasm bytes and same query in both arms"; exit 2; }
    local treat=build; [ "$sa" = "$sb" ] && treat=query
    keys=$(printf '%s\n%s\n' "$qa" "$qb" | { grep -oE 'RN_[A-Z0-9_]+' || true; } | sort -u | paste -sd'|' -)
    keys="${keys:+$keys|}gpu\.js: adapter"   # page knobs (?voCompact=0 ...) show up in the gpu.js mode line, not as RN_* env
    for i in $(seq 1 "$n"); do                          # A B A B: drift and thermal state hit both arms alike
        for arm in A B; do
            local nm=$name q=$qa; [ $arm = B ] && { nm=$nb; q=$qb; }
            ( name=$nm SPL=$BUILDS/${nm}_split; TAG=ab${arm}$i QS=$q smoke "$@" ) | grep -E "^FAST_TEST|^ship:" | cut -c1-200 || { echo "ship: ab run $arm$i failed"; exit 1; }
            local r=$RUNS/${nm}_smoke_ab${arm}$i
            [ $arm = A ] && runs_a+=("$r") || runs_b+=("$r")
            [ -z "$keys" ] || grep -hE "$keys" "$r/console.log" > "$r/applied.txt" 2>/dev/null || true
        done
    done
    local extra=(); [ $treat = query ] && extra=(--differs applied.txt --min-bytes 1)   # the game's own log must show the knob
    re-rsi ab --a "${runs_a[@]}" --b "${runs_b[@]}" --treatment $treat --metric "${METRIC:-result.json:avg_fps}" ${extra[@]+"${extra[@]}"}
}

case $cmd in
build) build ;; small) small ;; smoke) smoke "$@" ;; deploy) deploy ;; ab) ab "$@" ;;
all) build; smoke "$@"; deploy ;;
play)   # a build of this exact commit is reused; anything else is rebuilt
    want=$(cd "$ROOT" && echo "$(git rev-parse --short HEAD)$(git diff --quiet HEAD -- host web tools census || echo '+dirty')")
    [ -f "$SPL/wasm/mafia2.wasm" ] && [ "$(cat "$SPL/COMMIT" 2>/dev/null)" = "$want" ] && [ "${want%+dirty}" = "$want" ] || build
    deploy; echo "ship: open http://127.0.0.1:$PORT/ in Chrome or Safari; stop the server with: kill \$(lsof -t -iTCP:$PORT -sTCP:LISTEN)" ;;
*) sed -n '2,11p' "$0"; exit 2 ;;
esac
