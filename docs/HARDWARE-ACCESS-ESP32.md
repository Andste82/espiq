# ESP32 (classic): hardware access reference

How the radio of the classic ESP32 has to be used for IQ receive and transmit, and why. This file covers registers,
bring-up, limits and measured performance. It does not cover the host protocol (`PROTOCOL.md`) or how the firmware is
built (`PLAN.md`). Where a fact sets a device capability, it says so in one phrase (→ capability: …). The code is in
`firmware/chips/esp32/`.

| Tag | Meaning |
|---|---|
| **[HW]** | Measured on the board described in section 0, with the ESPIQ firmware or the probe firmware of section 0.3. |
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
| RX: snapshot, gap-free stream, retuning during a stream | in the firmware, verified [HW] |
| TX: stream from the host and loop, written by core 1 | in the firmware, verified on air [HW] |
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
| Streams with the host | RX and TX at the same rates (8.2, 10.3). The bridge is the limit, not the chip | [HW] |

---

## 2. Memory map, boot

### 2.1 Memory map

| Region | Use |
|---|---|
| `0x3ffe8000`–`0x3ffeffff` | lower bank (8192 words) |
| `0x3fff0000`–`0x3fff7fff` | upper bank (8192 words) |
| `0x400a0000`–`0x400bffff` | the same SRAM1 through the instruction bus, in reverse order: must stay free of code |

- The linker has to keep code below `0x400a0000` and static data below `0x3ffe0000` (`memory_guard.ld`), and the heap
  has to stay out of the banks (`memory.c`). [HW]
- Static data has 180 736 bytes. `librftest.a` takes 42 281 of them. [RE]
- While the transmit chain is on, nothing writes to the banks: the TX ring and the loops can lie there. [HW]
- **Two cores that fetch code from the same 32 KB block of SRAM0 stall each other:** 105 instead of 72 cycles per point
  of the TX filter. The loops of core 1 get a block of their own (`core1.ld`). [HW]

### 2.2 Bring-up without the Wi-Fi stack

Order [HW]:

1. `nvs_flash_init()`
2. `esp_wifi_power_domain_on()`. Without it the PHY start hangs.
3. `esp_phy_rftest_config(1)`, `esp_phy_rftest_init()`
4. Bank mode to 0 (3.2). The init leaves it at 2, so the CPU does not own the lower bank.
5. `esp_phy_test_start_stop(0)`, then tune (section 6).

Build: `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y`, `-O2`, 240 MHz, interrupt and task watchdog off.

- Without a console the IDF switches off the clocks of all UARTs at boot, and its bootloader without log output leads
  the input of UART0 to a constant. Set the clock bit before the first register access and clear `sig_in_sel` of the
  input signal; otherwise sending works and nothing is received. [HW]
- Allocate the UART interrupt before the PHY start; it keeps working afterwards. [HW]
- After `esp_phy_rftest_init()` **`periph_module_enable()` does not return**, and with it `uart_param_config()` and
  `uart_driver_install()`. Set the clock and reset bits in DPORT directly and use the `uart_ll` functions. Cause
  [Open]. [HW]
- `esp_phy_rftest_init()` switches off the RTC and the timer group 0 watchdog and turns all peripheral clocks on [RE].
  Start the RTC watchdog again afterwards.
- The functions of the PHY library and the ROM wait for the radio's internal buses without a limit [RE]. Keep the RTC
  watchdog running in every state, not only while transmitting.
- **`esp_restart()` and the vendor's exception handler hang after the PHY test init**, with the transmitter still on.
  Every restart has to take the way of 10.6. [HW]

### 2.3 Two cores

Core 1 runs capture and filters (RX) or the sample clock (TX) with interrupts masked. Core 0 serves the UART. One rule
for core 0: **do not poll the timer in a tight loop while waiting.** Doing so slows core 1 by 16 % and makes it miss
deadlines; `esp_rom_delay_us(100)` between polls costs nothing. script: `tlog.py` [HW]

When core 1 unmasks again, FreeRTOS makes up for every missed tick one by one in a single interrupt. Set `CCOMPARE0` to
one tick ahead before unmasking. [RE]

### 2.4 Errata that matter here

