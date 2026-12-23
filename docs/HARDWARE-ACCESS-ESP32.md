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
| RX: snapshot, gap-free stream, retuning during a stream | verified [HW] |
| TX: stream from the host, written by core 1 | verified on air [HW] |
| TX: playback engine | runs, but nothing reaches the antenna (10.5) [HW] |
| Transmitter off after a crash, a hang or a restart | verified with the reset of 10.6 [HW] |
| Absolute power | unknown, no calibrated receiver [Open] |

### 0.2 Board

ESP32-D0WDQ6 rev v1.0, 4 MB flash (QIO, 80 MHz), 40 MHz crystal, no PSRAM found. Two Xtensa LX6 cores at 240 MHz. One
USB socket: a CP2102 bridge on UART0 (VID:PID `10c4:ea60`). The chip has no USB of its own.
A second bridge, an FTDI FT232R (`0403:6001`), is wired to UART2 with 20 cm jumper wires. [HW]

### 0.3 Sources

`tools/` holds local proof-of-concept code. It is not part of the repository (`.gitignore`), so the probe and the
scripts named here are not in a clone.

- **Probe firmware** `tools/esp32-probe/main/`: `probe.c` (bring-up, commands), `stream.h` (RX stream and filters),
  `txs.h` (TX stream), `paced.h` (TX at a fixed rate), `u2.h` (UART2).
- **Vendor libraries** `librftest.a`, `libphy.a`, `libbttestmode.a` and the ROM image, disassembled → [RE].
- **Reference repositories** (facts read, no code copied) → [Ref]: `esp-sdr` (RX snapshots on the ESP32), `zsdr`
  (register description of the ESP32). Also Espressif's "ESP32 Series SoC
  Errata".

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
| Host link | UART only. UART0 through the board's bridge is the default; a faster bridge on UART2 is an option (9) | [HW] |
| Streams with the host, ci8, RX and TX | UART0: 41.7 kSa/s. FT232R on UART2: 142.9 kSa/s RX, 144.2 kSa/s TX. The bridge is the limit; the chip can compute 250 kSa/s for RX | [HW] |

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
- **`esp_restart()` and the vendor's exception handler hang after the PHY test init**, with the transmitter still on.
  Every restart has to take the way of 10.6. [HW]

### 2.3 Two cores

Core 1 runs capture and filters (RX) or the sample clock (TX) with interrupts masked. Core 0 serves the UART. One rule
for core 0: **do not poll the timer in a tight loop while waiting.** Doing so slows core 1 by 16 % and makes it miss
deadlines; `esp_rom_delay_us(100)` between polls costs nothing. script: `tlog.py` [HW]

### 2.4 Errata that matter here

From Espressif's errata list, chip revision v1.0, not fixed in the chip [Ref]:

- **CPU-3.21:** an interrupt during the read of a UART or I2S FIFO can block the peripheral accesses of both cores. Mask
  interrupts around every FIFO read.
- **CPU-3.10:** if one core reads DPORT (`0x3ff00000`–`0x3ff1efff`) while the other reads peripherals
  (`0x3ff40000`–`0x3ff7ffff`), the second can get a wrong value. So core 1 only writes the bank mode during a stream and
  keeps its value in a variable.
- **CPU-3.16:** two FIFO reads in a row can return the same value; at 240 MHz seven `nop` belong in between.
  `uart_ll_read_rxfifo()` of ESP-IDF has only one [RE]. It works for the streams of 10.3 [HW].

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

A carrier keeps its phase across the exchange: no word lost or doubled at 389 exchanges, with carriers from −3 to
+4 MHz. script: `edge2.py` [HW]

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

With the filter at its narrowest, a carrier at ±16 or ±32 MHz is at least 39 dB below one in the centre at the output of
the whole chain (script: `alias.py`). So 16 MSa/s is usable as continuous input. [HW]

Noise density at gain 50: −113.2, −112.8 and −112.2 dBFS/Hz at 80, 40 and 16 MSa/s. The low rate costs 1 dB. [HW]

---

## 6. Tuning

