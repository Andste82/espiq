# ESPIQ host protocol

Version 1.0 (draft 3). This document is the only definition of the communication between an ESPIQ
device and a host. It does not depend on the chip: a host driver that implements it works with every supported
device, and learns everything it needs about the device from the device itself (section 6).

Chip facts live in `HARDWARE-ACCESS-<CHIP>.md`; how firmware and host are built is in `PLAN.md`.

---

## 1. Conventions

- Multi-byte integers are **little endian**; signed values are two's complement.
- Fixed units: frequencies in **Hz**, durations in **µs** unless stated, levels in **centi-dB** (cdB = 0.01 dB),
  frequency corrections in **ppb**, temperatures in **centi-°C**.
- Sample rates are exact rationals `num / den` (two `u32`), e.g. `78125 / 1`.
- "Must", "should" and "may" are normative.
- A **stream** is one direction of IQ samples: RX (device → host) or TX (host → device). A device has 1…8 streams,
  identified by a **sid** 0…7. The capability record (6.3) lists them.
- A **band** is a frequency range a stream can tune within without recalibrating the radio (e.g. 2.4 GHz and 5 GHz on
  a dual-band chip). Bands are numbered per stream, 0…15, by the order of their `CAP_FREQ_RANGE` items (6.3).
- A **sample** is one complex pair (I, Q). The **sample index** of a stream counts samples since the stream's last
  start, starting at 0, at the rate of its profile (6.4). It is the time base: sample `n` belongs to time `n / rate`
  after the start. Indices are `u64` everywhere except in the 24-bit `aux` field of `DATA` frames (7.3).
- Protocol version `major.minor`. The frame header (3.1), `PING` and `GET_INFO` with key `INFO_PROTO` keep their
  layout across all versions. A host refuses a device with another `major`. A higher `minor` only adds keys, opcodes,
  event codes, status codes, profile fields and flags, sample formats and trailer bytes; receivers ignore what they do not know (5.4).

---

## 2. Transports and discovery

### 2.1 Transports

The frame format (section 3) is identical on all transports.

| Id | Transport | Kind | Notes |
|---|---|---|---|
| 0 | USB CDC-ACM (fixed-function USB-Serial/JTAG controller) | byte stream | line coding (baud, parity) has no effect |
| 1 | USB vendor class, Full-Speed bulk | byte stream | one bulk OUT endpoint (host → device), one bulk IN endpoint (device → host) |
| 2 | USB vendor class, High-Speed bulk | byte stream | as 1 |
| 3 | UART | byte stream | 8N1, no flow control |
| 4 | UDP | datagrams | one or more whole frames per datagram; a frame never spans datagrams |

Rules:

1. On byte streams, transfer and packet boundaries have no meaning; both sides parse a continuous stream of frames.
   On UDP, a lost datagram is a lost set of frames and is handled like any other loss.
2. The protocol port carries only frames. Diagnostic text goes to another port or travels as `EVT LOG`. Bytes that
   are not frames (e.g. boot ROM output) are skipped by resynchronisation (3.3).
3. The device keeps reading host frames at all times, also while streaming, so that commands such as `STREAM_STOP`
   are never blocked.

### 2.2 Finding devices

| Transport | How a host finds a device |
|---|---|
| USB CDC-ACM | the port's USB VID/PID belongs to a chip family that can run the firmware (e.g. Espressif's USB-Serial/JTAG IDs). The host sends `PING` (6.1); only a correct reply identifies an ESPIQ device. Hosts probe only ports the user allows or ports with known IDs |
| USB vendor | interface class 0xFF, subclass 0x51 (`'Q'`), protocol 0x01, interface string `ESPIQ`. The VID/PID pair is allocated per product [Open] |
| UART | the device starts at **921 600 baud**, which every usual bridge can do. Both ends can then agree on another rate (2.4), so a host also looks for it at the rates it would choose itself; `INFO_TRANSPORT` reports the present one |
| UDP | the device listens on port **5110**. A host may broadcast a `PING` to that port; every device answers from its own address. One host at a time owns a device (2.3) |

### 2.3 Sessions

- A **session** starts with the first valid `CMD` a device receives after boot. On UDP a session is bound to the
  host's address and stays active while one of its streams runs or while it has sent a frame within the last 3 s
  (an RX-only host keeps its session by its stream, not by sending). A `CMD` from another address while a session
  is active gets status `BUSY_SESSION` and is not executed.
- When a host connects, it does not know what a previous session left running. After discovery (6.1) it sends
  `STREAM_STOP` for every sid; `STATE` replies are expected and harmless.
- `EVT BOOT` (8) means all state is lost: the host starts over with 6.1.

### 2.4 The rate and the port of a UART

The host knows which bridge it talks to, so it proposes the rate:

1. The host makes sure that its own port can do the new rate. While no stream runs it sends `LINK_BAUD` (4.3).
2. The device answers at the old rate: `OUT_OF_RANGE` if it cannot do the rate, `NOT_SUPPORTED` or `UNKNOWN_OPCODE` if
   its rate is fixed, `STATE` while a stream runs. After `OK` it changes as soon as the response has left.
3. The host changes its port, waits 30 ms and checks the line with several `PING`s of 64 bytes and,
   without repeats, several `GET_CAPS`: some drivers and USB tunnels lose bytes only of long frames.