From Espressif's errata list, chip revision v1.0, not fixed in the chip [Ref]:

- **CPU-3.21:** an interrupt during the read of a UART or I2S FIFO can block the peripheral accesses of both cores. Mask
  interrupts around every FIFO read.
- **CPU-3.10:** if one core reads DPORT (`0x3ff00000`–`0x3ff1efff`) while the other reads peripherals
  (`0x3ff40000`–`0x3ff7ffff`), the second can get a wrong value. So core 1 only writes the bank mode during a stream and
  keeps its value in a variable, and decisions on the ring index need two reads.
- **CPU-3.16:** two FIFO reads in a row can return the same value; at 240 MHz seven `nop` belong in between.
  `uart_ll_read_rxfifo()` of ESP-IDF has only one and masks nothing [RE], and `uart_ll_rxfifo_rst()` empties the FIFO by
  reading it [RE]: do the reads yourself and mask both.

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

1. Wait until the cycle counter says that the planned position is near, then until the index reaches it, and switch the
   mode 2 ↔ 1. The index alone is ambiguous when more than half a ring is left, as after a start or an overrun.
2. The engine follows 2 to 4 words later. The first word that is no longer the marker `0xa5a0055a` shows the exact
   place. Words before it are taken from the old bank, words after it from the new one.
3. Filter the released bank, write markers around the place of its next exchange, move the plan by T.

The exchange comes at most 12 words late while core 0 serves the host; the markers cover 48. [HW]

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
| 26:20 | gain index that is set, not always the one in force (7.1) | [HW] |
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
  search), then `rom_set_rf_freq_offset(0, mhz, off)`. `off` counts in 1/1024 MHz (≈ 977 Hz); −512…+512 works. The PLL
  itself moves in steps of ≈ 458 Hz: the real frequency is −60 to +495 Hz beside the computed one. [HW]
- **Only after the PHY start and after transmitting:** `rom_pbus_workmode()`, `rom_pbus_xpd_tx_off()`,
  `rom_pbus_xpd_rx_on(1)`, `rom_set_rxclk_en(1)`, bits 9 and 8 of `0x3ff460a0`, then the gain as in 7.1. The receive
  path stays on while tuning. [HW]
- **The PLL reaches 2155 to 2911 MHz** on this board, for RX and TX, with the sequence above and no other setting.
  Beyond that it stays at its end, and nothing reports it. ESPIQ offers 2180 to 2880 MHz, because the ends differ from
  chip to chip. [HW]
- The level falls towards the upper end. TX at the lowest power, seen by a HackRF: the same from 2180 to 2500 MHz,
  7 dB less at 2600, 22 dB at 2700, 36 dB at 2880 MHz (part of it is the HackRF). RX, a tone from an ESP32-S31: −12 dBFS
  at 2184 and 2604 MHz, −25 at 2704, −32 to −37 from 2754 to 2904 MHz, there still 40 dB over the noise. [HW]
- On the Wi-Fi channels 1 to 13 the TX level is the same within 1.5 dB. script: `tune.py` [HW]
- **During a stream** core 0 can retune while core 1 captures. The call takes 0.25 ms for a Wi-Fi channel and 0.55 ms
  for any other frequency; the receiver has settled within one turn (0.5 ms). With the turns dropped for that and the
  memory of the filters the stream is silent for 3.0 ms, 3.5 ms at 62.5 kSa/s, at most 4.0 ms. No turn is
  missed, also at 142.9 kSa/s. [HW]
- **The gain stays while tuning**, as does the filter code, unless `rom_pbus_workmode()` is called: that clears FORCE
  and leaves the gain to the AGC (7.1). [HW]
- The board is ≈ 49 kHz (20 ppm) away from the HackRF. The host needs a frequency correction. It drifts
  by about 5 kHz within minutes of transmitting. [HW]
- **The LO has fractional spurs up to −45 dBc.** A strong signal beside the band can appear inside it: with the LO at
  2480.9648 MHz one 1.000 MHz away. Where a spur lies depends on the fraction of the PLL; one step of 1/1024 MHz moves
  what it lets in by 1.8 kHz, a fold only by 1 kHz. Tune a few kHz aside if such a line disturbs. [HW]
