#!/usr/bin/env python3
"""Builds the page's loading screen from Mafia II's own data, as the game draws its Loading layout
(gui.sds /config/gui/ScreenLayouts/Loading, gui-main.sds savingIdicatorIntro):
  skyline.png   /maps/gui/background.dds (gui.sds)
  vignette.png  skin background_Vignette_black, gradient.png skin DialogGradiend_black_bottom (gui.sds Default.dds)
  disc.png      /maps/loading/LoadingScreen_Animated.dds: record (Ico01) under its overlay (Ico02), as the game stacks them
  loading.png   /maps/loading/LoadingScreen.dds ("Loading...")
  font.png/json CREAMPUF 40 glyphs from text_default.sds (fonttexture.dds + /config/gui/fonttexture), the layout's font
  quotes.json   TextDatabase 00_72_02_*: the game's own loading quotes (the testimony of the first game's lead)
  python3 tools/site/loading_assets.py <game dir> -o <out dir>
The output is game data: it goes to R2 ui/, never into git."""
import argparse, base64, json, re, struct, subprocess, sys, tempfile, zlib
from pathlib import Path
import numpy as np
sys.path.insert(0, str(Path(__file__).resolve().parent))
from gui_extract import payload

SEP = b'\x00\x04\x00\x00\x00\x00\x00\x00\x00'


def dds_rgba(dds: bytes) -> np.ndarray:
    h, w = struct.unpack_from('<II', dds, 12)
    with tempfile.NamedTemporaryFile(suffix='.dds') as f:
        f.write(dds); f.flush()
        raw = subprocess.run(['ffmpeg', '-loglevel', 'error', '-i', f.name, '-f', 'rawvideo', '-pix_fmt', 'rgba', '-'],
                             check=True, capture_output=True).stdout
    return np.frombuffer(raw, np.uint8)[:w * h * 4].reshape(h, w, 4).copy()


def write_png(path: Path, a: np.ndarray):
    h, w, c = a.shape
    raw = b''.join(b'\x00' + a[y].tobytes() for y in range(h))
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    ihdr = struct.pack('>IIBBBBB', w, h, 8, {1: 0, 2: 4, 3: 2, 4: 6}[c], 0, 0, 0)
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def sds_textures(path: Path) -> tuple[dict, bytes]:
    """name -> DDS bytes (Texture resources pair with the DDS blobs in order), plus the raw blob."""
    _, blob, xml = payload(path.read_bytes())
    names = [n.decode() for t, n in re.findall(rb'<TypeName>([^<]+)</TypeName>\s*<SourceDataDescription>([^<]+)<', xml) if t == b'Texture']
    at = [m.start() for m in re.finditer(rb'DDS \x7c\x00\x00\x00', blob)]
    assert len(at) == len(names), (path, len(at), len(names))
    return {n.lower(): blob[s:(at[k + 1] if k + 1 < len(at) else len(blob))] for k, (n, s) in enumerate(zip(names, at))}, blob


def skin_rect(blob: bytes, skin: bytes, atlas: np.ndarray) -> np.ndarray:
    """A skin's part of the GUI atlas: its definition holds 'size u v' and the normal uvMapping 'u v' (top left)."""
    m = re.search(rb'skin\x00\x04\x00{7}' + skin + rb'\x00', blob)
    seg = blob[m.end():m.end() + 900]
    size = [float(v) for v in re.search(rb'size[^ ]* ([0-9.]+) ([0-9.]+)', seg).groups()]
    uv = [float(v) for v in re.search(rb'normal\x00.{0,40}?used\x00.{0,40}?true[^ ]* ([0-9.]+) ([0-9.]+)', seg, re.S).groups()]
    h, w = atlas.shape[:2]
    x0, y0 = round(uv[0] * w), round(uv[1] * h)
    return atlas[y0:y0 + round(size[1] * h), x0:x0 + round(size[0] * w)]


def over(top: np.ndarray, bottom: np.ndarray) -> np.ndarray:
    t, b = top.astype(np.float32) / 255, bottom.astype(np.float32) / 255
    a = t[..., 3:] + b[..., 3:] * (1 - t[..., 3:])
    rgb = (t[..., :3] * t[..., 3:] + b[..., :3] * b[..., 3:] * (1 - t[..., 3:])) / np.maximum(a, 1e-6)
    return (np.concatenate([rgb, a], -1) * 255 + 0.5).astype(np.uint8)


