# ESPIQ host protocol

Version 1.0. How a host uses an ESP32 with ESPIQ firmware as an SDR: tune it, receive samples, transmit samples. The
device tells the host everything it needs to know, so one driver works with every chip.

Chip facts are in `HARDWARE-ACCESS-<CHIP>.md`, the structure of firmware and host in `PLAN.md`.

---

## 1. Terms

- Integers are little endian, signed ones two's complement. Frequencies are in Hz, levels in cdB (0.01 dB).
- A **sample** is one pair I, Q.
- A **stream** carries samples in one direction. Its number, the **sid**, is 0 for RX (device to host) and 1 for TX
  (host to device). Some devices have no TX. Only one stream runs at a time.
- The **index** of a sample counts from 0 at the start of the stream. It is the time: sample `n` belongs to `n / rate`
  after the start, whatever was lost before.

---

## 2. Link

### 2.1 Transports

| Transport | Properties |
|---|---|
| USB serial port of the chip (USB-Serial/JTAG) | the baud rate has no effect |
| UART, usually behind a USB bridge | 8N1, no flow control, 921 600 baud after a reset |
| USB bulk: vendor-specific interface with one endpoint per direction | High-Speed |

All carry the same frames (3) as a stream of bytes; the borders of USB packets mean nothing. One exception: over USB
bulk the host sends every frame as one transfer. The transfer ends with a packet that is not full, if need be with
one byte 0 behind the frame, unless the frame has the full length of `INFO_MAX_PAYLOAD` (5.2). Other bytes, for example
the output of the boot ROM, are skipped (3.3).

### 2.2 Finding a device

A host tries the serial ports the user names, or those with the USB ids of Espressif and of the usual bridges. Only the
right answer to a `PING` shows that an ESPIQ device is there. At a UART the host sends it at 921 600 baud.

Over USB bulk the interface has class `0xFF`, subclass `0x45` and protocol `0x01`. Product ids can change.

### 2.3 Connecting

1. Send `PING` with a random token until the same token comes back. Start with a random `seq` (4.2).
2. `GET_INFO`: check the protocol version, learn the capabilities (5.2).
3. `STOP`: an earlier program may have left a stream running.

The settings of the earlier program are still there too, so a host sets everything it needs.

If the device falls silent, for example because it was reset, the host starts here again. All settings are back at their
defaults then, and a UART is at 921 600 baud.

### 2.4 Rate of a UART, change of the port

The host knows its bridge, so it proposes the rate:

1. While no stream runs, the host sends `LINK_BAUD`. The answer still comes at the old rate, then the device changes.
2. The host changes its port, waits 30 ms and checks the line with some long `PING`s. Some drivers and USB tunnels lose
   bytes only of long frames.
3. If no valid frame arrives within 500 ms after the change, the device returns to 921 600 baud. A host that finds the
   line bad asks for the old rate, waits 700 ms and looks for the device again.
4. Before the host closes the port, it stops the stream and sends `LINK_BAUD` with 921 600, so that the next program
   finds the device. Without this the device keeps its rate until a reset.

A change of the rate sets all settings to their defaults, and the capabilities can be others: the host reads them again.

A device can have more than one port, for example USB and a UART. While no stream runs, a valid command at another one
makes that one the link, with default settings and a UART at 921 600 baud. This first command gets no answer; the host
repeats it (4.2). During a stream the other ports are silent, also if the host of the stream has died: an endless
receive stream then needs a reset.

---

## 3. Frames

### 3.1 Layout

```
offset size field
0      1    sync   0xA5
1      1    bits 7..4 kind, bits 3..1 sid, bit 0 P: a pcrc follows the payload
2      2    len    bytes of the payload
4      3    aux    depends on the kind
7      1    hcrc   CRC-8 of bytes 0..6
8      len  payload
8+len  4    pcrc   CRC-32 of the payload, only if P = 1
```

- CRC-8: polynomial 0x07, start 0, not reflected, no final XOR. `123456789` gives `0xF4`.
- CRC-32: the one of zlib and Ethernet. `123456789` gives `0xCBF43926`.

### 3.2 Kinds