- Receiver spurs at multiples of 40 MHz: 2440 MHz ≈ −46 dBFS, 2480 MHz −36.5 dBFS at gain 50. [HW]

---

## 7. Gain, bandwidth, levels

### 7.1 Gain

`0x3ff5c02c`: index in bits 31:24, bit 23 (FORCE) forces it, cleared = AGC. About 0.9 dB per step from index 28 to 72.
72 is the highest calibrated index; from 84 on the receiver saturates. [HW]

- **The receiver takes a new index only while FORCE is on.** Writing the same index again does nothing. [HW]
- **Setting FORCE is a race with the AGC:** in 0.1 to 0.5 % of the cases the AGC still puts its own gain in force
  afterwards, −34 to +16 dB off, until the index changes. Neither the register nor the gain index in the sample word
  shows it. Waiting before FORCE, clearing and setting it again, or `disable_wifi_agc()` around it do not help. [HW]
- So: keep FORCE on. When it has to be set, wait 200 µs, write a neighbouring index, wait 20 µs, write the right one:
  no wrong gain in 125 000 cases (1 in 117 000 without the 200 µs), and none in 160 000 tunings with FORCE on. [HW]
- **The AGC is no use for IQ:** with a steady carrier its index jumps between 42 and 60, the level by 17 dB.
  → capability: no AGC. [HW]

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

Use code 127 at 16 MSa/s, for streams and snapshots, 64 at 40 MSa/s and 32 at 80 MSa/s. Code 0 is flat over this range.
The attenuation differs between boards: at 10 MHz with code 127 it is 28 dB on another one, and 35 dB at 11 MHz. [HW]
At the edge of 10, 20 and 32 MHz of usable bandwidth the alias rejection is 32, 27 and 34 dB.
→ capability: snapshots with these bandwidths.

---

## 8. RX DSP on core 1

### 8.1 Cost of the parts

| Part | Cycles | Tag |
|---|---|---|
| Read a word from the bank | 1.25; through the instruction bus 8.25 | [HW] |
| Pairs added, then CIC2 with R = 8: 16 words to one sample | 7.5 per word | [HW] |
| FIR | 1.02 per tap, 28 more per call; 62 with conversion and DC removal | [HW] |

- **CIC2** computes I and Q together in unsigned arithmetic (sign bits flipped with one `xor`), unrolled in assembly. It
  takes I from the word and gets Q as word − I × 2¹⁰: so the gain index and the status bits never reach a sample.
- **FIR:** `mula.dd.*.ldinc` multiplies, adds and loads in one cycle. It only runs at that speed if every register is
  loaded three cycles before its use: the coefficient array is moved by one sample for that. Loading later costs a stall
  (1.5 or 2 cycles per tap). [HW]
- MAC16 loads aligned pairs of samples. For windows that begin at an odd sample, use a second coefficient set, moved by
  one. [HW]
- **Two FIRs instead of one:** the first is short and only suppresses what folds at its own output rate. The last one
  decimates by 2, is steep and takes out the droop of everything before it. From 166.667 kSa/s on
  there is only one: the last of two takes 126 samples per turn at most.

### 8.2 Filters and load of core 1

One turn of 8064 words lasts 120 960 cycles. Behind the CIC the rate is 1 MSa/s. Coefficients: `gen_filters.py`. [HW]

| Output | First FIR: taps, D | Last FIR: taps, D | Usable band | Alias rejection | Load |
|---|---|---|---|---|---|
| 20.833 kSa/s | 160, 24 | 56, 2 | 18.1 kHz | ≥ 50 dB | 60.2 % |
| 41.667 kSa/s | 80, 12 | 76, 2 | 37.9 kHz | ≥ 50 dB | 63.7 % |
| 62.5 kSa/s | 56, 8 | 116, 2 | 58.7 kHz | ≥ 50 dB | 69.6 % |
| 83.333 kSa/s | 40, 6 | 116, 2 | 77.5 kHz | ≥ 50 dB | 73.0 % |
| 125 kSa/s | 28, 4 | 116, 2 | 116.2 kHz | 47 dB | 81.2 % |
| 166.667 kSa/s | | 176, 6 | 150 kHz | 43 dB (computed) | 83.4 % |
| 250 kSa/s | | 96, 4 | 220 kHz | ≥ 30 dB, 36 dB computed | 81.9 % |
| 333.333 kSa/s | | 72, 3 | 293.3 kHz | 30 dB (computed) | 85.7 % |

