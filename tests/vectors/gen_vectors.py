#!/usr/bin/env python3
# SPDX-License-Identifier: CC0-1.0
"""Writes the *.txt files of this folder (README.md describes them) from PROTOCOL.md alone, independent of the C code
of ESPIQ. Run: python3 gen_vectors.py"""
import math, os, struct, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SIZES = {"u8": "<B", "u16": "<H", "u32": "<I", "u64": "<Q", "i32": "<i"}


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
        else: out += struct.pack(SIZES[kind], int(value, 0))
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
    # 5.2 information
    ("INFO_PROTO", 0x01, 255, "major:u8=1 minor:u8=0"),
    ("INFO_CHIP", 0x02, 255, "chip:u16=23 revision:u16=100"),
    ("INFO_FW", 0x03, 255, "text:str=0.1.0"),
    ("INFO_SERIAL", 0x04, 255, "text:str=00:11:22:33:44:55"),
    ("INFO_MAX_PAYLOAD", 0x05, 255, "bytes:u16=2048"),
    ("CAP_FREQ_RANGE", 0x10, 0, "min:u64=2400000000 max:u64=2500000000"),
    ("CAP_PROFILE", 0x11, 0,
     "id:u16=0 rate_num:u32=78125 rate_den:u32=1 usable_bw:u32=62500 formats:u8=3 max_samples:u32=0"),
    ("CAP_GAIN", 0x12, 0, "min:i32=0 max:i32=8100 step:i32=100 default:i32=7600 agc:u8=1"),
    ("CAP_LEVEL", 0x13, 0, "format:u8=0 full_scale:i32=16384"),
    # 5.4 settings
    ("FREQ", 0x20, 0, "hz:u64=5500000000"),
    ("FREQ_CORR", 0x21, 255, "ppb:i32=-2500"),
    ("PROFILE", 0x22, 0, "id:u16=0"),
    ("FORMAT", 0x23, 0, "format:u8=1"),
    ("GAIN_MODE", 0x24, 0, "mode:u8=0"),
    ("GAIN", 0x25, 1, "cdb:i32=-600"),
]
write("items.txt", [f"{n} {item(k, s, v).hex()} key:u16={k:#06x} scope:u8={s} len:u8={len(pack(v))} {v}"
                    for n, k, s, v in ITEMS])
KEY = {n: k for n, k, _, _ in ITEMS}
EXAMPLE = {n: item(k, s, v) for n, k, s, v in ITEMS}


def it(name, scope, value): return item(KEY[name], scope, value)


# ---------- payloads ----------
OP = {"PING": 1, "GET_INFO": 2, "SET": 3, "START": 4, "STOP": 5, "LINK_BAUD": 6, "REBOOT": 7}
FIELDS = []                    # (frame name, fields of its payload)


def cmd(seq, op, args=b""): return frame(1, 0, seq, struct.pack("<H", OP[op]) + args)
def rsp(seq, op, status=0, results=b""): return frame(2, 0, seq, struct.pack("<HH", OP[op], status) + results)