| Kind | Name | Direction | sid | aux | Payload |
|---|---|---|---|---|---|
| 1 | `CMD` | to the device | 0 | `seq` (16 bits) | command (4) |
| 2 | `RSP` | to the host | 0 | `seq` of the command | response (4) |
| 3 | `LOG` | to the host | 0 | 0 | `u8 level` (0 error, 1 warning, 2 info, 3 debug), text; at most 10 per second |
| 4 | `DATA` | RX to the host, TX to the device | stream | low 24 bits of the first sample's index | samples (5.5) |
| 5 | `SINFO` | to the host | 0 | 0 | report of the RX stream (6.3) |
| 6 | `TXSTAT` | to the host | 1 | 0 | report of the TX stream (7.2) |

`P` is 1 in every frame but `DATA`. For `DATA` the sender chooses: 1 on a UART, 0 on USB, which has its own check. The
receiver follows the bit.

### 3.3 Receiving

1. Find `0xA5`, discard what comes before it.
2. With 8 bytes there: check `hcrc`, kind, sid, `P` and `len` (3.4). `DATA` must hold whole samples. If something is
   wrong, discard one byte and go to 1.
3. Wait for the rest of the frame. If the `pcrc` is wrong, discard one byte and go to 1. The host does the same if
   nothing arrives for 100 ms before the frame is complete: bytes were lost, and what follows would be taken for them.
4. After any discarded byte, `0xA5` can be a sample and the header a coincidence. A frame with `P = 0` then counts only
   if a valid header follows it, or 10 ms of silence; otherwise discard one byte and go to 1.

A damaged command gets no answer, damaged samples are a gap.

### 3.4 Size

Payloads have up to 1024 bytes. Only `DATA` may be longer: to the device up to `INFO_MAX_PAYLOAD` (5.2), to the host
over USB bulk up to 16 384.

### 3.5 Order

- `RSP` overtakes waiting samples. `DATA`, `SINFO` and `TXSTAT` keep their order. So after the response to a `STOP`,
  samples can still follow, and the final report is the last frame of the stream.
- If the link is too slow, the device drops `DATA`, nothing else. The index of the next frame shows the gap.
- The device takes commands at all times, also during a stream.

---

## 4. Commands

### 4.1 Payloads

`CMD`: `u16 opcode`, arguments. `RSP`: `u16 opcode`, `u16 status`, results. Results come only with status `OK`.

| Opcode | Name | Arguments | Results |
|---|---|---|---|
| 1 | `PING` | 0 to 1020 bytes | the same bytes |
| 2 | `GET_INFO` | | items: the device and its capabilities (5.2) |
| 3 | `SET` | items: settings to change, or none (5.4) | items: all settings as they are now |
| 4 | `START` | 21 bytes (6.1) | |
| 5 | `STOP` | | |
| 6 | `LINK_BAUD` | `u32 baud` (2.4) | |
| 7 | `REBOOT` | | |

- `STOP` stops the stream that runs. `OK` as well if there is none.
- `REBOOT` resets the chip after the response. Not while a stream runs: `STATE`. The host does not repeat it.
- `LINK_BAUD` is `UNKNOWN` on USB, `OUT_OF_RANGE` for a rate the device cannot do, `STATE` while a stream runs.

### 4.2 Sequence and repeats

- The host sends one command at a time and waits for its response. Each new command has the next `seq`.
- Without a response after 500 ms (`START`: 3 s) the host sends the same frame again. While it transmits, after 150 ms:
  otherwise one lost command would end the stream (7.4).
- A command with the `seq` and `pcrc` of the last one is a repeat: the device sends the stored response again and
  executes nothing.

### 4.3 Status

| Code | Name | Meaning |
|---|---|---|
| 0 | `OK` | |
| 1 | `UNKNOWN` | no such opcode, key or stream, or a key with the wrong scope |
| 2 | `BAD_FRAME` | arguments too short or malformed |
| 3 | `OUT_OF_RANGE` | the device cannot do this value |
| 4 | `STATE` | not possible while a stream runs |
| 5 | `HW_FAIL` | the hardware did not do it |

---

## 5. Information and settings

### 5.1 Items

Information and settings are lists of items, one behind the other:

```
offset size field
0      2    key
2      1    scope   0 RX stream, 1 TX stream, 0xFF device
3      1    len     bytes of the value
4      len  value
```

A host ignores unknown keys and bytes behind the known ones. Text has no terminator.

### 5.2 Information (`GET_INFO`)

