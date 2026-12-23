# ESP32 (classic): hardware access reference

How the radio of the classic ESP32 has to be used for IQ receive and transmit, and why. This file covers registers,
bring-up, limits and measured performance. It does not cover the host protocol (`PROTOCOL.md`) or how the firmware is
built (`PLAN.md`). Where a fact sets a device capability, it says so in one phrase (→ capability: …). ESPIQ has no
firmware for this chip; the procedures here are those of the probe.

| Tag | Meaning |
|---|---|
| **[HW]** | Measured on the board described in section 0 with the probe firmware `tools/esp32-probe/`. |
| **[RE]** | From our own disassembly of Espressif's binary libraries (ESP-IDF v6.1) and of the ROM. |
| **[Ref]** | Read in a reference repository (section 0.3). Not verified on the board unless a [HW] line says so. |
| **[Hyp]** | Hypothesis or inference that has not been tested. |
| **[Open]** | Not known yet. Listed again in section 14. |

"probe: X" names the probe command that measured a fact, "script: Y" the host script under
`tools/esp32-probe/scripts/`.

---

## 0. Status, board, sources

### 0.1 Status

| Area | State |
|---|---|
| RX snapshot at 80, 40 and 16 MSa/s | verified [HW] |
| Gap-free RX at 16 MSa/s by bank exchange, decimated on core 1, streamed over a UART | verified at sample level [HW] |
| TX: continuous stream from the host, written by core 1 | verified on air [HW] |
| TX: playback engine | runs, but nothing reaches the antenna (10.5) [HW] |
| Tuning in 2.4 GHz | verified around 2437 MHz [HW] |
| Streams at double rate over an FT232R on UART2 | verified, RX and TX [HW] |
| Runs longer than 15 s, RX and TX at the same time, absolute power | not tested [Open] |

### 0.2 Board

ESP32-D0WDQ6 rev v1.0, 4 MB flash (QIO, 80 MHz), 40 MHz crystal, no PSRAM found. Two Xtensa LX6 cores at 240 MHz. One
USB socket: a CP2102 bridge on UART0 (VID:PID `10c4:ea60`). The chip has no USB of its own.
A second bridge, an FTDI FT232R (`0403:6001`), is wired to UART2 with 20 cm jumper wires. [HW]

### 0.3 Sources

`tools/` holds local proof-of-concept code. It is not part of the repository (`.gitignore`), so the probe and the
scripts named here are not in a clone.

- **Probe firmware** `tools/esp32-probe/main/`: `probe.c` (bring-up, commands), `stream.h` (RX stream and filters),
  `txs.h` (TX stream), `paced.h` (TX at a fixed rate).
- **Vendor libraries** `librftest.a`, `libphy.a`, `libbttestmode.a` and the ROM image, disassembled → [RE].
- **Reference repositories** (facts read, no code copied) → [Ref]: `esp-sdr` (RX snapshots on the ESP32), `zsdr`
  (register description of the ESP32). Neither has gap-free RX or TX on this chip.

---

## 1. Chip summary

| Item | Value | Tag |
|---|---|---|
| Radio | 2.4 GHz only | [HW] |
| Raw RX samples | 10-bit signed I and Q, 80/40/16 MSa/s | [HW] |
| Capture memory | 64 KiB of SRAM1 in two halves of 32 KiB, switched separately | [HW] |
| Best continuous input rate | **16 MSa/s** (15 cycles per word and core) | [HW] |
| RX DSP | CIC2 and FIR on core 1; MAC16 gives one filter tap per cycle | [HW] |
| TX | core 1 writes each sample into a register, ≤ 10 MSa/s | [HW] |
| Host link | UART only: 150 kB/s through the CP2102, 300 kB/s through an FT232R, 1000 kB/s by the UART itself | [HW] |
| Streams with the host, ci8 | CP2102: 71.4 kSa/s RX, 72.1 kSa/s TX. FT232R: **142.9 kSa/s RX, 144.2 kSa/s TX**. The bridge is the limit in all four cases | [HW] |

---

## 2. Memory map, boot

### 2.1 Memory map