4. **The device returns to 921 600 baud** if no valid frame arrives within 500 ms after the change. If the host finds
   the line unreliable, it sends `LINK_BAUD` with the old rate, waits 700 ms and looks for the device again.

The rate then stays until the next `LINK_BAUD` or reboot. **After a reboot the device is back at 921 600 baud and at its
first UART**, so `EVT BOOT` may not reach the host: if a device falls silent, the host looks for it again (2.2). With every
change **all settings return to their defaults** (5.5), and the host reads the capabilities again: they depend on the
rate (6.3).

A device may listen at more than one UART. One of them is the line, and everything is sent only there. While no stream
runs, a valid `CMD` at another one makes that one the line, at 921 600 baud and with default settings. This first `CMD`
gets no answer; the host repeats it (4.2). While a stream runs the other UARTs are ignored.

---

## 3. Frames

### 3.1 Layout

```
offset size field
0      1    sync   0xA5
1      1    kf     bits 7..4 kind (3.2) · bits 3..1 sid (0 if the kind has no stream) · bit 0 P (pcrc present)
2      2    len    payload length in bytes
4      3    aux    kind-specific, 24 bits (3.2)
7      1    hcrc   CRC-8 over bytes 0…6
8      len  payload
8+len  4    pcrc   CRC-32 over the payload, present if P = 1
```

- **hcrc**: CRC-8, polynomial 0x07, init 0x00, not reflected, no final XOR (CRC-8/SMBUS). Check value of the ASCII
  string `123456789`: `0xF4`.
- **pcrc**: CRC-32/ISO-HDLC (zlib/Ethernet CRC: polynomial 0x04C11DB7 reflected, init 0xFFFFFFFF, final XOR
  0xFFFFFFFF). Check value of `123456789`: `0xCBF43926`.
- Frames built by the device in its own buffers start 8-byte aligned, so their payload is 8-byte aligned. Receivers
  must not assume any alignment of received frames.

### 3.2 Kinds

| kind | Name | Direction | sid field | P | aux | Payload |
|---|---|---|---|---|---|---|
| 0x1 | `CMD` | host → device | 0 | must be 1 | bits 0…15 `seq`, bits 16…23 0 | 4.1 |
| 0x2 | `RSP` | device → host | 0 | must be 1 | `seq` of the request | 4.1 |
| 0x3 | `EVT` | device → host | 0 | must be 1 | 0 | 8 |
| 0x4 | `DATA` | RX: device → host; TX: host → device | stream | as set by `DATA_CRC` (5.5) | low 24 bits of the index of the first sample | 7 |
| 0x5 | `SINFO` | device → host | RX stream | must be 1 | 0 | 9.1 |
| 0x6 | `TXSTAT` | device → host | TX stream | must be 1 | 0 | 10.2 |

Kinds 0x0 and 0x7…0xF are reserved and treated as a bad header.

### 3.3 Receiving and resynchronisation

The receiver keeps a buffer and repeats:

1. Find `0xA5`; discard the bytes before it.
2. With 8 bytes available: check `hcrc`, the kind, that `P` is set where required, and that `len` is plausible for
   the kind: `≤` the receiver's maximum payload (3.4); `CMD`, `RSP`, `EVT`, `SINFO`, `TXSTAT` `≤ 1024`; `DATA` a
   multiple of the stream's bytes per `frame_multiple` samples. On failure discard **one** byte and go to 1.
3. Wait for `len` (+ 4) bytes. If `P = 1` and `pcrc` is wrong, count a CRC error, discard **one** byte and go to 1
   (the header may have been a false sync inside other data).
4. **After a resynchronisation** (any byte discarded since the last accepted frame), a frame with `P = 0` is accepted
   only when the next 8 bytes after it form a valid header as in step 2 (or the stream of bytes pauses there, which a
   receiver may treat as valid after 10 ms). Otherwise discard one byte and go to 1. Without this check a false
   `0xA5` with a matching `hcrc` (≈ 1 in 256 positions) could swallow up to 64 KiB of real frames.
5. Accept the frame; continue after its last byte.

A wrong `pcrc` on a `CMD` is not answered (the host repeats, 4.2). `DATA` rules: 7.4 and 10.3.

### 3.4 Payload limits

- Every device and host must accept payloads of at least **1024 bytes** (`MIN_PAYLOAD`). Until the host has sent its
  limit in `GET_INFO` (4.3), the device sends no frame with a larger payload; every `RSP` and `EVT` payload is at most
  1024 bytes at all times (`GET_CAPS` is paged for this reason).
- After `GET_INFO`, frames are limited to the smaller of the device's `INFO_MAX_PAYLOAD` and the host's limit.
- Recommended `DATA` sizes: 1–2 KiB on Full-Speed byte streams, 16–64 KiB on High-Speed USB, one datagram's worth on
  UDP (≈ 1400 bytes without jumbo frames).

### 3.5 Send order and priority (device)

- The device keeps `RSP` frames apart from `DATA`. An `RSP` is sent at the next frame boundary, ahead of any queued
  `DATA`.
- `SINFO` and `EVT` **keep their order with `DATA`**: an index or a state they report refers to the frames before and
  after them. After an `RSP` to `STREAM_STOP` the host therefore still receives the queued samples, then the final
  `SINFO` and `EVT STREAM_STATE`.
