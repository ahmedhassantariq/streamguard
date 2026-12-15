#!/usr/bin/env python3
"""Checks the recording made by streamguard_rtmp_e2e (see tests/rtmp_e2e.cpp).

Usage: rtmp_e2e_check.py out.flv   (needs ffmpeg and ffprobe on PATH)

The e2e run captures 24 s (440 Hz tone, moving bar), with an 8 s delay:
  cut 3-5 s, mute 6.2-6.9 s, bleep 8-9 s, freeze 10-11 s, refill 2 s at the
  first free keyframe (7 s). On the output timeline that is:
  0-3 tone | 3-4.2 tone | 4.2-4.9 silence | 4.9-5 tone | 5-7 filler (silence)
  | 7-8 tone | 8-9 bleep (~984 Hz) | 9-24 tone. 24 s in total.
"""
import array
import subprocess
import sys


def run(cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=False)


def packets(path):
    out = run(["ffprobe", "-v", "error", "-show_entries", "packet=codec_type,pts_time,dts_time,flags",
               "-of", "csv=p=0", path]).stdout.decode()
    rows = []
    for line in out.splitlines():
        kind, pts, dts, flags = (line.split(",") + ["", "", "", ""])[:4]
        if pts in ("", "N/A"):
            continue
        rows.append((kind, float(pts), float(dts) if dts not in ("", "N/A") else float(pts), flags))
    return rows


def main(path):
    failures = []

    def check(ok, what):
        print(("ok   " if ok else "FAIL ") + what)
        if not ok:
            failures.append(what)

    rows = packets(path)
    video = [r for r in rows if r[0] == "video"]
    audio = [r for r in rows if r[0] == "audio"]
    check(len(video) > 600 and len(audio) > 1000, f"{len(video)} video / {len(audio)} audio packets")
    check(video[0][3].startswith("K"), "stream starts on a keyframe")
    vd = [r[2] for r in video]
    ad = [r[1] for r in audio]
    check(all(b > a for a, b in zip(vd, vd[1:])), "video dts strictly increasing")
    check(all(b > a for a, b in zip(ad, ad[1:])), "audio pts strictly increasing")
    check(all(r[1] >= r[2] - 1e-6 for r in video), "video pts >= dts")
    vgap = max(b - a for a, b in zip(vd, vd[1:]))
    agap = max(b - a for a, b in zip(ad, ad[1:]))
    check(vgap < 0.05, f"no video gap (largest {vgap * 1000:.0f} ms)")
    # A keyframe-aligned cut can't also land on the AAC frame grid: each cut
    # seam may leave a hole shorter than one audio frame. Nothing else may.
    seams = [(a, b) for a, b in zip(ad, ad[1:]) if b - a > 0.0225]
    check(len(seams) <= 1 and agap < 0.0215 * 2, f"audio gaps only at the cut seam ({len(seams)}, largest {agap * 1000:.0f} ms)")
    vlen = max(r[1] for r in video) - min(r[1] for r in video)
    alen = ad[-1] - ad[0]
    check(abs(vlen - 24.0) < 0.2, f"video length {vlen:.2f} s (24 - 2 cut + 2.005 refill)")
    check(abs(alen - 24.0) < 0.2, f"audio length {alen:.2f} s")
    check(abs(min(r[1] for r in video) - ad[0]) < 0.1, "audio and video start together")

    err = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-fps_mode", "passthrough", "-f", "null", "-"],
                         capture_output=True).stderr
    check(not err.strip(), "decodes without errors" + ("" if not err.strip() else ": " + err.decode()[:300]))

    # Audio content per window: RMS and pitch (zero crossings).
    rate = 48000
    raw = run(["ffmpeg", "-v", "error", "-i", path, "-vn", "-ac", "1", "-ar", str(rate), "-f", "f32le", "-"]).stdout
    pcm = array.array("f")
    pcm.frombytes(raw[: len(raw) // 4 * 4])
    start = ad[0]

    def window(a, b):
        i0, i1 = int((a - start) * rate), int((b - start) * rate)
        seg = pcm[i0:i1]
        if len(seg) < 100:
            return 0.0, 0.0
        rms = (sum(x * x for x in seg) / len(seg)) ** 0.5
        zc = sum(1 for x, y in zip(seg, seg[1:]) if (x < 0) != (y < 0))
        return rms, zc / 2 / ((i1 - i0) / rate)

    expect = [
        (0.5, 2.8, "tone", 440), (3.2, 4.0, "tone", 440), (4.35, 4.75, "silence", 0),
        (5.2, 6.8, "silence", 0), (7.2, 7.8, "tone", 440), (8.2, 8.8, "bleep", 984),
        (9.3, 12.0, "tone", 440), (20.0, 23.5, "tone", 440),
    ]
    for a, b, kind, hz in expect:
        rms, f = window(a, b)
        if kind == "silence":
            check(rms < 0.01, f"{a:5.2f}-{b:5.2f} s silent (rms {rms:.3f})")
        else:
            check(rms > 0.05 and abs(f - hz) < 25, f"{a:5.2f}-{b:5.2f} s {kind} (rms {rms:.3f}, {f:.0f} Hz)")

    print()
    print("PASS" if not failures else f"{len(failures)} check(s) failed")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "out.flv"))
