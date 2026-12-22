#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
"""Golden frames for PROTOCOL.md 3 and 4, written by an implementation independent of the firmware's C code
(zlib's CRC-32, a bitwise CRC-8 here). Output: frames.txt, one frame per line: <name> <hex>.
Run: python3 gen_frames.py > frames.txt"""
import struct, zlib

def crc8(b):
    c = 0
    for x in b:
        c ^= x
        for _ in range(8):
            c = ((c << 1) ^ 0x07) & 0xFF if c & 0x80 else (c << 1) & 0xFF
    return c

def frame(kind, sid, aux, payload, pcrc):
    h = bytes([0xA5, (kind << 4) | (sid << 1) | (1 if pcrc else 0)]) + struct.pack("<H", len(payload)) + struct.pack("<I", aux)[:3]
    h += bytes([crc8(h)])
    return h + payload + (struct.pack("<I", zlib.crc32(payload)) if pcrc else b"")

assert crc8(b"123456789") == 0xF4 and zlib.crc32(b"123456789") == 0xCBF43926
token = bytes(range(0x10, 0x18))
V = [
    ("cmd_ping", frame(1, 0, 0x1234, struct.pack("<H", 0x0001) + token, True)),
    ("rsp_ping", frame(2, 0, 0x1234, struct.pack("<HH", 0x0001, 0) + token, True)),
    ("cmd_get_info", frame(1, 0, 0x0001, struct.pack("<HH", 0x0002, 4096), True)),
    ("cmd_get_caps_p1", frame(1, 0, 0x0002, struct.pack("<HH", 0x0003, 1), True)),
    ("cmd_set_freq", frame(1, 0, 0x0003, struct.pack("<HB", 0x0011, 0) + struct.pack("<HBB", 0x0100, 0, 8) + struct.pack("<Q", 2440000000), True)),
    ("evt_boot", frame(3, 0, 0, struct.pack("<HI", 0x0001, 1), True)),
    ("data_rx_nocrc", frame(4, 0, 0xABCDEF, bytes(range(16)), False)),
    ("data_tx_crc_sid1", frame(4, 1, 0x000100, bytes(range(16, 32)), True)),
    ("rsp_empty_payload_err", frame(2, 0, 0xFFFF, struct.pack("<HH", 0x7777, 1), True)),
]
for name, b in V:
    print(name, b.hex())