def font(text_sds: Path, out: Path, key='33554432', size='40'):
    tex, blob = sds_textures(text_sds)
    atlas = dds_rgba(tex['fonttexture.dds'])[..., 1]          # coverage lives in green
    i = blob.find(b'/config/gui/fonttexture') + len(b'/config/gui/fonttexture')
    toks = [t.decode('latin1') for t in blob[i:].split(SEP)]
    glyphs, cur = [], None
    for k in range(len(toks) - 1):
        if toks[k] == 'CharDescription': cur = {}; glyphs.append(cur)
        elif cur is not None and toks[k][:1].isupper(): cur.setdefault(toks[k], toks[k + 1])
    gs = [g for g in glyphs if g.get('FontKey') == key and g.get('FontSize') == size]
    unit = int(size) * 0.8    # metrics are in units of 0.8 x FontSize pixels (checked: 40 -> 32 px, text renders as the game's)
    cells, x, y, row = {}, 1, 1, 0
    W = 512
    for g in sorted(gs, key=lambda g: -float(g['CharHeight'])):
        w, h = int(np.ceil(float(g['CharWidth']) * unit)) + 1, int(np.ceil(float(g['CharHeight']) * unit)) + 1
        if x + w + 1 > W: x, y, row = 1, y + row + 1, 0
        cells[g['KeyCode']] = (x, y, w, h, g); x += w + 1; row = max(row, h)
    H = y + row + 1
    sheet = np.zeros((H, W, 2), np.uint8); sheet[..., 0] = 255
    meta = {'size': int(size), 'unit': unit, 'ascender': float(gs[0]['FontAscender']) * unit,
            'descender': float(gs[0]['FontDescender']) * unit, 'glyphs': {}}
    for code, (x, y, w, h, g) in cells.items():
        sx, sy = int(g['XLeftTopPixel']), int(g['YLeftTopPixel'])
        sheet[y:y + h, x:x + w, 1] = atlas[sy:sy + h, sx:sx + w]
        meta['glyphs'][code] = [x, y, w, h, round(float(g['CharBearingX']) * unit, 2), round(float(g['CharBearingY']) * unit, 2),
                                round(float(g['CharAdvanceX']) * unit, 2)]
    write_png(out / 'font.png', sheet)
    (out / 'font.json').write_text(json.dumps(meta, separators=(',', ':')))
    db = blob[blob.find(b'00_72_02_0001:'):]
    lines = dict(re.findall(rb'(00_72_02_\d{4}):([^\r\n\x00]*)', db[:20000]))
    quotes = [lines[k].decode('utf-8').strip() for k in sorted(lines) if k != b'00_72_02_0001' and lines[k].strip()]
    (out / 'quotes.json').write_text(json.dumps({'sign': lines[b'00_72_02_0001'].decode('utf-8'), 'quotes': quotes}, ensure_ascii=False, indent=0))
    return len(gs), len(quotes)


def main():
    ap = argparse.ArgumentParser(description=__doc__); ap.add_argument('game', type=Path); ap.add_argument('-o', type=Path, required=True)
    a = ap.parse_args(); a.o.mkdir(parents=True, exist_ok=True)
    tex, blob = sds_textures(a.game / 'pc/sds/gui/gui.sds')
    write_png(a.o / 'skyline.png', dds_rgba(tex['background.dds'])[..., :3])
    skin = dds_rgba(tex['default.dds'])
    write_png(a.o / 'vignette.png', skin_rect(blob, b'background_Vignette_black', skin))
    write_png(a.o / 'gradient.png', skin_rect(blob, b'DialogGradiend_black_bottom', skin))
    anim = dds_rgba((a.game / 'edit/maps/loading/LoadingScreen_Animated.dds').read_bytes())
    h, w = anim.shape[:2]
    uv = lambda x1, y1, x2, y2: anim[round(y1 * h):round(y2 * h), round(x1 * w):round(x2 * w)]
    write_png(a.o / 'disc.png', over(uv(0.008, 0.004, 0.984, 0.492), uv(0.008, 0.496, 0.984, 0.984)))
    write_png(a.o / 'loading.png', dds_rgba((a.game / 'edit/maps/loading/LoadingScreen.dds').read_bytes()))
    n, q = font(a.game / 'pc/sds_en/text/text_default.sds', a.o)
    print(f'{a.o}: skyline vignette gradient disc loading font({n} glyphs) quotes({q})')


if __name__ == '__main__':
    main()
