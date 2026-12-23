#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Signal quality of a continuous profile (PLAN.md 9: T2 orientation and level, T3 tuning, T5 folding, T7 gain).

A HackRF sends one unmodulated carrier at minimum level; the device is retuned around it, so the source stays constant.
A fold is measured at the frequency the carrier must fold to. A value less than 12 dB over the median of the spectrum
is noise and only an upper limit (marked <=). Other marks:
  own        the receiver shows this line also with the carrier 3.3 MHz away, deep in the stop band: not a fold
  direct     an 80 MSa/s snapshot, which cannot fold there, shows it too: a spur of the source, not a fold
  by filter  a line above the limit at ±20 MHz, where the source's own spurs disturb: the value is the attenuation
             of the analog filter instead, measured without folding at 80 MSa/s

usage: stream_quality.py [--mhz 2440] [--profile 0] [--amp 20] [--gain 76]
"""
import argparse, math, statistics

import hwlib
from hwlib import capture, carrier, check, finish, level, spectrum, strongest

ap = argparse.ArgumentParser()
ap.add_argument("--mhz", type=float, default=2440)
ap.add_argument("--profile", type=int, default=0, choices=(0, 1, 4, 5, 6))
ap.add_argument("--espiq", default=hwlib.ESPIQ)
ap.add_argument("--amp", type=int, default=20, help="HackRF carrier amplitude, 0..127")
ap.add_argument("--gain", type=float, default=76)
a = ap.parse_args()
hwlib.ESPIQ = a.espiq

CARRIER = a.mhz * 1e6
RATE, HALF_BW, ALIAS, FMT = {0: (78125.0, 31250, 38.5, "ci16"), 1: (156250.0, 48000, 30.0, "ci8"),
                             4: (156250.0, 48000, 30.0, "ci16"), 5: (312500.0, 93750, 30.0, "ci8"),
                             6: (1.25e6 / 3, 125000, 30.0, "ci8")}[a.profile]
BAND = (2400e6, 2500e6) if a.mhz < 4000 else (5150e6, 5895e6)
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
    f, over = strongest(capture(2, CARRIER - 2e6, 16380, a.gain), 20e6)
    coarse = f - 2e6
    check(abs(coarse) < 60e3 and over > 25,
          "carrier found, %+.1f kHz off, %.0f dB over the median" % (coarse / 1e3, over))
    f, over = strongest(cap(CARRIER + coarse - 15e3), RATE)
    err = coarse + f - 15e3
    check(abs(f - 15e3) < 2e3 and over > 25, "orientation: LO 15 kHz below the carrier shows it at %+.2f kHz, %.0f dB"
          % (f / 1e3, over))
    ref = peak(quiet(CARRIER - 20e3 + err), 20e3)[0]
    lo0 = CARRIER + err          # LO at which the carrier sits at 0

    # The crystals drift: every step is compared with the line before and after it. 1 MHz: there and back.
    def line(step):
        return peak(spectrum(cap(lo0 - 20e3 + step)), 20e3 - step)[1] - (20e3 - step)

    dev, before = [], line(0)
    for step in (1e3, -1e3, 5e3, 10e3, 1000e3):
        if step > HALF_BW:
            cap(lo0 - 20e3 + step, n=512)
        d = line(0 if step > HALF_BW else step)
        after = line(0)
        dev.append((step, d - (before + after) / 2))
        before = after
    check(max(abs(d[1]) for d in dev) < 300,
          "tuning: " + ", ".join("%+g kHz %+.0f Hz" % (d[0] / 1e3, d[1]) for d in dev))

    base = power(quiet(lo0 - 20e3), 20e3)
    ripple = [(o, power(quiet(lo0 - o * 1e3), o * 1e3) - base) for o in (-30, -20, -10, 5, 10, 30)]
    check(all(abs(r[1]) < 2 for r in ripple), "pass band: " + ", ".join("%+d kHz %+.1f" % r for r in ripple) + " dB")

    gains = [(g, peak(spectrum(cap(lo0 - 20e3, g)), 20e3)[0]) for g in (40, 50, 60, 70, 76)]
    # In ci8 a line below half a step (-48 dBFS) may vanish in the rounding: no statement about the gain there.
    shown = [g for g in gains if FMT == "ci16" or g[1] > -48]
    steps = [(b[1] - a_[1]) / (b[0] - a_[0]) for a_, b in zip(shown, shown[1:])]
    check(steps and all(0.5 < s < 1.5 for s in steps), "gain: " + ", ".join("%g: %.1f dBFS" % g for g in gains))

    worst, noise = None, -200     # strongest fold; highest noise where there was none
    text = []
    ref80 = level(capture(3, lo0 - 2e6, 16380, a.gain), 80e6, 2e6)
    offsets = [50e3, 60e3, 70e3, 110e3, 120e3, 135e3, 200e3, 220e3, 270e3, 300e3, 333e3, 540e3, 645e3, 715e3,
               1.27e6, 2.52e6, 5.02e6, 10.02e6, 19.98e6, 20.02e6]
    for off in sorted(sign * o for o in offsets for sign in (1, -1)):
        fold = off - RATE * round(off / RATE)
        lo = lo0 - off
        if fold == off or abs(fold) > HALF_BW or not BAND[0] <= lo <= BAND[1]:
            continue
        s = quiet(lo)
        l = peak(s, fold)[0] - ref
        floor = statistics.median(s) - ref + 12
        why = ""
        if l >= floor and l > -ALIAS:
            # measured now, not once at the start: these lines vary by several dB
            if max(peak(spectrum(cap(lo0 - 3.3e6)), fold)[0] for _ in range(4)) - ref > l - 3:
                why = " own"
            elif 5e6 < abs(off) < 15e6 and level(capture(3, lo, 16380, a.gain), 80e6, fold) - ref80 > l - 4:
                why = " direct"
            elif abs(off) > 15e6:
                # Spurs of the source near the LO hide the fold. The analog filter decides here, and an 80 MSa/s
                # snapshot shows its attenuation of the carrier directly, at the carrier's own frequency.
                l = level(capture(3, lo, 16380, a.gain), 80e6, off) - ref80
                why = " by filter"
        text.append("%+.0f>%+.1f %s%.1f%s" % (off / 1e3, fold / 1e3, "<=" if l < floor else "", l, why))
        if why in (" own", " direct"):
            continue
        if l < floor:
            noise = max(noise, l)
        elif worst is None or l > worst[1]:
            worst = (off, l)
    print("      folds, kHz and dB: " + ", ".join(text))
    check(worst is None or worst[1] < -ALIAS + 1, "worst fold: %s (profile: -%.1f dB)"
          % ("%+.0f kHz, %.1f dB" % (worst[0] / 1e3, worst[1]) if worst else "none seen", ALIAS))
    print("      where no line was seen, noise limits the proof to %.1f dB" % noise)
    check(noise < -30, "the noise is low enough to prove the 30 dB of PLAN.md 1")


with carrier(CARRIER, a.amp, 80):
    main()
finish()
