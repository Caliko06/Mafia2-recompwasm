#!/usr/bin/env python3
"""Fail-closed check of a tree that is about to become public. Exit 0 only when every FAIL class is empty.

  python3 tools/public/opsec.py --root <dir> [--words <file>] [--strict]

FAIL classes
  path     home folders, mounted volumes, Windows profile folders, temp folders that carry a user or session name
  net      private and tailnet addresses, .local host names
  secret   provider key shapes, private keys, bearer/authorization values, 32+ hex or 40+ base64 next to a secret word
  mail     any e-mail address that is not a no-reply address
  word     a word of the private list (--words; one per line, '#' comments, '!text' = allowed on purpose)
  file     anything that is not source or text: binaries, game data, archives, media, dotfiles, files over 1 MB,
           symlinks; images are allowed only under the folders in IMAGE_OK and only without metadata
  git      (when --root is a git checkout) more than one GitHub account, or an author that is not a no-reply identity
WARN classes (--strict makes them fail): internal jargon that tells nothing about a person but reads as a private note.
The scan reads every file as bytes: a file it cannot decode is a `file` failure, never a skipped file.
"""
import argparse, os, re, shutil, subprocess, sys
from pathlib import Path

TEXT_EXT = {'.c', '.h', '.inc', '.js', '.mjs', '.py', '.sh', '.rs', '.toml', '.md', '.txt', '.tsv', '.json', '.html', '.css', '.lock', '.req',
            '.wgsl', '.s', '.asm', '.yml', '.yaml', '.cfg', '.ld', '.def', '.csv', '.lua', '.env.example', '.webmanifest'}
TEXT_NAMES = {'LICENSE', 'Makefile', '.gitignore', '.gitattributes', 'README', 'CONTRIBUTING'}
IMAGE_OK = ('docs/img/',)
IMAGE_EXT = {'.png', '.jpg', '.jpeg', '.webp', '.svg'}
MAX_BYTES = 1 << 20
BIG_OK = ()          # paths allowed over MAX_BYTES, each one named here on purpose

RULES = [
    ('path', re.compile(r"/Users/[A-Za-z0-9._-]+|/home/[a-z][a-z0-9._-]*|/Volumes/[A-Za-z0-9._-]+|[A-Za-z]:\\\\?Users\\\\?[A-Za-z0-9._-]+"
                        r"|/private/tmp/[a-z]+-\d+|/var/folders/[a-z0-9_]{2}/")),
    ('net', re.compile(r"(?<![0-9.])(?:10\.\d{1,3}|192\.168|172\.(?:1[6-9]|2\d|3[01])|100\.(?:6[4-9]|[7-9]\d|1[01]\d|12[0-7]))\.\d{1,3}\.\d{1,3}(?![0-9.])"
                       r"|\b[A-Za-z0-9-]+s?-(?:Mac|MacBook|iMac|PC|Laptop)[A-Za-z0-9-]*\.local\b|\b[A-Za-z0-9-]+\.(?:lan|internal|ts\.net)\b(?!\?\.)")),
    ('secret', re.compile(r"gh[pousr]_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|AKIA[0-9A-Z]{16}|ASIA[0-9A-Z]{16}|sk-[A-Za-z0-9_-]{20,}|xox[abprs]-[A-Za-z0-9-]{10,}"
                          r"|AIza[0-9A-Za-z_-]{30,}|-----BEGIN [A-Z ]*PRIVATE KEY|(?i:bearer)\s+[A-Za-z0-9._~+/-]{20,}"
                          r"|(?i:(?:api[_-]?key|secret|token|passwd|password|account[_-]?id|client[_-]?secret)\s*[\"']?\s*[:=]\s*[\"']?)(?:[0-9a-f]{32,}|[A-Za-z0-9+/_-]{40,})")),
    ('mail', re.compile(r"[A-Za-z0-9._%+-]+@(?!users\.noreply\.github\.com|noreply\.|example\.)[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)*\.[A-Za-z]{2,}")),
]
# an '@' that is code, not mail: decorators, npm scopes, WGSL attributes, printf-like text
MAIL_NOT = re.compile(r"@(?:group|binding|location|builtin|vertex|fragment|compute|size|align|interpolate|param|returns?|type|types|media|import|keyframes|font-face)\b")
MAIL_OK = re.compile(r"noreply@anthropic\.com")
WARN = [
    ('note', re.compile(r"\bOWNER\b")),
    ('note', re.compile(r"\b(?:chrome-bot|claude-acc|t3-code|T3 Code|worktrees?/RE-|the Air\b|on the mini\b|\bmini,|Mac mini M4|Air M5)")),
]