| Region | Use |
|---|---|
| `0x3ffe8000`–`0x3ffeffff` | lower bank (8192 words) |
| `0x3fff0000`–`0x3fff7fff` | upper bank (8192 words) |
| `0x400a0000`–`0x400bffff` | the same SRAM1 through the instruction bus, in reverse order: must stay free of code |

- The linker has to keep code below `0x400a0000` and `.bss` below `0x3ffe0000`. The probe checks both with `ASSERT`
  (`main/sram_guard.ld`), and keeps the banks out of the heap. [HW]
- About 180 kB of internal heap are free in the probe without stream buffers. [HW]

### 2.2 Bring-up without the Wi-Fi stack

Order [HW]:

1. `nvs_flash_init()`
2. `esp_wifi_power_domain_on()`. Without it the PHY start hangs.
3. `esp_phy_rftest_config(1)`, `esp_phy_rftest_init()`
4. Bank mode to 0 (3.2). The init leaves it at 2, so the CPU does not own the lower bank.
5. `esp_phy_test_start_stop(0)`, then tune (section 6).

Build: `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y`, `-O2`, 240 MHz, interrupt and task watchdog off.

- After `esp_phy_rftest_init()` **`periph_module_enable()` does not return**, and with it `uart_param_config()` and
  `uart_driver_install()`. Set the clock and reset bits in DPORT directly and use the `uart_ll` functions. Cause
  [Open]. [HW]
- `esp_phy_rftest_init()` switches off the RTC and the timer group 0 watchdog and turns all peripheral clocks on [RE].
  Start the RTC watchdog again afterwards.

### 2.3 Two cores

Core 1 runs capture and filters (RX) or the sample clock (TX) with interrupts masked. Core 0 serves the UART. One rule
for core 0: **do not poll the timer in a tight loop while waiting.** Doing so slows core 1 by 16 % and makes it miss
deadlines; `esp_rom_delay_us(100)` between polls costs nothing. script: `tlog.py` [HW]

---

## 3. Dump engine and banks

### 3.1 Registers

| Register | Field | Meaning | Tag |
|---|---|---|---|
| `0x60033d90` control | 31 | run | [HW] |
| | 19 | trigger (snapshot) | [HW] |
| | 18 | done | [HW] |
| | 17 | circular | [HW] |
| | 16 | 16 MSa/s, also when bit 15 is set | [HW] |
| | 15 | 40 MSa/s; bits 15 and 16 clear: 80 MSa/s | [HW] |
| | 13:0 | count = ring length; 0 = 16 384 | [HW] |
| `0x60033d94` index | 14:0 | write position | [HW] |
| `0x60033dc4` lanes | 4 × 8 | source of each byte of the word; `0x03020100` = I/Q | [HW] |
| `0x3ff000a8` owner | 6:5 | bank mode (3.2) | [HW] |

Snapshot durations of 16 380 words at 240 MHz: 49 211, 98 351 and 245 771 cycles, exactly 80, 40 and 16 MSa/s. [HW]

### 3.2 Bank mode

| Mode | Engine writes | CPU owns |
|---|---|---|
| 0 | nothing | both |
| 1 | the upper bank, at index 0…8191 | lower |
| 2 | the lower bank, at index 0…8191 | upper |
| 3 | both as one buffer of 16 384 words | none |

In modes 1 and 2 indices from 8192 on are lost. A bank owned by the engine reads as stale or constant data. [HW]

### 3.3 Gap-free harvest

The ring is **8192 words** long, so it fits one bank, and the bank under it is exchanged once per turn. The index runs
on without a jump. Turn length T = 8064 words, guard G = 32 words. Per turn [HW]:

1. Wait until the index reaches the planned position, then switch the mode 2 ↔ 1.
2. The engine follows 2 to 4 words later. The first word that is no longer the marker `0xa5a0055a` shows the exact
   place. Words before it are taken from the old bank, words after it from the new one.
3. Filter the released bank, write markers around the place of its next exchange, move the plan by T.

T has to be shorter than the ring, otherwise a bank would be overwritten where its last turn began.

### 3.4 Verification