- Wi-Fi channels: `set_chanfreq(mhz, 0)`.
- Any other frequency or an offset: set a channel, clear bit 7 of analog register `0x62`:1:0 (releases the capacitor
  search), then `rom_set_rf_freq_offset(0, mhz, off)`. `off` counts in 1/1024 MHz (≈ 977 Hz); −512…+512 works. [HW]
- Afterwards `rom_pbus_workmode()`, `rom_pbus_xpd_tx_off()`, `rom_pbus_xpd_rx_on(1)`, `rom_set_rxclk_en(1)` and bits 9
  and 8 of `0x3ff460a0`. [HW]
- Range: RX from 2402 to 2480 MHz, TX on channels 1 to 13 with the same level within 1.5 dB. script: `tune.py` [HW]
- **During a stream** core 0 can retune while core 1 captures. The call takes 0.25 ms for a Wi-Fi channel and 0.55 ms
  for any other frequency; the signal is back after 1 to 3 ms. Use at most 125 kSa/s for it: at 142.9 kSa/s core 1 has
  too little reserve and can lose a turn of 8064 words. script: `live2.py` [HW]
- **Set the gain again after every tuning**, otherwise the level is off by up to 9 dB. The filter code stays. [HW]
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

One turn of 8064 words lasts 120 960 cycles. The rows for 250 and 500 kSa/s are runs without a UART (script: `dry.py`),
the others also ran as streams. [HW]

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

→ capability: the chip can compute 250 kSa/s; more needs core 0 in the filter chain.

Alias rejection and transport at 250 kSa/s are [Open].

### 8.3 Streams to the host

All without gaps in the chip [HW]:

| Link | ci8 | ci16 |
|---|---|---|
| **UART0, 921 600 baud** | **41.7 kSa/s**, 35.7 kSa/s | 20.8 kSa/s |
| UART0, CP2102 at 1.5 Mbaud (9) | 71.4 kSa/s, 62.5 kSa/s | 35.7 kSa/s, 31.25 kSa/s |
| **UART2, FT232R at 3 Mbaud** | **142.9 kSa/s**, 125 kSa/s | 71.4 kSa/s, 62.5 kSa/s |

**Every frame needs a sequence number and a CRC-32.** The line to the host has no flow control for received streams and
damages or loses single frames: up to 0.02 %, on UART0 as well as on UART2. script: `ten.py` [HW]

### 8.4 Alias rejection (filter code 127)

Level against a carrier in the pass band. From −31 dB down the values are limited by the noise of the measurement: the
rejection is at least that good. script: `ftdi2.py alias` [HW]

**71.4 kSa/s** (R = 16, D = 14, 256 taps):

| Offset | 28 kHz | 33 kHz | 40 kHz | 45 kHz | 80 kHz | 150 kHz | 1 MHz | 2 MHz | 4…32 MHz |
|---|---|---|---|---|---|---|---|---|---|
| Level | 0 dB | −4 | −23 | −31 | −34 | −39 | −31 | −38 | ≤ −38 |

**142.9 kSa/s** (R = 8, D = 14, 128 taps):

| Offset | 50 kHz | 56 kHz | 64 kHz | 75 kHz | 90 kHz | 150 kHz | 1 MHz | 2 MHz | ±16 MHz |
|---|---|---|---|---|---|---|---|---|---|
| Level | 0 dB | −1 | −3 | −8 | −23 | −36 | −35 | −34 | ≤ −39 |

→ capability: usable bandwidth 56 kHz at 71.4 kSa/s and ≈ 105 kHz at 142.9 kSa/s (fold ≤ −23 dB at the edge).

### 8.5 Signal quality at 142.9 kSa/s

QPSK at 2482 MHz, filter code 127, gain 60. script: `rxe2.py`, `rxtone.py`, `flick.py` [HW]

| Signal | Level at the output | EVM | MER |
|---|---|---|---|
| 25 kBd, 25 kHz beside the centre | −11 dBFS | **2.8 %** | 31 dB |
| the same, 10 dB weaker | −21 dBFS | 7.2 % | 23 dB |
| 50 kBd, 10 kHz beside the centre | −11 dBFS | 7.0 % | 23 dB |

