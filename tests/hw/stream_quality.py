#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Signal quality of a continuous profile (PLAN.md 9: T2 orientation and level, T3 tuning, T5 folding, T7 gain).

A HackRF sends one unmodulated carrier at minimum level; the device is retuned around it, so the source stays constant.
A fold is measured at the frequency the carrier must fold to. A value less than 12 dB over the median of the spectrum
is noise and only an upper limit (marked <=). Other marks:
  own        the receiver shows this line also with the carrier 3.3 MHz away, deep in the stop band: not a fold
  spur       it is still there at the same LO when the source is off (looked at in the end): not a fold either
  direct     an 80 MSa/s snapshot, which cannot fold there, shows it too: a spur of the source, not a fold
  by filter  a line above the limit at the native rate, where the source's own spurs disturb: the value is the
             attenuation of the analog filter instead, measured without folding at 80 MSa/s. Only for the ESP32-C5:
             other chips take snapshots with another filter setting than streams

usage: stream_quality.py [-p PORT] [--mhz 2440] [--profile N] [--format ci16] [--amp 20] [--gain DB]
"""
import argparse, math, statistics

import hwlib
from hwlib import capture, carrier, check, finish, level, spectrum, strongest

ap = argparse.ArgumentParser()
ap.add_argument("--mhz", type=float, default=2440)
ap.add_argument("--profile", type=int, help="default: the first one, which is the default of the device")
ap.add_argument("--format", help="default: ci16 if the profile has it")
hwlib.options(ap)
ap.add_argument("--amp", type=int, default=20, help="HackRF carrier amplitude, 0..127")
ap.add_argument("--gain", type=float, help="default: 76 dB, or the default of a device whose range ends below")
a = ap.parse_args()
hwlib.use(a)
RX = hwlib.caps().rx
if a.profile is None:
    a.profile = next(iter(RX.profiles))
P = RX.profiles.get(a.profile)
if not P or P.kind != "continuous" or (a.format and a.format not in P.formats):
    ap.error("the device has no such continuous profile")
if a.gain is None:
    a.gain = 76 if RX.gain[1] >= 76 else RX.gain[3]

CARRIER = a.mhz * 1e6
RATE, HALF_BW, ALIAS, FMT = P.rate, P.usable / 2, P.alias, a.format or P.formats[0]
BAND = hwlib.band(CARRIER)
LOW, HIGH = hwlib.snapshots()
NATIVE = RX.profiles[LOW].rate       # the continuous profiles start from it as well
TONE = min(20e3, 0.64 * HALF_BW)     # where the carrier is put
EDGE = 0.96 if HALF_BW > 30e3 else 0.92          # room for drift and for the PLL's grid
N = 8192
SEARCH = 1500        # Hz around the expected place: crystals drift


def cap(lo, gain=a.gain, n=N):
    return capture(a.profile, lo, n, gain, FMT)


def peak(s, f):
    """Highest level within SEARCH of f, and where."""
    step = RATE / len(s)
    ks = range(round((f - SEARCH) / step), round((f + SEARCH) / step) + 1)
    k = max(ks, key=lambda i: s[i % len(s)])
    return s[k % len(s)], k * step


def power(s, f):
    """Power of the line near f within +-100 Hz. Its phase noise spreads it over some bins, so the peak
    alone scatters."""
    step = RATE / len(s)
    k, w = round(peak(s, f)[1] / step), round(100 / step)
    return 10 * math.log10(sum(10 ** (s[i % len(s)] / 10) for i in range(k - w, k + w + 1)))


def quiet(lo):
    """Of five captures the one with the least power: the carrier is constant, Wi-Fi bursts only add. Not the minimum
    per bin: the line drifts by a few bins between captures, so that would hide it."""
    return spectrum(min((cap(lo) for _ in range(5)), key=lambda x: sum(c.real * c.real + c.imag * c.imag for c in x)))


def main():
    # The crystals may differ by more than half the band: find the carrier in a 20 MSa/s snapshot first.
    f, over = strongest(capture(LOW, CARRIER - 2e6, 16380, a.gain), NATIVE)
    coarse = f - 2e6
    check(abs(coarse) < 60e3 and over > 25,
          "carrier found, %+.1f kHz off, %.0f dB over the median" % (coarse / 1e3, over))
    want = 0.75 * TONE
    f, over = strongest(cap(CARRIER + coarse - want), RATE)
    err = coarse + f - want
    check(abs(f - want) < 2e3 and over > 25, "orientation: LO %.1f kHz below the carrier shows it at %+.2f kHz, %.0f dB"
          % (want / 1e3, f / 1e3, over))
    ref = peak(quiet(CARRIER - TONE + err), TONE)[0]
    lo0 = CARRIER + err          # LO at which the carrier sits at 0

    # The crystals drift: every step is compared with the line before and after it. 1 MHz: there and back.
    def line(step):
        s = spectrum(cap(lo0 - TONE + step))
        return peak(s, lo0 - hwlib.tuned)[1] - (lo0 - hwlib.tuned)

    dev, before = [], line(0)
    for step in (1e3, -1e3, 5e3, 10e3, 1000e3):
        if step > HALF_BW:
            cap(lo0 - TONE + step, n=512)
        d = line(0 if step > HALF_BW else step)
        after = line(0)
        dev.append((step, d - (before + after) / 2))
        before = after
    # T3 asks for the stated step, 1 kHz. The PLL of the ESP32 has a grid of its own, the reported frequency is up to
    # 0.5 kHz off.
    check(max(abs(d[1]) for d in dev) < (600 if hwlib.caps().chip == "ESP32" else 300),
          "tuning: " + ", ".join("%+g kHz %+.0f Hz" % (d[0] / 1e3, d[1]) for d in dev))

    def track():
        """The LO at which the carrier sits at 0 now, and the carrier's power."""
        s = spectrum(cap(lo0 - TONE))
        return hwlib.tuned + peak(s, lo0 - hwlib.tuned)[1], power(s, lo0 - hwlib.tuned)

    ripple = []
    for o in sorted({f * h for f in (-EDGE, -0.64, -0.32, 0.16, 0.32, EDGE) for h in (min(HALF_BW, 31250), HALF_BW)}):
        lo0, base = track()
        ripple.append((o / 1e3, power(quiet(lo0 - o), o) - base))
    check(all(abs(r[1]) < 2 for r in ripple), "pass band: " + ", ".join("%+.1f kHz %+.1f" % r for r in ripple) + " dB")

    g0, g1 = RX.gain[:2]
    points = (40, 50, 60, 70, 76) if g1 >= 76 else [g0 + k * (g1 - g0) / 5 for k in range(6)]
    gains = [(g, peak(spectrum(cap(lo0 - TONE, g)), TONE)[0]) for g in points]
    # In ci8 a line below half a step may vanish in the rounding, one near its largest value clips: no statement there.
    least, most = (20 * math.log10(v / RX.full["ci8"]) for v in (0.5, 100))
    shown = [g for g in gains if FMT == "ci16" or least < g[1] < most]
    steps = [(b[1] - a_[1]) / (b[0] - a_[0]) for a_, b in zip(shown, shown[1:])]
    check(steps and all(0.5 < s < 1.5 for s in steps), "gain: " + ", ".join("%.1f: %.1f dBFS" % g for g in gains))

    def follows(lo, fold, l):
        """Whether the line at fold moves exactly as the carrier when the LO moves, 5 and 7 kHz towards the centre. The
        spurs of a fractional PLL move at another speed."""
        at, tuned = peak(quiet(lo), fold)[1], hwlib.tuned
        for d in (5e3, 7e3):
            s = quiet(lo + math.copysign(d, fold))
            want, step = at - (hwlib.tuned - tuned), RATE / len(s)
            near = range(round((want - 500) / step), round((want + 500) / step) + 1)
            if max(s[k % len(s)] for k in near) - ref > l - 4:
                return True
        return False

    lines, noise = [], -200       # folds: offset, LO, place, level; highest noise where there was none
    text = []
    ref80 = level(capture(HIGH, lo0 - 2e6, 16380, a.gain), 80e6, 2e6)
    offsets = [50e3, 60e3, 70e3, 110e3, 120e3, 135e3, 200e3, 220e3, 270e3, 300e3, 333e3, 540e3, 645e3, 715e3,
               1.27e6, 2.52e6, 5.02e6, 10.02e6, NATIVE - 20e3, NATIVE + 20e3]
    # the first images of the band edge, 1.3 times to 5 times the rate, and what folds from the multiples of 1 MHz
    offsets += [k * RATE + d * HALF_BW for k, d in ((1, -EDGE), (1, EDGE), (1, 0.64), (2, 0.5), (3, -0.5), (5, 0.5))]
    offsets += [round(m * 1e6 / RATE) * RATE + d * HALF_BW for m in (1, 2, 4, 8, NATIVE / 1e6) for d in (0.5, -0.9)]
    for off in sorted(sign * o for o in offsets for sign in (1, -1)):
        fold = off - RATE * round(off / RATE)
        lo = lo0 - off
        if fold == off or abs(fold) > HALF_BW or not BAND[0] <= lo <= BAND[1]:
            continue
        if abs(off) < 2 * RATE:                # beside the steep edge of the filter
            lo0 = track()[0]
            lo = lo0 - off
        s = quiet(lo)
        l = peak(s, fold)[0] - ref
        floor = statistics.median(s) - ref + 12
        why = ""
        if l > -ALIAS:                         # a fold is there every time, packets are not
            s = quiet(lo)
            l = min(l, peak(s, fold)[0] - ref)
        if l >= floor and l > -ALIAS:
            # measured now, not once at the start: these lines vary by several dB
            if max(peak(spectrum(cap(lo0 - 3.3e6)), fold)[0] for _ in range(4)) - ref > l - 3:
                why = " own"
            elif 5e6 < abs(off) < 15e6 and level(capture(HIGH, lo, 16380, a.gain), 80e6, fold) - ref80 > l - 4:
                why = " direct"
            elif abs(fold) > 6e3 and not follows(lo, fold, l):
                why = " LO spur"
            elif abs(off) > 15e6 and hwlib.caps().chip == "ESP32-C5":
                # Spurs of the source near the LO hide the fold. The analog filter decides here, and an 80 MSa/s
                # snapshot shows its attenuation of the carrier directly, at the carrier's own frequency.
                l = level(capture(HIGH, lo, 16380, a.gain), 80e6, off) - ref80
                why = " by filter"
        text.append("%+.0f>%+.1f %s%.1f%s" % (off / 1e3, fold / 1e3, "<=" if l < floor else "", l, why))
        if why in (" own", " direct", " LO spur"):
            continue
        if l < floor:
            noise = max(noise, l)
        else:
            lines.append((off, lo, fold, l))
    print("      folds, kHz and dB: " + ", ".join(text))
    print("      where no line was seen, noise limits the proof to %.1f dB" % noise)
    check(noise < -30, "the noise is low enough to prove the 30 dB of PLAN.md 1")
    return ref, lines


def judge(ref, lines):
    """The source is off now."""
    folds = []
    for off, lo, fold, l in lines:
        if l > -ALIAS and max(peak(spectrum(cap(lo)), fold)[0] for _ in range(4)) - ref > l - 3:
            print("      %+.0f kHz, %.1f dB: spur of the receiver at LO %.3f MHz" % (off / 1e3, l, lo / 1e6))
        else:
            folds.append((l, off))
    worst = max(folds, default=None)
    check(worst is None or worst[0] < -ALIAS + 1, "worst fold: %s (profile: -%.1f dB)"
          % ("%+.0f kHz, %.1f dB" % (worst[1] / 1e3, worst[0]) if worst else "none seen", ALIAS))


with carrier(CARRIER, a.amp, 550):
    found = main()
judge(*found)
finish()