| Test | Result | Tag |
|---|---|---|
| Phase of a carrier across the exchange, 16 MSa/s, six carriers (−3…+4 MHz) | **no word lost or doubled at 389 exchanges** without foreign packets; largest deviation 15.7° against 33…89° for one word. The same measure inside one bank spreads equally. script: `edge2.py` | [HW] |
| Stream of 12 s, twice (23 821 turns each) | no deadline missed. script: `long.py` | [HW] |

→ capability: gap-free RX input at 16 MSa/s.

---

## 4. Sample word

| Bits | Content | Tag |
|---|---|---|
| 9:0 | Q, two's complement | [HW] |
| 19:10 | I, two's complement | [HW] |
| 26:20 | gain index at this sample | [HW] |
| 31:27 | status flags, change with packets on air | [HW] |

With I and Q the other way round (as in `esp-sdr`) the spectrum is mirrored. A DC offset of a few percent of full scale
remains; a high-pass or a tuning offset has to deal with it. [HW]

---

## 5. Native rates and aliasing

The lower rates only skip samples, there is no digital filter: a carrier at +10 MHz folds in at full level at 16 MSa/s.
Only the analog filter (7.2) protects the band. [HW]

With the filter at its narrowest, a carrier at ±16 or ±32 MHz is ≈ 39 dB below one in the centre at the output of the
whole chain; the result is limited by the noise of the measurement (script: `alias.py`). So 16 MSa/s is usable as
continuous input. The filter curve (7.2) suggests ≥ 45 dB. [HW]

Noise density at gain 50: −113.2, −112.8 and −112.2 dBFS/Hz at 80, 40 and 16 MSa/s. The low rate costs 1 dB. [HW]

---

## 6. Tuning

- Wi-Fi channels: `set_chanfreq(mhz, 0)`.
- Any other frequency or an offset: set a channel, clear bit 7 of analog register `0x62`:1:0 (releases the capacitor
  search), then `rom_set_rf_freq_offset(0, mhz, off)`. `off` counts in 1/1024 MHz (≈ 977 Hz); −512…+512 works. [HW]
- Afterwards `rom_pbus_workmode()`, `rom_pbus_xpd_tx_off()`, `rom_pbus_xpd_rx_on(1)`, `rom_set_rxclk_en(1)` and bits 9
  and 8 of `0x3ff460a0`. [HW]
- The board is ≈ 49 kHz (20 ppm) away from the HackRF. The host needs a frequency correction. [HW]
- Receiver spur at 2440 MHz (61 × 40 MHz), ≈ −46 dBFS. [HW]

---

## 7. Gain, bandwidth, levels

### 7.1 Gain

`0x3ff5c02c`: index in bits 31:24, bit 23 forces it, cleared = AGC. About 0.9 dB per step from index 28 to 72. 72 is the
highest calibrated index; from 84 on the receiver saturates. [HW]

### 7.2 Analog filter

Analog registers `0x67`:1:1 and `0x67`:1:2 (I and Q): bit 7 set, code in bits 6:0. A higher code is narrower; the start
value is code 80. Level in dB against the offset from the centre [HW]:

| Code | 6 MHz | 8 MHz | 10 MHz | 12 MHz | 16 MHz | 24 MHz | 32 MHz |
|---|---|---|---|---|---|---|---|
| 127 | −3 | −19 | −32 | −40 | −45 | | |
| 96 | | −4 | −17 | −28 | −42 | | |
| 80 | | | −8 | −19 | −37 | | |
| 64 | | | | −7 | −27 | | |
| 32 | | | | | −3 | −17 | −34 |

Use code 127 for the 16 MSa/s stream. Code 0 is flat over this range.

---

## 8. RX DSP on core 1

### 8.1 Cost of the parts

| Part | Cycles | Tag |
|---|---|---|
| Read a word from the bank | 1.25; through the instruction bus 8.25 | [HW] |
| CIC2, R = 8 | 10.5 per word | [HW] |
| CIC2, R = 16 | 9.0 per word | [HW] |
| FIR, 256 taps | 1.05 per tap | [HW] |

