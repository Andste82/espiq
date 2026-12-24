#!/usr/bin/env python3
# SPDX-License-Identifier: CC0-1.0
"""Writes the *.txt files of this folder (README.md describes them) from PROTOCOL.md alone, independent of the C code
of ESPIQ. Run: python3 gen_vectors.py"""
import math, os, struct, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SIZES = {"u8": "<B", "u16": "<H", "u24": "<I", "u32": "<I", "u64": "<Q", "i16": "<h", "i32": "<i"}


def crc8(b):
    c = 0
    for x in b:
        c ^= x
        for _ in range(8):
            c = ((c << 1) ^ 0x07) & 0xFF if c & 0x80 else (c << 1) & 0xFF
    return c


def frame(kind, sid, aux, payload, pcrc=True):
    h = bytes([0xA5, kind << 4 | sid << 1 | pcrc]) + struct.pack("<H", len(payload)) + struct.pack("<I", aux)[:3]
    return h + bytes([crc8(h)]) + payload + (struct.pack("<I", zlib.crc32(payload)) if pcrc else b"")


def pack(fields):
    """fields: "name:type=value ...", the notation of the files."""
    out = b""
    for f in fields.split():
        kind, value = f.split(":", 1)[1].split("=", 1)
        if kind == "str": out += value.encode()
        elif kind == "hex": out += bytes.fromhex(value)
        else: out += struct.pack(SIZES[kind], int(value, 0))[:3 if kind == "u24" else None]
    return out


def item(key, scope, value):
    v = pack(value)
    return struct.pack("<HBB", key, scope, len(v)) + v


def write(name, lines):
    with open(os.path.join(HERE, name), "w", newline="\n") as f:
        f.writelines(line + "\n" for line in lines)


# ---------- check values ----------
def ramp(n): return bytes(k & 255 for k in range(n))


write("crc.txt", [f"{n} {b.hex() or '-'} {crc8(b):02x} {zlib.crc32(b):08x}" for n, b in [
    ("check", b"123456789"), ("empty", b""), ("one_zero", b"\0"), ("one_ff", b"\xff"), ("ramp_256", ramp(256))]])
assert crc8(b"123456789") == 0xF4 and zlib.crc32(b"123456789") == 0xCBF43926