| Key | Name | Scope | Value |
|---|---|---|---|
| 0x01 | `INFO_PROTO` | device | `u8 major`, `u8 minor`: 1, 0. A host refuses another `major` |
| 0x02 | `INFO_CHIP` | device | `u16 chip` (`esp_chip_model_t` of ESP-IDF: 1 ESP32, 9 ESP32-S3, 13 ESP32-C6, 23 ESP32-C5, 32 ESP32-S31), `u16 revision` (major × 100 + minor); for display |
| 0x03 | `INFO_FW` | device | text: version of the firmware |
| 0x04 | `INFO_SERIAL` | device | text: unique for every device |
| 0x05 | `INFO_MAX_PAYLOAD` | device | `u16`: longest payload of `DATA` to the device |
| 0x10 | `CAP_FREQ_RANGE` | stream | `u64 min`, `u64 max`; one item per band |
| 0x11 | `CAP_PROFILE` | stream | one item per profile (5.3) |
| 0x12 | `CAP_GAIN` | stream | `i32 min`, `i32 max`, `i32 step`, `i32 default` in cdB, `u8 agc` (1: `GAIN_MODE` 1 exists) |
| 0x13 | `CAP_LEVEL` | stream | `u8 format`, `i32 full_scale`; one item per format |

A device without items of scope 1 cannot transmit. `full_scale` is the sample value of a full converter (RX), or of the
end of the transmitter's linear range (TX). Hosts divide by it.

### 5.3 Profiles

A profile is a sample rate the device can sustain over this link, with the filters that belong to it. A host picks one
by rate and format; the ids have no meaning.

```
offset size field
0      2    id
2      4    rate_num      rate = rate_num / rate_den samples per second
6      4    rate_den
10     4    usable_bw     Hz: two-sided width of the flat part of the filters
14     1    formats       bit n: format n (5.5)
15     4    max_samples   0: continuous. Else the most samples of a burst
```

A burst is for rates the link cannot carry. RX: a snapshot, taken at once and sent afterwards. TX: a loop, loaded first
and then repeated without a gap; its length is a multiple of 4.

### 5.4 Settings (`SET`)

| Key | Name | Scope | Value | Default | During the stream |
|---|---|---|---|---|---|
| 0x20 | `FREQ` | stream | `u64` Hz, centre frequency | in the first band | RX yes, TX no |
| 0x21 | `FREQ_CORR` | device | `i32` ppb, −100 000 to 100 000: every tuning is multiplied by `1 + ppb / 10⁹` | 0 | RX yes, TX no |
| 0x22 | `PROFILE` | stream | `u16` id | the first one | no |
| 0x23 | `FORMAT` | stream | `u8` (5.5) | CI16 if the profile has it, else CI8 | no |
| 0x24 | `GAIN_MODE` | stream | `u8`: 0 manual, 1 automatic | 0 | yes |
| 0x25 | `GAIN` | stream | `i32` cdB. TX: level, 0 is `full_scale` at the lowest setting of the output stage | `CAP_GAIN`; TX: 0 | yes |

- All or nothing: if one item is not possible, the device changes nothing.
- The device rounds to what it can do. The response has the real values.
- `PROFILE` sets `FORMAT` to its default, unless the same `SET` has a `FORMAT` too.
- "No" gives `STATE`: the host stops the stream, sets and starts again. The settings of the other stream can always
  change.
- The settings stay until a reset or a change of the link (2.4).

### 5.5 Samples

| Format | Name | Bytes | Layout |
|---|---|---|---|
| 0 | `CI16` | 4 | `i16 I`, `i16 Q` |
| 1 | `CI8` | 2 | `i8 I`, `i8 Q` |
| 2 | `CI10` | 5 for 2 samples | `i10 I0`, `i10 Q0`, `i10 I1`, `i10 Q1`, the first one in the lowest bits |

With `CI10` a frame holds an even number of samples from an even index on, and an odd `count` in `START` gives
`OUT_OF_RANGE`.

A signal above the centre frequency has a positive frequency in I + jQ, for RX and TX.

---

## 6. Streams

### 6.1 Start and end

Arguments of `START`:

```
offset size field
0      1    sid
1      4    tag       chosen by the host, new for every start; the reports repeat it
5      8    count     samples until the stream ends by itself; 0: until STOP. A burst: its length, not 0
13     4    prebuf    TX, continuous: samples there before the output begins; 0, or too many: 7/8 of the credit
17     4    repeat    TX, loop: how many times; 0: until STOP. The ESP32-C5 plays long loops a few µs longer
```

`START` gives `STATE` while a stream runs. After the response comes a first report. The states in the reports:

| State | Name | Meaning |
|---|---|---|
| 0 | `IDLE` | ended by `STOP` |
| 1 | `PREBUF` | TX: collects samples |
| 2 | `RUNNING` | |
| 3 | `ENDED` | all samples or repeats are done |
| 4 | `FAULT` | ended by a fault of the hardware |
| 5 | `SILENT` | TX: ended because the host was silent (7.4) |

A report with 0, 3, 4 or 5 is the last one of its stream. The host ignores reports with another `tag` than its own.

### 6.2 Received samples

- `DATA` has 1024 bytes, over USB bulk 16 384, in `CI10` the nearest number of whole pairs below. The last frame before
  the end or before a gap can be shorter.
- `aux` has only 24 bits of the index. The full index is the one with these low bits that is nearest to the expected
  one, the end of the frame before.
- `DATA` before the first report with the own `tag` belongs to an earlier stream.
- An index above the expected one is a gap: samples were lost or dropped. The stream goes on in time.
- A stream without a report for 1 s is lost: `PING`, and if there is no answer, connect again (2.3).

### 6.3 `SINFO`

Sent at the start, after every change of a setting that concerns the stream, every 100 ms, at least every 2²² samples,
and at the end.

```
offset size field
0      4    tag
4      1    state     6.1
5      3    0
8      8    index     of the next sample
16     8    freq      Hz, of the next sample
24     4    gain      cdB
```

A new `FREQ` during the stream makes a gap of some milliseconds. The `SINFO` with the new frequency comes before the
first sample that has it.

---

## 7. Transmitting

### 7.1 Course

`START` switches the transmitter on, silent. The host sends `DATA` from index 0 on. The output begins when `prebuf`
samples are there, or all `count` of them; the device raises a `prebuf` that is too small for it. A loop begins when all
its samples are there.

If the state stays `PREBUF` although the host has sent all it may, the last frame was lost: the host sends it again. If
a loop starts with `lost` above 0, it repeats the hole: the host stops it and loads it again.

`STOP` ends the output at once and discards what is still in the buffer. A host that wants everything to go out gives
`count`, or waits until `play` has passed its last sample.

### 7.2 Credit and `TXSTAT`

The host may send samples with an index below `credit`. The device extends `aux` as in 6.2.

```
offset size field
0      4    tag
4      1    state      6.1
5      3    0
8      8    play       index of the sample that goes out now; 0 in a loop
16     8    credit     the first index that may not be sent yet
24     8    underrun   samples that were not there in time, since the start
32     8    lost       samples missing between others, since the start
```

`TXSTAT` comes at the start, when the output begins, at the end, and in between so often that the host can use the
credit: eight times while all buffered samples go out, but every 2 ms to 100 ms.

The payload of a frame should be a multiple of 512 bytes, over USB bulk `INFO_MAX_PAYLOAD`, in `CI10` the
nearest number of whole pairs below: others fill the memory of the device before the credit is used up, and samples get
lost.

### 7.3 Missing samples

Instead of a missing sample the device sends silence, and the time goes on. Samples that come too late, twice or beyond
the credit are discarded. A host that falls behind (`play` above its own index, or `underrun` grows) continues at an
index ahead of `play`.

### 7.4 Dead-man rule

If no valid frame of the host arrives for **500 ms**, the device ends the stream (`SILENT`) and the transmitter is off.
A host that has no samples to send, for example during a loop, sends a `PING` every 200 ms.

---

## 8. Sequences

```
receive                                       transmit
host                 device                   host                     device
PING         ──────▶ RSP                      PING, GET_INFO, STOP ──▶ RSP each
GET_INFO     ──────▶ RSP items                SET PROFILE, FREQ, GAIN ▶ RSP settings
STOP         ──────▶ RSP                      START sid 1  ──────────▶ RSP, TXSTAT PREBUF, credit
SET PROFILE, FREQ ─▶ RSP settings             DATA 0, 1, ... ────────▶ TXSTAT RUNNING, play, credit
START sid 0  ──────▶ RSP, SINFO RUNNING       DATA ... below credit ─▶ TXSTAT ...
                     DATA, DATA, SINFO ...    STOP         ──────────▶ RSP, TXSTAT IDLE
STOP         ──────▶ RSP, DATA, SINFO IDLE
```

---

## 9. Test vectors

`tests/vectors/` has frames, items, damaged input for the receiver and both sequences of section 8 byte by byte, free
for any use (CC0-1.0).