- **CIC2** computes I and Q together in unsigned arithmetic (sign bits flipped with one `xor`), unrolled in assembly.
- **FIR:** `mula.dd.*.ldinc` multiplies, adds and loads in one cycle. It only runs at that speed if every register is
  loaded three cycles before its use: the coefficient array is moved by one sample for that. Loading later costs a stall
  (1.5 or 2 cycles per tap). [HW]
- MAC16 loads aligned pairs of samples. The decimation of the FIR therefore has to be **even**. An odd one gives wrong
  output. [HW]

### 8.2 Load of core 1 at 16 MSa/s

One turn of 8064 words lasts 120 960 cycles. script: `part.py`, `dry.py` [HW]

| Output | CIC R | FIR D | Taps | Load |
|---|---|---|---|---|
| 62.5 kSa/s | 8 | 32 | 256 | 89 % |
| 125 kSa/s | 8 | 16 | 128 | 90 % |
| 142.9 kSa/s | 8 | 14 | 128 | 93 % |
| **250 kSa/s** | 8 | 8 | 64 | **94 %** |
| 500 kSa/s | 8 | 4 | 32 | 103 %, misses turns |
| 62.5 kSa/s | 16 | 16 | 256 | 78 % |
| 71.4 kSa/s | 16 | 14 | 256 | 80 % |
| 35.7 kSa/s | 16 | 28 | 384 | 75 % |

→ capability: the chip can deliver 250 kSa/s; more needs a second core in the filter chain.

### 8.3 Streams to the host

| Stream | Rate to the host | Result | Tag |
|---|---|---|---|
| **142.9 kSa/s ci8**, FT232R | 288 kB/s | 15 s, no gap | [HW] |
| 125 kSa/s ci8, FT232R | 252 kB/s | 4 s, no gap | [HW] |
| 71.4 kSa/s ci16, FT232R | 288 kB/s | 4 s, no gap | [HW] |
| 62.5 kSa/s ci16, FT232R | 252 kB/s | 4 s, no gap | [HW] |
| 71.4 kSa/s ci8, CP2102 | 143 kB/s | 12 s, no gap | [HW] |
| 62.5 kSa/s ci8, CP2102 | 125 kB/s | 4 s, no gap | [HW] |
| 35.7 kSa/s ci16, CP2102 | 143 kB/s | 12 s, one of 1672 frames damaged on the line | [HW] |
| 31.25 kSa/s ci16, CP2102 | 125 kB/s | 4 s, no gap | [HW] |

Frames carry a sequence number and a CRC-32. The CP2102 line is not free of errors, so a frame check is
needed. script: `long.py`, `ftdi.py`, `ftdi2.py`

### 8.4 Alias rejection (filter code 127)

**71.4 kSa/s** (R = 16, D = 14, 256 taps). Level against a carrier at 9 kHz; the noise floor is at −40…−48 dB, so the
values are lower limits. [HW]

| Offset | 28 kHz | 33 kHz | 40 kHz | 45 kHz | 80 kHz | 150 kHz | 1 MHz | 2 MHz | 4…32 MHz |
|---|---|---|---|---|---|---|---|---|---|
| Level | 0 dB | −4 | −23 | −31 | −34 | −39 | −31 | −38 | ≤ −38 |

**142.9 kSa/s** (R = 8, D = 14, 128 taps). Floor at −45…−48 dB. script: `ftdi2.py alias` [HW]

| Offset | 50 kHz | 56 kHz | 64 kHz | 75 kHz | 90 kHz | 150 kHz | 1 MHz | 2 MHz | ±16 MHz |
|---|---|---|---|---|---|---|---|---|---|
| Level | 0 dB | −1 | −3 | −8 | −23 | −36 | −35 | −34 | ≤ −39 |

→ capability: usable bandwidth 56 kHz at 71.4 kSa/s and ≈ 105 kHz at 142.9 kSa/s (fold ≤ −23 dB at the edge).

---

## 9. Host link: UART