- The usable band is flat within 0.05 dB. The longest turn takes 87.6 % of its time, at 333.333 kSa/s.
- At 125 and 166.667 kSa/s the weakest spot is a signal at 1 MHz ± the edge of the usable band, beside the double zero
  of the CIC; "≥ 50" is the limit of the measurement.
- **Around 8 MHz only the pairs suppress**, by 40 dB at the band edge of 125 kSa/s. The analog filter at code 127 has to
  add the rest; both together give at least 53 dB.
- **500 kSa/s gain no bandwidth:** what folds over in the CIC, at 1 MSa/s, leaves 30 dB of rejection only up to 300 kHz
  (computed). One FIR of 64 taps also misses turns (103 %). [HW]

→ capability: usable bandwidth of every RX profile.

### 8.3 Streams to the host

The fastest rates that a line carries, without a gap in the chip [HW]:

| Line | ci8 | ci16 |
|---|---|---|
| **921 600 baud** | 41.667 kSa/s | 20.833 kSa/s |
| 2 Mbaud | 83.333 kSa/s | 41.667 kSa/s |
| 3 Mbaud | 125 kSa/s | 62.5 kSa/s |
| 4 Mbaud | 166.667 kSa/s | 83.333 kSa/s |
| 6 Mbaud | 250 kSa/s | 125 kSa/s |
| 8 Mbaud | 333.333 kSa/s | 166.667 kSa/s |
| 12 Mbaud | 333.333 kSa/s | 250 kSa/s |

These fill at most 87 % of the line, 94 % at 921 600 baud. A stream that fills 97 % never catches up after a pause of
the host, and does not cover a clock difference of 2 % between bridge and chip. [HW]

**Every frame needs a sequence number and a CRC-32.** The line to the host has no flow control for received streams and
damages or loses single frames: up to 0.02 %, on UART0 as well as on UART2. script: `ten.py` [HW] The bytes are lost in
the bridge when the PC fetches them too late [Hyp].

The host program may pause for 40 ms on UART0 at 921 600 baud and for less than 20 ms on UART2 at 3 Mbaud. More buffers
on the chip do not help; that needs flow control (RTS/CTS). [HW]

### 8.4 Formats

ci16 is raw × 32. ci8 is raw × 2 (full scale 1024, 18 dB of digital gain): with 128 the receiver's noise would vanish
below one step. ci8 costs 0.4 dB of noise against ci16 at gain 54 and 2.4 dB at gain 40. [HW]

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
- Choose the gain for −11 dBFS rms at the output: QPSK then peaks at 0.7 of full scale. At −5 dBFS it clips. [HW]
- The DC offset depends on frequency and gain and reaches 0.6 of the output range of ci8 at gain 60. It has to be
  removed before the digital gain. Behind the removal it is below −88 dBFS. [HW]

---

## 9. Host link: UART

| Part | Limit | Tag |
|---|---|---|
| **UART0 through the CP2102, ordinary Linux driver** | **921 600 baud, 92 kB/s**; the driver caps every higher request | [HW] |
| UART0 through the CP2102, vendor request | 1.5 Mbaud, 150 kB/s in either direction | [HW] |
| UART0 through a CH340C | 2 Mbaud. To the host 168 kB/s without loss; **to the chip at most 153 kB/s**, 84 kB/s at 921 600 baud: the bridge leaves gaps between the bytes | [HW] |
| UART2 through an FT232R, ordinary driver | 3 Mbaud, 300 kB/s in both directions at once; the FT232R has no higher rate | [HW] |
| **UART2 through an FT232H**, ordinary driver | **12 Mbaud**, 1 MB/s of samples in either direction, with flow control (below); without it 8 Mbaud loses less. The bridge divides 12 Mbaud by 1, 1.5, 2 and more in steps of 1/8: it has no 10 Mbaud | [HW] |
| UART of the ESP32, internal loopback, polled | 10 Mbaud, 1000 kB/s. probe: `ULOOP` | [HW] |