def ci10(*v):
    """I, Q, I, Q ... with 10 bits each, the first one in the lowest bits"""
    return sum((c & 0x3FF) << 10 * k for k, c in enumerate(v)).to_bytes(len(v) * 10 // 8, "little")


def start_fields(sid, tag, count=0, prebuf=0, repeat=0):
    return f"sid:u8={sid} tag:u32={tag} count:u64={count} prebuf:u32={prebuf} repeat:u32={repeat}"


def sinfo_fields(tag, state, index, freq=2440000000, gain=7600):
    return f"tag:u32={tag} state:u8={state} zero:u8=0 zero:u16=0 index:u64={index} freq:u64={freq} gain:i32={gain}"


def txstat_fields(tag, state, play, credit, underrun=0, lost=0):
    return (f"tag:u32={tag} state:u8={state} zero:u8=0 zero:u16=0 play:u64={play} credit:u64={credit} "
            f"underrun:u64={underrun} lost:u64={lost}")


def start(*a, **k): return pack(start_fields(*a, **k))
def sinfo(*a, **k): return frame(5, 0, 0, pack(sinfo_fields(*a, **k)))
def txstat(*a, **k): return frame(6, 1, 0, pack(txstat_fields(*a, **k)))


# ---------- single frames ----------
token = bytes(range(0x10, 0x18))
freq = it("FREQ", 0, "hz:u64=2440000000")
V = [
    ("cmd_ping", cmd(0x1234, "PING", token)),
    ("rsp_ping", rsp(0x1234, "PING", 0, token)),
    ("cmd_ping_empty", cmd(0, "PING")),
    ("cmd_ping_longest", cmd(0xFFFF, "PING", ramp(1020))),
    ("rsp_ping_longest", rsp(0xFFFF, "PING", 0, ramp(1020))),
    ("rsp_unknown_opcode", frame(2, 0, 1, struct.pack("<HH", 0x7777, 1))),
    ("cmd_get_info", cmd(1, "GET_INFO")),
    ("cmd_set_nothing", cmd(2, "SET")),
    ("cmd_set_freq", cmd(3, "SET", freq)),
    ("cmd_set_two", cmd(4, "SET", it("PROFILE", 0, "id:u16=0") + it("FORMAT", 0, "format:u8=1"))),
    ("cmd_set_out_of_range", cmd(5, "SET", it("FREQ", 0, "hz:u64=2600000000"))),
    ("rsp_set_out_of_range", rsp(5, "SET", 3)),
    ("rsp_start", rsp(6, "START")),
    ("rsp_start_state", rsp(7, "START", 4)),
    ("cmd_stop", cmd(8, "STOP")),
    ("rsp_stop", rsp(8, "STOP")),
    ("cmd_link_baud", cmd(9, "LINK_BAUD", struct.pack("<I", 2000000))),
    ("rsp_link_baud", rsp(9, "LINK_BAUD")),
    ("cmd_reboot", cmd(10, "REBOOT")),
    ("rsp_reboot", rsp(10, "REBOOT")),
    ("data_rx_nocrc", frame(4, 0, 0xABCDEF, bytes(range(16)), False)),
    ("data_tx_crc", frame(4, 1, 0x100, bytes(range(16, 32)))),
    ("data_ci16", frame(4, 0, 0, struct.pack("<8h", 1, -1, 32767, -32768, 0, 256, -256, 2))),
    ("data_ci8", frame(4, 0, 0, struct.pack("<8b", 1, -1, 127, -128, 0, 16, -16, 2))),
    ("data_ci10", frame(4, 0, 0, ci10(1, -1, 511, -512, 0, 64, -64, 2))),
]
for name, kind, sid, aux, fields in [
    ("cmd_start_rx", 1, 0, 6, "opcode:u16=4 " + start_fields(0, 0xCAFE0001)),
    ("cmd_start_rx_count", 1, 0, 6, "opcode:u16=4 " + start_fields(0, 2, 0x123456789)),
    ("cmd_start_tx", 1, 0, 6, "opcode:u16=4 " + start_fields(1, 3, 0, 4096)),
    ("cmd_start_loop", 1, 0, 6, "opcode:u16=4 " + start_fields(1, 4, 256, 0, 10)),
    ("log", 3, 0, 0, "level:u8=2 text:str=ready"),
    ("sinfo", 5, 0, 0, sinfo_fields(0xCAFE0001, 2, 0x123456789A, 5500000000, 6000)),
    ("sinfo_ended", 5, 0, 0, sinfo_fields(2, 3, 0x123456789)),
    ("txstat", 6, 1, 0, txstat_fields(3, 2, 0x100000010, 0x100000190, 16, 32)),
    ("txstat_silent", 6, 1, 0, txstat_fields(3, 5, 5000, 20360, 1000)),
]:
    V.append((name, frame(kind, sid, aux, pack(fields))))
    FIELDS.append((name, fields))
write("frames.txt", [f"{n} {b.hex()}" for n, b in V])
write("payloads.txt", [f"{n} {f}" for n, f in FIELDS])
F = dict(V)


# ---------- receiver: name, input, what it accepts ----------
def bad(b, at, mask=1): return b[:at] + bytes([b[at] ^ mask]) + b[at + 1:]


def case(name, data, accepted, discarded=0, crc_errors=0):
    return f"{name} {data.hex()} {','.join(a.hex() for a in accepted) or '-'} {discarded} {crc_errors}"


ping, pong, data_p0, data_p1 = F["cmd_ping"], F["rsp_ping"], F["data_rx_nocrc"], F["data_tx_crc"]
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
    case("rsp_with_sid", frame(2, 1, 1, b"\1\0\0\0") + pong, [pong], 16),
    case("data_with_sid_2", frame(4, 2, 1, bytes(4)) + pong, [pong], 16),
    case("control_above_1024", long_control + pong, [pong], len(long_control)),
    case("false_header_after_garbage", b"\0" + false_header + pong + data_p0 + ping, [pong, data_p0, ping], 9),
    case("p0_after_garbage", b"\0" + data_p0 + pong, [data_p0, pong], 1),
    case("p0_then_pause", b"\0" + data_p0, [data_p0], 1),
    case("frame_inside_payload", sync_payload + ping, [sync_payload, ping]),
    case("cut_frame", ping[:9] + pong + ping, [pong, ping], 9, 1),
])

# ---------- index extension (6.2): expected index, aux, 64-bit index ----------
W = 1 << 24