| Part | Limit | Tag |
|---|---|---|
| UART of the ESP32, internal loopback, polled | **10 Mbaud, 1000 kB/s**, 200 kB without an error. Higher rates not tested. probe: `ULOOP` | [HW] |
| CP2102 | **1.5 Mbaud, 150 kB/s** in either direction | [HW] |
| FT232R on UART2 | **3 Mbaud, 300 kB/s** in each direction, also both at once, no error in 300 kB each. The FT232R has no higher rate. script: `u2.py` | [HW] |
| CP2102 with the Linux driver | 921 600 baud: the driver caps every higher request | [HW] |

- **The bridge is the bottleneck**, not the chip: core 1 can deliver 250 kSa/s in ci8, which is 500 kB/s.
- 1.5 Mbaud needs the vendor request `SET_BAUDRATE` (`0x1E`) sent to the bridge directly. It is lost at every baud rate
  change through the driver. script: `cprate.py` [HW]
- Keep 8 bytes of the 128-byte transmit FIFO free. Filling it completely loses two bytes. [HW]
- The receive FIFO overflows after 850 µs at 1.5 Mbaud. [HW-derived]
- Flash at 460 800 baud. 921 600 damaged data once. [HW]
- **Pins for a second bridge:** UART2 with GPIO17 = TX and GPIO16 = RX. They sit directly on the UART (IO_MUX). On
  modules with PSRAM (WROVER) these pins are taken. 3.3 V levels. 20 cm of jumper wire carry 3 Mbaud without an error.
  [HW]
- The FT232R runs at 3 Mbaud with the normal Linux driver, no vendor request needed. [HW]
- The full 250 kSa/s need 5 Mbaud or more, so a high-speed bridge such as the FT232H. Rates above 3 Mbaud on real pins
  are [Open].
- Commands stay on UART0; a stream uses only one of the two UARTs.

---

## 10. TX

### 10.1 Chain on and off

```c
/* on */
esp_phy_test_start_stop(3);
esp_phy_tx_contin_en(true);
esp_phy_wifi_tx_tone(1, channel, backoff);
rom_stop_tx_tone(1);                    /* the tone ends, the chain stays on */
/* off */
esp_phy_wifi_tx_tone(0, channel, 80); esp_phy_tx_contin_en(false); esp_phy_test_start_stop(0);
rom_stop_tx_tone(0); rom_pbus_xpd_tx_off(); rom_pbus_workmode();
```

Switching on takes 0.3–0.4 ms. After switching off the HackRF sees no carrier. [HW]

**Backoff:** ≈ 0.23 dB per step from 0 (loudest) to 104. **At 112 and 120 it wraps around to about full
power.** Always limit it to 104. [HW]

### 10.2 Transmit register `0x600050d0`

| Bits | Content |
|---|---|
| 9:0 | I, signed |
| 19:10 | Q, signed |

The value goes to the DAC and stays until the next write. At the address `0x3ff450d0` a write takes 12 cycles, at
`0x600050d0` 18. With one core as sample clock [HW] (script: `paced.py`):

| Output rate | Cycles per sample | Writes late by more than half a period | Seen on air |
|---|---|---|---|
| 1 MSa/s | 240 | 0 | yes |
| 2 MSa/s | 120 | 0 | |
| 4 MSa/s | 60 | 0.2 % | yes |
| 6 MSa/s | 40 | 0.3 % | |
| 8 MSa/s | 30 | 0.7 % | |
| 10 MSa/s | 24 | 1.9 % | |
| 12 MSa/s | 20 | falls behind | |

A 50 kHz tone at 1 MSa/s: image −44 dBc, repetition at −950 kHz −26 dBc. [HW]

Espressif's errata for early ESP32 revisions warn that repeated writes to one address below `0x3ff80000` can get lost
[Ref]. The tones on air show no sign of it, but a count of lost writes is [Open].

### 10.3 Stream from the host

Core 0 receives ci8, interpolates by L with a FIR of 16 taps per phase and fills a ring. Core 1 interpolates linearly
by 4 and writes the register. The input rate is 240 MHz / (4 × L × cycles). script: `txs.py`, `gap.py`, `long.py`,
`ftdi.py` [HW]