- Control frames are **never dropped** while a host reads; the device reserves room for them.
- Only `DATA` frames are dropped when the transport cannot keep up (7.4). A `SINFO` that reports the drop follows
  within one `SINFO_PERIOD`.
- Frames are never interleaved: a frame, once started, is completed before the next one.

---

## 4. Commands

### 4.1 Payloads

- `CMD`: `u16 opcode`, then the arguments.
- `RSP`: `u16 opcode` (copied), `u16 status` (4.4), then the results. A failed request may carry `ERR_DETAIL` (5.3).

### 4.2 Requests, retries, duplicates

- The host has at most one command outstanding. It chooses `seq` freely for the first command and increments it by
  one per new command (wrapping 65535 → 0).
- Every `CMD` is answered by exactly one `RSP` with the same `seq`, unless it was lost. The host repeats a command
  after a timeout (recommended 500 ms; 3 s for `STREAM_START` and `CALIBRATE`) with the **same** `seq` and payload.
- The device remembers `seq`, opcode and `pcrc` of the last executed command, and its response. A command is a
  **repeat** only if all three match. A repeated **non-idempotent** command (`SET`, `STREAM_START`, `STREAM_STOP`,
  `CALIBRATE`, `LINK_BAUD`, `REG_WRITE`) is answered with the stored response and not executed again. Idempotent
  commands (`PING`, `GET_INFO`, `GET_CAPS`, `GET`, `REG_READ`) are simply executed again.
- The memory is cleared at boot and by every `GET_INFO`, which starts each host's discovery (6.1); a new host
  therefore never receives the stored response of an earlier host's command. A host never repeats `REBOOT`; it waits
  for `EVT BOOT` instead.

### 4.3 Opcodes

| Opcode | Name | Arguments | Results |
|---|---|---|---|
| 0x0001 | `PING` | 0…64 bytes | the same bytes |
| 0x0002 | `GET_INFO` | `u16 host_max_payload` (≥ 1024) | device information items (6.2) |
| 0x0003 | `GET_CAPS` | `u16 page` | `u16 next_page` (0 = this was the last page), capability items (6.3) |
| 0x0010 | `GET` | `u16 key, u8 scope` pairs | one item per pair, in request order |
| 0x0011 | `SET` | `u8 flags`, setting items | effective values of all settings of every scope touched (5.2) |
| 0x0020 | `STREAM_START` | `u8 sid`, start items (7.2, 10.1) | `u32 epoch` |
| 0x0021 | `STREAM_STOP` | `u8 sid` | none |
| 0x0030 | `CALIBRATE` | `u8 sid`, `u8 what` (bits as in `CAP_CORR.calibrate`, 6.3) | the setting items that changed |
| 0x0040 | `REBOOT` | `u8 mode` (0 normal, 1 bootloader) | none; the device resets after the response |
| 0x0041 | `LINK_BAUD` | `u32 baud` | `u32 baud`; the device changes its UART to this rate after the response (2.4) |
| 0x00F0 | `REG_READ` | `u32 addr`, `u16 count` (1…64) | `count × u32` |
| 0x00F1 | `REG_WRITE` | `u32 addr`, `u32 value`, `u32 mask` | `u32` read back after the write |

- `SET` flags: bit 0 `ALLOW_RESTART` (5.2); other bits 0.
- `REG_READ`/`REG_WRITE` exist only with device flag `DF_REG_ACCESS` (6.2), for development and hardware tests;
  release firmware does not contain them. The
  device writes `(old & ~mask) | (value & mask)`; it may refuse addresses outside its allowed list with
  `OUT_OF_RANGE`.

### 4.4 Status codes

| Code | Name | Meaning |
|---|---|---|
| 0 | `OK` | |
| 1 | `UNKNOWN_OPCODE` | |
| 2 | `BAD_FRAME` | arguments too short or malformed |
| 3 | `UNKNOWN_KEY` | key or scope does not exist (`ERR_DETAIL`) |
| 4 | `OUT_OF_RANGE` | value outside the capabilities (`ERR_DETAIL`) |
| 5 | `NOT_SUPPORTED` | valid request this device cannot do |
| 6 | `RESTART_NEEDED` | a setting requires a stream restart and `ALLOW_RESTART` was not set |
| 7 | `BUSY_RADIO` | the radio is held by another stream (half duplex) |
| 8 | `STATE` | wrong stream state (e.g. starting a running stream, stopping an idle one) |
| 9 | `HW_FAIL` | the hardware did not respond as expected (calibration failed, capture timeout) |
| 10 | `NO_RESOURCE` | buffers exhausted |
| 11 | `BUSY_SESSION` | another host owns the device (UDP, 2.3) |

---

## 5. Items and settings

### 5.1 Item encoding

Information, capabilities, settings and start parameters are lists of **items**:

```
offset size field
0      2    key
2      1    scope   0xFF = device, 0…7 = sid
3      1    len     value length (0…255)
4      len  value
```

Items follow each other without padding. Where a key is marked **repeatable**, each element of the list is its own
item with the same key and scope; their order is significant where stated. Strings are UTF-8 without terminator.
Value layouts are fixed by the tables below; a value longer than its layout carries fields of a later minor version,
which a receiver ignores.