# ---------- items: name, key, scope, value ----------
ITEMS = [
    # 6.2 device information
    ("INFO_PROTO", 0x0001, 255, "major:u8=1 minor:u8=0"),
    ("INFO_CHIP", 0x0002, 255, "chip:u16=23 revision:u16=100"),
    ("INFO_FW", 0x0003, 255, "text:str=0.1.0"),
    ("INFO_BUILD", 0x0004, 255, "text:str=example"),
    ("INFO_SERIAL", 0x0005, 255, "text:str=00:11:22:33:44:55"),
    ("INFO_REF_CLOCK", 0x0006, 255, "hz:u32=48000000"),
    ("INFO_MAX_PAYLOAD", 0x0007, 255, "bytes:u16=4096"),
    ("INFO_TRANSPORT", 0x0008, 255, "transport:u8=0 baud:u32=0"),
    ("INFO_FLAGS", 0x0009, 255, "flags:u32=6"),
    ("INFO_BOOT_ID", 0x000A, 255, "boot_id:u32=0x1234567"),
    # 5.3
    ("ERR_DETAIL", 0x00FF, 0, "key:u16=0x0100 reason:u16=2"),
    # 6.3 capabilities
    ("CAP_STREAM", 0x0040, 0, "dir:u8=0 name:str=rx"),
    ("CAP_FREQ_RANGE", 0x0041, 0,
     "min:u64=2400000000 max:u64=2500000000 default:u64=2440000000 step:u32=1000 verified:u8=1"),
    ("CAP_PROFILE", 0x0042, 0,
     "id:u16=0 rate_num:u32=78125 rate_den:u32=1 usable_bw:u32=62500 alias_cdb:u16=3850 flags:u16=1 formats:u8=3 "
     "default_format:u8=0 frame_default:u16=16 frame_multiple:u16=1 max_samples:u32=0 length_multiple:u32=1 "
     "native_num:u32=20000000 native_den:u32=1 load_permille:u16=700 bands:u16=1 name:str=78k"),
    ("CAP_GAIN", 0x0043, 0, "band:u8=255 min:i32=0 max:i32=8100 step:i32=100 default:i32=7600 kind:u8=2"),
    ("CAP_BW_RANGE", 0x0044, 0, "min:u32=5000000 max:u32=20000000 step:u32=1000000"),
    ("CAP_BW_VALUE", 0x0045, 0, "hz:u32=20000000"),
    ("CAP_LIVE_KEYS", 0x0046, 0, "key:u16=0x0100"),
    ("CAP_AGC", 0x0047, 0, "flags:u8=1"),
    ("CAP_TUNE_TIME", 0x0048, 0, "tune_us:u32=1300 band_change_us:u32=3500"),
    ("CAP_ANTENNA", 0x0049, 0, "name:str=internal"),
    ("CAP_TX_BUFFER", 0x004A, 1, "ring:u32=512 reserve:u32=128"),
    ("CAP_LEVEL", 0x004B, 0, "band:u8=255 format:u8=0 full_scale:i32=16384"),
    ("CAP_CORR", 0x004C, 0, "dc_modes:u8=3 iq_modes:u8=3 calibrate:u8=0"),
    ("CAP_DUPLEX", 0x0060, 255, "full:u8=0 switch_us:u32=1000"),
    ("CAP_SENSORS", 0x0061, 255, "key:u16=0x0120"),
    ("CAP_THROUGHPUT", 0x0062, 255, "up:u32=800000 down:u32=500000"),
    # 5.5 settings
    ("FREQ", 0x0100, 0, "hz:u64=5500000000"),
    ("FREQ_CORR", 0x0101, 255, "ppb:i32=-2500"),
    ("PROFILE", 0x0102, 0, "id:u16=0"),
    ("FORMAT", 0x0103, 0, "format:u8=1"),
    ("BANDWIDTH", 0x0104, 0, "hz:u32=0"),
    ("GAIN_MODE", 0x0105, 0, "mode:u8=0"),
    ("GAIN", 0x0106, 0, "cdb:i32=7600"),
    ("DIG_GAIN", 0x0107, 1, "cdb:i32=-600"),
    ("LO_OFFSET", 0x0108, 0, "hz:i32=-250000"),
    ("DC_CORR", 0x0109, 0, "mode:u8=1"),
    ("IQ_CORR", 0x010A, 0, "mode:u8=1"),
    ("ANTENNA", 0x010B, 0, "index:u8=0"),
    ("FRAME_SAMPLES", 0x0110, 0, "samples:u16=256"),
    ("DATA_CRC", 0x0111, 0, "on:u8=1"),
    ("SINFO_PERIOD", 0x0112, 0, "ms:u16=100"),
    ("TEMP", 0x0120, 255, "centi_c:i16=-550"),
    # 7.2, 10.1 start items
    ("START_COUNT", 0x0200, 0, "samples:u64=0x123456789"),
    ("TX_PREBUF", 0x0202, 1, "samples:u32=256"),
    ("TX_REPEAT", 0x0204, 1, "times:u32=10"),
]
write("items.txt", [f"{n} {item(k, s, v).hex()} key:u16={k:#06x} scope:u8={s} len:u8={len(pack(v))} {v}"
                    for n, k, s, v in ITEMS])
KEY = {n: k for n, k, _, _ in ITEMS}
EXAMPLE = {n: item(k, s, v) for n, k, s, v in ITEMS}


def it(name, scope, value): return item(KEY[name], scope, value)


# ---------- payloads ----------
OP = {"PING": 1, "GET_INFO": 2, "GET_CAPS": 3, "GET": 0x10, "SET": 0x11, "STREAM_START": 0x20, "STREAM_STOP": 0x21,
      "CALIBRATE": 0x30, "REBOOT": 0x40, "LINK_BAUD": 0x41, "REG_READ": 0xF0, "REG_WRITE": 0xF1}
BOOT_ID = 0x1234567
FIELDS = []                    # (frame name, fields of its payload)


