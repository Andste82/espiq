# ESP32-S3: hardware access reference

How the radio of the ESP32-S3 has to be used for IQ receive and transmit, and why. This file covers registers, bring-up,
limits and measured performance. It does not cover the host protocol (`PROTOCOL.md`) or how the firmware is built
(`PLAN.md`). Where a fact sets a device capability, it says so in one phrase (→ capability: …). "ESP32 §n", "C5 §n", "C6
§n" and "S31 §n" point to the documents of the other chips.

| Tag | Meaning |
|---|---|
| **[HW]** | Measured on the board described in section 0, with the probe firmware of section 0.3. |
| **[IDF]** | Defined in the headers or sources of ESP-IDF v6.1. |
| **[RE]** | From our own disassembly of Espressif's binary libraries (ESP-IDF v6.1) and of the ROM. |
| **[Ref]** | Read in a reference repository or an Espressif document (section 0.3). Not verified on the board unless a [HW] line says so. |
| **[Ref+M]** | As [Ref], and the authors report a measurement on an S3. |
| **[Hyp]** | Hypothesis, inference or calculation that has not been tested. |
| **[Open]** | Not known yet. Listed again in section 14. |

---

## 0. Status, board, sources

### 0.1 Status

| Area | State |
|---|---|
| RX snapshot at 80, 40 and 16 MSa/s | verified [HW] |
| RX ring over two and three banks at 16 MSa/s | verified without a lost word at the exchanges [HW] |
| RX streams to the host, 20.8 to 500 kSa/s | verified without a lost sample at 1.0 MB/s [HW] |
| Tuning, gain, analog filters | verified [HW] |
| TX: looped playback at 80 and 40 MSa/s | verified on air [HW] |
| TX streams from the host, 20.8 to 333.3 kSa/s | verified on air without a gap [HW] |
| Transmitter off after a hang or a restart | verified [HW] |
| Simultaneous RX and TX | not possible (10.8) [HW] |
| Absolute power | not measured [Open] |

All [HW] measurements come from one board. The transmitter was measured at low levels only (10.4).

### 0.2 Board

ESP32-S3 (QFN56) rev v0.2, 40 MHz crystal, 8 MB PSRAM in the package, 16 MB external flash. Two of the USB-C sockets
lead to the chip: native USB (VID `303a`) and a CH343 bridge on UART0 (VID `1a86`), whose DTR and RTS reset the chip.
Toolchain: ESP-IDF v6.1, `xtensa-esp32s3-elf-gcc` 15.2.0. [HW]

The chip has **one** internal USB PHY, on GPIO 19 and 20, which either USB-Serial/JTAG or USB-OTG uses (9.1). [IDF]

### 0.3 Sources

`tools/` holds local proof-of-concept code. It is not part of the repository (`.gitignore`), so the probe is not in a
clone.

- **Probe firmware** `tools/s3-probe/main/probe.c`: line protocol over USB-Serial/JTAG; reads and writes registers,
  calls functions by address, and holds the timed loops.

| Source | Version |
|---|---|
| ESP-IDF | tag `v6.1`, commit `fff9895c82` |
| `libphy.a`, `librftest.a` for the S3 | `esp-phy-lib` `5695f4f` (submodule of IDF v6.1); SHA256 `038ac2bc…`, `d3e3b808…` |
| `esp32s3_rev0_rom.elf` | `esp-rom-elfs` 20241011 |
| `zsdr` (GPL-3.0) | commit `0dbb78be`; `doc/dev/_registers-esp32s3/`, `doc/samples/rings-s3.md`, `lib/zsdr/src/`. Board: XIAO ESP32S3 |
| `esp-sdr` (GPL-3.0) | commit `3ab3b65`; `main/targets/esp32s3/`, `main/common/ring_capture.c`; receive only |
| `esp32-iq-tx` (GPL-3.0) | commit `cf88cb6`; `firmware/src/targets/esp32s3.c`; transmit only. Board: Freenove ESP32-S3 WROOM |
| `ESP32SDR` (no licence) | commit `dbff7bb`; `docs/FINDINGS.md`. Board: LILYGO T-Dongle-S3 |
| Espressif | "ESP32-S3 Series SoC Errata" |

Only facts were taken from these repositories, no code.

---

## 1. Chip summary

| Item | Value | Tag |
|---|---|---|
| CPU | two Xtensa LX7 cores at 240 MHz, each with FPU, MAC16 and a 128-bit vector unit | [IDF] |
| RAM | 512 KiB SRAM, 16 KiB RTC RAM; PSRAM depends on the module | [IDF] |
| Radio | 2.4 GHz; LO from 1839 to 2791 MHz (section 6) | [HW] |
| Raw samples | 10-bit I and Q at 80, 40 or 16 MSa/s | [HW] |
| Capture memory | three banks of 64 KiB, switched one by one | [HW] |
| Best continuous input rate | 16 MSa/s (15 cycles per word and core) | [HW] |
| TX | playback from the same banks at 80 or 40 MSa/s | [HW] |
| Host link | USB Full-Speed: OTG or Serial/JTAG; three UARTs up to 5 Mbaud | [IDF] |
| Others | GDMA, UHCI, LCD_CAM; no PARLIO, no BitScrambler | [IDF] |

**Compared with the other chips:** the dump engine is the one of the ESP32 with other addresses (ESP32 §3), the playback
register works like that of the C6 (C6 §10.2), and unlike on the ESP32 it reaches the antenna. The vector unit makes the
filters cheaper than on the ESP32 at the same clock.

---

## 2. Memory map, boot

### 2.1 Memory map

SRAM1 has two addresses: data bus `0x3fc88000`–`0x3fceffff`, instruction bus `0x6f0000` higher. [IDF]