### 5.2 Applying settings

- `SET` is **atomic**: the device validates every item first. If one is invalid nothing changes and the reply carries
  the status and `ERR_DETAIL`. Otherwise all items are applied (in an order the device chooses).
- If a `SET` changes `FREQ` into another band, the device also re-applies `GAIN` (clamped to the new band's
  `CAP_GAIN`) and checks `PROFILE` against the new band.
- The reply contains the **effective** value of every setting of every scope touched (after rounding to hardware
  steps). The host uses these, not its requested values.
- Setting `PROFILE` first resets `FORMAT`, `FRAME_SAMPLES` and `BANDWIDTH` of that stream to the profile's defaults;
  other items in the same `SET` are applied afterwards.
- A key is **live** for a stream if the stream's `CAP_LIVE_KEYS` lists it, otherwise **restart**.
  - Live: applied while the stream runs, without a new epoch. It may cause a short gap, which the device reports
    (`SINFO.retunes`, `dropped`; `TXSTAT.discarded`).
  - Restart, stream running: with `ALLOW_RESTART` the device stops the stream, applies, starts it again with a new
    epoch (index 0) and announces it (`EVT STREAM_STATE` reason 5, new `SINFO`/`TXSTAT`). Without the flag:
    `RESTART_NEEDED`.
- Settings persist until changed, until the rate or the port of a UART changes (2.4) or until reboot. Defaults
  after boot are listed in 5.5.

### 5.3 `ERR_DETAIL`

Key 0x00FF, scope of the offending item. Value: `u16 key`, `u16 reason` (0 unspecified, 1 below minimum, 2 above
maximum, 3 not on a valid step, 4 combination not available, 5 read-only).

### 5.4 Forward compatibility

- Receivers ignore unknown keys in replies, unknown event codes, unknown trailing bytes of fixed structures, and
  unknown repeatable items.
- A device answers unknown keys in `GET` and `SET` with `UNKNOWN_KEY`.

### 5.5 Setting keys

Scope: S = stream, D = device.

| Key | Name | Scope | Value | Default | Bounded by | Meaning |
|---|---|---|---|---|---|---|
| 0x0100 | `FREQ` | S | `u64` Hz | `default` of the first `CAP_FREQ_RANGE` item | `CAP_FREQ_RANGE` | centre frequency, applied to the nearest tunable value; the reply gives that value exactly. A value in another band than the current one is always a **restart** change (5.2), even if `FREQ` is a live key |
| 0x0101 | `FREQ_CORR` | D | `i32` ppb | 0 | `DF_FREQ_CORR` | correction of the device's frequency reference: every tuning is multiplied by `1 + ppb / 10⁹` (positive if the reference is slow), −100 000…100 000. `FREQ` stays the wanted, corrected frequency. Sample rates do not change. For a running stream it counts as a change of `FREQ`: live or restart (5.2) |
| 0x0102 | `PROFILE` | S | `u16` profile id | 0 | `CAP_PROFILE` | how the stream runs (6.4) |
| 0x0103 | `FORMAT` | S | `u8` (7.5) | profile `default_format` | profile `formats` | |
| 0x0104 | `BANDWIDTH` | S | `u32` Hz, 0 = automatic | 0 | `CAP_BW_RANGE` / `CAP_BW_VALUE` | analog filter; automatic = the profile's choice |
| 0x0105 | `GAIN_MODE` | S, RX | `u8`: 0 manual, 1 automatic | 0 | `CAP_AGC` | automatic = AGC |
| 0x0106 | `GAIN` | S | `i32` cdB | `CAP_GAIN.default` | `CAP_GAIN` | RX front-end gain or TX analog output stage, in the stream's gain scale |
| 0x0107 | `DIG_GAIN` | S, TX | `i32` cdB, ≤ 0 | 0 | always present for TX | digital scaling of TX samples; at 0 a sample of value `CAP_LEVEL.full_scale` reaches the device's linear output limit |
| 0x0108 | `LO_OFFSET` | S | `i32` Hz | 0 | profile flag `PF_SHIFT` | tune the LO this far from `FREQ` and shift the samples back digitally (moves DC spike and LO leakage out of the band) |
| 0x0109 | `DC_CORR` | S | `u8`: 0 off, 1 chip calibration, 2 chip + continuous digital | the highest in `CAP_CORR.dc_modes` | `CAP_CORR.dc_modes` | |
| 0x010A | `IQ_CORR` | S | `u8`: 0 off, 1 chip calibration | 1 | `CAP_CORR.iq_modes` | |
| 0x010B | `ANTENNA` | S | `u8` index into the `CAP_ANTENNA` items (order of appearance) | 0 | `CAP_ANTENNA` | |
| 0x0110 | `FRAME_SAMPLES` | S, RX | `u16` | profile `frame_default` | multiple of profile `frame_multiple`; payload ≤ limit (3.4) | samples per RX `DATA` frame |
| 0x0111 | `DATA_CRC` | S | `u8`: 0 off, 1 on | 1 on UART, else 0 | | whether this stream's `DATA` frames carry `pcrc` (both directions) |
| 0x0112 | `SINFO_PERIOD` | S | `u16` ms, 10…1000 | 100 | | RX report period (9.1); the device may report more often (7.3) |
| 0x0120 | `TEMP` | D | `i16` centi-°C, read-only | | `CAP_SENSORS` | chip temperature |

