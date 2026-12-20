#!/usr/bin/env python3
"""Extracts the resources of Mafia II SDS v19 archives (GUI textures as .dds, Scaleform movies, XML names) into a folder.
  python3 tools/site/gui_extract.py <file.sds>... -o <dir>
The output is game data: keep it out of git (the public site serves it from R2)."""
import argparse, re, struct, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import zlib


def payload(data):
    res_type_off, block_off, xml_off = struct.unpack_from('<3I', data, 16)
    pos, types = res_type_off + 4, {}
    for _ in range(struct.unpack_from('<I', data, res_type_off)[0]):
        tid, n = struct.unpack_from('<II', data, pos); pos += 8
        types[tid] = data[pos:pos + n].decode(); pos += n + 4
    out, b = bytearray(), block_off + 9
    while b < xml_off:
        size, comp = struct.unpack_from('<IB', data, b); b += 5
        if size == 0: break
        if comp == 1:
            hdr = struct.unpack_from('<I', data, b + 4)[0]
            out += zlib.decompress(data[b + hdr:b + size])
        else:
            out += data[b:b + size]
        b += size
    return types, bytes(out), data[xml_off:]


def main():
    ap = argparse.ArgumentParser(description=__doc__); ap.add_argument('sds', nargs='+', type=Path); ap.add_argument('-o', type=Path, required=True)
    a = ap.parse_args(); a.o.mkdir(parents=True, exist_ok=True)
    for f in a.sds:
        types, blob, xml = payload(f.read_bytes())
        names = re.findall(rb'<SourceDataDescription>([^<]+)</SourceDataDescription>', xml)
        dds = [m.start() for m in re.finditer(rb'DDS \x7c\x00\x00\x00', blob)]
        gfx = [m.start() for m in re.finditer(rb'(GFX|CFX|FWS|CWS)[\x06-\x0a]', blob)]
        print(f'{f.name}: types={list(types.values())} dds={len(dds)} gfx={len(gfx)} names={[n.decode()[:40] for n in names[:6]]}')
        for k, at in enumerate(dds):
            h, w = struct.unpack_from('<II', blob, at + 12)
            end = dds[k + 1] if k + 1 < len(dds) else len(blob)
            (a.o / f'{f.stem}_{k:03d}_{w}x{h}.dds').write_bytes(blob[at:end])
        for k, at in enumerate(gfx):
            n = struct.unpack_from('<I', blob, at + 4)[0]
            (a.o / f'{f.stem}_{k:03d}.gfx').write_bytes(blob[at:at + n])
        (a.o / f'{f.stem}.xml').write_bytes(xml)


if __name__ == '__main__':
    main()