- **UART0 at 921 600 baud is the default link.** It needs nothing but the USB cable. A second bridge on UART2 is an
  option for more bandwidth; most boards need wiring for it. The rate is agreed with the host, and the port is the one
  where the host speaks (`PROTOCOL.md` 2.4).
- A stream and its commands share one UART: the line has one wire for each direction.
- 1.5 Mbaud on the CP2102 needs the vendor request `SET_BAUDRATE` (`0x1E`), sent to the bridge directly after every baud
  rate change through the driver. script: `cprate.py` [HW]
- **TX through a CH340C at 2 Mbaud ends at 125 kB/s of samples**: 62.5 kSa/s in ci8, 20.8 kSa/s in ci16. 83.3 kSa/s in
  ci8 and 41.7 kSa/s in ci16 underrun. [HW]
- **A CH340 behind a USB tunnel (usbip, WSL) loses bytes from 921 600 baud** with the Linux driver, about 0.15 % of the
  samples: the bridge has packets of 32 bytes and little memory, and the driver keeps too few reads open for the delay
  of the tunnel. With 256 open reads nothing is lost at 2 Mbaud. [HW]
- **DMA (UHCI0) moves the bytes** as they are: `conf1`, `escape_conf` and the packet bits of `conf0` are 0. It runs
  beside the capture engine and the PHY. What is left for core 0 is nearly all the CRC of received frames: [HW]

  | Stream | Load with DMA | Load with an interrupt that reads and writes the FIFO |
  |---|---|---|
  | RX, 1 MB/s | 0.1 % | 8 % |
  | TX, 571 kB/s | 6 % | 16 to 20 % |
  | TX, 1 MB/s | 10 % | 30 %, and 8 % of the points of core 1 come late |

- Received bytes go round a ring of 16 pieces of 128 bytes. A piece ends when it is full, or after 32 bit times of
  silence (`uart_idle_eof_en`, `rx_idle_thrhd`), so a single command does not wait. Nothing may mask the interrupts of
  core 0 for longer than the ring lasts, 1.7 ms at 12 Mbaud.
- A frame to send is one descriptor straight on its buffer. With `out_eof_mode` = 1 it has ended when its last byte is
  in the FIFO: time enough to start the next one. [HW]
- The core has only two free interrupts of level 3: the two UARTs share one. [HW]
- To listen at a UART without DMA, take the fill level from `uart_ll_get_rxfifo_len()`: the count register is not
  reliable [RE]. Never use `uart_ll_txfifo_rst()`: UART1 and UART2 share it.
- Flash at 460 800 baud; 921 600 is not reliable. [HW]
- **Pins for a second bridge:** UART2 with GPIO17 = TX and GPIO16 = RX, directly on the UART (IO_MUX), 3.3 V. On modules
  with PSRAM (WROVER) these pins are taken. [HW] **In packages with flash or PSRAM inside** (D2WD, U4WDH, PICO, D0WDR2)
  they belong to that memory: leave them alone unless the package code in eFuse is 0 or 1. [Ref] GPIO17 becomes an
  output only after a valid command at GPIO16, so nothing is driven against another circuit on these pins.
- **Flow control from the bridge to the chip makes reception through an FT232H gap-free at 12 Mbaud**, 1 MB/s behind a
  USB tunnel (usbip, WSL) with the Linux driver: 30 s without a loss. Its memory of 1 KB is full after 0.9 ms; without
  flow control it overruns, and up to 9 % is missing. RTS# goes to GPIO4 = CTS of UART2, whose pull-down lets the chip
  send if there is no wire. The frames wait in the pool, up to 75 ms. [HW]
- With flow control the FT232H also obeys its input CTS#, so that one has to be at GND. Not at an output of the chip:
  GPIO17 shows why, nothing is driven before the first command, and without CTS# that command never comes.
- **For TX only the credit helps against pauses of the host:** 15 360 samples are 61 ms at 250 kSa/s. The line itself is
  clean: no CRC error in 58 000 frames, most at 12 Mbaud. [HW]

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

