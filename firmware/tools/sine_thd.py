"""Measure speaker distortion from the terminal's sine test.

Usage: python sine_thd.py [COM4] [out_dir]

Start it, then hold BOOT on the terminal for 1 s: the terminal plays a 1 kHz sine
at rising levels while its own mic records the speaker, and sends the take over
serial (MICDUMP). For every sine segment this prints THD (harmonics 2..10 against
the fundamental) and the level of everything that is neither the tone nor its
harmonics (buzz, rattle, noise), and saves the take as WAV.
"""
import base64
import os
import sys
import wave

import numpy as np
import serial

RATE = 16000
F0 = 1000
LEVELS = [10, 15, 20, 25, 30, 40]   # must match SINE_LEVELS in terminal.ino


def read_dump(port):
    with serial.Serial(port, 115200, timeout=1) as s:
        s.dtr = True
        print(f"Listening on {port}: hold BOOT on the terminal for 1 s...")
        header, lines = None, {}
        while True:
            line = s.readline().decode("ascii", "replace").strip()
            if not line:
                continue
            if line.startswith("MICDUMP_BEGIN"):
                _, n, rate = line.split()
                header, lines = (int(n), int(rate)), {}
            elif line == "MICDUMP_END" and header:
                return header, lines
            elif header:
                idx, _, b64 = line.partition(" ")
                try:
                    lines[int(idx)] = base64.b64decode(b64, validate=True)
                except ValueError:
                    pass                      # corrupt line: left as a gap
            elif line.startswith("[tone]"):
                print(" ", line)


def assemble(n, lines):
    """int16 samples plus a mask of samples lost on the USB link."""
    pcm = np.zeros(n, dtype=np.float64)
    ok = np.zeros(n, dtype=bool)
    for idx, chunk in lines.items():
        a = np.frombuffer(chunk[: len(chunk) // 2 * 2], dtype="<i2")
        start = idx * 24
        end = min(n, start + len(a))
        pcm[start:end] = a[: end - start]
        ok[start:end] = True
    return pcm, ok


def find_segments(pcm, ok, rate):
    """Runs of >= 1.2 s where 1 kHz dominates (the 1.2 kHz announce beeps don't)."""
    win = rate // 20                            # 50 ms frames
    flags = []
    for i in range(0, len(pcm) - win, win):
        x = pcm[i:i + win]
        if not ok[i:i + win].all():
            flags.append(False)
            continue
        spec = np.abs(np.fft.rfft(x * np.hanning(win)))
        freqs = np.fft.rfftfreq(win, 1 / rate)
        peak = freqs[np.argmax(spec[1:]) + 1]
        flags.append(abs(peak - F0) < 30 and np.sqrt(np.mean(x ** 2)) > 50)
    segs, start = [], None
    for k, f in enumerate(flags + [False]):
        if f and start is None:
            start = k
        elif not f and start is not None:
            if (k - start) * win >= 1.2 * rate:
                segs.append((start * win, k * win))
            start = None
    return segs


def analyse(x, rate):
    # skip the edges (fade, room build-up), analyse the steady middle
    trim = int(0.2 * rate)
    x = x[trim:-trim]
    x = x - x.mean()
    n = len(x)
    spec = np.abs(np.fft.rfft(x * np.blackman(n))) ** 2
    freqs = np.fft.rfftfreq(n, 1 / rate)

    def band(f, w=25):
        m = (freqs > f - w) & (freqs < f + w)
        return spec[m].sum()

    fund = band(F0)
    harm = sum(band(F0 * k) for k in range(2, 11) if F0 * k < rate / 2 - 50)
    total = spec[freqs > 80].sum()                  # ignore rumble below 80 Hz
    rest = max(total - fund - harm, 1e-12)
    rms = np.sqrt(np.mean(x ** 2))
    return 100 * np.sqrt(harm / fund), 10 * np.log10(rest / fund), rms


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    port = args[0] if args else "COM4"
    out = args[1] if len(args) > 1 else "."
    (n, rate), lines = read_dump(port)
    pcm, ok = assemble(n, lines)
    lost = n - int(ok.sum())
    print(f"\nGot {n / rate:.1f} s, {lost} samples lost on USB")

    os.makedirs(out, exist_ok=True)
    with wave.open(os.path.join(out, "sine_take.wav"), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(np.clip(pcm, -32768, 32767).astype("<i2").tobytes())

    segs = find_segments(pcm, ok, rate)
    print(f"Found {len(segs)} sine segments (expected {len(LEVELS)})\n")
    print(" #  level   mic RMS   THD (harm.)   other (buzz/noise)")
    ref = None
    for i, (a, b) in enumerate(segs):
        thd, other, rms = analyse(pcm[a:b], rate)
        lvl = LEVELS[i] if i < len(LEVELS) else None
        ref = ref or (rms, lvl)
        exp = rms / ref[0] * ref[1] if lvl else 0
        print(f"{i + 1:2d}  {lvl or '?':>4}%  {rms:8.0f}   {thd:8.2f} %    {other:7.1f} dB"
              f"   (loudness ~{exp:.0f}% by mic)")
    print(f"\nSaved {os.path.join(os.path.abspath(out), 'sine_take.wav')}")


if __name__ == "__main__":
    main()