---

## 6. Discovery of the device

### 6.1 Procedure

1. `PING` with a random 8-byte token until the matching `RSP` arrives (skips stale bytes and boot output).
2. `GET_INFO` with the host's payload limit; check the `INFO_PROTO` major.
3. `GET_CAPS` pages 0, 1, … until `next_page = 0`.
4. `STREAM_STOP` for every sid (2.3).
5. Build the device model from the items. Nothing is inferred from the chip name.

### 6.2 Device information (`GET_INFO`, scope 0xFF)

| Key | Name | Value |
|---|---|---|
| 0x0001 | `INFO_PROTO` | `u8 major, u8 minor` |
| 0x0002 | `INFO_CHIP` | `u16 chip id`, `u16 silicon revision` (major × 100 + minor) |
| 0x0003 | `INFO_FW` | string: firmware version |
| 0x0004 | `INFO_BUILD` | string: build id (source revision, SDK and radio library versions) |
| 0x0005 | `INFO_SERIAL` | string: unique device id |
| 0x0006 | `INFO_REF_CLOCK` | `u32` Hz: frequency reference (crystal) |
| 0x0007 | `INFO_MAX_PAYLOAD` | `u16`: largest payload the device sends and accepts |
| 0x0008 | `INFO_TRANSPORT` | `u8` transport id (2.1), `u32` UART baud (0 otherwise) |
| 0x0009 | `INFO_FLAGS` | `u32`: bit 0 `DF_REG_ACCESS`, bit 1 `DF_FREQ_CORR`, bit 2 `DF_DEV_TIME` (`dev_time_us` in reports is valid) |
| 0x000A | `INFO_BOOT_ID` | `u32`: random value chosen at every boot, never 0; also in every `SINFO` and `TXSTAT` (9.4) |

The chip id is the ESP-IDF `esp_chip_model_t` value (1 ESP32, 2 S2, 9 S3, 5 C3, 12 C2, 13 C6, 16 H2, 20 C61, 23 C5,
32 S31). It is for display only.

### 6.3 Capabilities (`GET_CAPS`)

Capabilities describe the device **as reachable over the current transport**: profiles the transport cannot sustain
are not listed.

Per stream (scope = sid). R = repeatable.

| Key | Name | Value | R |
|---|---|---|---|
| 0x0040 | `CAP_STREAM` | `u8 dir` (0 RX, 1 TX), name string | |
| 0x0041 | `CAP_FREQ_RANGE` | `u64 min Hz`, `u64 max Hz`, `u64 default Hz`, `u32 step Hz`, `u8 verified` (1 = tested on hardware, 0 = tunable, untested). One item per band; the item's position is the band number | R |
| 0x0042 | `CAP_PROFILE` | 6.4 | R |
| 0x0043 | `CAP_GAIN` | `u8 band` (0xFF = all bands), `i32 min`, `i32 max`, `i32 step`, `i32 default` (cdB), `u8 kind`: 0 calibrated dB, 1 approximate dB, 2 relative only | R |
| 0x0044 | `CAP_BW_RANGE` | `u32 min Hz`, `u32 max Hz`, `u32 step Hz` | R |
| 0x0045 | `CAP_BW_VALUE` | `u32 Hz` (one discrete setting) | R |
| 0x0046 | `CAP_LIVE_KEYS` | `u16 key` | R |
| 0x0047 | `CAP_AGC` | `u8 flags`: bit 0 available, bit 1 samples stay on the manual gain scale while automatic | |
| 0x0048 | `CAP_TUNE_TIME` | `u32 µs`: gap caused by a live `FREQ` change within a band; `u32 µs`: time of a band change (restart) | |
| 0x0049 | `CAP_ANTENNA` | name string | R |
| 0x004A | `CAP_TX_BUFFER` | `u32 ring samples` (≤ 2²²), `u32 reserve samples` | |
| 0x004B | `CAP_LEVEL` | `u8 band` (0xFF = all bands), `u8 format`, `i32 full_scale` | R |
| 0x004C | `CAP_CORR` | `u8 dc_modes` (bit n = `DC_CORR` value n allowed), `u8 iq_modes`, `u8 calibrate` (bit 0 DC, bit 1 IQ, bit 2 PLL) | |

Band-qualified items (`CAP_GAIN`, `CAP_LEVEL`): an item for a specific band overrides the 0xFF item for that band.
Missing `CAP_GAIN` = no gain control on that stream; missing `CAP_BW_*` = no analog filter control; missing
`CAP_ANTENNA` = one unnamed antenna.

`CAP_LEVEL`: for RX the integer value that equals the converter's full scale; for TX the value at which the output
reaches the device's linear limit (larger values may distort). Hosts normalise with it.

Per device (scope 0xFF):

| Key | Name | Value | R |
|---|---|---|---|
| 0x0060 | `CAP_DUPLEX` | `u8` (0 half, 1 full), `u32 switch µs` (RX ↔ TX turnaround) | |
| 0x0061 | `CAP_SENSORS` | `u16 key` of a read-only setting | R |
| 0x0062 | `CAP_THROUGHPUT` | `u32` sustained bytes/s device → host, `u32` host → device, on the current transport | |