Switching on takes 0.27 to 0.36 ms, off 0.04 ms. The receive level is the same after each change. After switching off
no carrier is left. [HW]

**Frequencies between the channels:** switch on at the nearest channel, then set the frequency as in section 6. It works
over the whole range of the PLL. At 2480 MHz, a multiple of the 40 MHz clock, the leftover carrier is 10 dB stronger
(−26 dBc) and the phase noise four times as high (0.10 rad) as at 2478 MHz. [HW]

**Backoff:** ≈ 0.24 dB per step, 0 is the loudest. **Limit it to 84.** The vendor function computes backoff + 43 − (low
byte of `0x3ff46004`) in 8 bits with sign, and a negative result means full power [RE]. That register reads 22 on this
board: 104 is still quiet, 112 is at full power [HW]. 84 is safe for every value of the register.
**It is the level of the tone only**: from 84 to 40 samples (10.2) have the same level within 1 dB. [HW]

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

The bus is busy for 12 cycles after a write, and a barrier (`memw`, which the compiler puts before every volatile and
every atomic access) waits for the end. So at most one barrier per point, one step after a write.

### 10.3 Stream from the host

Core 0 filters in two steps: a FIR of 64 taps (40 with 4 points per sample) to twice the rate, which takes out the
droop, and a short one (8 taps) to 4 to 16 points per sample. They go into a ring of 4096 points in the lower bank.
Core 1 draws straight lines between the points and writes the register every 30 cycles, 8 MSa/s at every input rate.
[HW]

| Input | Points per sample | Steps per point | Strongest image | Load of core 0 |
|---|---|---|---|---|
| 20.833 kSa/s | 16 | 24 | ≤ −50 dB | 10 % |
| 41.667 kSa/s | 16 | 12 | ≤ −50 dB | 19 % |
| 62.5 kSa/s | 16 | 8 | ≤ −50 dB | 31 % |
| 83.333 kSa/s | 8 | 12 | ≤ −50 dB | 29 % |
| 125 kSa/s | 8 | 8 | −45 dB, at 8 MHz | 45 % |
| 166.667 kSa/s | 8 | 6 | −40 dB, at 8 MHz (computed) | 60 % |
| 250 kSa/s | 4 | 8 | −35 dB, at 1 MHz (computed) | 63 % |
| 333.333 kSa/s | 4 | 6 | −34 dB, at 8 MHz (computed) | 81 % |

- Images are those of a tone at 0.47 of the rate, the worst case; "≤ −50" is the limit of the measurement. The band is
  flat within 0.12 dB over 0.95 of the rate, with 4 points per sample over 0.92.
- **333.333 kSa/s need the short first filter.** With 64 taps core 0 is busy for 87 %, the ring runs almost empty, and
  8 % of the points come late. [HW]
- The rates have to equal those of 8.2 as fractions: 16 MHz / (16 × D) = 8 MHz / (points × steps).
- **Spread the work between two points over the steps.** Done in one step, its next write comes 16 cycles late at every
  point, and images of −39 dB appear at the point rate. The loop has to be assembly: compiled C at 30 cycles is 10 to 16
  cycles late in the first steps. [HW]
- **Filter whole blocks of 64 samples.** With a few samples per call core 0 is busy for 70 % at 125 kSa/s, because every
  call moves the histories. [HW]
- **Feed the RTC watchdog only every 400 ms.** Its register is behind the slow clock's bus, and a write there holds up
  those of core 1. Then 0.0015 % of the points come late, with a feed in every round 1.7 %. [HW]
- The stream needs 1536 samples before it starts, to fill the ring; with fewer it runs dry at once. [HW]
- The host may pause for 350 ms at 41.667 kSa/s, for 110 ms at 125 kSa/s and 60 ms at 250 kSa/s, with 15 360 samples of
  credit. [HW]
- **A stream that fills 97 % of the line (8.3) cannot make up for a pause of the host:** its samples come late from then
  on, up to 9 % of 50 MB. On a line with room to spare only the pause itself is missing. [HW]

→ capability: the TX streams have the rates and formats of the RX streams, with 0.95 of the rate as usable band,
0.92 from 250 kSa/s on.

