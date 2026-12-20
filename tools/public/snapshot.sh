#!/bin/sh
# The public repository is one commit per snapshot of this one: only the paths of tools/public/manifest.txt, plus the
# public root files of tools/public/root/ (README.md, LICENSE, CONTRIBUTING.md, gitignore). The two histories never meet.
# Config in tools/local.env (untracked): PUB_DIR (a clone or empty folder for the public repo), PUB_AUTHOR ("Name <no-reply mail>"),
# PUB_WORDS (the private word list of tools/public/opsec.py; default private/opsec-words.txt of the main checkout).
#   tools/public/snapshot.sh             build the commit on branch `snapshot` in PUB_DIR and check it. Pushes nothing.
# Publishing is a separate, deliberate step by a person: review PUB_DIR, then push it yourself.
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
[ -f "$ROOT/tools/local.env" ] && . "$ROOT/tools/local.env"
: "${PUB_DIR:?set PUB_DIR in tools/local.env or the environment}" "${PUB_AUTHOR:?set PUB_AUTHOR (\"Name <id+name@users.noreply.github.com>\")}"
WORDS="${PUB_WORDS:-$(cd "$(git -C "$ROOT" rev-parse --git-common-dir)/.." && pwd)/private/opsec-words.txt}"
name="${PUB_AUTHOR% <*}"; email="${PUB_AUTHOR#*<}"; email="${email%>}"
case "$email" in *noreply*) ;; *) echo "snapshot: PUB_AUTHOR must be a no-reply address" >&2; exit 1;; esac
[ -z "$(git -C "$ROOT" status --porcelain --untracked-files=no | head -1)" ] || echo "snapshot: note: uncommitted changes are not in the snapshot (it is HEAD)" >&2

mkdir -p "$PUB_DIR"; cd "$PUB_DIR"
[ -d .git ] || git init -q
git checkout -q snapshot 2>/dev/null || git checkout -q --orphan snapshot
git rm -rq --cached . >/dev/null 2>&1 || true
find . -mindepth 1 -maxdepth 1 ! -name .git -exec rm -rf {} +
keep=$(grep -v '^[#!]' "$ROOT/tools/public/manifest.txt" | grep . | while read -r p; do [ -n "$(git -C "$ROOT" ls-files -- "$p" | head -1)" ] && printf '%s\n' "$p" || echo "snapshot: manifest path not in HEAD: $p" >&2; done)
# shellcheck disable=SC2086
git -C "$ROOT" archive HEAD -- $keep | tar -x -C "$PUB_DIR"
grep '^!' "$ROOT/tools/public/manifest.txt" | cut -c2- | while read -r p; do rm -rf "./$p"; done
for f in "$ROOT"/tools/public/root/*; do [ -e "$f" ] || continue; b=$(basename "$f"); [ "$b" = gitignore ] && b=.gitignore; cp "$f" "./$b"; done
rm -rf tools/public/root
find . -name .DS_Store -not -path './.git/*' -delete
git add -A
# Check BEFORE the commit: a tree that fails must never enter the history of the public repository.
python3 "$ROOT/tools/public/opsec_selftest.py"
python3 "$ROOT/tools/public/opsec.py" --root "$PUB_DIR" --words "$WORDS" ${OPSEC_STRICT:+--strict} || { echo "snapshot: not committed" >&2; exit 1; }
if command -v gitleaks >/dev/null 2>&1; then gitleaks dir --no-banner --redact -l warn . >/dev/null 2>"$PUB_DIR/.git/gitleaks.log" || { echo "snapshot: gitleaks found something, not committed: $PUB_DIR/.git/gitleaks.log" >&2; exit 1; }
else echo "snapshot: gitleaks not installed: second secret scan skipped, not committed" >&2; exit 1; fi
if git diff --cached --quiet 2>/dev/null && git rev-parse -q --verify HEAD >/dev/null; then
  echo "snapshot: nothing changed since the last snapshot"
else
  prev=$(git rev-parse -q --verify HEAD || true)
  GIT_AUTHOR_NAME="$name" GIT_AUTHOR_EMAIL="$email" GIT_COMMITTER_NAME="$name" GIT_COMMITTER_EMAIL="$email" \
    git commit -q -m "Snapshot of $(git -C "$ROOT" log -1 --format=%cs)"
  # Again with the commit in place: identity and message of every commit, and the history as gitleaks reads it.
  if ! { python3 "$ROOT/tools/public/opsec.py" --root "$PUB_DIR" --words "$WORDS" >/dev/null && gitleaks git --no-banner --redact -l warn . >/dev/null 2>>"$PUB_DIR/.git/gitleaks.log"; }; then
    if [ -n "$prev" ]; then git update-ref refs/heads/snapshot "$prev"; else git update-ref -d refs/heads/snapshot; fi
    echo "snapshot: the commit failed the check and was removed" >&2; exit 1
  fi
fi
echo "snapshot $(git rev-parse --short HEAD): $(git rev-list --count HEAD) commit(s), $(git ls-files | wc -l | tr -d ' ') files, opsec PASS, gitleaks PASS. Nothing was pushed."
