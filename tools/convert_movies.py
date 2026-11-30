#!/usr/bin/env python3
"""Convert Need for Speed Carbon PC (.vp6) movies into PS Vita hardware-decodable MP4 (H.264 + AAC).

Carbon's .vp6 files use EA's MVhd/SCHl/SCDl container:
  - 16 ea_bumper_*.vp6 files contain 2-channel adpcm_ea_r3 audio (decoded natively by ffmpeg).
  - The other 45 story / boss / crew / tutorial / canyon .vp6 files contain 6-channel (5.1)
    adpcm_ea_r3 audio in EA channel order [C, FL, SL, FR, LFE, SR]. Standard ffmpeg rejects
    6-channel EA streams ("Unsupported number of channels: 6"), so this script splits the
    6-channel SCDl blocks into three 2-channel EA audio streams, decodes all 6 channels with
    ffmpeg's adpcm_ea_r3 decoder, and downmixes them cleanly to 48 kHz stereo AAC.

Output profile is tuned for PS Vita's SceAvPlayer hardware H.264 decoder:
  - 960x480 (exact 2:1 matching Carbon's 1024x512; width % 64 == 0, height % 16 == 0)
  - H.264 Main@L3.1, yuv420p, no B-frames (-bf 0), 2 ref frames, BT.601 limited range
  - AAC-LC 48 kHz stereo 128 kbps, +faststart

Usage:
  python tools/convert_movies.py --in "<NFSC>/MOVIES" --out "work/movies_mp4" [--jobs 4] [--filter ea_bumper]
"""

import argparse
import concurrent.futures
import glob
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time


def inspect_and_split_ea_audio(vp6_path: str, tmp_dir: str):
    """Return (num_channels, pair_paths). For 6-ch files, writes 3 valid 2-ch .ea files."""
    with open(vp6_path, "rb") as f:
        data = f.read()

    pos = 0
    total = len(data)
    num_ch = 0
    schl_idx = -1

    # Quick pass to check channel count in SCHl
    while pos + 8 <= total:
        tag = data[pos:pos + 4]
        sz = struct.unpack_from("<I", data, pos + 4)[0]
        if sz < 8 or pos + sz > total:
            break
        if tag == b"SCHl":
            idx = data.find(b"\x82\x01", pos + 12, pos + sz)
            if idx != -1 and idx + 2 < pos + sz:
                num_ch = data[idx + 2]
                schl_idx = idx - pos
            break
        pos += sz

    if num_ch <= 2:
        return num_ch, []

    if num_ch % 2 != 0:
        raise ValueError(f"{os.path.basename(vp6_path)}: unexpected channel count {num_ch}")

    num_pairs = num_ch // 2
    pairs = [bytearray() for _ in range(num_pairs)]

    pos = 0
    while pos + 8 <= total:
        tag = data[pos:pos + 4]
        sz = struct.unpack_from("<I", data, pos + 4)[0]
        if sz < 8 or pos + sz > total:
            break
        chunk = data[pos:pos + sz]
        if tag == b"SCHl":
            b = bytearray(chunk)
            b[schl_idx + 2] = 2
            patched = bytes(b)
            for p in pairs:
                p.extend(patched)
        elif tag == b"SCCl" or tag == b"SCEl":
            for p in pairs:
                p.extend(chunk)
        elif tag == b"SCDl":
            # SCDl inner header (sample count + channel offsets) is big-endian.
            num_samples = struct.unpack_from(">I", chunk, 8)[0]
            offs = [struct.unpack_from(">I", chunk, 12 + i * 4)[0] for i in range(num_ch)]
            payload_base = 12 + num_ch * 4
            payload_len = sz - payload_base
            ch_blobs = []
            for i in range(num_ch):
                s = offs[i]
                e = offs[i + 1] if i + 1 < num_ch else payload_len
                ch_blobs.append(chunk[payload_base + s : payload_base + e])
            for pi in range(num_pairs):
                c0 = ch_blobs[pi * 2]
                c1 = ch_blobs[pi * 2 + 1]
                body = struct.pack(">III", num_samples, 0, len(c0)) + c0 + c1
                pad = (-len(body)) & 3
                new_sz = 8 + len(body) + pad
                pairs[pi].extend(b"SCDl" + struct.pack("<I", new_sz) + body + (b"\x00" * pad))
        pos += sz

    paths = []
    for pi in range(num_pairs):
        outp = os.path.join(tmp_dir, f"pair{pi}.ea")
        with open(outp, "wb") as f:
            f.write(pairs[pi])
        paths.append(outp)
    return num_ch, paths