**Loops** play raw words from a bank, up to 8192, at 1 or 4 MSa/s. Nothing filters the held samples: at the edge of ±0.1
of the rate the image is only 19 dB below the signal. → capability: usable bandwidth 0.2 of the rate.

### 10.4 Level and purity

Backoff 80; all values in dBc. script: `lo.py` [HW]

| Amplitude (of 511) | LO leakage | Image | −3 and +5 × f | 2 × f |
|---|---|---|---|---|
| **100** | −37 | −48…−50 | −33…−34 | −51 |
| 60 | −32 | −46 | −42 | −54 |
| 30 | −24 | −44 | −50 | −52 |

QPSK, roll-off 0.35 [HW]:

| Signal | EVM |
|---|---|
| 23.8 kBd beside the centre | 2.6…2.7 % |
| 47.6 kBd over the centre, peak amplitude 100 | 4.3 %, with the offset below 2.7 % |
| 47.6 kBd over the centre, peak amplitude 60 | 6.5 %, with the offset below 3.0 % |

- **Amplitude 60 to 100** is the useful range: below, the LO leakage counts, above, the distortion (−21 dBc at 400).
  → capability: full scale is 100.
- **The LO leakage is a constant offset at the converter, different on every board**: ≈ (+0.2, −1.8) steps on one,
  ≈ (+4.5, +0.7) on another. On one board it is the same from 2417 to 2472 MHz and within ±0.3 from boot to boot. Adding
  the opposite to I and Q brings it from −33.5 to −44 dBc and from −29 to −54 dBc; the value of the other board makes it
  worse. So the firmware has no fixed correction; the host can add one per board. [HW]

**Output stage**: `ram_pbus_force_test(5, 1, pa)`, `pa` 0 to 127, also while it transmits. The chain of 10.1 leaves 127.
At 2447 MHz, amplitude 10, within ±1 dB: [HW]

| `pa` | 1 | 2 | 3 | 5 | 7 | 11 | 15 | 23 | 31 | 47 | 63 | 71 | 95 | 111 | 127 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| dB over `pa` 1 | 0 | 3 | 5 | 7 | 11 | 15 | 16 | 17 | 22 | 26 | 28 | 24 | 32 | 33 | 35 |

The stage before it, `ram_pbus_force_test(1, 2, bb)`, stays as the chain leaves it (288): 292 is 10 dB louder, but the
carrier rises by 18 dB. [HW]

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
  is back after 0.2 s. After `WDT_STAGE_ACTION_RESET_SYSTEM` a carrier remains (23 dB weaker) and the chip does not
  start. script: `hang.py`, `crash2.py` [HW]
- **Send every restart to that reset:** wrap `esp_restart`, `panicHandler`, `xt_unhandled_exception` and
  `esp_system_abort` with the linker option `--wrap`; interrupts off, stage 0 to ≈ 10 ms, wait. The vendor's versions
  hang (2.2) and leave the carrier on at full level. [HW]
- **While transmitting, a watchdog of 1 s, fed only as long as both cores run:** core 0 feeds it when a counter of core
  1 has moved. A hang of either core then ends in the reset after at most 1.1 s. [HW]