Half duplex: one stream at a time holds the radio; `STREAM_START` on another stream returns `BUSY_RADIO` until the
first is stopped.

### 6.4 Stream profiles

A profile is one **sustainable** way to run a stream. It hides how the device gets there (native converter rate,
on-chip filters, rate dividers, playback engine). The host chooses a profile; it never combines rates and filters.

`CAP_PROFILE` value:

```
offset size field
0      2    id              unique within the stream; id 0 must exist and is the recommended default
2      4    rate_num        stream rate = rate_num / rate_den (Sa/s)
6      4    rate_den
10     4    usable_bw       Hz, two-sided band delivered within the filters' pass band
14     2    alias_cdb       measured rejection of out-of-band signals that fold into usable_bw (0 = none, e.g. a rate divider that skips samples)
16     2    flags           see below
18     1    formats         bit n = format id n allowed (7.5)
19     1    default_format
20     2    frame_default   default FRAME_SAMPLES (RX)
22     2    frame_multiple  FRAME_SAMPLES (RX) and DATA sample counts (TX) must be multiples of this
24     4    max_samples     PF_SNAPSHOT: longest burst; PF_LOOP: longest buffer; 0 otherwise
28     4    length_multiple PF_LOOP: buffer length must be a multiple of this; 1 otherwise
32     4    native_num      hardware converter rate before the device's filters (information)
36     4    native_den
40     2    load_permille   measured CPU load (information, 0 = unknown)
42     2    bands           bit n = the profile is valid (and its alias_cdb measured) in band n
44     ..   name            string, rest of the item
```

Flags:

| Bit | Name | Direction | Meaning |
|---|---|---|---|
| 0 | `PF_CONTINUOUS` | RX, TX | gap-free stream at the stated rate, indefinitely |
| 1 | `PF_SNAPSHOT` | RX | bursts of ≤ `max_samples`, not real-time; the stream ends by itself |
| 2 | `PF_LOOP` | TX | the host loads a buffer once, the device repeats it gap-free (10.5) |
| 3 | `PF_SHIFT` | RX, TX | `LO_OFFSET` supported |
| 4 | `PF_EXPERIMENTAL` | RX, TX | meets its rate on average but has no worst-case reserve; may report missed deadlines |

Exactly one of bits 0–2 is set; `STREAM_START` behaves according to it (7.2, 10.1). A profile may only be used while
`FREQ` lies in one of its `bands`; `SET` of a combination outside them returns `OUT_OF_RANGE` with reason 4.
Profile 0 must be valid in every band of the stream. Profiles with low `alias_cdb`
are allowed but never profile 0; a host should prefer high `alias_cdb` for the same rate.

---

## 7. RX streams

### 7.1 Before the start

The host sets `PROFILE`, then `FORMAT`, `FREQ`, gains and `FRAME_SAMPLES`, `DATA_CRC`, `SINFO_PERIOD` as needed.

### 7.2 Start items

`STREAM_START` items have scope = sid (other scopes: `BAD_FRAME`).

| Key | Name | Value | Meaning |
|---|---|---|---|
| 0x0200 | `START_COUNT` | `u64` samples | `PF_CONTINUOUS`: stop after this many (0 or absent = until stopped). `PF_SNAPSHOT`: burst length, required, ≤ `max_samples` |

The device sends `SINFO` immediately after the start, then `DATA`. A `PF_SNAPSHOT` stream may capture faster than the
transport and send afterwards; its indices are still consecutive. When `START_COUNT` is reached the stream ends by
itself (`EVT STREAM_STATE` → `ENDED`).

### 7.3 Sample index in `DATA`

`aux` holds the low 24 bits of the index of the first sample of the frame. The receiver keeps the expected index `e`
(index of the last frame + its sample count, or the index of the last report) and takes the 64-bit value `n` with
`n mod 2²⁴ = aux` that is nearest to `e`. To keep this unambiguous the device sends `SINFO` (9.1) at least every 2²²
samples (≈ 0.2 s at 20 MSa/s), even if `SINFO_PERIOD` is longer. A frame whose extended index is
**less** than `e` is a protocol error (the host discards it and resynchronises on the next `SINFO`). One whose index is
**greater** than `e` is normal: the samples in between were dropped (7.4), and the next `SINFO` will count them.

### 7.4 Losses

- The index is time: missing indices are a known gap; the stream never shifts.
- The device never blocks on the transport: if it cannot send, it drops whole frames, counts the samples in
  `SINFO.dropped` and continues with the correct index.
- A `DATA` frame with a wrong `pcrc` is a gap for the host.

### 7.5 Sample formats

| Id | Name | Bytes/sample | Layout |
|---|---|---|---|
| 0 | `CI16` | 4 | `i16 I`, `i16 Q` |
| 1 | `CI8` | 2 | `i8 I`, `i8 Q` |

Further formats (e.g. packed 10/12-bit) may be added by a later minor version, when a profile needs them.

- **Spectrum orientation:** on the wire `I + jQ` has RF above the LO at positive frequency, for RX and TX. A device
  whose hardware is mirrored corrects it before sending or after receiving.
- **Scale:** `CAP_LEVEL` per format (6.3).
- Narrowing to a format rounds to nearest and saturates.

---

## 8. Events

`EVT` payload: `u16 code`, then the data. The device sends at most 20 `LOG` events per second.