def cmd(seq, op, args=b""): return frame(1, 0, seq, struct.pack("<H", OP[op]) + args)
def rsp(seq, op, status=0, results=b""): return frame(2, 0, seq, struct.pack("<HH", OP[op], status) + results)


def sinfo_fields(index, epoch, state, dropped=0, retunes=0, freq=2440000000, gain=7600, missed=0, flags=0):
    return (f"index:u64={index} epoch:u32={epoch} state:u8={state} format:u8=0 profile:u16=0 "
            f"dev_time_us:u64={1000000 + index * 1000000 // 78125} rate_num:u32=78125 rate_den:u32=1 freq:u64={freq} "
            f"gain:i32={gain} flags:u32={flags} dropped:u64={dropped} missed:u64={missed} retunes:u64={retunes} "
            f"boot_id:u32={BOOT_ID:#x} reserved:u32=0")


def txstat_fields(state, play, contig, credit, epoch=1, underrun=0, lost=0, discarded=0, crc_err=0):
    return (f"state:u8={state} reserved:u24=0 epoch:u32={epoch} play:u64={play} contig:u64={contig} "
            f"credit:u64={credit} underrun:u64={underrun} lost:u64={lost} discarded:u64={discarded} "
            f"crc_err:u64={crc_err} boot_id:u32={BOOT_ID:#x} reserved2:u32=0")


def state_fields(sid, state, reason): return f"code:u16=2 sid:u8={sid} state:u8={state} reason:u16={reason}"


def sinfo(*a, **k): return frame(5, 0, 0, pack(sinfo_fields(*a, **k)))
def txstat(*a, **k): return frame(6, 1, 0, pack(txstat_fields(*a, **k)))
def state(*a): return frame(3, 0, 0, pack(state_fields(*a)))