- **Keep a narrow signal beside the centre.** The noise rises towards it: against 1–2 MHz offset it is 2 dB higher at
  30–60 kHz and 4 dB at 15–30 kHz, and between 30 kHz and 200 Hz it rises by another 20 dB. [HW]
- **Use gain 50 to 60.** The image of a tone is at −33…−35 dBc there, at gain 40 only at −24…−26 dBc. [HW]
- Set the digital gain for −11 dBFS rms: QPSK then peaks at 0.7 of full scale. At −5 dBFS it clips. [HW]
- The DC offset depends on frequency and gain and reaches 0.6 of the output range at gain 60 with 18 dB of digital gain.
  It has to be removed before the digital gain. [HW]

---

## 9. Host link: UART

| Part | Limit | Tag |
|---|---|---|
| **UART0 through the CP2102, ordinary Linux driver** | **921 600 baud, 92 kB/s**; the driver caps every higher request | [HW] |
| UART0 through the CP2102, vendor request | 1.5 Mbaud, 150 kB/s in either direction | [HW] |
| UART2 through an FT232R, ordinary driver | 3 Mbaud, 300 kB/s in both directions at once; the FT232R has no higher rate | [HW] |
| UART of the ESP32, internal loopback, polled | 10 Mbaud, 1000 kB/s. probe: `ULOOP` | [HW] |

- **UART0 at 921 600 baud is the default link.** It needs nothing but the USB cable. A second bridge on UART2 is an
  option for more bandwidth; most boards need wiring for it.
- A stream and its commands share one UART: the line has one wire for each direction.
- 1.5 Mbaud on the CP2102 needs the vendor request `SET_BAUDRATE` (`0x1E`), sent to the bridge directly after every baud
  rate change through the driver. script: `cprate.py` [HW]
- Keep 8 bytes of the 128-byte transmit FIFO free. Filling it completely loses two bytes. [HW]
- The receive FIFO overflows after 1.4 ms at 921 600 baud and after 0.4 ms at 3 Mbaud. Core 0 has to empty it more often
  than that, also during a tuning call. [HW-derived]
- Flash at 460 800 baud; 921 600 is not reliable. [HW]
- **Pins for a second bridge:** UART2 with GPIO17 = TX and GPIO16 = RX, directly on the UART (IO_MUX), 3.3 V. On modules
  with PSRAM (WROVER) these pins are taken. [HW]
- 250 kSa/s in ci8 are 500 kB/s and need 5 Mbaud or more, so a high-speed bridge such as the FT232H. [Open]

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

Switching on takes 0.4 ms, off 0.1 ms, and tuning back to receive 0.26 ms. The receive level is the same after each
change. After switching off no carrier is left. script: `start.py switch` [HW]

**Backoff:** ≈ 0.24 dB per step, 0 is the loudest. **Limit it to 84.** The vendor function computes backoff + 43 − (low
byte of `0x3ff46004`) in 8 bits with sign, and a negative result means full power [RE]. That register reads 22 on this
board: 104 is still quiet, 112 is at full power [HW]. 84 is safe for every value of the register.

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

### 10.3 Stream from the host

Core 0 receives ci8, interpolates by L with a FIR of 16 taps per phase and fills a ring. Core 1 interpolates linearly
by 4 and writes the register. The input rate is 240 MHz / (4 × L × cycles). script: `txs.py`, `gap.py`, `long.py`,
`ftdi.py` [HW]

No byte lost and no underrun at any of these rates:

| Input, ci8 | L | Cycles | Output | Link |
|---|---|---|---|---|
| 36.1 kSa/s | 16 | 104 | 2.3 MSa/s | UART0, 921 600 baud |
| **41.7 kSa/s** | 16 | 90 | 2.7 MSa/s | UART0, 921 600 baud |
| 62.5 kSa/s | 16 | 60 | 4.0 MSa/s | UART0, 1.5 Mbaud |
| 72.1 kSa/s | 16 | 52 | 4.6 MSa/s | UART0, 1.5 Mbaud |
| 125 kSa/s | 8 | 60 | 4.0 MSa/s | UART2, FT232R |
| **144.2 kSa/s** | 8 | 52 | 4.6 MSa/s | UART2, FT232R |

