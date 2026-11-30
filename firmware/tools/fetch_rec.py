"""Grab a recording dumped by firmware/hw_test and analyse it.

Usage: python fetch_rec.py [COM4] [out_dir] [--now]
  --now  ask the board to resend the last recording instead of waiting for PTT

Waits for RAWDUMP_BEGIN ... RAWDUMP_END on the serial port (hw_test sends it
after every PTT playback), then writes rec_raw.wav (raw >> 16, no gain) and
rec_norm.wav (normalised to -1 dBFS), and prints stats that tell a broken mic
format from a clipped / noisy signal.
"""
import base64
import os
import sys
import wave

import numpy as np
import serial


def decode_lines(lines, n):
    """Decode line by line: a line lost on the USB link becomes silence, not a crash."""
    out, bad = bytearray(), 0
    for line in lines:
        try:
            chunk = base64.b64decode(line, validate=True)
        except ValueError:
            chunk, bad = bytes(48), bad + 1
        out += chunk
    if bad or len(out) != n * 4:
        print(f"WARNING: {bad} corrupt lines, got {len(out)} of {n * 4} bytes")
    return bytes(out[: len(out) // 4 * 4])


def read_dump(port, now):
    with serial.Serial(port, 115200, timeout=1) as s:
        s.dtr = True
        if now:
            s.write(b"d")
            print(f"Asked {port} to resend the last recording...")
        else:
            print(f"Listening on {port}: hold PTT, speak, release...")
        lines, header = [], None
        while True:
            line = s.readline().decode("ascii", "replace").strip()
            if not line:
                continue
            if line.startswith("RAWDUMP_BEGIN"):
                _, n, rate = line.split()
                header, lines = (int(n), int(rate)), []
            elif line == "RAWDUMP_END" and header:
                return header, decode_lines(lines, header[0])
            elif header:
                lines.append(line)
            elif line.startswith(("PTT", "Playing", "Too short")):
                print(" ", line)


def save_wav(path, pcm16, rate):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm16.astype("<i2").tobytes())


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    port = args[0] if args else "COM4"
    out = args[1] if len(args) > 1 else "."
    (n, rate), blob = read_dump(port, "--now" in sys.argv)
    raw = np.frombuffer(blob, dtype="<i4")
    os.makedirs(out, exist_ok=True)
    raw.tofile(os.path.join(out, "rec_raw32.bin"))
    print(f"\nGot {len(raw)} slots (expected {n}), {len(raw) / rate:.2f} s @ {rate} Hz")

    s24 = raw >> 8
    low8 = raw & 0xFF
    print(f"low 8 bits non-zero: {np.count_nonzero(low8)} of {len(raw)}  (INMP441 should give ~0)")
    print(f"exact zero slots:    {np.count_nonzero(raw == 0)}")
    print(f"24-bit: min {s24.min()}  max {s24.max()}  mean(DC) {s24.mean():.0f}  rms {s24.std():.0f}")
    full = 1 << 23
    print(f"near full scale (>95%): {np.count_nonzero(np.abs(s24) > 0.95 * full)}")
    d = np.abs(np.diff(s24.astype(np.int64)))
    print(f"sample-to-sample jump: median {np.median(d):.0f}  p99 {np.percentile(d, 99):.0f}  max {d.max()}")
    # Bit usage: a stuck / shifted data line shows up as bits that never toggle.
    bits = [(np.count_nonzero((raw >> b) & 1) / len(raw)) for b in range(32)]
    print("bit set ratio 31..0:", " ".join(f"{bits[b]:.2f}" for b in range(31, -1, -1)))

    pcm = (raw >> 16).astype(np.int32)
    pcm = pcm - int(pcm.mean())
    os.makedirs(out, exist_ok=True)
    save_wav(os.path.join(out, "rec_raw.wav"), np.clip(pcm, -32768, 32767), rate)
    peak = max(1, np.abs(pcm).max())
    save_wav(os.path.join(out, "rec_norm.wav"), (pcm * (29000 / peak)).astype(np.int32), rate)
    print(f"\nSaved rec_raw.wav / rec_norm.wav to {os.path.abspath(out)} (gain to normalise: x{29000 / peak:.1f})")


if __name__ == "__main__":
    main()