# ---------- single frames ----------
token = bytes(range(0x10, 0x18))
pair = lambda name, scope: struct.pack("<HB", KEY[name], scope)
V = [
    ("cmd_ping", cmd(0x1234, "PING", token)),
    ("rsp_ping", rsp(0x1234, "PING", 0, token)),
    ("cmd_get_info", cmd(1, "GET_INFO", struct.pack("<H", 4096))),
    ("cmd_get_caps_p1", cmd(2, "GET_CAPS", struct.pack("<H", 1))),
    ("cmd_set_freq", cmd(3, "SET", b"\0" + it("FREQ", 0, "hz:u64=2440000000"))),
    ("evt_boot", frame(3, 0, 0, pack("code:u16=1 reason:u32=1"))),
    ("data_rx_nocrc", frame(4, 0, 0xABCDEF, bytes(range(16)), False)),
    ("data_tx_crc_sid1", frame(4, 1, 0x100, bytes(range(16, 32)))),
    ("rsp_empty_payload_err", frame(2, 0, 0xFFFF, struct.pack("<HH", 0x7777, 1))),
    ("cmd_ping_empty", cmd(0, "PING")),
    ("cmd_get", cmd(4, "GET", pair("FREQ", 0) + pair("TEMP", 255))),
    ("rsp_get", rsp(4, "GET", 0, it("FREQ", 0, "hz:u64=2440000000") + it("TEMP", 255, "centi_c:i16=-550"))),
    ("cmd_set_restart", cmd(5, "SET", b"\1" + it("PROFILE", 0, "id:u16=0") + it("FORMAT", 0, "format:u8=1"))),
    ("cmd_set_out_of_range", cmd(6, "SET", b"\0" + it("FREQ", 0, "hz:u64=2600000000"))),
    ("rsp_set_out_of_range", rsp(6, "SET", 4, EXAMPLE["ERR_DETAIL"])),
    ("cmd_start_count", cmd(7, "STREAM_START", b"\0" + it("START_COUNT", 0, "samples:u64=4096"))),
    ("rsp_start", rsp(7, "STREAM_START", 0, struct.pack("<I", 1))),
    ("cmd_start_loop", cmd(8, "STREAM_START", b"\1" + it("START_COUNT", 1, "samples:u64=256") + EXAMPLE["TX_REPEAT"])),
    ("rsp_start_busy_radio", rsp(8, "STREAM_START", 7)),
    ("cmd_stop", cmd(9, "STREAM_STOP", b"\0")),
    ("rsp_stop", rsp(9, "STREAM_STOP")),
    ("rsp_stop_idle", rsp(9, "STREAM_STOP", 8)),
    ("cmd_calibrate", cmd(10, "CALIBRATE", b"\0\3")),
    ("rsp_calibrate_unsupported", rsp(10, "CALIBRATE", 5)),
    ("cmd_reboot", cmd(11, "REBOOT", b"\0")),
    ("rsp_reboot", rsp(11, "REBOOT")),
    ("cmd_link_baud", cmd(12, "LINK_BAUD", struct.pack("<I", 2000000))),
    ("rsp_link_baud", rsp(12, "LINK_BAUD", 0, struct.pack("<I", 2000000))),
    ("cmd_reg_read", cmd(13, "REG_READ", struct.pack("<IH", 0x60001000, 2))),
    ("rsp_reg_read", rsp(13, "REG_READ", 0, struct.pack("<II", 0x11223344, 0xDEADBEEF))),
    ("cmd_reg_write", cmd(14, "REG_WRITE", struct.pack("<III", 0x60001000, 0xAB00, 0xFF00))),
    ("rsp_reg_write", rsp(14, "REG_WRITE", 0, struct.pack("<I", 0x1122AB44))),
    ("data_sid7", frame(4, 7, 0xFFFFFF, bytes(4), False)),
    ("data_ci16", frame(4, 0, 0, struct.pack("<8h", 1, -1, 32767, -32768, 0, 256, -256, 2))),
    ("data_ci8", frame(4, 0, 0, struct.pack("<8b", 1, -1, 127, -128, 0, 16, -16, 2))),
    ("cmd_ping_64", cmd(15, "PING", ramp(64))),
]
for name, kind, sid, fields in [
    ("evt_stream_ended", 3, 0, state_fields(0, 3, 1)),
    ("evt_stream_dead_man", 3, 0, state_fields(1, 4, 4)),
    ("evt_log", 3, 0, "code:u16=3 level:u8=2 text:str=ready"),
    ("evt_fault", 3, 0, "code:u16=4 fault:u16=1 text:str=pll"),
    ("sinfo", 5, 0, sinfo_fields(0x123456789A, 7, 2, 256, 3, 5500000000, 6000, 1, 3)),
    ("txstat", 6, 1, txstat_fields(2, 0x100000010, 0x100000180, 0x100000190, 9, 16, 32, 48, 2)),
]:
    V.append((name, frame(kind, sid, 0, pack(fields))))
    FIELDS.append((name, fields))
FIELDS.insert(0, ("evt_boot", "code:u16=1 reason:u32=1"))
write("frames.txt", [f"{n} {b.hex()}" for n, b in V])
write("payloads.txt", [f"{n} {f}" for n, f in FIELDS])
F = dict(V)


# ---------- receiver: name, input, what it accepts ----------
def bad(b, at, mask=1): return b[:at] + bytes([b[at] ^ mask]) + b[at + 1:]


def case(name, data, accepted, discarded=0, crc_errors=0):
    return f"{name} {data.hex()} {','.join(a.hex() for a in accepted) or '-'} {discarded} {crc_errors}"