- **Flow control:** the ESP32 sets the clock. It answers one byte for every 512 bytes taken; the host starts with 8
  blocks of credit (14 at 3 Mbaud). The input buffer has to hold all of the credit, and core 0 has to empty the FIFO
  even while it waits for the ring. Otherwise about 1 % of the data is lost.
- Core 0 is busy for ≈ 45 % of the time, at 72.1 kSa/s with L = 16 as well as at 144.2 kSa/s with L = 8.
- Check the timing once per group of four samples (11.2).

→ capability: continuous TX from the host at 41.7 kSa/s ci8 (UART0) or 144.2 kSa/s (FT232R on UART2).

### 10.4 Level and purity (144.2 kSa/s, L = 8, backoff 80, channel 13)

Tone at 20 kHz; all values in dBc. script: `lo.py` [HW]

| Amplitude (of 511) | LO leakage | with offset (−1, +1) | Image | −3 and +5 × f | 2 × f |
|---|---|---|---|---|---|
| 100 | −37 | −44 | −48…−50 | −33…−34 | −51 |
| **60** | −32 | **−37** | −46 | **−42** | −54 |
| 30 | −24 | −28 | −44 | −50 | −52 |

QPSK, roll-off 0.35. script: `qual.py tx` [HW]

| Symbol rate | Peak amplitude 60 | 100 | 120 |
|---|---|---|---|
| 24 kBd | 2.2 % EVM (33 dB MER) | 2.2 % (backoff 60) | 2.4 % |
| 48 kBd | 5.3 % (26 dB) | 3.6 % (29 dB) | 3.7 % |

- **Amplitude 60 to 100** is the useful range: below, the LO leakage counts, above, the distortion.
- **LO leakage** falls by 4 to 7 dB with a constant offset added to I and Q. The value belongs to this board and
  channel.
- At amplitude 400 the distortion reaches −21 dBc.
- The image of the interpolation at −1.13 MHz lies at −45 dBc.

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

- **Reset only through the RTC watchdog with `WDT_STAGE_ACTION_RESET_RTC`.** The transmitter is then off, and the chip
  is back after 0.4 s. After `WDT_STAGE_ACTION_RESET_SYSTEM` a carrier remains (23 dB weaker) and the chip does not
  start. script: `hang.py`, `crash2.py` [HW]
- **Send every restart to that reset:** wrap `esp_restart`, `panicHandler`, `xt_unhandled_exception` and
  `esp_system_abort` with the linker option `--wrap`; interrupts off, stage 0 to ≈ 10 ms, wait. The vendor's versions
  hang (2.2) and leave the carrier on at full level. [HW]
- While transmitting, an RTC watchdog fed only by the running loop, and a timer that switches the chain off.
- Backoff never above 84 (10.1).

---

## 11. What does not work

### 11.1 Limits of the chip

No USB, no 5 GHz, no native rate below 16 MSa/s, no 16 MSa/s for playback.

### 11.2 Examined and rejected