| Input | L | Cycles | Output | Bridge | Result |
|---|---|---|---|---|---|
| 62.5 kSa/s | 16 | 60 | 4.0 MSa/s | CP2102 | no byte lost, no underrun |
| 69.4 kSa/s | 16 | 54 | 4.4 MSa/s | CP2102 | the same, also with the transmitter on |
| 72.1 kSa/s | 16 | 52 | 4.6 MSa/s | CP2102 | the same, 14 s and 2.0 MB |
| 125 kSa/s | 8 | 60 | 4.0 MSa/s | FT232R | the same, 4 s |
| 138.9 kSa/s | 8 | 54 | 4.4 MSa/s | FT232R | the same, 4 s |
| **144.2 kSa/s** | 8 | 52 | 4.6 MSa/s | FT232R | the same, 15 s and 4.3 MB |

- **Flow control:** the ESP32 sets the clock. It answers one byte for every 512 bytes taken; the host starts with 8
  blocks of credit (14 at 3 Mbaud). The input buffer has to hold all of the credit, and core 0 has to empty the FIFO
  even while it waits for the ring. Otherwise about 1 % of the data is lost.
- Core 0 is busy for ≈ 45 % of the time, at 72.1 kSa/s with L = 16 as well as at 144.2 kSa/s with L = 8.
- Check the timing once per group of four samples. A check for every sample is too slow for core 1.
- In runs with a check for every sample both cores sometimes stood still for 1 ms, and the FIFO overflowed. With the
  check per group this did not happen in more than 20 runs. Cause [Open].

→ capability: continuous TX from the host at 144.2 kSa/s ci8 (FT232R) or 72.1 kSa/s (CP2102).

### 10.4 Level and purity (channel 6, backoff 80, tone at 10 kHz)

| Amplitude (of 511) | Tone | Strongest other lines |
|---|---|---|
| 100 | −13.7 dBFS at the HackRF | −38 dBc (±40 kHz beside the tone) |
| 400 | −5.6 dBFS | −21 dBc |

Stay at an amplitude of about 100. Two tones of half that level: strongest other line −36 dBc. LO leakage −46 dBc at
amplitude 100. With 144.2 kSa/s and L = 8 (tone at 20 kHz): strongest other line −33 dBc, LO leakage −36 dBc, image of
the interpolation at −1.13 MHz −45 dBc. [HW]

### 10.5 Playback engine `0x60033d98`

| Bits | Meaning |
|---|---|
| 31 | run |
| 19 | trigger; held = loop |
| 18 | done |
| 15 | 80 MSa/s, else 40 MSa/s; no 16 MSa/s |
| 13:0 | count |

16 000 words take 96 040 cycles at 40 MSa/s and 48 050 at 80 MSa/s. The engine runs with and without the transmit chain
and in every bank mode. **But its samples do not reach the antenna:** with the chain on, only the carrier is there. The
switch that connects it to the DAC is not found (11.2). [HW]

### 10.6 TX safety rules

- RTC watchdog of 10 s, fed only by the running loop, and a timer that switches the chain off.
- Backoff never above 104 (10.1).
- Flipping bit 20 or 21 of `0x60033d30` interrupts the carrier at once. [HW]

---

## 11. What does not work

### 11.1 Limits of the chip

No USB, no 5 GHz, no native rate below 16 MSa/s, no 16 MSa/s for playback.

### 11.2 Examined and rejected