| Data address | Instruction address | Use | Tag |
|---|---|---|---|
| — | `0x40370000`–`0x40377fff` | instruction cache; with 16 KB of cache the upper half is IRAM | [IDF] |
| `0x3fc88000`–`0x3fcaffff` | `0x40378000`–`0x4039ffff` | program: IRAM code, `.data`, `.bss`; 160 KiB for both | [IDF] |
| `0x3fcb0000`–`0x3fcbffff` | `0x403a0000`–`0x403affff` | bank 0 | [HW] |
| `0x3fcc0000`–`0x3fccffff` | `0x403b0000`–`0x403bffff` | bank 1 | [HW] |
| `0x3fcd0000`–`0x3fcdffff` | `0x403c0000`–`0x403cffff` | bank 2, the one Espressif's code uses | [RE], [HW] |
| `0x3fce0000`–`0x3fced70f` | `0x403d0000`–`0x403dd70f` | heap; from `0x3fce9710` on only after the start of the app | [IDF] |
| `0x3fced710`–`0x3fceffff` | | data of the ROM | [IDF] |
| `0x3fcf0000`–`0x3fcf7fff` | none | heap, if the data cache has 32 KB or less | [IDF] |

- **Never give bank 3 (`0x3fce0000`) to the engine.** It holds the data of the ROM; the chip hangs. [Ref+M]
- **Code and data share the 160 KiB below bank 0.** `librftest.a` takes 41.9 KB of `.bss` [RE], most of it in
  `mac_common.o`. The linker has to stop the build when `_bss_end` passes `0x3fcb0000` or `_iram_end` `0x403a0000`,
  and the heap has to stay out of the banks (`SOC_RESERVE_MEMORY_REGION`). [Ref]
- With all three banks reserved the heap in internal RAM is what the image leaves below bank 0, 58 KiB in bank 3 (in two
  parts of 37 and 21 KiB) and 32 KiB above it. [HW]
- **Two banks are enough for streams, snapshots and loops.** With banks 0 and 1 reserved, bank 2 and the heap above it
  form one piece of 122 KiB, 101 KiB of it from the start of the app on. [HW]
- The bootloader uses memory inside the banks. That is over when the app starts. [IDF]

### 2.2 Bring-up without the Wi-Fi stack

The Wi-Fi driver is not needed, neither for reception nor for transmission. The PHY starts in 32 to 39 ms. [HW] Order:

1. `nvs_flash_init()`
2. Power domain of the radio on (`esp_wifi_power_domain_on()`), clock of the Wi-Fi module on and its reset released.
3. `esp_phy_enable(PHY_MODEM_WIFI)`, `phy_wifi_enable_set(1)`
4. Tune (6.2), front end (below), filter (7.2), gain (7.1), then 3 ms to settle.

Front end for reception, in this order [HW]: `stop_tx_tone(1)`, `force_txon_mode(0, 0, 0)`, `rom_pbus_debugmode()`,
`rom_pbus_xpd_tx_off()`, `rom_set_txclk_en(0)`, `rom_pbus_xpd_rx_on(1)`, `rom_set_rxclk_en(1)`, `rom_pbus_workmode()`.

- **`rom_pbus_xpd_tx_off()` works in debug mode only.** After `rom_pbus_workmode()` it does nothing: after a
  transmission in debug mode the output stage stays on, and the noise of the receiver rises from 4 to 53 LSB at gain
  index 50. [HW]
- `esp_phy_rftest_config(1)` and `esp_phy_rftest_init()` instead of step 3 (the way of the ESP32, ESP32 §2.2) give the
  same reception and the same transmitter, and take 46 to 55 ms. [HW] They run `mac_init()`, which fills packet
  buffers. [RE] So there is no reason for them.
- `esp_restart()` returns after both ways. [HW]
- `librftest.a` needs a function `cmd_parse` from the program. [RE]

Build options [Ref], [IDF]:

