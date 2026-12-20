#!/usr/bin/env python3
"""A checker that cannot find a planted needle clears nothing: one planted finding per class, each must fail alone, and a
clean tree must pass. Run by tools/public/snapshot.sh before the real check. The needles are built at run time so this
file itself stays clean."""
import subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
J = ''.join
NEEDLES = {
    'path-home':   ('a.py', J(['x = "/Us', 'ers/', 'someone/project"'])),
    'path-volume': ('a.sh', J(['K=/Vol', 'umes/', 'DISK'])),
    'path-tmp':    ('a.md', J(['see /private', '/tmp/', 'tool-501/x'])),
    'net-lan':     ('a.c',  J(['// server at 192.', '168.', '7.21'])),
    'net-host':    ('a.md', J(['built on Someones-', 'Mac-mini', '.local'])),
    'secret-gh':   ('a.js', J(['const t = "gh', 'p_', 'A' * 36, '"'])),
    'secret-key':  ('a.txt', J(['-----BEGIN RSA ', 'PRIVATE KEY', '-----'])),
    'secret-kv':   ('a.toml', J(['account', '_id = "', '0123456789abcdef' * 2, '"'])),
    'mail':        ('a.md', J(['write to some.person', '@', 'mailhost.org'])),
    'word':        ('a.md', 'the planted-private-word is here'),
    'word-name':   ('planted-private-word.md', 'clean text'),
    'file-binary': ('a.c', 'int x;\0\0\0'),
    'file-type':   ('a.dll', 'MZ'),
    'file-dot':    ('.env', 'A=1'),
    'file-image':  ('shot.png', 'not really a png'),
}
bad = 0
with tempfile.TemporaryDirectory() as t:
    words = Path(t) / 'words.txt'
    words.write_text('planted-private-word\n')
    def run(name, files):
        d = Path(t) / name
        d.mkdir()
        for f, body in files.items():
            (d / f).write_bytes(body.encode() if isinstance(body, str) else body)
        return subprocess.run([sys.executable, str(HERE / 'opsec.py'), '--root', str(d), '--words', str(words)], capture_output=True, text=True).returncode
    if run('clean', {'ok.c': 'int main(void) { return 0; }\n', 'README.md': 'by Someone <1+someone@users.noreply.github.com>\n'}) != 0:
        print('selftest: a clean tree FAILED'); bad += 1
    for name, (f, body) in NEEDLES.items():
        if run(name, {'ok.c': 'int y;\n', f: body}) == 0:
            print(f'selftest: planted {name} was NOT found'); bad += 1
    if subprocess.run([sys.executable, str(HERE / 'opsec.py'), '--root', str(Path(t) / 'clean')], capture_output=True).returncode == 0:
        print('selftest: a run with no word list PASSED'); bad += 1
print(f'opsec selftest: {len(NEEDLES) + 2 - bad} of {len(NEEDLES) + 2} ok')
sys.exit(1 if bad else 0)
