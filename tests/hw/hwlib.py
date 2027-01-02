# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Shared parts of the hardware tests: captures through the espiq CLI, spectra, the HackRF as a carrier source.
Standard library only."""
import cmath, contextlib, math, os, re, shutil, statistics, struct, subprocess, sys, tempfile, time, types

ESPIQ = "build/hostside/espiq"
PORT = None              # as the CLI takes it, None = search
TMP = tempfile.mkdtemp()
failures = []


def check(ok, text):
    print(("ok    " if ok else "FAIL  ") + text, flush=True)
    if not ok:
        failures.append(text)


def options(ap):
    """The arguments every script has."""
    ap.add_argument("--espiq", default=ESPIQ)
    ap.add_argument("-p", "--port", help="as for the CLI; needed when several devices are attached")


def use(args):
    global ESPIQ, PORT
    ESPIQ, PORT = args.espiq, args.port


def cli(*args):
    return [ESPIQ] + (["-p", PORT] if PORT else []) + [str(a) for a in args]


# dB: what folds into the usable band of an RX profile is weaker by this much (HARDWARE-ACCESS-*.md); 30 for all others
ALIAS = {"ESP32-C5": {21: 38, 42: 38, 63: 38, 83: 38, 125: 38, 167: 38, 20: 10, 40: 24, 80: 24},
         "ESP32-C6": {80: 24, 40: 27},
         "ESP32-S3": dict.fromkeys((21, 42, 63, 83, 125, 167, 250, 333, 400), 50) | {80: 24},
         "ESP32-S31": {21: 38, 42: 38, 63: 38, 83: 38, 125: 38, 167: 38, 40: 24, 80: 24},
         "ESP32": {16: 32, 40: 27, 80: 34, 21: 50, 42: 50, 63: 50, 83: 50, 125: 47, 167: 43}}
_caps = None
tuned = 0.0              # Hz: what the device reported for the last capture; its grid can be coarser than 1 kHz


def caps():
    """What the device says about itself: .chip, .uart and per direction .rx, .tx: .bands (Hz), .gain (dB: least,
    most, step, default), .full (full scale per format), .profiles by id (.rate, .usable, .kind, .formats,
    and for rx .alias)."""
    global _caps
    if _caps:
        return _caps
    info, text = (subprocess.run(cli(c), capture_output=True, text=True, timeout=30) for c in ("info", "caps"))
    if info.returncode or text.returncode:
        sys.exit("no capabilities: " + info.stderr + text.stderr)
    _caps = types.SimpleNamespace(chip=re.search(r"chip +(\S+)", info.stdout)[1], uart="UART" in info.stdout)
    side = None
    for line in text.stdout.splitlines():
        if m := re.match(r"(RX|TX)$", line):
            side = types.SimpleNamespace(bands=[], gain=None, full={}, profiles={})
            setattr(_caps, m[1].lower(), side)
        elif m := re.match(r" +band \d+: ([\d.]+)-([\d.]+) MHz", line):
            side.bands.append((float(m[1]) * 1e6, float(m[2]) * 1e6))
        elif m := re.match(r" +profile (\d+): ([\d.]+) kSa/s, usable ([\d.]+) kHz, formats([ \w]+), (\w+)", line):
            side.profiles[int(m[1])] = types.SimpleNamespace(
                rate=float(m[2]) * 1e3, usable=float(m[3]) * 1e3, kind=m[5], formats=m[4].split(),
                alias=ALIAS.get(_caps.chip, {}).get(int(m[1]), 30))
        elif m := re.match(r" +gain: (-?[\d.]+)\.\.(-?[\d.]+) dB step ([\d.]+), default (-?[\d.]+)", line):
            side.gain = tuple(map(float, m.groups()))
        elif m := re.match(r" +full scale (\w+): (\d+)", line):
            side.full[m[1]] = int(m[2])
    return _caps


def snapshots():
    """Ids of the slowest and the fastest snapshot profile. The continuous profiles start from the slowest rate."""
    s = sorted((p.rate, i) for i, p in caps().rx.profiles.items() if p.kind == "snapshot")
    return s[0][1], s[-1][1]


def band(hz):
    return next((b for b in caps().rx.bands if b[0] <= hz <= b[1]), None) or sys.exit("%g Hz is in no band" % hz)


def capture(profile, lo, n, gain=76, fmt="ci16"):
    """n samples with full scale 1, DC removed. Any gap is an error; on a UART the line itself can lose a frame, so
    there a capture with a gap is taken again, twice at most."""
    path = os.path.join(TMP, "s.iq")
    global tuned
    wide = fmt != "ci8"                      # ci10 has the scale of ci16 in the file
    full = caps().rx.full["ci16" if wide else fmt]
    for _ in range(3 if caps().uart else 1):
        r = subprocess.run(cli("rx", "-P", profile, "-n", n, "-f", round(lo), "-g", gain, "-F", fmt, "-o", path),
                           capture_output=True, text=True, timeout=30)
        if not r.returncode or "gaps 0," in r.stdout:
            break
        print("      a frame was damaged on the line: " + r.stdout.strip(), flush=True)
    if r.returncode:
        sys.exit("espiq rx failed: " + r.stdout + r.stderr)
    tuned = float(re.search(r"([\d.]+) MHz", r.stdout)[1]) * 1e6
    with open(path, "rb") as f:
        v = struct.unpack("<%d%s" % (2 * n, "h" if wide else "b"), f.read())
    # A receiver always shows noise. Many equal samples in a row mean that it, or the capture engine, stood still. In
    # ci8 the noise can be below one step, then some hundred equal samples happen by chance: 2048 are needed, and
    # enough gain.
    # A strong packet of somebody else drives the converter to its end: equal samples there are no standstill.
    run = 128 if wide else 4096
    ends = [(min(v[c::2]), max(v[c::2])) for c in (0, 1)]
    loud = gain + 20 * math.log10(full / 128)
    for k in range(0, 2 * n - run + 1, run) if wide or loud >= 60 else ():
        if (len(set(v[k:k + run:2])) == 1 and len(set(v[k + 1:k + run:2])) == 1
                and not (max(abs(c) for c in v[k:k + 2]) > full / 4 and v[k] in ends[0] and v[k + 1] in ends[1]
                         and all(low < high for low, high in ends))):
            keep = os.path.join(tempfile.gettempdir(), "espiq-constant-%d.iq" % time.time())
            shutil.copy(path, keep)
            check(False, "constant samples from index %d, profile %d, LO %.6f MHz; kept as %s"
                  % (k // 2, profile, lo / 1e6, keep))
            break
    s = 1 / full
    x = [complex(v[2 * k] * s, v[2 * k + 1] * s) for k in range(n)]
    m = sum(x) / n
    return [c - m for c in x]


def window(n):
    return [0.5 - 0.5 * math.cos(2 * math.pi * (k + 0.5) / n) for k in range(n)]


def fft(x):
    n = len(x)
    if n == 1:
        return x
    e, o = fft(x[::2]), fft(x[1::2])
    t = [cmath.exp(-2j * math.pi * k / n) * o[k] for k in range(n // 2)]
    return [e[k] + t[k] for k in range(n // 2)] + [e[k] - t[k] for k in range(n // 2)]


def level(x, rate, f):
    """Amplitude at frequency f in dB re full scale."""
    n = len(x)
    w = cmath.exp(-2j * math.pi * f / rate)
    acc, ph = 0, 1
    for c, g in zip(x, window(n)):
        acc += c * g * ph
        ph *= w
    return 20 * math.log10(abs(acc) / (n / 2) + 1e-12)


def spectrum(x):
    """dB re full scale per bin, length padded to a power of two; bin k is k * rate / len, negative ones at the end."""
    n = 1 << (len(x) - 1).bit_length()
    s = fft([c * g for c, g in zip(x, window(len(x)))] + [0] * (n - len(x)))
    return [20 * math.log10(abs(c) / (len(x) / 2) + 1e-12) for c in s]


def strongest(x, rate):
    """Frequency of the strongest line and its height over the median."""
    s = spectrum(x)
    n = len(s)
    k = max(range(n), key=lambda i: s[i])
    return (k if k < n // 2 else k - n) * rate / n, s[k] - statistics.median(s)


@contextlib.contextmanager
def carrier(hz, amp, seconds, on=True):
    """An unmodulated carrier at minimum level: RF amplifier off, TX VGA 0. The HackRF has spurs at multiples of its
    sample rate beside the carrier; at 2 MHz they would lie where a CIC filter has its weak spots."""
    p, rate = None, 2300000
    try:
        if on:
            p = subprocess.Popen(["hackrf_transfer", "-c", str(amp), "-f", str(round(hz)), "-s", str(rate), "-x", "0",
                                  "-a", "0", "-n", str(round(seconds * rate))],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            time.sleep(1.2)
            if p.poll() is not None:
                sys.exit("hackrf_transfer ended: " + p.stderr.read().decode(errors="replace")[-300:])
        yield
    finally:
        if p and p.poll() is None:
            p.terminate()
            p.wait(5)


def hackrf_reset():
    """Under WSL the HackRF sometimes delivers nothing until its USB link is reset. Not while anybody has it open."""
    import fcntl, glob
    for d in glob.glob("/sys/bus/usb/devices/*"):
        try:
            with open(d + "/idVendor") as v, open(d + "/busnum") as b, open(d + "/devnum") as n:
                if v.read().strip() != "1d50":
                    continue
                node = "/dev/bus/usb/%03d/%03d" % (int(b.read()), int(n.read()))
        except OSError:
            continue
        for link in glob.glob("/proc/[0-9]*/fd/*"):
            try:
                if os.readlink(link) == node:
                    sys.exit("the HackRF is in use by process " + link.split("/")[2])
            except OSError:
                pass
        fd = os.open(node, os.O_WRONLY)
        fcntl.ioctl(fd, 0x5514, 0)               # USBDEVFS_RESET
        os.close(fd)
        time.sleep(0.5)


def finish():
    print("%d failures" % len(failures))
    sys.exit(1 if failures else 0)