| Approach | Why not | Tag |
|---|---|---|
| 40 MSa/s as continuous input | 6 cycles per word; the CIC2 needs 9 to 10.5. Both cores together have 12, which leaves too little for FIR and UART, and the narrow filter already makes 16 MSa/s clean enough | [HW-derived] |
| Ring of 16 384 words with a bank exchange | in modes 1 and 2 the engine reaches only index 0…8191, so half of the samples is lost | [HW] |
| Source field, bits 27:20 of `0x60033d90` | all 256 values give the same I/Q | [HW] |
| Other lanes | lane 4 holds the upper bits of I, 5…14 other signals, 15…63 zero: no filtered or decimated IQ | [HW] |
| CP2102 at 1.6, 1.8432, 2 and 3 Mbaud | no usable data, also with the vendor request | [HW] |
| TX with a timing check for every sample | too slow for core 1, and the receive FIFO overflows | [HW] |
| ci16 as the normal format | halves the rate on the UART | [HW-derived] |
| Core clock above 240 MHz | `DPORT_CPU_PERIOD_SEL` = 3 changes nothing. The rest would be a different PLL frequency, which also clocks ADC, DAC and UART | [HW]/[Hyp] |
| Finding the DAC switch by flipping single bits during playback | nothing found in `0x60005000`–`0x6000511c`, `0x60006000`–`0x6000601c`, `0x60006030`–`0x60006090`, `0x600060ac`–`0x600060fc`, `0x60006100`–`0x60006190`, `0x60031200`–`0x600312fc`, `0x60033c00`–`0x60033dfc`, `0x6001c000`–`0x6001c13c`, `0x6001c400`–`0x6001c47c`, `0x6001c800`–`0x6001c89c`, `0x6001cc00`–`0x6001cd1c`, `0x6001d000`–`0x6001d07c`. Weak spots: from `0x6000507c` to `0x600050bc` a loud tone was on, and `0x60006094`–`0x600060a8` (PBUS) was left out | [HW] |
| Forced TX bits: all 64 values of `0x600060a0`[13:8], all 16 of `0x600312e0`[18:15] | no effect on the playback | [HW] |

---

## 12. Capability summary

| Capability | ESP32 value | Basis |
|---|---|---|
| Frequency range | 2.4 GHz, verified RX 2402–2480 MHz, TX channels 1–13; limits of the PLL [Open] | §6 [HW] |
| Tuning step | ≈ 977 Hz | §6 [HW] |
| Frequency accuracy | ≈ 20 ppm against the HackRF: needs calibration | §6 [HW] |
| RX snapshot | ≤ 16 380 samples at 80/40/16 MSa/s | §3 [HW] |
| RX continuous input | 16 MSa/s, gap-free | §3.4 [HW] |
| Duplex | half duplex: core 1 serves either RX or TX | §2.3, §8.2, §10.3 |
| RX ↔ TX | 0.4 ms to TX, 0.4 ms back | §10.1 [HW] |
| RX output | UART0: 41.7 kSa/s ci8; FT232R: 142.9 kSa/s ci8 or 71.4 kSa/s ci16; computed by the chip: 250 kSa/s | §8 [HW] |
| RX gain | ≈ 0.9 dB per step, manual or AGC | §7.1 [HW] |
| Signal quality, QPSK at 25 kBd | RX 2.8 % EVM, TX 2.2 % EVM | §8.5, §10.4 [HW] |
| TX continuous stream | UART0: 41.7 kSa/s ci8; FT232R: 144.2 kSa/s | §10.3 [HW] |
| TX loop from memory | table of samples at ≤ 10 MSa/s by core 1 (on air verified to 4 MSa/s); no engine | §10.2 [HW] |
| Host link | 92 kB/s (UART0), 300 kB/s (FT232R on UART2) | §9 [HW] |

## 13. Development setup and test method

- `tools/esp32-probe/env.sh` adds the Xtensa compiler; `flash.sh` builds and flashes.
- **HackRF as source:** CW, amplitude 20…60, TX VGA 0, amplifier off. **As receiver:** LNA 8, VGA 14.
- **Frequencies without Wi-Fi:** 2482 MHz for RX, channel 13 for TX. Elsewhere packets disturb about every tenth of a
  second. Judge the EVM per block of 400 symbols.

---

## 14. Open questions

1. How the playback engine is connected to the DAC. (10.5)
2. Why `periph_module_enable()`, `esp_restart()` and the exception handler hang after the PHY test init. (2.2)
3. How the best LO offset changes with channel, level and temperature; an IQ correction for RX. (8.5, 10.4)
4. RX with both cores in the filter chain, for more than 250 kSa/s. (8.2)
5. UART above 3 Mbaud on real pins, with a high-speed bridge. (9)
6. Limits of the PLL. (6)
7. The baseband diagnostic bus `BB_DIAG` through the GPIO matrix into I2S-DMA, a way around the banks.
8. Ethernet (RMII) as host link on boards that have it.