| Option | Why |
|---|---|
| `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y` | links `librftest.a` |
| `CONFIG_ESP_PHY_ENABLE_USB=y` (default) | otherwise the PHY start switches the USB PHY off |
| `CONFIG_ESP_INT_WDT=n`, `CONFIG_ESP_TASK_WDT_EN=n` | loops with interrupts masked starve both |
| `CONFIG_ESP_SYSTEM_MEMPROT_FEATURE=n` | access to the banks over both buses |
| `CONFIG_ESP_PHY_DISABLE_PLL_TRACK=y` | its timer uses the bus of the radio at any time, also while another task tunes |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`, `CONFIG_COMPILER_OPTIMIZATION_PERF=y`, `CONFIG_FREERTOS_HZ=1000` | speed |

### 2.3 Two cores

Core 1 runs capture and filters with interrupts masked, core 0 serves the host. [HW] Pitfalls:

- **Everything core 1 runs during a stream has to be in IRAM, its data in internal RAM.** Nothing may write to
  the flash meanwhile. [Ref+M]
- **With the Wi-Fi driver or `mac_init()`, CPU interrupt 0 is the Wi-Fi MAC.** It fires for every packet on air, and
  its handler takes far longer than a deadline allows. Keep it off the core that runs the ring. [Ref+M]
- Start `esp_timer` on core 0: its interrupt stays on the core that started it. [Ref+M]
- **Core 1 without FreeRTOS tasks owns its vector registers.** In a task they belong to coprocessor 3, which FreeRTOS
  saves per task and only on tasks pinned to a core. [IDF] Interrupt handlers must not use them.
  Run one vector instruction before masking the interrupts, so that the task owns the unit. [HW]
- Two cores that read the same block of SRAM and run the same code in IRAM do not slow each other down, unlike on the
  ESP32 (ESP32 §2.1): a load takes 2 cycles with and without the other core. [HW]

### 2.4 Errata

Of Espressif's list only two concern ESPIQ, all revisions [Ref]:

- **CACHE-126:** reading a cache line while it is written back can return wrong data. The functions of ESP-IDF avoid it;
  do not write back the cache with ROM functions or registers of your own.
- **USBOTG-4289:** download over USB-OTG is locked on chips made before week 19 of 2022. USB-Serial/JTAG works.

The errata of the ESP32 for FIFO reads and DPORT accesses (ESP32 §2.4) are not in the list.

---

## 3. Dump engine and banks

### 3.1 Registers

| Register | Field | Meaning | Tag |
|---|---|---|---|
| `0x60033d5c` control | 31 | run | [RE], [HW] |
| | 30:28 | trigger source; 0 = bit 19 | [RE] |
| | 27:20 | source; 0 = IQ | [RE] |
| | 19 | trigger (snapshot): set, then clear | [RE], [HW] |
| | 18 | done | [HW] |
| | 17 | circular | [HW] |
| | 16 | 16 MSa/s | [HW] |
| | 15 | 40 MSa/s; bits 15 and 16 clear: 80 MSa/s | [HW] |
| | 14:0 | count | [RE], [HW] |
| `0x60033d60` index | 14:0 | write position; in a ring bits 13:0 | [HW] |
| `0x60033d64` playback | | section 10.2 | [RE], [HW] |
| `0x60033d90` lanes | 4 × 6 | `0x000c2040` (lanes 0, 1, 2, 3) = IQ | [RE], [HW] |
| `0x600c101c` owner | 3:0 | bit n gives bank n to the engine, 0 gives all to the CPU | [IDF], [HW] |

- The owner field is `SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE`. [IDF] Keep the bits above it. It serves capture and
  playback alike.
- **The CPU cannot reach a bank that belongs to the engine.** Stores are lost. [Ref+M]
- Espressif's `adctrig` works the same way with bank 2 (owner = 4); it always selects 16 or 80 MSa/s and writes the
  count plus 1. [RE]

### 3.2 Snapshot

1. Fill the bank with marker words.
2. Control = 0; lanes; owner = 1 << bank.
3. Control = run | rate | count, then the same with bit 19, then without it.
4. Wait for bit 18, with a timeout.
5. Control = 0, owner back.

16 380 words take 205, 410 and 1024 µs at 80, 40 and 16 MSa/s. All three banks work. [HW] **The engine can stop early
and still report nothing**, so check that the first and the last marker are gone; checking all words takes 1.2 ms.
[Ref+M]

Two owner bits at once make the engine write the same samples into both banks. [HW]

→ capability: snapshots of 16 380 samples at 80, 40 and 16 MSa/s.

### 3.3 Gap-free harvest

Control = `0x80034000` (run, circular, 16 MSa/s, 16 384 words) without a trigger starts the ring. The engine writes
round a bank of 16 384 words, and the index runs on whichever bank it owns. **Changing the owner while the ring runs
moves the engine to another bank without losing a sample.** So two banks take turns: one is filled, the other one is
filtered. [HW] One bank lasts 1.024 ms at 16 MSa/s.

- **Use turns of 8192 words, half a bank.** Set both owner bits 32 words before the border, clear the old one 8 words
  behind it. During the overlap the engine writes into both banks, so both hold the words at the border and the turn
  ends exactly there, without marker words and without a search. One bank then only ever uses its lower half, the other
  its upper half, and no turn wraps around. [HW] The third bank stays free for buffers.
- The engine follows the change of the owner 4 words later at 16 MSa/s, 21 to 25 words at 80. So the change must not
  come more than 24 words (360 cycles) late. With interrupts masked on core 1 it was never more than 2. [HW]
- **No sample is lost or doubled**: in streams of 20 s at 250 kSa/s and 15 s at 500 kSa/s the phase of a carrier never
  jumped by more than 5°; one missing word would be 45°. [HW]
- Without the overlap nothing is lost either, but then only marker words show the place of the exchange. [HW]
- Retuning from core 0 (6.2) does not disturb the ring. [HW]

→ capability: gap-free RX input at 16 MSa/s.

---

## 4. Sample word

| Bits | Content | Tag |
|---|---|---|
| 9:0 | Q, two's complement | [HW] |
| 19:10 | I, two's complement | [HW] |
| 26:20 | gain index | [HW] |
| 31:27 | flags, 4 at a forced gain | [HW] |

Read this way the spectrum is not mirrored; read the other way round, as `esp-sdr` does, it is. [HW] The order is the
same as on the ESP32 and the C6. **For transmission it is reversed** (10.2).

---

## 5. Native rates and aliasing

| Control bits 16:15 | Rate | CPU cycles per word |
|---|---|---|
| 0 | 80 MSa/s | 3 |
| 1 | 40 MSa/s | 6 |
| 2 | 16 MSa/s | 15 |

[HW]

**The lower rates only leave samples out, they do not filter.** A carrier 10 to 35 MHz beside the LO comes at 16 and 40
MSa/s at its folded frequency with the level it has at 80 MSa/s, within 1 dB. [HW] Only the analog filter (7.2) protects
the band: at 16 MSa/s the bands ±16 and ±32 MHz beside the wanted one fold onto it. So set a high capacitor code.

---

## 6. Tuning

### 6.1 Range

| Way | LO on air | Without a complaint of the PLL | Tag |
|---|---|---|---|
| direct | 2200 to 2795 MHz | 2206 to 2791 MHz | [HW] |
| through the 5/6 divider (6.3) | from 1850 MHz (TX) | 1839 to 2325 MHz, the same PLL range / 1.2 | [HW] |

- `0x62:12[3:2]` compares the PLL with its window: 0 inside, 1 below, 2 above. Check it after tuning. [HW]
- The ends are not fixed: the upper one was at 2791 MHz and, hours later, at 2787 MHz [HW], on another board they are at
  2193 and 2781 MHz. [Ref+M] So offer up to 2780 MHz.
- Receiver and transmitter get weaker below the Wi-Fi band: a carrier at 2100 MHz arrives 25 dB below one at 2400 MHz,
  measured over the air with the HackRF and both antennas. [HW]
- Two boards differed by 8 ppm. [Ref+M] The host needs a frequency correction.

### 6.2 Functions

- `set_chanfreq(mhz, bw)` is the complete channel setup. It converts MHz into a channel number, so **frequencies off the
  Wi-Fi grid are lost**. [RE]
- `set_rf_freq_offset(0, mhz, khz)` sets the PLL directly. The first argument selects the crystal: 1 = 26, 2 = 32,
  all others 40 MHz. The offset is an int16 **in kHz**, not in 1/1024 MHz as on the ESP32. [RE]
- `phy_set_freq(mhz, khz)` does the same with the crystal from `phy_param`. [RE]
- Both start the search of the capacitor code each time and wait for it. [RE]
- PLL step 458 Hz: `f = 30 MHz × (32 + r3 + r4 / 2^8 + r5 / 2^16)`, registers 3 to 5 of block `0x63`. **The result is
  cut off, not rounded**, so the real frequency is 0 to 458 Hz too low. [RE] It can be computed and
  reported.

Sequence: divider off; `set_chanfreq(2412, 0)`; `set_rf_freq_offset(0, mhz, khz)`; front end (2.2); divider if needed;
wait 3 ms. [HW] On a Wi-Fi channel without an offset `set_chanfreq(mhz, 0)` alone is enough.

- With the waiting time this takes 3.9 ms. [HW]
- **For small steps `set_rf_freq_offset(0, mhz, khz)` or `phy_set_freq(mhz, khz)` alone is enough**: 0.65 ms, tested up
  to ±500 kHz. Level, gain and front end stay as they are, and a running ring goes on. [HW]
- `set_chanfreq` can take the capacitor code from a table made at the start instead of searching it. [RE]

### 6.3 5/6 divider

Bit 4 of the analog register `0x65:0`: LO = PLL / 1.2, for receiver and transmitter alike. Set the PLL to 1.2 times the
frequency. Use it below 2210 MHz. Change only this bit, switch it off before `set_chanfreq`, and on after the front end
is set up. Without it a transmitter sends at 6/5 of the frequency; with it nothing is left there. [HW]

### 6.4 Analog registers

`rom_chip_i2c_readReg(block, host, reg)` at `0x40005cd0`, `rom_chip_i2c_writeReg(block, host, reg, value)` at
`0x40005cdc`. [IDF] They take no lock, and the PHY uses the same bus, so protect the accesses. The functions find the
right host themselves. [Ref]

| Block | Content | Tag |
|---|---|---|
| `0x62` | PLL: capacitor code in reg 5 and reg 7 bit 2; window in reg 12 (6.1) | [Ref+M] |
| `0x63` | PLL divider word, regs 3–5 | [RE] |
| `0x65` | reg 0 bit 4: 5/6 divider | [HW] |
| `0x67` | analog filters (7.2, 10.5) | [RE], [HW] |

Writing other registers of block `0x67` than those of this file disturbed reception until a restart. [Ref+M]

### 6.5 Lines of the chip's own clocks

The receiver sees the multiples of 16 MHz, those of 48 MHz strongest (2448, 2496, 2544 MHz …): up to −41 dBFS at gain
index 60. The multiples of 40 MHz are there too, 11 to 23 dB above their surroundings. [HW] They need no transmitter and
have no frequency error against the chip, so they serve as a test signal. Choose the LO so that they fall outside the
wanted band.

---

## 7. Gain, bandwidth, levels

### 7.1 Gain

`0x6001c02c`: index in bits 31:24, bit 23 (FORCE) forces it, cleared = AGC; bits 14:8 hold the largest calibrated index,
at most 82. `force_rx_gain(force, index, 0)` writes this register after two short steps in `0x6001c080[7:6]` and
`0x60006110[9:8]`. [RE]

- **1.0 dB per step from index 20 to 82**, without jumps. [HW]
- Noise in the band, dBFS per bin of 4.9 kHz:

| Index | 0–30 | 40 | 50 | 60 | 70 | 75 | 80 | 82 |
|---|---|---|---|---|---|---|---|---|
| Noise | −88 | −82 | −80 | −75 | −67 | −62 | −57 | −55 |

  Up to index 60 the noise rises more slowly than the signal, so each step up gains sensitivity; above it both rise
  alike and a step only costs headroom. [HW]
- DC offset: −45 dBFS or less up to index 60, −24 at 70, −13 at 80. [HW]
- **Set the gain over another index**: first the one beside it, 5 µs later the wanted one. The analog stages only follow
  an index that changes. After a channel setup they are about 20 dB too low in 0.7 % of the cases, and the same index
  written again leaves them there, until the next change. With the detour: none in 4573 setups. [HW] The index in the
  sample word (4) does not show it. `zsdr` also saw the gain get lost now and then. [Ref+M]
- Without a channel setup a gain stays. [HW]
- The AGC changes the gain in the middle of a capture: index 69, 70 and 73 within 1 ms. [HW] No use for IQ.

### 7.2 Analog filter

Capacitor code in `0x67:4` (I) and `0x67:5` (Q), bits 5:0; keep bits 7:6. A higher code is narrower. Attenuation in dB
over the distance from the LO [HW]:

| Code | 6 MHz | 8.3 MHz | 10 MHz | 13 MHz | 17 MHz | 21 MHz | 25 MHz | 30 MHz |
|---|---|---|---|---|---|---|---|---|
| 0 | 1 | 1 | 2 | 2 | 2 | 3 | 3 | 5 |
| 16 | 1 | 1 | 1 | 2 | 6 | 20 | 31 | 41 |
| 33 (PHY) | 1 | 2 | 3 | 18 | 34 | 45 | > 50 | |
| 48 | 1 | 7 | 20 | 34 | 48 | | | |
| 60 | 1 | 19 | 31 | 43 | 54 | | | |

- The width goes with 1 / (code + 8), and the PHY's own code comes from a calibration of the chip. [RE] So the same code
  gives another width on another chip.
- A channel setup writes the PHY's values again, so set the code after tuning. [Ref]
- Leave the bandwidth argument of `set_chanfreq` at 0 for narrow signals. With 2 (40 MHz) receiver and transmitter
  together pass ±18 MHz within ±3 dB; with 0 a signal of 36 MHz is cut. [Ref+M]
- **Code 60 for streams at 16 MSa/s**: what folds onto the LO from ±16 MHz is then 50 dB down, with the PHY's code 30.
  [HW]

---

## 8. RX DSP on core 1

### 8.1 Cost of the parts

15 cycles per word at 16 MSa/s. Unpacking and the first FIR take 3.8 of them on the vector unit, a
whole stream 6.5 to 7.9 (8.3). [HW]

| Part | Cycles | Tag |
|---|---|---|
| Unpack words into separate arrays of I and Q, 16 bits, raw × 64 | 1.0 per word | [HW] |
| First FIR, 32 taps, decimation by 8, both rails | 2.8 per word (11.1 per output and rail) | [HW] |
| Last FIR, any decimation | 0.4 per tap and rail, 15 more per output; 41 with 64 taps | [HW] |
| For comparison: CIC2 of the ESP32 with R = 16 (ESP32 §8.1) | 7.3 per word | [HW] |
| For comparison: FIR of the ESP32 with MAC16 | 1.0 per tap, 20 more per output | [HW] |

- **Unpacking**, 8 words in 8 instructions: shift the words left by 6 (`ee.vsl.32`), then `ee.vunzip.16`. The low halves
  are Q × 64. The high halves hold I below the flags; `ee.vmul.s16` with 4096 and the same shift of 6 gives I × 64 and
  drops the flags.
- **First FIR**: with a decimation by 8 every window of 16-bit samples begins at a multiple of 16 bytes. Keep the
  32 coefficients in four registers and load the samples with `ee.vmulas.s16.accx.ld.ip`.
- **Last FIR**: windows begin at any sample. `ee.ld.128.usar.ip` takes the offset from the address, `ee.src.q.qup` joins
  two loads. Vector loads themselves ignore the lowest 4 bits of the address. [IDF]
- One last FIR is enough for every rate, up to 1920 taps at a decimation by 96.
- **Shift the history with a vector copy** (0.4 cycles per sample). `memmove()` of the ROM needs 20 to 27 cycles per
  sample, which is 62 % more load at 1920 taps. [HW]
- Scale: raw × 64 behind the unpacking, raw × 32 behind the first FIR. There its overshoot still fits into 16 bits, and
  `ee.srs.accx` does not limit. Behind the last FIR raw × 32 is ci16; limit it for ci8, the filter overshoots.

### 8.2 Hardware sums (IQ estimator)

**The unit that carries the RX streams of the C6 (C6 §8.1) exists here too**, with the same fields at other addresses.
The ROM uses it like this [RE]:

| Address | Fields |
|---|---|
| `0x60006140` | `[27:26]` mode = 1 |
| `0x60006144` | `[20:19]` source = 2, `[16:2]` count, bit 1 start, bit 0 enable |
| `0x6000615c`, `0x60006160` | sum of I, sum of Q, signed, × 64 |
| `0x60006164` | sum of I² + Q², ÷ 8 |
| `0x60006168`, `0x6000616c` | sums of I² and Q², ÷ 4 |
| `0x60006174` | bit 16: done |

**The sums can be read while they grow**, so the difference of two readings is a sample, filtered from 80 MHz. A carrier
comes out clean with a reading of both sums every 240 and every 96 cycles (1 and 2.5 MSa/s). [HW]

- The count has 15 bits: at 0x7fff the sums stop after 410 µs. Restart before that: write `0x60006144` with bit 0 set
  and bit 1 clear, then with both set. [HW] The samples between the last reading and the restart are lost.
- It needs no bank. For streams the ring is better: more bandwidth and no restart every 410 µs.

### 8.3 Streams to the host

16 MSa/s → first FIR → 2 MSa/s → last FIR. One turn of 8192 words lasts 122 880 cycles. [HW]

| Output | Last FIR: taps, D | Usable band | Formats that USB carries | Load of core 1 |
|---|---|---|---|---|
| 20.833 kSa/s | 1920, 96 | ±8.3 kHz | ci16, ci8 | 43 % |
| 41.667 kSa/s | 960, 48 | ±16.7 kHz | ci16, ci8 | 43 % |
| 62.5 kSa/s | 640, 32 | ±25 kHz | ci16, ci8 | 43 % |
| 83.333 kSa/s | 480, 24 | ±33.3 kHz | ci16, ci8 | 44 % |
| 125 kSa/s | 320, 16 | ±50 kHz | ci16, ci8 | 45 % |
| 166.667 kSa/s | 240, 12 | ±66.7 kHz | ci16, ci8 | 46 % |
| 250 kSa/s | 160, 8 | ±100 kHz | ci8 | 48 % |
| 333.333 kSa/s | 120, 6 | ±133 kHz | ci8 | 50 % |
| 400 kSa/s | 104, 5 | ±160 kHz | ci8 | 53 % |
| 500 kSa/s | 80, 4 | ±200 kHz | ci8 | 55 % |

- Filters: windowed sinc (Kaiser). First: cutoff 0.35 MHz, β 7.75, 79 dB at the bands around the multiples of 2 MHz.
  Last: 20 taps per step of the output, cutoff at half the output rate, β 6.2. It also takes out the droop of the first
  one. What folds into the usable band is down by at least 65 dB, the band is flat within 0.01 dB (calculated). On air
  no fold is stronger than −50 dB, the limit of the measurement. [HW]
- **1.0 MB/s is too much for a profile** (250 kSa/s in ci16, 500 kSa/s in ci8). Left alone such a stream runs without a
  lost sample, but it hardly catches up after a pause: with commands and retunes in between, 99 KB of buffer fill up and
  5 % of the samples are lost. [HW] 400 kSa/s in ci8 leaves enough room.
- Any whole fraction of 2 MSa/s is possible. 208.333 kSa/s, a profile of the C5 and C6, is none.

→ capability: RX streams from 20.833 to 166.667 kSa/s in ci16 and to 400 kSa/s in ci8.

---

## 9. Host link

### 9.1 USB

| | USB-OTG | USB-Serial/JTAG |
|---|---|---|
| Speed | Full-Speed, bulk | Full-Speed, bulk |
| To the host | 1.16 MB/s [Ref+M] | 1.09 MB/s with polled access [HW] |
| To the chip | 1.18 MB/s [Ref+M] | 0.74 MB/s with polled access [HW] |
| Driver | TinyUSB, as on the S31, or own access to the FIFO | polled access of the C5 (C5 §9.3) |
| Flashing | needs download mode by button after a crash [Hyp] | always possible |

**Only one of them works at a time**, because they share the PHY: `0x60008120` bit 20 = 1 lets the software choose, bit
19 = 1 selects OTG, 0 Serial/JTAG. [IDF] **Both bits survive a software reset**, so after an app with OTG the port does
not come back as Serial/JTAG until the bits are cleared or the chip is reset by its pin. [Ref+M]

Use USB-Serial/JTAG: the driver of the C5 and C6 exists, flashing stays simple, and it carries the rates of 8.3 and
10.3. [HW]

### 9.2 UART

Three UARTs with FIFOs of 128 bytes, at most 5 Mbaud; UART0 at GPIO 43 (TX) and 44 (RX). UHCI and GDMA carry a UART
without the CPU, as on the C5 (C5 §9.4). [IDF] UART0 runs without an error at 2 to 4 Mbaud, at 3 and 4 Mbaud also in
both directions at once. Above 4 Mbaud nothing arrives through the CH343 of this board. [HW]

---

## 10. TX

### 10.1 Chain on and off

Two ways exist. Both need the tuning of 6.2 first.

**A: without a carrier** [HW]

1. `rom_pbus_workmode()`, `rom_pbus_xpd_rx_on(0)`, `rom_pbus_xpd_tx_on(1, 0)`
2. Level with `force_tx_gain()` (10.4), 5/6 divider if needed (6.3)
3. `force_txon_mode(1, 0, 0)`, 50 µs to settle, then playback (10.2). Without this call the transmitter stays off,
   because no packet is waiting. [HW]
4. Off: playback register = 0, owner = 0, then the front end of the receiver (2.2) and the gain.

**B: through the vendor's carrier** (`esp32-iq-tx`) [Ref+M]

1. `esp_phy_wifi_tx_tone(1, channel, backoff)`: channel setup, chain on, carrier on. [RE]
2. **Switch off the tone generators**: clear bit 18 in `0x60006040`, `0x60006044` and `0x6000604c`. Otherwise the
   carrier goes out instead of the samples. `stop_tx_tone(0)` clears all three, `stop_tx_tone(1)` only the first.
   [RE], [Ref+M]
3. `rom_set_txclk_en(1)`, `rom_set_rxclk_en(0)`, `rom_dac_rate_set()`, playback.

Use A: it radiates nothing but the samples and has its own level control.

- `force_txon_mode` sets `0x60006000` bit 1 and the index of the gain memory in bits 17:10. [RE] The PHY leaves 160
  there; keep it. With index 0 the transmitter falls silent at the next switch-on. [HW]
- `rom_dac_rate_set(1)` belongs to 40 MSa/s, `(0)` to 80. [Ref+M] It changes `0x6000608c[27]`, `0x66:4[4]` and
  `0x67:2[4]`, and does nothing if `0x66:4[1]` is set. [RE] A does not need it: at 40 MSa/s it changes neither level nor
  carrier nor image. [HW]
- A takes 143 to 156 µs from reception to transmission and 140 to 158 µs back; half of it is the gain. [Ref+M]

### 10.2 Playback engine `0x60033d64`

| Bits | Field | Tag |
|---|---|---|
| 31 | run | [RE], [HW] |
| 19 | trigger: pulsed = one pass, held = loop | [Ref+M], [HW] for the loop |
| 18 | done, after a single pass; **comes without a bank too** | [RE], [HW] |
| 15 | 1 = 80 MSa/s, 0 = 40 MSa/s | [HW] |
| 13:0 | words, from the start of the bank | [RE], [HW] |
| 27:20 | keep 0: with other values nothing is sent | [HW] |
| 16 | no effect on the rate: nothing is slower than 40 MSa/s | [HW] |

- Word: **I `[9:0]`, Q `[19:10]`**, signed; the spectrum is not mirrored. [HW]
- Give the bank to the engine first (`0x600c101c`), and stop the capture (`0x60033d5c` = 0).
- A loop has no gap. A single pass started again leaves a hole of 1.35 µs. [Ref+M]
- **The engine plays whichever bank it owns at the moment**: changing the owner during a loop moves it to
  another bank at the same position. [HW] This is the way to a stream (10.3).
- No register shows the read position. The clock is exact, so the CPU cycle counter gives it: 6 cycles per word at 40
  MSa/s. [Ref+M]
- **Any length loops without a fault**, odd ones too: 80 to 16 383 words tested. [HW]
- **After a stop the DAC holds the word played last** and sends it as a carrier of the same strength, also when the bank
  goes back to the CPU. [HW] Switch the chain off, or loop over a few zero words first.
- At 40 MSa/s the same words come out 5.5 dB weaker than at 80. [HW]
- Espressif's `dactrig` overwrites bank 2 with a ramp, so write the register directly. [RE]

→ capability: tx loop of up to 16 383 samples at 80 or 40 MSa/s.

### 10.3 Stream from the host

Playback at 40 MSa/s over two banks. Each bank holds one turn: the engine loops over 2 × T words, one bank covers the
first T positions, the other one the rest, and the owner changes at each border at a time computed from the cycle
counter. Core 1 fills the bank that is not playing. A word lasts 6 cycles. [HW]

| Rate | Formats | Words per sample | Points × words per line | Load of core 1 |
|---|---|---|---|---|
| 20.833 kSa/s | ci16, ci8 | 1920 | 80 × 24 | 52 % |
| 41.667 kSa/s | ci16, ci8 | 960 | 48 × 20 | 58 % |
| 62.5 kSa/s | ci16, ci8 | 640 | 32 × 20 | 59 % |
| 83.333 kSa/s | ci16, ci8 | 480 | 24 × 20 | 59 % |
| 125 kSa/s | ci16, ci8 | 320 | 16 × 20 | 61 % |
| 166.667 kSa/s | ci16, ci8 | 240 | 12 × 20 | 63 % |
| 250 kSa/s | ci8 | 160 | 8 × 20 | 66 % |
| 333.333 kSa/s | ci8 | 120 | 6 × 20 | 69 % |

- **Interpolation**: a FIR with 16 taps per point (10.4 cycles per point and rail), then straight lines from point to
  point (2.5 cycles per word with lines of 16 words). Images at ± the rate: below −55 dBc. [HW]
- A line computes I and Q together in 16-bit lanes at raw × 64, four words at once. Starting each line at the exact
  point keeps rounding errors from adding up. Packing: `ee.vmul.u16` with 64 and 0 and a shift of 12 gives I, a 32-bit
  shift by 12 and a mask give Q.
- **Change the bank with both owner bits set in between** (`0b010`, `0b110`, `0b100`). Two writes in a row are enough:
  with an overlap of 1 to 100 cycles no fault is left above 0.2 words. Without the overlap about one word is missing at
  every change. [HW]
- **Both banks have to hold the same words around the border.** 24 before and 40 behind it are enough with interrupts
  masked; the change came at most 12 cycles late. Keep a copy of them, because the bank that plays cannot be written.
  [HW]
- Late input plays the old bank again, so fill with zeros when no samples are there. Keep the half of a bank that
  belongs to the other one at zero: a change that comes too late then leaves silence and no old samples.
- ci8 at a small amplitude limits the purity: lines at −37 to −41 dBc with 15 of 127, −46 dBc or less in ci16. [HW]
- 400 kSa/s in ci8 fits into core 1 (77 %), but not through USB-Serial/JTAG (9.1). [HW]

→ capability: TX streams from 20.833 to 166.667 kSa/s in ci16 and to 333.333 kSa/s in ci8.

### 10.4 Level

`force_tx_gain(gain, bb, 0)` writes the first 14 slots of the gain memory with one value and switches the PHY's power
control off. [RE] The PHY's own table has 18 steps [RE]; `zsdr` numbers them from the weakest:

| Step | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|---|
| `gain` | 0 | 16 | 32 | 48 | 49 | 81 | 82 | 115 | 87 |
| Table, dB over step 0 | 0 | 6 | 9.5 | 12.25 | 17.5 | 21.25 | 23.75 | 29.5 | 33 |
| Measured [HW] | 0 | 6.1 | 9.8 | 12.3 | 18.5 | 21.8 | 24.5 | 30.2 | 31.8 |

| Step | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 | 17 |
|---|---|---|---|---|---|---|---|---|---|
| `gain` | 119 | 107 | 95 | 111 | 127 | 127 | 127 | 127 | 127 |
| `bb` | 0 | 0 | 0 | 0 | 0 | `0x80` | `0x100` | `0x20` | `0xa0` |
| Table, dB over step 0 | 35.25 | 37 | 38.5 | 40 | 41 | 43 | 45 | 47 | 49 |

`bb` is 0 for steps 0 to 8. All 18 steps rise without exception and span 46 dB. [Ref+M]

→ capability: TX gain from step 0 (lowest) to 17. **Step 0 for every test.**

- **A new level takes effect only when `force_txon_mode` switches on.** `force_tx_gain` alone changes nothing while the
  chip transmits. Order: `force_txon_mode(0, 0, 0)`, `force_tx_gain(gain, bb, 0)`, `force_txon_mode(1, 0, 0)`; tuning
  and playback go on. [HW]

### 10.5 Signal quality

One tone at +1 MHz, step 0, 80 MSa/s, over its amplitude (full scale 511), in dBc [HW]:

| Amplitude | 30 | 60 | 100 | 150 | 200 | 300 | 400 | 500 |
|---|---|---|---|---|---|---|---|---|
| Gain, dB against small signals | 0 | 0 | 0 | 0 | 0 | −1 | −2 | −3 |
| Carrier | −26 | −30 | −36 | −41 | −44 | −48 | −57 | −66 |
| Image | −39 | −45 | −47 | −46 | −49 | −49 | −45 | −45 |
| Product at −3 MHz | −49 | −55 | −52 | −47 | −48 | −42 | −31 | −33 |
| Two tones, 3rd order | −41 | −48 | −53 | −54 | −51 | −43 | −30 | −18 |

- **Use amplitudes up to about 250 of 511**; above that the chain compresses.
- The carrier has a constant level, so a larger amplitude makes it weaker against the signal.
- Values of others: OFDM with 116 carriers reaches 26 to 29 dB MER at an RMS amplitude of 60 to 90 and 16 dB at 120, and
  4 dB less at 40 than at 80 MSa/s. [Ref+M]
- The mirror image is corrected in `0x6000607c`: `[4:0]` ±15 and `[10:5]` ±31; `rom_iq_corr_enable()` sets bits 11, 12,
  27 and 28. [RE] In way A the values of the PHY are right; leave them. [HW]
- Bits 27 and 28 of the same register correct the receiver. With both set, as the PHY leaves them, its image is at −35
  to −38 dBc; without bit 27 it is 4 to 8 dB stronger. [HW]
- Analog TX filter: `0x67:12` and `0x67:13`, bits 5:0. Level in dB against +1 MHz [HW]:

| Code | 5 MHz | 8 MHz | 10 MHz | 15 MHz | 20 MHz | 30 MHz |
|---|---|---|---|---|---|---|
| 0 | 0 | 0 | −1 | −1 | −1 | −5 |
| 33 (PHY) | 0 | 0 | −1 | −31 | −48 | −64 |
| 60 | 0 | −16 | −35 | −55 | −65 | −65 |

  The images of a stream that lie closer to the carrier than 8 MHz have to be filtered before playback.

### 10.6 Why one reference does not transmit

`ESP32SDR` reports that playback ends with "done" and nothing but a carrier reaches the antenna. Its code uses the right
register, but leaves out two steps, so this is no limit of the chip [Ref], [Hyp]:

- **It never gives the bank to the engine**: the owner register keeps its value during playback. "Done" comes without a
  bank too (10.2), so it proves nothing.
- **It leaves the tone generators of the vendor's carrier on** (10.1 B step 2), so the carrier goes out instead of the
  samples. `esp32-iq-tx` saw exactly this until it cleared the three bits. [Ref+M]

### 10.7 TX safety rules

As on the other chips (C5 §10.10, ESP32 §10.6): every radiating path runs under the RTC watchdog and has a dead-man
stop.

- **The system reset of the watchdog (`WDT_STAGE_ACTION_RESET_SYSTEM`) switches the transmitter off**, and so does the
  RTC reset (`RESET_RTC`), with both cores hanging and interrupts masked. [HW] After the system reset USB-Serial/JTAG
  stays connected; the RTC reset takes it off the bus and the host has to open it again. [HW] So use the system reset.
- `esp_restart()` switches it off too. [HW]
- The stop of the playback does not: the word played last stays on air (10.2).
- Way B radiates a carrier between steps 1 and 2 and falls under the rules too.

### 10.8 No full duplex

- **Capture and playback share the owner field.** The capture writes into every bank the engine owns, so it overwrites
  the bank that plays. [HW]
- **The analog side is switched too**, by `0x60006110[9:8]`: `force_rx_gain` brings the receiver back and silences the
  transmitter, `force_txon_mode` does the opposite. So the IQ estimator (8.2), which needs no bank, hears nothing either
  while the chip transmits. [HW]
- The calls of the receiver's front end (2.2) take 14 µs, setting the gain 30 µs. [HW]

---

## 11. What does not work

| Approach | Why not | Tag |
|---|---|---|
| Bank 3 for the engine | it holds the data of the ROM; the chip hangs | [Ref+M] |
| Lower rates as a filter | 16 and 40 MSa/s only leave samples out (5) | [HW] |
| `rom_pbus_xpd_tx_off()` in work mode | no effect; the output stage stays on and raises the noise of the receiver from 4 to 53 LSB (2.2) | [HW] |
| Setting the same RX gain index again after a channel setup | does not bring back a gain that got lost (7.1) | [HW] |
| `force_tx_gain` while it transmits | the level stays until `force_txon_mode` switches on again (10.4) | [HW] |
| Change of the TX bank without an overlap of the owner bits | about one word is missing (10.3) | [HW] |
| Output stage by hand in debug mode (`rom_pbus_force_test(5, 1, …)`) | its steps are irregular, and the DC values of the PHY have to be set as well; without them the carrier is about 15 dB stronger | [HW] |
| Restarting the estimator with a single write | all later sums are 0 (8.2) | [HW] |
| `esp_phy_rftest_init()` for the transmitter | not needed, 15 ms slower (2.2) | [HW] |
| 40 MSa/s as continuous input | 108 to 117 % load with the filters of 8.3, and no gain: the noise near the LO is the same within 0.6 dB | [HW] |
| CIC2 in front of the FIRs, as on the ESP32 | 7.3 cycles per word against 3.8 for unpacking and a better FIR (8.1) | [HW] |
| Receiving while transmitting | 10.8 | [HW] |
| All filtering on core 0 beside the host link | only enough for rates below 16 MSa/s | [Ref] |
| Playback without `force_txon_mode` or the vendor's carrier | the transmitter stays off (10.1) | [HW] |
| Playback slower than 40 MSa/s | no such setting (10.2) | [HW] |
| Packet DMA of the MAC as an IQ source | `ESP32SDR` copied all known registers of a sending chip; no samples on air | [Ref+M] |
| "Done" as a proof that something was sent | it comes without a bank too (10.2) | [HW] |
| USB-OTG and USB-Serial/JTAG at the same time | one PHY (9.1) | [IDF] |
| An FFT kernel in the ROM | only the table is there | [Ref] |

---

## 12. Capability summary

| Capability | S3 value | Basis |
|---|---|---|
| RX and TX frequency range | 1840 to 2780 MHz | §6.1 [HW] |
| Tuning step | 1 kHz; the real frequency is known to 1 Hz | §6.2 [RE] |
| Retune time | 3.9 ms; small steps 0.65 ms | §6.2 [HW] |
| Raw sample format | 10-bit signed I/Q, spectrum not mirrored | §4 [HW] |
| RX snapshot | ≤ 16 380 samples at 80/40/16 MSa/s | §3.2 [HW] |
| RX streams | 20.833 to 166.667 kSa/s in ci16 and ci8, 250 to 400 kSa/s in ci8 | §8.3 [HW] |
| TX streams | 20.833 to 166.667 kSa/s in ci16 and ci8, 250 and 333.333 kSa/s in ci8 | §10.3 [HW] |
| RX gain | index 0 to 82, 1 dB per step from 20 on | §7.1 [HW] |
| RX analog bandwidth | about 13 to 50 MHz | §7.2 [HW] |
| TX loop | ≤ 16 383 samples at 80 or 40 MSa/s | §10.2 [HW] |
| TX gain | 18 steps over 46 dB | §10.4 [HW] up to step 8, [Ref+M] above |
| TX purity at step 0, amplitude 200 | carrier −44 dBc, image −49 dBc | §10.5 [HW] |
| Duplex | half | §10.8 [HW] |
| Host link | USB Full-Speed, 1.09 MB/s to the host, 0.74 MB/s to the chip; UART0 up to 4 Mbaud | §9 [HW] |

---

## 13. Development setup and test method

- Flash through USB-Serial/JTAG. Boot messages are on UART0. [HW]
- Opening the CH343 port must not release DTR before RTS: the chip is reset. [HW]
- **The HackRF transmits at its lowest level** (TX VGA 0, amplifier off, amplitude 40), the chip at step 0. For a weak
  signal raise the gain of the receiver or measure longer.
- As receiver: 2.5 MHz beside the LO, so that carrier, tone and image fall on different frequencies; 8 MSa/s.
- A tone with the same words in both banks shows a fault at a change of the bank: average the received signal over the
  period of the changes, with a period that is no multiple of the loop.

---

## 14. Open questions

1. Absolute level of the transmitter. (0.1)