| Code | Name | Data |
|---|---|---|
| 0x0001 | `BOOT` | `u32` reset reason (chip-specific code, for display) |
| 0x0002 | `STREAM_STATE` | `u8 sid`, `u8 state` (9.2), `u16 reason`: 0 host request, 1 count reached, 2 hardware fault, 3 watchdog, 4 host silent (TX dead-man), 5 restart for a setting, 6 radio taken by another stream |
| 0x0003 | `LOG` | `u8 level` (0 error … 3 debug), string |
| 0x0004 | `FAULT` | `u16 code`, string. Device-wide fault; all streams are stopped and the transmitter is off |

`STREAM_STATE` is sent on every state change of every stream, whatever the cause, directly after the `SINFO`/`TXSTAT`
that reports the new state.

---

## 9. Stream reports and states

### 9.1 `SINFO` (RX streams)

Sent right after the start, after every change of an effective setting, every `SINFO_PERIOD` ms and at least every
2²² samples (7.3), and once after the stream stopped (before `EVT STREAM_STATE`).

```
offset size field
0      8    index          index of the next sample the device will send
8      4    epoch          increments on every start of this stream
12     1    state          9.2
13     1    format
14     2    profile
16     8    dev_time_us    device clock when sample `index` was taken (valid with DF_DEV_TIME)
24     4    rate_num
28     4    rate_den
32     8    freq           effective centre frequency, Hz
40     4    gain           effective gain, cdB (current AGC value if automatic)
44     4    flags          bit 0 gain automatic, bit 1 overload since the last report
48     8    dropped        samples the device could not send (cumulative per epoch)
56     8    missed         deadlines the device missed (cumulative per epoch)
64     8    retunes        live retunes that caused a gap (cumulative per epoch)
72     4    boot_id        INFO_BOOT_ID (9.4)
76     4    reserved       0
80     ..   trailer        later minor versions
```

### 9.2 Stream states

| Value | State | Meaning |
|---|---|---|
| 0 | `IDLE` | not running |
| 1 | `PREBUF` | TX only: started, collecting samples before output begins |
| 2 | `RUNNING` | |
| 3 | `ENDED` | stopped by itself after `START_COUNT` or `TX_REPEAT` |
| 4 | `ABORTED` | stopped by a fault, the watchdog, the dead-man rule or another stream taking the radio |

`ENDED` and `ABORTED` are reported once (`EVT STREAM_STATE`); afterwards the stream is `IDLE`. A host stop goes
directly to `IDLE` (reason 0).

### 9.3 Time and live changes

- The index is the stream's clock. `dev_time_us` relates it to the device clock; neither is calibrated against
  absolute time.
- A live `FREQ` change interrupts the stream for up to `CAP_TUNE_TIME`: RX samples of that interval are dropped
  (counted in `dropped` and `retunes`); TX samples whose play time falls into it are discarded (counted in
  `TXSTAT.discarded`). The index keeps counting time in both cases.

### 9.4 Detecting a lost device (host)

- **Silent reboot**: `boot_id` in every `SINFO`/`TXSTAT` must equal the `INFO_BOOT_ID` read at discovery. A different
  value means the device rebooted (`EVT BOOT` may have been lost, e.g. while a USB port re-enumerated): all state is
  gone, the host starts over with 6.1.
- **Silence**: a running RX stream whose `SINFO` is missing for 3 × `SINFO_PERIOD`, or a TX stream whose `TXSTAT` is
  missing for 3 report periods (10.2), is treated as lost; the host sends `PING`, and if that fails too, starts over
  with 6.1.
- **Port loss**: if the transport disappears (USB port removed or reset), the host closes it, waits for it to come
  back and starts over with 6.1. It does not assume any stream survived.

---

## 10. TX streams

### 10.1 Start items

| Key | Name | Value | Meaning |
|---|---|---|---|
| 0x0200 | `START_COUNT` | `u64` samples | `PF_CONTINUOUS`: stop after this many (0 or absent = until stopped). `PF_LOOP`: buffer length, required, ≤ `max_samples`, multiple of `length_multiple` |
| 0x0202 | `TX_PREBUF` | `u32` samples | `PF_CONTINUOUS`: samples to collect before output starts. Default and maximum: `ring − reserve` (`CAP_TX_BUFFER`); larger values are clamped, and so is anything above `START_COUNT` if that is set. The device raises a value too small to start its output without an underrun |
| 0x0204 | `TX_REPEAT` | `u32` | `PF_LOOP`: number of repetitions, 0 = until stopped |

After `STREAM_START` the device switches the transmitter on, reports `TXSTAT` with state `PREBUF` and starts the
dead-man timer (10.4).

### 10.2 `TXSTAT` and credit

Sent right after the start, immediately on every state change, once after the stream stopped (before
`EVT STREAM_STATE`), and periodically while `PREBUF` or `RUNNING`: at least every `T/8`, where `T` is the play time of
`ring − reserve` samples (`CAP_TX_BUFFER`) at the profile rate, but not more often than every 2 ms. `PF_LOOP` streams
report every 100 ms once running.