ping, pong, data_p0, data_p1 = F["cmd_ping"], F["rsp_ping"], F["data_rx_nocrc"], F["data_tx_crc_sid1"]
boot = b"ESP-ROM:esp32c5\r\n\xA5\xA5 boot:0x18\r\n"
false_header = frame(4, 0, 0, b"\0" * 20, False)[:8]
sync_payload = frame(1, 0, 1, struct.pack("<H", 1) + pong)      # a whole frame inside the payload of another
long_control = frame(2, 0, 1, struct.pack("<HH", 1, 0) + bytes(1021))
write("receiver.txt", [
    case("clean", ping + pong + data_p0, [ping, pong, data_p0]),
    case("boot_output", boot + ping, [ping], len(boot)),
    case("bad_hcrc", bad(ping, 7) + pong, [pong], len(ping)),
    case("bad_pcrc", bad(ping, 12) + pong, [pong], len(ping), 1),
    case("bad_pcrc_data", bad(data_p1, 12) + pong, [pong], len(data_p1), 1),
    case("reserved_kind_0", frame(0, 0, 0, b"") + pong, [pong], 12),
    case("reserved_kind_7", frame(7, 0, 0, b"") + pong, [pong], 12),
    case("cmd_without_pcrc", frame(1, 0, 1, b"\1\0", False) + pong, [pong], 10),
    case("rsp_with_sid", frame(2, 3, 1, b"\1\0\0\0") + pong, [pong], 16),
    case("control_above_1024", long_control + pong, [pong], len(long_control)),
    case("false_header_after_garbage", b"\0" + false_header + pong + data_p0 + ping, [pong, data_p0, ping], 9),
    case("p0_after_garbage", b"\0" + data_p0 + pong, [data_p0, pong], 1),
    case("p0_then_pause", b"\0" + data_p0, [data_p0], 1),
    case("frame_inside_payload", sync_payload + ping, [sync_payload, ping]),
    case("cut_frame", ping[:9] + pong + ping, [pong, ping], 9, 1),
])

# ---------- index extension (7.3): expected index, aux, 64-bit index ----------
W = 1 << 24