| Approach | Why not | Tag |
|---|---|---|
| 40 MSa/s as continuous input | 6 cycles per word; the CIC2 needs 9 to 10.5 | [HW] |
| Ring of 16 384 words with a bank exchange | in modes 1 and 2 the engine reaches only index 0…8191, so half of the samples is lost | [HW] |
| Source field, bits 27:20 of `0x60033d90` | all 256 values give the same I/Q | [HW] |
| Other lanes | lane 4 holds the upper bits of I, 5…14 other signals, 15…63 zero: no filtered or decimated IQ | [HW] |
| CP2102 at 1.6, 1.8432, 2 and 3 Mbaud | no usable data | [HW] |
| ci16 as the normal format | halves the rate on the UART | [HW-derived] |
| Core clock above 240 MHz | `DPORT_CPU_PERIOD_SEL` = 3 changes nothing. The rest would be a different PLL frequency, which also clocks ADC, DAC and UART | [HW]/[Hyp] |
| Finding the DAC switch by flipping single bits during playback | nothing found in `0x60005000`–`0x6000511c`, `0x60006000`–`0x6000601c`, `0x60006030`–`0x60006090`, `0x600060ac`–`0x600060fc`, `0x60006100`–`0x60006190`, `0x60031200`–`0x600312fc`, `0x60033c00`–`0x60033dfc`, `0x6001c000`–`0x6001c13c`, `0x6001c400`–`0x6001c47c`, `0x6001c800`–`0x6001c89c`, `0x6001cc00`–`0x6001cd1c`, `0x6001d000`–`0x6001d07c`. Weak spots: from `0x6000507c` to `0x600050bc` a loud tone was on, and `0x60006094`–`0x600060a8` (PBUS) was left out | [HW] |
| Forced TX bits: all 64 values of `0x600060a0`[13:8], all 16 of `0x600312e0`[18:15] | no effect on the playback | [HW] |

---

## 12. Capability summary

| Capability | ESP32 value | Basis |
|---|---|---|
| Frequency range | 2.4 GHz, verified around 2437 MHz; limits [Open] | §6 [HW] |
| Tuning step | ≈ 977 Hz | §6 [HW] |
| Frequency accuracy | ≈ 20 ppm against the HackRF: needs calibration | §6 [HW] |
| RX snapshot | ≤ 16 384 samples at 80/40/16 MSa/s | §3 [HW] |
| RX continuous input | 16 MSa/s, gap-free | §3.4 [HW] |
| RX output | FT232R: 142.9 kSa/s ci8 or 71.4 kSa/s ci16; CP2102: half of that; the chip: 250 kSa/s | §8 [HW] |
| RX gain | ≈ 0.9 dB per step, manual or AGC | §7.1 [HW] |
| TX continuous stream | FT232R: 144.2 kSa/s ci8; CP2102: 72.1 kSa/s | §10.3 [HW] |
| TX loop from memory | table of samples at ≤ 10 MSa/s by core 1 (on air verified to 4 MSa/s); no engine | §10.2 [HW] |
| Host link | 150 kB/s (CP2102), 300 kB/s (FT232R), 1000 kB/s (UART alone) | §9 [HW] |

## 13. Development setup and test method

- Toolchain: `tools/esp32-probe/env.sh` adds the Xtensa compiler; `flash.sh` builds and flashes.
- **HackRF as source:** CW, amplitude 20…60, TX VGA 0, amplifier off. **As receiver:** LNA 8, VGA 14.
- **Under WSL an open CP2102 port stalls the recording of the HackRF**, mostly within a second (complete recordings:
  21 of 21 with the port closed, 0 of 14 with it open; cause [Open]). Queue the commands on the board (probe: `QADD`,
  `QRUN`), close the port, then record. script: `seq.py`. Short recordings with a repeat also work. [HW]
- **Register search:** the probe sends a tone of 5 ms as time marker, then flips each bit for 0.4 ms while the HackRF
  records. Check the length of the marker, and judge a line only against its direct surroundings, otherwise Wi-Fi
  packets look like hits. script: `scan3.py`.
- **Phase tests:** compare each exchange with the same measure inside one bank. Foreign packets cause outliers in both.

---

## 14. Open questions

1. How the playback engine is connected to the DAC. (10.5)
2. Why `periph_module_enable()` hangs after the PHY test init. (2.2)
3. The standstill of 1 ms in some TX runs. (10.3)
4. Whether repeated writes to the transmit register get lost. (10.2)
5. RX with both cores in the filter chain, for more than 250 kSa/s. (8.2)
6. UART above 3 Mbaud on real pins, with a high-speed bridge. (9)
7. Runs of 10 minutes; RX while TX; absolute power; tuning limits. (0.1, 6)
8. The baseband diagnostic bus `BB_DIAG` through the GPIO matrix into I2S-DMA, a way around the banks.
9. Alias rejection below the noise floor of the present measurement. (5, 8.4)