```
offset size field
0      1    state       9.2
1      3    reserved    0
4      4    epoch
8      8    play        index of the sample being played now
16     8    contig      next index expected; every sample below it has arrived or was filled with zeros
24     8    credit      the host may send samples with index < credit
32     8    underrun    samples played as zero because they had not arrived (cumulative per epoch)
40     8    lost        samples filled with zero because of a gap or a CRC error (cumulative per epoch)
48     8    discarded   samples discarded: duplicate, below contig, at or above credit, or during a retune
56     8    crc_err     DATA frames with a wrong pcrc (cumulative per epoch)
64     4    boot_id     INFO_BOOT_ID (9.4)
68     4    reserved    0
72     ..   trailer
```

- `PF_CONTINUOUS`: `credit = play + ring − reserve`. Before output starts `play` is 0.
- The device extends the `aux` of TX `DATA` like 7.3, relative to `contig`. The host never has more than `ring`
  samples in flight, so the extension is unambiguous (`ring ≤ 2²²`).
- The host keeps its fill level (`sent − estimated play`) near a target (recommended: half of `ring`) and never sends
  indices ≥ `credit`. Between reports it estimates `play` from the last report and the stream rate.
- All indices count samples at the profile rate (the rate the host sends), not at the hardware's output rate.
- Frames should carry at least 512 bytes, best a multiple of 512: a device may keep them in blocks of that size, and
  many short frames can then use up its memory before `credit` is reached. What finds no room becomes a gap (`lost`).

### 10.3 Device rules for TX `DATA`

| Case | Action | Counter |
|---|---|---|
| index > `contig` (gap) | fill the gap with zeros | `lost` |
| index < `contig` (duplicate or too late) | discard these samples | `discarded` |
| index ≥ `credit` | discard these samples | `discarded` |
| `pcrc` wrong | discard the frame; its range becomes a gap | `crc_err` (+ `lost` when filled) |
| sample count not a multiple of `frame_multiple` | discard the frame | `discarded` |
| nothing to play | play zeros, keep counting | `underrun` |

Zeros mean RF silence with the transmitter on; old data are never repeated.

### 10.4 Dead-man and safety

- The dead-man timer starts at `STREAM_START` and restarts on every valid frame from the host (`DATA` or `CMD`). If
  it expires (**500 ms** without a valid host frame) the device stops the stream (`ABORTED`, reason 4) and switches
  the transmitter off.
- `PF_LOOP` streams receive no data after loading; the host keeps them alive with any `CMD`
  (`PING` every ≤ 200 ms is recommended).
- Every transmitting path is guarded by a hardware watchdog: if the firmware stops servicing it, the chip resets and
  the transmitter is off.
- `STREAM_STOP`, the dead-man rule, `FAULT`, and loss of the connection (USB reset or suspend) switch the transmitter
  off.

### 10.5 Loop playback

- The host sends exactly `START_COUNT` samples (indices 0 … N−1) while the state is `PREBUF`; credit is `N` during
  loading. When `contig = N` the device starts output (`RUNNING`) and repeats the buffer without gaps.
- Periodic bursts (a loaded buffer played every period, silent in between) are not part of 1.0; a later minor version
  can add them as a new profile flag when a device needs them.
- `DIG_GAIN` may change during the playback if it is a live setting: the device then plays the same buffer at the new
  level.
- While running, `TXSTAT.play` is the index within the buffer (0 … N−1), or 0 if the device cannot know it. After
  `TX_REPEAT` repetitions (if not 0) the stream ends with `ENDED`.

---

## 11. Typical sequences

**Discover and receive**

```
host                                      device
PING(token) ───────────────────────────▶
          ◀───────────────────────────── RSP PING(token)
GET_INFO(host_max_payload) ────────────▶
          ◀───────────────────────────── RSP info items
GET_CAPS(0), GET_CAPS(1) … ────────────▶
          ◀───────────────────────────── RSP caps, next_page … 0
STREAM_STOP for each sid ──────────────▶ (STATE replies)
SET sid0: PROFILE=0, FREQ, GAIN ───────▶
          ◀───────────────────────────── RSP effective values
STREAM_START sid0 ─────────────────────▶
          ◀───────────────────────────── RSP epoch
          ◀───────────────────────────── SINFO (RUNNING); EVT STREAM_STATE RUNNING reason 0
          ◀───────────────────────────── DATA, DATA, … SINFO every period
STREAM_STOP sid0 ──────────────────────▶
          ◀───────────────────────────── RSP; SINFO (IDLE); EVT STREAM_STATE IDLE reason 0
```

**Transmit a stream**

```
SET sid1: PROFILE, FREQ, DIG_GAIN ─────▶ RSP
STREAM_START sid1 ─────────────────────▶ RSP epoch; TXSTAT PREBUF (credit C)
DATA idx 0 … < C ──────────────────────▶
          ◀───────────────────────────── TXSTAT RUNNING (play, contig, credit) periodically (10.2)
DATA … ────────────────────────────────▶
STREAM_STOP sid1 ──────────────────────▶ RSP; TXSTAT (IDLE); EVT STREAM_STATE IDLE reason 0
```

---

## 12. Conformance

A device conforms if it implements sections 2–10 for every stream it reports. A host conforms if it learns
everything through 6.1 and makes no chip-specific assumptions. Golden byte sequences for frames, items, CRC check
values and the sequences of section 11 are kept in `tests/vectors/`; they are the reference for both sides
and free to use in any implementation (CC0-1.0).