def extend(e, aux):
    return min((n for n in ((e // W + d) * W + aux for d in (-1, 0, 1)) if n >= 0), key=lambda n: abs(n - e))


write("index.txt", [f"{e} {a} {extend(e, a)}" for e, a in [
    (0, 0), (0, 256), (W - 256, W - 256), (W, 0), (W - 256, 0), (W - 256, 512), (3 * W + 5, 4), (3 * W + 5, 6),
    (3 * W, W - 1), (0x123456789A, 0x56789A), (0x123456789A, 0x56799A), (0x1234FFFF00, 0x000100),
    (5 * W + 100, 100 + (1 << 22)),
    (1 << 40, 0)]])


# ---------- sequences (11) ----------
class Seq:
    def __init__(self, first): self.seq, self.lines = first, []

    def host(self, name, b): self.lines.append(f"host {name} {b.hex()}")
    def device(self, name, b): self.lines.append(f"device {name} {b.hex()}")

    def command(self, op, args=b"", results=b"", status=0, note=""):
        name = op.lower() + note
        self.host("cmd_" + name, cmd(self.seq, op, args))
        self.device("rsp_" + name, rsp(self.seq, op, status, results))
        self.seq = (self.seq + 1) & 0xFFFF


def scoped(names, sid): return b"".join(EXAMPLE[n][:2] + bytes([sid]) + EXAMPLE[n][3:] for n in names)


INFO = b"".join(EXAMPLE[n] for n in EXAMPLE if n.startswith("INFO_"))
TX_PROFILE = next(v for n, _, _, v in ITEMS if n == "CAP_PROFILE")
TX_PROFILE = TX_PROFILE.replace("frame_default:u16=16", "frame_default:u16=0")
RX_CAPS = scoped(["CAP_STREAM", "CAP_FREQ_RANGE", "CAP_PROFILE", "CAP_GAIN", "CAP_LIVE_KEYS"], 0) \
    + it("CAP_LIVE_KEYS", 0, "key:u16=0x0106") + scoped(["CAP_TUNE_TIME", "CAP_LEVEL"], 0) \
    + it("CAP_LEVEL", 0, "band:u8=255 format:u8=1 full_scale:i32=128")
TX_CAPS = it("CAP_STREAM", 1, "dir:u8=1 name:str=tx") + scoped(["CAP_FREQ_RANGE"], 1) \
    + it("CAP_PROFILE", 1, TX_PROFILE) \
    + scoped(["CAP_TUNE_TIME", "CAP_TX_BUFFER", "CAP_LEVEL"], 1) \
    + it("CAP_LEVEL", 1, "band:u8=255 format:u8=1 full_scale:i32=128") \
    + EXAMPLE["CAP_DUPLEX"] + EXAMPLE["CAP_THROUGHPUT"]


def discover(s):
    s.command("PING", token, token)
    s.command("GET_INFO", struct.pack("<H", 4096), INFO)
    s.command("GET_CAPS", struct.pack("<H", 0), struct.pack("<H", 1) + RX_CAPS, note="_0")
    s.command("GET_CAPS", struct.pack("<H", 1), struct.pack("<H", 0) + TX_CAPS, note="_1")
    s.command("STREAM_STOP", b"\0", status=8, note="_0")
    s.command("STREAM_STOP", b"\1", status=8, note="_1")


def tone(index, n):
    """I + jQ, a quarter of full scale, fs / 16 above the centre."""
    return b"".join(struct.pack("<2h", round(4096 * math.cos(2 * math.pi * k / 16)),
                                round(4096 * math.sin(2 * math.pi * k / 16))) for k in range(index, index + n))


def data(sid, index, n): return frame(4, sid, index % W, tone(index, n), False)


s = Seq(0xFFFE)                # seq wraps on the way
discover(s)
wanted = it("PROFILE", 0, "id:u16=0") + it("FREQ", 0, "hz:u64=2441000000") + it("GAIN", 0, "cdb:i32=6000")
s.command("SET", b"\0" + wanted,
          it("FREQ", 0, "hz:u64=2441000000") + it("PROFILE", 0, "id:u16=0") + it("FORMAT", 0, "format:u8=0")
          + it("GAIN", 0, "cdb:i32=6000") + it("FRAME_SAMPLES", 0, "samples:u16=16") + it("DATA_CRC", 0, "on:u8=0")
          + it("SINFO_PERIOD", 0, "ms:u16=100"))
s.command("STREAM_START", b"\0", struct.pack("<I", 1))
rx = dict(freq=2441000000, gain=6000)
s.device("sinfo_running", sinfo(0, 1, 2, **rx))
s.device("evt_running", state(0, 2, 0))
s.device("data_0", data(0, 0, 16))
s.device("data_16", data(0, 16, 16))
s.device("data_48_after_gap", data(0, 48, 16))           # 32 .. 47 were dropped
s.device("sinfo_periodic", sinfo(64, 1, 2, 16, **rx))
s.device("data_64", data(0, 64, 16))
s.host("cmd_stream_stop", cmd(s.seq, "STREAM_STOP", b"\0"))
s.device("rsp_stream_stop", rsp(s.seq, "STREAM_STOP"))
s.device("data_80_queued", data(0, 80, 16))
s.device("sinfo_idle", sinfo(96, 1, 0, 16, **rx))
s.device("evt_idle", state(0, 0, 0))
write("sequence_rx.txt", s.lines)

s = Seq(1)
discover(s)
wanted = it("PROFILE", 1, "id:u16=0") + it("FREQ", 1, "hz:u64=2441000000") + it("DIG_GAIN", 1, "cdb:i32=-600")
s.command("SET", b"\0" + wanted,
          it("FREQ", 1, "hz:u64=2441000000") + it("PROFILE", 1, "id:u16=0") + it("FORMAT", 1, "format:u8=0")
          + it("DIG_GAIN", 1, "cdb:i32=-600") + it("DATA_CRC", 1, "on:u8=0"))
s.command("STREAM_START", b"\1", struct.pack("<I", 1))
s.device("txstat_prebuf", txstat(1, 0, 0, 384))
s.device("evt_prebuf", state(1, 1, 0))
for k in (0, 128, 256): s.host(f"data_{k}", data(1, k, 128))
s.device("txstat_running", txstat(2, 0, 384, 384))
s.device("evt_running", state(1, 2, 0))
s.device("txstat_periodic", txstat(2, 128, 384, 512))
s.host("data_384", data(1, 384, 128))
s.device("txstat_periodic", txstat(2, 256, 512, 640))
s.host("cmd_stream_stop", cmd(s.seq, "STREAM_STOP", b"\1"))
s.device("rsp_stream_stop", rsp(s.seq, "STREAM_STOP"))
s.device("txstat_idle", txstat(0, 300, 512, 684))
s.device("evt_idle", state(1, 0, 0))
write("sequence_tx.txt", s.lines)
