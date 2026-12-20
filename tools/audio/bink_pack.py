"""Pack Mafia II GOG .bik movies into BKM1 v3 (MPEG-1 video + multi-track MP2/PCM audio).

Supports all 24 GOG .bik files: silent (0 tracks), single-track boot/menu movies, and
8-track story/DLC cutscenes (track 0 = stereo music+SFX bed, tracks 4..10 = mono dialogue).
Default audio codec is MP2 (256 kbps stereo / 128 kbps mono, 44.1 kHz) with exact pre_skip=481
ISO Layer-II filterbank delay compensation (>0.999 normalized correlation, 0-sample A/V alignment,
and ~11x smaller memory/bandwidth than raw float32 PCM). Pass --pcm for uncompressed float32.
"""
import argparse
import os
import struct
import subprocess
from pathlib import Path

# Measured exact priming delay of ffmpeg MP2 encoder + pl_mpeg MP2 decoder (ISO/IEC 11172-3 Layer II):
MP2_PRE_SKIP = 481


def parse_bik_header(path: Path):
    with path.open('rb') as source:
        h = source.read(44)
        if len(h) < 44 or h[:3] != b'BIK':
            raise ValueError(f'Not a Bink file: {path}')
        frames, _, _, w, height, num, den, flags, num_tracks = struct.unpack_from('<9I', h, 8)
        tracks = []
        if num_tracks > 0:
            source.read(4 * num_tracks)  # max_mem per track
            rf = [struct.unpack('<HH', source.read(4)) for _ in range(num_tracks)]
            tids = struct.unpack(f'<{num_tracks}I', source.read(4 * num_tracks))
            for i in range(num_tracks):
                rate, aflags = rf[i]
                ch = 2 if (aflags & 0x2000) else 1
                tracks.append({'idx': i, 'id': tids[i], 'src_rate': rate, 'ch': ch, 'aflags': aflags})
    return frames, w, height, num, den, flags, tracks


def pack_movie(path: Path, out_dir: Path, use_pcm: bool, force: bool, video_q: int):
    frames, w, height, num, den, flags, tracks = parse_bik_header(path)
    ffmpeg = os.getenv('FFMPEG', 'ffmpeg')
    cmd = [ffmpeg, '-v', 'error', '-i', str(path)]
    # MPEG-1 can only signal a fixed set of frame rates; TV_Noise.bik runs at 15 fps. Up-sample such clips to 30 fps CFR
    # (frames duplicated, same wall-clock duration) and record the 30/1 count below. The host paces by the BKM1 num/den
    # (host/bink.c), so playback timing is preserved.
    legal_fps = (24000 / 1001, 24, 25, 30000 / 1001, 30, 50, 60000 / 1001, 60)
    rate = num / den if den else 0.0
    retime = not any(abs(rate - g) < 0.05 for g in legal_fps)
    out_num, out_den, out_frames = num, den, frames
    if retime:
        out_num, out_den = 30, 1
        out_frames = max(1, round(frames * out_num * den / (num * out_den))) if num and den else frames
    video = subprocess.check_output(
        cmd + ['-an', '-c:v', 'mpeg1video', '-q:v', str(video_q), '-g', '15', '-bf', '0', '-threads', '2']
        + (['-r', str(out_num)] if retime else ['-fps_mode', 'passthrough'])
        + ['-f', 'mpeg1video', '-']
    ) + b'\0\0\1\xb7'
    target_samples = (frames * den * 44100) // num
    track_blobs = []
    for tr in tracks:
        ch = tr['ch']
        if use_pcm:
            blob = subprocess.check_output(
                cmd + ['-vn', '-map', f"0:a:{tr['idx']}", '-ar', '44100', '-ac', str(ch), '-f', 'f32le', '-']
            )
            max_bytes = target_samples * ch * 4
            if len(blob) > max_bytes:
                blob = blob[:max_bytes]
            samples = len(blob) // (ch * 4)
            track_blobs.append((tr['id'], 2, 44100, ch, samples, 0, blob))
        else:
            bitrate = '256k' if ch == 2 else '128k'
            blob = subprocess.check_output(
                cmd + ['-vn', '-map', f"0:a:{tr['idx']}", '-ar', '44100', '-ac', str(ch),
                       '-c:a', 'mp2', '-b:a', bitrate, '-f', 'mp2', '-']
            )
            track_blobs.append((tr['id'], 1, 44100, ch, target_samples, MP2_PRE_SKIP, blob))

    # Layout: 64-byte BKM1 v3 header + (32 * N)-byte track table + MPEG-1 video + track audio blobs.
    tbl_off = 64
    tbl_len = 32 * len(track_blobs)
    v_off = tbl_off + tbl_len
    cursor = v_off + len(video)
    tbl_bytes = bytearray()
    for tid, codec, rate, ch, samples, pre_skip, blob in track_blobs:
        tbl_bytes += struct.pack('<8I', tid, codec, rate, ch, samples, pre_skip, cursor, len(blob))
        cursor += len(blob)

    max_samples = max((x[4] for x in track_blobs), default=0)
    max_ch = max((x[3] for x in track_blobs), default=0)
    header = struct.pack(
        '<4s15I', b'BKM1', 3, out_frames, w, height, out_num, out_den,
        44100 if track_blobs else 0, max_ch, max_samples,
        v_off, len(video), tbl_off, tbl_len, flags, len(track_blobs),
    )

    dst = out_dir / (path.stem.lower() + '.bkm')
    mode = 'wb' if force else 'xb'
    with dst.open(mode) as f:
        f.write(header)
        f.write(tbl_bytes)
        f.write(video)
        for item in track_blobs:
            f.write(item[6])
    audio_kb = sum(len(x[6]) for x in track_blobs) // 1024
    print(f'{path.name} -> {dst.name}: {w}x{height} {out_frames}f@{out_num}/{out_den}, {len(track_blobs)} tracks '
          f'({[x[0] for x in track_blobs]}), video {len(video)//1024} KiB, audio {audio_kb} KiB', flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('out_dir', type=Path)
    ap.add_argument('inputs', nargs='+', type=Path)
    ap.add_argument('--pcm', action='store_true', help='Store raw float32 PCM instead of MP2')
    ap.add_argument('-f', '--force', action='store_true', help='Overwrite existing .bkm files')
    ap.add_argument('-q', '--video-q', type=int, default=1, help='MPEG-1 video quality (1=best, default 1)')
    args = ap.parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    for p in args.inputs:
        pack_movie(p, args.out_dir, args.pcm, args.force, args.video_q)


if __name__ == '__main__':
    main()