def convert_one(vp6_path: str, out_dir: str, width: int, height: int, crf: int, overwrite: bool, ffmpeg_bin: str):
    name = os.path.basename(vp6_path)
    stem = os.path.splitext(name)[0]
    mp4_path = os.path.join(out_dir, stem + ".mp4")
    tmp_mp4 = mp4_path + ".part"

    if not overwrite and os.path.isfile(mp4_path) and os.path.getsize(mp4_path) > 1024:
        return (name, "skipped", os.path.getsize(mp4_path), 0.0)

    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="nfsc_mv_") as td:
        num_ch, pair_paths = inspect_and_split_ea_audio(vp6_path, td)

        cmd = [ffmpeg_bin, "-y", "-v", "error", "-i", vp6_path]
        if num_ch == 6 and len(pair_paths) == 3:
            for p in pair_paths:
                cmd += ["-i", p]
            # EA 6ch layout: c0=C, c1=FL, c2=SL, c3=FR, c4=LFE, c5=SR
            af = (
                "[1:a][2:a][3:a]amerge=inputs=3,"
                "pan=stereo|"
                "FL=0.60*c1+0.45*c0+0.40*c2+0.25*c4|"
                "FR=0.60*c3+0.45*c0+0.40*c5+0.25*c4,"
                "alimiter=limit=0.95[aout]"
            )
            cmd += ["-filter_complex", af, "-map", "0:v:0", "-map", "[aout]"]
        elif num_ch > 0:
            cmd += ["-map", "0:v:0", "-map", "0:a:0?"]
        else:
            cmd += ["-map", "0:v:0", "-an"]

        # Vita SceAvPlayer hardware H.264 settings: Main@L3.1, no B-frames, 2 refs, yuv420p, BT.601 TV range.
        vf = f"scale={width}:{height}:flags=lanczos,format=yuv420p"
        cmd += [
            "-vf", vf,
            "-c:v", "libx264",
            "-preset", "medium",
            "-profile:v", "main",
            "-level:v", "3.1",
            "-bf", "0",
            "-refs", "2",
            "-crf", str(crf),
            "-maxrate", "2500k",
            "-bufsize", "5000k",
            "-colorspace", "smpte170m",
            "-color_primaries", "smpte170m",
            "-color_trc", "smpte170m",
            "-color_range", "tv",
            "-c:a", "aac",
            "-b:a", "128k",
            "-ar", "48000",
            "-ac", "2",
            "-movflags", "+faststart",
            "-f", "mp4",
            tmp_mp4,
        ]

        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            if os.path.exists(tmp_mp4):
                os.remove(tmp_mp4)
            raise RuntimeError(f"{name}: ffmpeg failed ({res.returncode}): {res.stderr.strip()}")

        os.replace(tmp_mp4, mp4_path)
        return (name, f"ok ({num_ch}ch)", os.path.getsize(mp4_path), time.monotonic() - t0)


def main():
    ap = argparse.ArgumentParser(description="Convert NFS Carbon .vp6 movies to PS Vita H.264 .mp4")
    ap.add_argument("--in", dest="in_dir", required=True, help="Directory containing .vp6 files")
    ap.add_argument("--out", dest="out_dir", required=True, help="Output directory for .mp4 files")
    ap.add_argument("--width", type=int, default=960, help="Output width (default 960, multiple of 64)")
    ap.add_argument("--height", type=int, default=544, help="Output height (default 544, native Vita 16:9, multiple of 16)")
    ap.add_argument("--crf", type=int, default=21, help="x264 CRF quality (default 21)")
    ap.add_argument("--jobs", type=int, default=4, help="Parallel ffmpeg workers (default 4)")
    ap.add_argument("--filter", default="", help="Only convert files containing this substring")
    ap.add_argument("--overwrite", action="store_true", help="Re-encode existing .mp4 files")
    args = ap.parse_args()

    ffmpeg_bin = shutil.which("ffmpeg")
    if not ffmpeg_bin:
        sys.exit("ffmpeg not found on PATH")

    os.makedirs(args.out_dir, exist_ok=True)
    vp6s = sorted(glob.glob(os.path.join(args.in_dir, "*.vp6")))
    if args.filter:
        vp6s = [p for p in vp6s if args.filter.lower() in os.path.basename(p).lower()]
    if not vp6s:
        sys.exit(f"No .vp6 files found in {args.in_dir}")

    print(f"Converting {len(vp6s)} movies ({args.width}x{args.height}, CRF {args.crf}, {args.jobs} workers)...")
    t_start = time.monotonic()
    total_in = sum(os.path.getsize(p) for p in vp6s)
    total_out = 0
    errors = []

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        futs = {
            ex.submit(convert_one, p, args.out_dir, args.width, args.height, args.crf, args.overwrite, ffmpeg_bin): p
            for p in vp6s
        }
        done = 0
        for fut in concurrent.futures.as_completed(futs):
            done += 1
            try:
                name, status, out_sz, secs = fut.result()
                total_out += out_sz
                print(f"[{done:2d}/{len(vp6s)}] {name:42s} {status:10s} {out_sz/1048576:5.1f} MB ({secs:.1f}s)")
            except Exception as e:
                errors.append(str(e))
                print(f"[{done:2d}/{len(vp6s)}] ERROR: {e}", file=sys.stderr)

    elapsed = time.monotonic() - t_start
    print(f"\nDone in {elapsed:.1f}s: {len(vp6s) - len(errors)}/{len(vp6s)} succeeded. "
          f"Size: {total_in/1048576:.1f} MB -> {total_out/1048576:.1f} MB.")
    if errors:
        sys.exit(1)


if __name__ == "__main__":
    main()
