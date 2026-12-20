# Sourced by the shell tools: sets every M2_* variable (tools/m2env.py: environment, then tools/local.env, then defaults).
_m2=$(python3 "$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)/m2env.py") || { echo "m2env: python3 tools/m2env.py failed" >&2; exit 1; }
eval "$_m2"; unset _m2
export M2_GAME M2_WORK M2_BUILDS M2_RUNS M2_SAVES M2_PE_DIR M2_PHYSX M2_MOVIES M2_PACK M2_LIFTERS M2_CARGO_TARGET M2_PORT \
       M2_SEED_REF M2_CHROME M2_TMP M2_SPARSEIMAGE M2_PRUNE
if [ -n "$M2_SPARSEIMAGE" ] && [ ! -d "$M2_WORK" ]; then   # a work folder kept on a disk image: attach it first
    hdiutil attach -quiet -nobrowse "$M2_SPARSEIMAGE" || { echo "m2env: cannot mount $M2_SPARSEIMAGE" >&2; exit 1; }
fi
[ -z "$M2_TMP" ] || { mkdir -p "$M2_TMP"; export TMPDIR=${TMPDIR:-$M2_TMP}; }