def extend(e, aux):
    return min((n for n in ((e // W + d) * W + aux for d in (-1, 0, 1)) if n >= 0), key=lambda n: abs(n - e))


write("index.txt", [f"{e} {a} {extend(e, a)}" for e, a in [
    (0, 0), (0, 256), (W - 256, W - 256), (W, 0), (W - 256, 0), (W - 256, 512), (3 * W + 5, 4), (3 * W + 5, 6),
    (3 * W, W - 1), (0x123456789A, 0x56789A), (0x123456789A, 0x56799A), (0x1234FFFF00, 0x000100),
    (5 * W + 100, 100 + (1 << 22)),
    (1 << 40, 0)]])


# ---------- sequences (8) ----------
class Seq:
    def __init__(self, first): self.seq, self.lines = first, []

    def host(self, name, b): self.lines.append(f"host {name} {b.hex()}")
    def device(self, name, b): self.lines.append(f"device {name} {b.hex()}")

    def command(self, op, args=b"", results=b""):
        self.host("cmd_" + op.lower(), cmd(self.seq, op, args))
        self.device("rsp_" + op.lower(), rsp(self.seq, op, 0, results))
        self.seq = (self.seq + 1) & 0xFFFF


INFO = b"".join(EXAMPLE[n] for n in EXAMPLE if n.startswith("INFO_"))
RX_CAPS = b"".join(EXAMPLE[n] for n in EXAMPLE if n.startswith("CAP_")) \
    + it("CAP_LEVEL", 0, "format:u8=1 full_scale:i32=128")
TX_CAPS = it("CAP_FREQ_RANGE", 1, "min:u64=2402000000 max:u64=2480000000") \
    + it("CAP_PROFILE", 1, next(v for n, _, _, v in ITEMS if n == "CAP_PROFILE")) \
    + it("CAP_GAIN", 1, "min:i32=-4000 max:i32=0 step:i32=1 default:i32=0 agc:u8=0") \
    + it("CAP_LEVEL", 1, "format:u8=0 full_scale:i32=16384") + it("CAP_LEVEL", 1, "format:u8=1 full_scale:i32=128")


def settings(rx_freq=2440000000, rx_gain=7600, tx_freq=2441000000, tx_gain=0):
    b = it("FREQ_CORR", 255, "ppb:i32=0")
    for sid, hz, gain in (0, rx_freq, rx_gain), (1, tx_freq, tx_gain):
        b += it("FREQ", sid, f"hz:u64={hz}") + it("PROFILE", sid, "id:u16=0") + it("FORMAT", sid, "format:u8=0") \
            + it("GAIN_MODE", sid, "mode:u8=0") + it("GAIN", sid, f"cdb:i32={gain}")
    return b


def connect(s):
    s.command("PING", token, token)
    s.command("GET_INFO", b"", INFO + RX_CAPS + TX_CAPS)
    s.command("STOP")


def tone(index, n):
    """I + jQ, a quarter of full scale, fs / 16 above the centre."""
    return b"".join(struct.pack("<2h", round(4096 * math.cos(2 * math.pi * k / 16)),
                                round(4096 * math.sin(2 * math.pi * k / 16))) for k in range(index, index + n))


def data(sid, index, n): return frame(4, sid, index % W, tone(index, n), False)


s = Seq(0xFFFE)                # seq wraps on the way
connect(s)
s.command("SET", it("PROFILE", 0, "id:u16=0") + it("FREQ", 0, "hz:u64=2441000000") + it("GAIN", 0, "cdb:i32=6000"),
          settings(rx_freq=2441000000, rx_gain=6000))
s.command("START", start(0, 77))
rx = dict(freq=2441000000, gain=6000)
s.device("sinfo_running", sinfo(77, 2, 0, **rx))
s.device("data_0", data(0, 0, 256))
s.device("data_256", data(0, 256, 256))
s.device("data_768_after_gap", data(0, 768, 256))        # 512 .. 767 were dropped
s.device("sinfo_periodic", sinfo(77, 2, 1024, **rx))
s.host("cmd_stop", cmd(s.seq, "STOP"))
s.device("rsp_stop", rsp(s.seq, "STOP"))
s.device("data_1024_queued", data(0, 1024, 256))
s.device("sinfo_idle", sinfo(77, 0, 1280, **rx))
write("sequence_rx.txt", s.lines)

s = Seq(1)
connect(s)
s.command("SET", it("PROFILE", 1, "id:u16=0") + it("FREQ", 1, "hz:u64=2441000000") + it("GAIN", 1, "cdb:i32=-600"),
          settings(tx_gain=-600))
s.command("START", start(1, 78))
s.device("txstat_prebuf", txstat(78, 1, 0, 384))
for k in (0, 128, 256): s.host(f"data_{k}", data(1, k, 128))
s.device("txstat_running", txstat(78, 2, 0, 384))
s.device("txstat_periodic", txstat(78, 2, 128, 512))
s.host("data_384", data(1, 384, 128))
s.device("txstat_periodic", txstat(78, 2, 256, 640))
s.host("cmd_stop", cmd(s.seq, "STOP"))
s.device("rsp_stop", rsp(s.seq, "STOP"))
s.device("txstat_idle", txstat(78, 0, 300, 684))
write("sequence_tx.txt", s.lines)
