# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""T8: what the transmitter really sends, received by a HackRF at close range.

    python3 tests/hw/tx_signal.py [-p PORT] [--espiq PATH] [--freq MHZ] [--level DB] [PROFILE ...]

THIS TRANSMITS, at a low level, for a few seconds per profile. Use a short distance or a load, and a frequency you may
use.

A tone above the carrier, at a seventh of the sample rate (loops and streams above 2 MSa/s: a 28th). Checked: its
frequency and side, the leftover carrier, the mirror image, the images of the interpolation, an unbroken phase, the
level control, and that nothing is left after a stop and after the host has died. Standard library only."""
import argparse, array, atexit, cmath, math, os, signal, statistics, subprocess, sys, time

import hwlib
from hwlib import check, finish, fft, window

RATE = 2000000           # of the HackRF
N = 65536
PROFILES = {}            # profile: rate, format, loop; from the capabilities, streams first


def receive(hz, n, rate=RATE):
    lna, vga = (24, 30) if hz > 4e9 else (8, a.vga)       # the HackRF hears 5 GHz about 32 dB weaker
    if a.lna is not None:
        lna, vga = a.lna, a.vga
    path = os.path.join(hwlib.TMP, "h.iq")
    for attempt in range(6):
        ok = False
        try:
            r = subprocess.run(["hackrf_transfer", "-r", path, "-f", str(round(hz)), "-s", str(rate), "-n",
                                str(n + rate // 10), "-l", str(lna), "-g", str(vga), "-a", "0"],
                               capture_output=True, timeout=5 + n / rate)
            ok = r.returncode == 0 and os.path.getsize(path) >= 2 * (n + rate // 10) - 65536
        except subprocess.TimeoutExpired:
            pass
        if ok:
            break
        hwlib.hackrf_reset()
        time.sleep(0.3 * attempt)
    else:
        sys.exit("the HackRF delivers nothing")
    b = array.array("b")
    with open(path, "rb") as f:
        b.frombytes(f.read()[2 * (rate // 10):])          # the first tenth of a second settles
    x = [complex(b[k], b[k + 1]) / 128 for k in range(0, len(b) - 1, 2)][:n]
    peak = max(abs(v) for v in b)
    mean = sum(x) / len(x)                                # its own offset would be a line like a carrier
    x = [c - mean for c in x]
    return x, peak


def spectrum(x):
    w = window(N)
    acc = [0.0] * N
    parts = len(x) // N
    for p in range(parts):
        s = fft([c * g for c, g in zip(x[p * N:], w)])
        for k, c in enumerate(s):
            acc[k] += abs(c) ** 2
    return [10 * math.log10(v / parts / (N / 2) ** 2 + 1e-16) for v in acc]


def near(s, hz, rate, width=6):
    k = round(hz / rate * N)
    best = max(range(k - width, k + width + 1), key=lambda i: s[i % N])
    return best * rate / N, s[best % N]


def period(wide):
    return 28 if wide else 7                 # samples per period; near enough to the carrier for 8 MSa/s


def is_wide(rate, loop):
    """The HackRF needs its high rate to see the tone, and sees no images."""
    return loop or rate > RATE


def tone_file(rate, fmt, loop, seconds):
    """A tone with 7 or 28 samples per period: 7 divides no ring of the device, so stale samples would not fit in
    unnoticed. A loop holds 175 whole periods."""
    n = period(is_wide(rate, loop))
    path = os.path.join(hwlib.TMP, "t.iq")
    full, code = (16384, "h") if fmt == "ci16" else (127, "b")
    one = [round(full * fn(math.tau * k / n)) for k in range(n) for fn in (math.cos, math.sin)]
    periods = 175 if loop else int(rate * seconds / n)
    with open(path, "wb") as f:
        f.write(array.array(code, one).tobytes() * periods)
    return path


def stop(p):
    if p.poll() is None:
        p.send_signal(signal.SIGINT)
        try:
            p.wait(3)
        except subprocess.TimeoutExpired:
            p.kill()


def sender(args, profile, path, level, extra=()):
    fmt = PROFILES[profile][1]
    p = subprocess.Popen(hwlib.cli("tx", "-P", profile, "-f", round(args.freq * 1e6), "-l", level, "-F", fmt,
                                   "-i", path, *extra), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    atexit.register(stop, p)                 # whatever happens here, nothing goes on transmitting
    return p


def phase_jumps(x, f, rate, block):
    """Phase of the tone from block to block without its mean slope: rms and largest step."""
    w = cmath.exp(-2j * math.pi * f / rate)
    ph, b = 1, []
    for k in range(0, len(x) - block, block):
        acc = 0
        for c in x[k:k + block]:
            acc += c * ph
            ph *= w
        ph /= abs(ph)
        b.append(acc)
    d = [cmath.phase(q * p.conjugate()) for p, q in zip(b, b[1:])]
    m = statistics.median(d)
    d = [math.remainder(v - m, math.tau) for v in d]
    return math.sqrt(sum(v * v for v in d) / len(d)), max(map(abs, d))


def one(args, profile):
    rate, fmt, loop = PROFILES[profile]
    lo = args.freq * 1e6
    wide = is_wide(rate, loop)
    offset = rate / period(wide)
    hw_rate = 8000000 if wide else RATE
    lo_rx = lo + (600e3 if wide else -300e3)
    want = lo - lo_rx + offset
    path = tone_file(rate, fmt, loop, 7 if not hwlib.caps().uart else 10)
    for _ in range(3):
        p = sender(args, profile, path, args.level, ("-r", "0") if loop else ())
        time.sleep(1.5 if not hwlib.caps().uart else 3)   # a full buffer of the slowest profile lasts 0.8 s
        x, peak = receive(lo_rx, 8 * N, hw_rate)
        if p.poll() is None:
            break                                         # else the HackRF took so long that the stream was over
        print("      the stream had ended before the HackRF delivered: " + p.communicate()[0].strip(), flush=True)
    name = "profile %d (%.6g kSa/s %s) at %g MHz" % (profile, rate / 1e3, fmt, args.freq)
    check(peak < 127, "%s: receiver not overloaded (peak %d)" % (name, peak))
    s = spectrum(x)
    floor = statistics.median(s)
    top = max(range(100, N - 100), key=lambda k: s[k])    # not what is left of the offset
    f_top = (top if top < N // 2 else top - N) * hw_rate / N
    ppm = (f_top - want) / lo * 1e6
    line = s[top]
    check(line - floor > 40 and abs(ppm) < 60, "%s: the tone is the strongest line, %.1f dB over the floor, %+.1f ppm"
          % (name, line - floor, ppm))
    shift = f_top - want
    carrier = near(s, lo - lo_rx + shift, hw_rate)[1] - line
    mirror = near(s, lo - lo_rx + shift - offset, hw_rate)[1] - line
    check(carrier < -20 and mirror < -25, "%s: carrier %.1f dBc, mirror image %.1f dBc" % (name, carrier, mirror))
    if not wide:
        images = {}
        for m in range(-8, 9):
            f = m * rate + offset
            if m and abs(lo - lo_rx + shift + f) < hw_rate * 0.45:
                images[m] = near(s, lo - lo_rx + shift + f, hw_rate)[1] - line
        worst = max(images, key=images.get)
        check(images[worst] < -30, "%s: strongest image %.1f dBc, %+d times the rate" % (name, images[worst], worst))
    if wide:                                          # at high rates the HackRF itself loses samples now and then
        near_tone = lo + f_top - (lo - lo_rx) - 300e3
        x, _ = receive(near_tone, 4 * N)
        phase_rate, f_phase = RATE, 300e3
    else:
        phase_rate, f_phase = hw_rate, f_top
    rms, most = phase_jumps(x, f_phase, phase_rate, a.block)
    check(most < 0.5, "%s: phase unbroken for %.0f ms, rms %.3f rad, largest step %.3f rad"
          % (name, len(x) / phase_rate * 1e3, rms, most))
    if loop:
        p.send_signal(signal.SIGINT)
    out = p.communicate(timeout=20)[0].strip()
    check(p.returncode == 0 and "underrun 0, lost 0," in out, "%s: %s" % (name, out))
    x, _ = receive(lo_rx, 2 * N, hw_rate)
    left = near(spectrum(x), f_top, hw_rate)[1]
    check(left < line - 35, "%s: after the end %.1f dB below the tone" % (name, line - left))
    return line, f_top, lo_rx, hw_rate


def level_and_death(args):
    line, f_top, lo_rx, rate = None, None, None, RATE
    levels = {}
    rate, fmt, _ = PROFILES[next(iter(TX.profiles))]
    path = tone_file(rate, fmt, False, 8)
    for level in (args.level, args.level - 6, args.level - 12):
        p = sender(args, next(iter(TX.profiles)), path, level)
        time.sleep(1.2 if not hwlib.caps().uart else 2.5)
        lo_rx = args.freq * 1e6 - 300e3
        # the weakest of three: packets of others are short
        levels[level] = min(max(spectrum(receive(lo_rx, 2 * N)[0])[100:N - 100]) for _ in range(3))
        if level != args.level - 12:
            p.send_signal(signal.SIGINT)
            p.communicate(timeout=10)
    a, b, c = levels.values()
    check(abs(a - b - 6) < 1.5 and abs(b - c - 6) < 1.5,
          "level control: steps of 6 dB measured as %.1f and %.1f dB" % (a - b, b - c))
    p.kill()
    p.wait()
    time.sleep(0.8)                                   # 10.4: 500 ms
    s = spectrum(receive(lo_rx, 2 * N)[0])
    left = max(s[100:N - 100])
    check(left < c - 20, "the host died: carrier gone within 0.8 s (%.1f dB lower)" % (c - left))


ap = argparse.ArgumentParser()
hwlib.options(ap)
ap.add_argument("--freq", type=float, default=2440)
ap.add_argument("--level", type=float, default=0)
ap.add_argument("--vga", type=int, default=14, help="receive gain of the HackRF; more for a weak transmitter")
ap.add_argument("--lna", type=int, help="first receive gain of the HackRF: 0 to 40 in steps of 8")
ap.add_argument("--block", type=int, default=128, help="samples per phase value; more for a weak signal")
ap.add_argument("--format", help="default: ci16 if the profile has it")
ap.add_argument("profiles", nargs="*", type=int)
a = ap.parse_args()
hwlib.use(a)
TX = hwlib.caps().tx
limit = min(35 if hwlib.caps().chip == "ESP32" else 4, TX.gain[1])     # a receiver close by takes no more
for i, q in sorted(TX.profiles.items(), key=lambda kv: (kv[1].kind == "loop", kv[0])):
    if not a.format or a.format in q.formats:
        PROFILES[i] = (q.rate, a.format or q.formats[0], q.kind == "loop")
if not any(lo <= a.freq * 1e6 <= hi for lo, hi in TX.bands) or a.level > limit:
    ap.error("outside the bands of the device, or above %g dB" % limit)
for n in a.profiles or list(PROFILES):
    one(a, n)
if not a.profiles or next(iter(TX.profiles)) in a.profiles:
    level_and_death(a)
finish()
