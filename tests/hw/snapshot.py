#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Snapshot acceptance on hardware (PLAN.md 9: T2 orientation and level, T3 tuning, T5 folding).

A HackRF sends one unmodulated carrier at minimum level (RF amplifier off, TX VGA 0) for the length of the run. The
carrier stays fixed and the device is retuned, so the source level is constant and one start of the HackRF is enough.

usage: snapshot.py [--mhz 2440] [--espiq build/hostside/espiq] [--amp 20] [--gain 76] [--folds] [--dry]
Needs hackrf_transfer; standard library only. --dry does not transmit (shows what lines the receiver has itself).
"""
import argparse, cmath, math, os, statistics, struct, subprocess, sys, tempfile, time

ap = argparse.ArgumentParser()
ap.add_argument("--mhz", type=float, default=2440)
ap.add_argument("--espiq", default="build/hostside/espiq")
ap.add_argument("--amp", type=int, default=20, help="HackRF carrier amplitude, 0..127")
ap.add_argument("--gain", type=float, default=76)
ap.add_argument("--folds", action="store_true", help="only the reference level and the folds")
ap.add_argument("--dry", action="store_true")
a = ap.parse_args()

CARRIER = a.mhz * 1e6
N = 16380
P20, P80 = 2, 3          # snapshot profiles
RATE = {P20: 20e6, P80: 80e6}
BAND = (2400e6, 2500e6) if a.mhz < 4000 else (5150e6, 5895e6)
TMP = tempfile.mkdtemp()
WINDOW = [0.5 - 0.5 * math.cos(2 * math.pi * (k + 0.5) / N) for k in range(N)]
failures = []


def check(ok, text):
    print(("ok    " if ok else "FAIL  ") + text, flush=True)
    if not ok:
        failures.append(text)


def snap(profile, lo, fmt="ci16"):
    """One snapshot, DC removed, as complex samples with full scale 1."""
    path = os.path.join(TMP, "s.iq")
    r = subprocess.run([a.espiq, "rx", "-P", str(profile), "-n", str(N), "-f", str(round(lo)), "-g", str(a.gain),
                        "-F", fmt, "-o", path], capture_output=True, text=True, timeout=20)
    if r.returncode:
        sys.exit("espiq rx failed: " + r.stdout + r.stderr)
    raw = open(path, "rb").read()
    v = struct.unpack("<%d%s" % (2 * N, "h" if fmt == "ci16" else "b"), raw)
    s = 1 / (16384 if fmt == "ci16" else 128)
    x = [complex(v[2 * k] * s, v[2 * k + 1] * s) for k in range(N)]
    m = sum(x) / N
    return [c - m for c in x]


def fft(x):
    n = len(x)
    if n == 1:
        return x
    e, o = fft(x[::2]), fft(x[1::2])
    t = [cmath.exp(-2j * math.pi * k / n) * o[k] for k in range(n // 2)]
    return [e[k] + t[k] for k in range(n // 2)] + [e[k] - t[k] for k in range(n // 2)]


def level(x, rate, f):
    """Amplitude at frequency f in dB re full scale."""
    w = cmath.exp(-2j * math.pi * f / rate)
    acc, ph = 0, 1
    for k in range(N):
        acc += x[k] * WINDOW[k] * ph
        ph *= w
    return 20 * math.log10(abs(acc) / (N / 2) + 1e-12)


def refine(x, rate, f, width):
    """Frequency of the line near f, by narrowing in on the maximum."""
    while width > 5:
        f = max((f - width, f - width / 2, f, f + width / 2, f + width), key=lambda g: level(x, rate, g))
        width /= 2
    return f


def strongest(x, rate):
    s = [abs(c) for c in fft([c * w for c, w in zip(x, WINDOW)] + [0] * (16384 - N))]
    k = max(range(16384), key=lambda i: s[i])
    f = (k if k < 8192 else k - 16384) * rate / 16384
    return f, 20 * math.log10(s[k] / statistics.median(s))


def quiet_level(profile, lo, f, fmt="ci16"):
    """Level in the snapshot with the least total power of five: the carrier is constant, Wi-Fi bursts only add."""
    x = min((snap(profile, lo, fmt) for _ in range(5)), key=lambda y: sum(c.real * c.real + c.imag * c.imag for c in y))
    return max(level(x, RATE[profile], f + d * 1000) for d in range(-4, 5))   # the crystals drift by a few kHz


def offsets(*mhz):
    """(offset in MHz, LO) for both signs, as far as the LO stays inside the band."""
    both = sorted(sign * m for m in mhz for sign in (1, -1))
    return [(m, CARRIER - m * 1e6) for m in both if BAND[0] <= CARRIER - m * 1e6 <= BAND[1]]


def tuning_and_filter(err, ref):
    # T3: the line moves against the LO, 1 kHz steps included
    # One snapshot lasts 0.8 ms, so phase noise moves a single reading by a few 100 Hz: median of seven. The crystals
    # drift, so every step is compared with step 0 measured before and after it.
    def line(step):
        want = 2e6 + err - step
        return statistics.median(refine(snap(P20, CARRIER - 2e6 + step), 20e6, want, 1200) for _ in range(7)) - want

    dev, before = [], line(0)
    for step in (1e3, -1e3, 3e3, 10e3, 499e3, 500e3, 501e3, -1000e3):
        d, after = line(step), line(0)
        dev.append((step, d - (before + after) / 2))
        before = after
    check(max(abs(d[1]) for d in dev) < 300, "tuning: deviation per step "
          + ", ".join("%+g kHz %+.0f Hz" % (d[0] / 1e3, d[1]) for d in dev))

    # the analog filter, seen without folding at 80 MSa/s
    curve = [(off, quiet_level(P80, lo, off * 1e6 + err) - ref[P80])
             for off, lo in offsets(1, 4, 6, 8, 10, 12, 14, 16, 18, 20, 24, 28, 32)]
    print("      analog filter: " + ", ".join("%+d MHz %.1f" % c for c in curve) + " dB")


def main():
    # T2: a carrier above the LO must appear at positive frequency
    x = snap(P20, CARRIER - 2e6)
    f, over = strongest(x, 20e6)
    check(abs(f - 2e6) < 100e3 and over > 25,
          "orientation: carrier at LO + 2 MHz found at %+.4f MHz, %.0f dB over the median" % (f / 1e6, over))
    err = refine(x, 20e6, f, 1200) - 2e6
    print("      reference offset %+.1f kHz (%.1f ppm)" % (err / 1e3, err / CARRIER * 1e6))
    ref = {p: quiet_level(p, CARRIER - 2e6, 2e6 + err) for p in RATE}
    ci8 = quiet_level(P20, CARRIER - 2e6, 2e6 + err, "ci8")
    image = quiet_level(P20, CARRIER - 2e6, -2e6 - err)
    check(abs(ref[P20] - ref[P80]) < 1.5 and abs(ref[P20] - ci8) < 1.5,
          "level: 20 MSa/s %.1f, 80 MSa/s %.1f, ci8 %.1f dBFS; image %.1f dBc"
          % (ref[P20], ref[P80], ci8, image - ref[P20]))

    if not a.folds:
        tuning_and_filter(err, ref)

    # T5: at 20 MSa/s the carrier folds. "direct" marks a line that 80 MSa/s shows at the same place: then it is a real
    # signal there (a spur of the source), not a fold.
    text = []
    for off, lo in offsets(12, 13, 14, 16, 18, 19, 21, 22, 24, 26, 28, 33, 39, 41):
        f = off * 1e6 + err
        f -= 20e6 * round(f / 20e6)
        l = quiet_level(P20, lo, f) - ref[P20]
        direct = quiet_level(P80, lo, f) - ref[P80]
        text.append("%+d MHz %.1f%s" % (off, l, " direct" if direct > l - 3 else ""))
    print("      folded at 20 MSa/s: " + ", ".join(text) + " dB")

    text = []
    for off, lo in offsets(72, 74, 77, 79, 81, 83, 86, 88):
        f = off * 1e6 + err
        text.append("%+d MHz %.1f" % (off, quiet_level(P80, lo, f - 80e6 * round(f / 80e6)) - ref[P80]))
    print("      folded at 80 MSa/s: " + (", ".join(text) or "no offset fits into the band") + " dB")


hackrf = None
try:
    if not a.dry:
        hackrf = subprocess.Popen(["hackrf_transfer", "-c", str(a.amp), "-f", str(round(CARRIER)), "-s", "2000000",
                                   "-x", "0", "-a", "0", "-n", str(90 * 2000000)],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        time.sleep(1.2)
        if hackrf.poll() is not None:
            sys.exit("hackrf_transfer ended: " + hackrf.stderr.read().decode(errors="replace")[-300:])
    main()
finally:
    if hackrf and hackrf.poll() is None:
        hackrf.terminate()
        hackrf.wait(5)
print("%d failures" % len(failures))
sys.exit(1 if failures else 0)