def files(root):
    if (root / '.git').exists():
        out = subprocess.run(['git', '-C', str(root), 'ls-files', '-z'], capture_output=True, check=True).stdout.split(b'\0')
        return sorted(Path(os.fsdecode(p)) for p in out if p)
    return sorted(p.relative_to(root) for p in root.rglob('*') if p.is_file() or p.is_symlink())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', type=Path, required=True)
    ap.add_argument('--words', type=Path)
    ap.add_argument('--strict', action='store_true')
    a = ap.parse_args()
    root, fails, warns = a.root.resolve(), [], []
    block, allow = [], []
    if a.words and a.words.exists():
        for w in a.words.read_text().splitlines():
            w = w.strip()
            if w and not w.startswith('#'):
                (allow if w.startswith('!') else block).append(w.lstrip('!'))
    else:
        fails.append(('word', str(a.words or '--words'), 0, 'no private word list: names, user names and hosts are NOT checked'))
    # Reviewed exceptions, each one a line `class<TAB>path<TAB>text` in tools/public/opsec-allow.tsv: that text, in that file, is
    # not a finding of that class (an emulated LAN address, a generic probe address, one large table the build reads).
    okf = Path(__file__).with_name('opsec-allow.tsv')
    ok = [tuple(l.split('\t')) for l in okf.read_text().splitlines() if l and not l.startswith('#')] if okf.exists() else []
    allowed = lambda cls, s, text: any(c == cls and f == s and t in text for c, f, t in ok)
    word_re = re.compile('|'.join(re.escape(w) for w in sorted(block, key=len, reverse=True)), re.I) if block else None
    names = files(root)
    for rel in names:
        p = root / rel
        s = str(rel)
        if p.is_symlink():
            fails.append(('file', s, 0, 'symlink')); continue
        ext = ''.join(rel.suffixes[-2:]) if rel.name.endswith('.env.example') else rel.suffix.lower()
        size = p.stat().st_size
        is_img = ext in IMAGE_EXT
        if rel.name.startswith('.') and rel.name not in TEXT_NAMES:
            fails.append(('file', s, 0, 'dotfile'))
        if is_img:
            if not s.startswith(IMAGE_OK):
                fails.append(('file', s, 0, 'image outside ' + ', '.join(IMAGE_OK)))
            elif ext != '.svg':
                if not shutil.which('exiftool'):
                    fails.append(('file', s, 0, 'exiftool missing: image metadata not checked'))
                else:
                    meta = subprocess.run(['exiftool', '-a', '-G1', '-s', str(p)], capture_output=True, text=True).stdout
                    bad = [l for l in meta.splitlines() if re.match(r"\[(?:IFD0|ExifIFD|GPS|XMP[^\]]*|IPTC|MakerNotes|Photoshop|ICC_Profile|PNG)\]\s+(?!ImageWidth|ImageHeight|BitDepth|ColorType|Compression|Filter|Interlace|SRGBRendering|Gamma|PixelsPerUnit|PixelUnits)", l)]
                    if bad:
                        fails.append(('file', s, 0, 'image metadata: ' + bad[0][:80]))
            if ext != '.svg':
                continue
        elif ext not in TEXT_EXT and rel.name not in TEXT_NAMES:
            fails.append(('file', s, 0, f'type {ext or "(none)"} is not on the text list')); continue
        if size > MAX_BYTES and s not in BIG_OK:
            fails.append(('file', s, 0, f'{size} bytes, over {MAX_BYTES}'))
        raw = p.read_bytes()
        if b'\0' in raw[:8192]:
            fails.append(('file', s, 0, 'binary content')); continue
        try:
            text = raw.decode('utf-8')
        except UnicodeDecodeError:
            fails.append(('file', s, 0, 'not UTF-8: cannot be read, so it cannot be cleared')); continue
        if word_re and word_re.search(s):
            fails.append(('word', s, 0, 'private word in the file name'))
        for n, line in enumerate(text.split('\n'), 1):
            for cls, rx in RULES:
                m = rx.search(line)
                if not m:
                    continue
                if cls == 'mail' and (MAIL_OK.fullmatch(m.group(0)) or MAIL_NOT.search(line[m.start():]) or '://' in line[max(0, m.start() - 8):m.start()]):
                    rest = MAIL_OK.sub('', line)
                    m = next((x for x in rx.finditer(rest) if not MAIL_NOT.search(rest[x.start():])), None)
                    if not m:
                        continue
                fails.append((cls, s, n, line.strip()[:110]))
            if word_re:
                rest = line
                for w in allow:
                    rest = re.sub(re.escape(w), ' ', rest, flags=re.I)
                if word_re.search(rest):
                    fails.append(('word', s, n, '(line holds a word of the private list)'))   # never echo the word
            for cls, rx in WARN:
                if rx.search(line):
                    warns.append((cls, s, n, line.strip()[:110]))
    if (root / '.git').exists():
        who = set(subprocess.run(['git', '-C', str(root), 'log', '--all', '--format=%an <%ae>%n%cn <%ce>'], capture_output=True, text=True).stdout.split('\n')) - {''}
        # GitHub gives one account two no-reply addresses, `login@` and `number+login@`: the same person.
        people = {re.sub(r'<\d+\+', '<', w) for w in who}
        if len(people) > 1:
            fails.append(('git', '.git', 0, f'{len(people)} identities in history'))
        for w in who:
            if 'noreply' not in w:
                fails.append(('git', '.git', 0, 'an identity in history is not a no-reply address'))
            if word_re and word_re.search(w):
                fails.append(('git', '.git', 0, 'an identity in history holds a private word'))
        msgs = subprocess.run(['git', '-C', str(root), 'log', '--all', '--format=%B'], capture_output=True, text=True).stdout
        for cls, rx in RULES:
            if rx.search(msgs):
                fails.append(('git', '.git', 0, f'a commit message matches the {cls} rule'))
        if word_re and word_re.search(msgs):
            fails.append(('git', '.git', 0, 'a commit message holds a private word'))
    fails = [f for f in fails if not allowed(f[0], f[1], f[3])]
    by = {}
    for cls, s, n, t in fails:
        by.setdefault(cls, []).append(f'  FAIL {cls:6} {s}:{n}: {t}')
    for cls in by:
        print('\n'.join(by[cls][:25]) + (f'\n  ... {len(by[cls]) - 25} more {cls}' if len(by[cls]) > 25 else ''))
    wfiles = sorted({s for _, s, _, _ in warns})
    if warns:
        print(f'  WARN note: {len(warns)} internal-note lines in {len(wfiles)} files' + (': ' + ', '.join(wfiles[:8]) if wfiles else ''))
    bad = bool(fails) or (a.strict and bool(warns))
    print(f"opsec: {len(names)} files, {len(block)} private words, " + ', '.join(f'{k} {len(v)}' for k, v in by.items()) + ('' if by else 'no failures')
          + f", warn {len(warns)} -> {'FAIL' if bad else 'PASS'}")
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