- The IDF's brownout handler also ends in the wrong reset. Its callback comes first: reset there. [RE]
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
| CIC2 with R = 16 instead of pairs and R = 8 | 9.0 instead of 7.5 cycles per word | [HW] |
| One FIR instead of two | 84 to 87 % load of core 1 at every rate, with a narrower usable band | [HW] |
| A third integrator in the CIC, for more alias rejection at 1 MHz | about 12 % more load, 93 % at 125 kSa/s | [HW-derived] |
| CIC2 with boxes of 8 and 9 pairs instead of twice 8 | worse alias rejection | [HW-derived] |
| 43.478 kSa/s for 921 600 baud | decimation 23 is a prime, so one long FIR; 95.5 % of the line for 4 % more rate | [HW-derived] |
| Moving buffers to other SRAM banks for RX | no conflict between the cores can be measured | [HW] |
| CP2102 at 1.6, 1.8432, 2 and 3 Mbaud | no usable data, also with the vendor request | [HW] |
| TX with a timing check for every sample | too slow for core 1, and the receive FIFO overflows | [HW] |
| ci16 as the normal format | halves the rate on the UART | [HW-derived] |
| TX steps of 24 cycles (10 MSa/s) | core 1 falls behind for good | [HW] |
| Unrolling the 64 taps of the TX filter | 9 of 335 cycles | [HW] |
| 36 more blocks for TX credit | 30 % longer host pauses for 20 KB of RAM, and a longer start | [HW-derived] |
| Core clock above 240 MHz | `DPORT_CPU_PERIOD_SEL` = 3 changes nothing. The rest would be a different PLL frequency, which also clocks ADC, DAC and UART | [HW]/[Hyp] |
| Finding the DAC switch by flipping single bits during playback | nothing found in `0x60005000`–`0x6000511c`, `0x60006000`–`0x6000601c`, `0x60006030`–`0x60006090`, `0x600060ac`–`0x600060fc`, `0x60006100`–`0x60006190`, `0x60031200`–`0x600312fc`, `0x60033c00`–`0x60033dfc`, `0x6001c000`–`0x6001c13c`, `0x6001c400`–`0x6001c47c`, `0x6001c800`–`0x6001c89c`, `0x6001cc00`–`0x6001cd1c`, `0x6001d000`–`0x6001d07c`. Weak spots: from `0x6000507c` to `0x600050bc` a loud tone was on, and `0x60006094`–`0x600060a8` (PBUS) was left out | [HW] |
| Forced TX bits: all 64 values of `0x600060a0`[13:8], all 16 of `0x600312e0`[18:15] | no effect on the playback | [HW] |

---

## 12. Capability summary

| Capability | ESP32 value | Basis |
|---|---|---|
| Frequency range | RX and TX 2180–2880 MHz | §6 [HW] |
| Tuning step | ≈ 977 Hz | §6 [HW] |
| Frequency accuracy | ≈ 20 ppm against the HackRF: needs calibration | §6 [HW] |
| RX snapshot | ≤ 16 380 samples at 80/40/16 MSa/s | §3, §7.2 [HW] |
| RX and TX streams | 20.8 to 333 kSa/s; which of them fit depends on the line | §8.2, §8.3, §10.3 [HW] |
| Duplex | half duplex: core 1 serves either RX or TX | §2.3 |
| RX gain | ≈ 0.9 dB per step, manual only | §7.1 [HW] |
| Signal quality, QPSK at ≈ 25 kBd | RX 2.8 % EVM, TX 2.7 % EVM | §8.5, §10.4 [HW] |
| TX loop | ≤ 8192 samples at 1 or 4 MSa/s, written by core 1 | §10.3 [HW] |
| Host link | 92 kB/s (UART0), 300 kB/s (FT232R on UART2), 1.2 MB/s (FT232H) | §9 [HW] |

---

## 13. Development setup and test method

- `tools/esp32-probe/env.sh` adds the Xtensa compiler; `flash.sh` builds and flashes.
- **HackRF as source:** CW, amplitude 20…60, TX VGA 0, amplifier off. **As receiver:** LNA 8, VGA 14.
- Images at 4 MSa/s of the HackRF lie on top of the line, because its rate divides the converter's: use 5.2 MSa/s.
- Compare levels by the power around the line, not by the peak: the board's clock drifts after transmitting.
- **Frequencies without Wi-Fi:** 2482 MHz for RX, channel 13 for TX. Elsewhere packets disturb about every tenth of a
  second. Judge the EVM per block of 400 symbols.

---

## 14. Open questions

1. How the playback engine is connected to the DAC. (10.5)
2. Why `periph_module_enable()`, `esp_restart()` and the exception handler hang after the PHY test init. (2.2)
3. The LO offset of other boards and at other temperatures; an IQ correction for RX. (8.5, 10.4)
4. RX with more than 300 kHz of bandwidth: a CIC output above 1 MSa/s, with both cores in the filter chain. (8.2)
5. Limits of the PLL. (6)
6. The baseband diagnostic bus `BB_DIAG` through the GPIO matrix into I2S-DMA, a way around the banks.
7. Ethernet (RMII) as host link on boards that have it.
