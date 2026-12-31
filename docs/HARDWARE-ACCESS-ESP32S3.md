# ESP32-S3: hardware access reference

How the radio of the ESP32-S3 has to be used for IQ receive and transmit, and why. This file covers registers, bring-up,
limits and performance. It does not cover the host protocol (`PROTOCOL.md`) or how the firmware is built (`PLAN.md`).
Where a fact sets a device capability, it says so in one phrase (→ capability: …). "ESP32 §n", "C5 §n", "C6 §n" and
"S31 §n" point to the documents of the other chips. ESPIQ does not support this chip yet.

**Nothing in this file has been measured on a board of this project.** It rests on ESP-IDF, on disassembly and on
measurements that others report. Section 13.2 says what has to be measured first.

| Tag | Meaning |
|---|---|
| **[IDF]** | Defined in the headers or sources of ESP-IDF v6.1. |
| **[RE]** | From our own disassembly of Espressif's binary libraries (ESP-IDF v6.1) and of the ROM. |
| **[Ref]** | Read in a reference repository or an Espressif document (section 0.3). |
| **[Ref+M]** | As [Ref], and the authors report a measurement on an S3. |
| **[Hyp]** | Hypothesis, inference or calculation that has not been tested. |
| **[Open]** | Not known yet. Listed again in section 14. |

---

## 0. Status, board, sources

### 0.1 Status

| Area | State |
|---|---|
| RX snapshot at 80, 40 and 16 MSa/s | works in two references [Ref+M] |
| RX stream: ring over three banks at 16 MSa/s, filter on core 1 | works in two references [Ref+M] |
| Tuning, gain, analog filter | registers known, ranges measured by others [Ref+M] |
| TX: playback from SRAM at 40 and 80 MSa/s | on air in two references, not in a third (10.6) [Ref+M] |
| TX stream from the host | works in one reference [Ref+M] |
| Transmitter off after a crash, a hang or a restart | [Open] |
| Simultaneous RX and TX, absolute power | [Open] |

### 0.2 Board

A module with three USB-C sockets. To find out when it is here [Open]: chip revision, flash, PSRAM (size, quad or
octal), crystal, and what each socket is connected to.

The chip has **one** internal USB PHY, on GPIO 19 and 20, which either USB-Serial/JTAG or USB-OTG uses (9.1). [IDF] So
at most one socket is the native port, unless the board has an external PHY; the others are UART bridges or power only.
[Hyp] The vendor ID of each socket shows it: `303a` is the native port, `1a86` a CH34x, `10c4` a CP210x.

### 0.3 Sources

| Source | Version |
|---|---|
| ESP-IDF | tag `v6.1` |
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
| Radio | 2.4 GHz; LO from 1817 to 2793 MHz (section 6) | [Ref+M] |
| Raw samples | 10-bit I and Q at 80, 40 or 16 MSa/s | [Ref+M] |
| Capture memory | three banks of 64 KiB, switched one by one | [Ref+M] |
| Best continuous input rate | 16 MSa/s (15 cycles per word and core) | [Ref+M] |
| TX | playback from the same banks at 80 or 40 MSa/s | [Ref+M] |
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
| `0x3fcb0000`–`0x3fcbffff` | `0x403a0000`–`0x403affff` | bank 0 | [Ref+M] |
| `0x3fcc0000`–`0x3fccffff` | `0x403b0000`–`0x403bffff` | bank 1 | [Ref+M] |
| `0x3fcd0000`–`0x3fcdffff` | `0x403c0000`–`0x403cffff` | bank 2, the one Espressif's code uses | [RE], [Ref+M] |
| `0x3fce0000`–`0x3fced70f` | `0x403d0000`–`0x403dd70f` | heap; from `0x3fce9710` on only after the start of the app | [IDF] |
| `0x3fced710`–`0x3fceffff` | | data of the ROM | [IDF] |
| `0x3fcf0000`–`0x3fcf7fff` | none | heap, if the data cache has 32 KB or less | [IDF] |

- **Never give bank 3 (`0x3fce0000`) to the engine.** It holds the data of the ROM; the chip hangs. [Ref+M]
- **Code and data share the 160 KiB below bank 0.** `librftest.a` takes 41.9 KB of `.bss` [RE], most of it in
  `mac_common.o`. The linker has to stop the build when `_bss_end` passes `0x3fcb0000` or `_iram_end` `0x403a0000`,
  and the heap has to stay out of the banks (`SOC_RESERVE_MEMORY_REGION`). [Ref]
- With all three banks reserved the heap in internal RAM is what the image leaves below bank 0, 53 KB in bank 3 and 32
  KB above it. [Hyp]
- The bootloader uses memory inside the banks. That is over when the app starts. [IDF]

### 2.2 Bring-up without the Wi-Fi stack

One reference runs without the Wi-Fi driver, with the same noise floor within 0.7 dB. [Ref+M] Its order:

1. `nvs_flash_init()`
2. Power domain of the radio on (`esp_wifi_power_domain_on()`), clock of the Wi-Fi module on and its reset released.
3. `esp_phy_enable(PHY_MODEM_WIFI)`, `phy_wifi_enable_set(1)`
4. Tune (6.2), front end (below), filter (7.2), gain (7.1), then 3 ms to settle.

Front end for reception [Ref+M]: `stop_tx_tone(1)`, `force_txon_mode(0, 0, 0)`, `rom_pbus_workmode()`,
`rom_pbus_xpd_tx_off()`, `rom_pbus_xpd_rx_on(1)`, `rom_set_rxclk_en(1)`. The last one sets `0x60006110[15:14]`. [RE]

- The way of the ESP32 through `esp_phy_rftest_config(1)` and `esp_phy_rftest_init()` (ESP32 §2.2) exists too and is
  used by the two transmitting references. [Ref+M] It runs `mac_init()`, which switches on the engine's
  lanes (3.1), and fills packet buffers. [RE] Whether it is needed for transmission is [Open].
- After it `periph_module_enable()` and `esp_restart()` hang on the ESP32 (ESP32 §2.2). Here [Open].
- `librftest.a` needs a function `cmd_parse` from the program. [RE]

Build options [Ref], [IDF]:

| Option | Why |
|---|---|
| `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y` | links `librftest.a` |
| `CONFIG_ESP_PHY_ENABLE_USB=y` (default) | otherwise the PHY start switches the USB PHY off |
| `CONFIG_ESP_INT_WDT=n`, `CONFIG_ESP_TASK_WDT_EN=n` | loops with interrupts masked starve both |
| `CONFIG_ESP_SYSTEM_MEMPROT_FEATURE=n` | access to the banks over both buses |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`, `CONFIG_COMPILER_OPTIMIZATION_PERF=y`, `CONFIG_FREERTOS_HZ=1000` | speed |

### 2.3 Two cores

Core 1 runs capture and filters with interrupts masked, core 0 serves the host. [Ref+M] Pitfalls:

- **Everything core 1 runs during a stream has to be in IRAM, its data in internal RAM.** Nothing may write to
  the flash meanwhile. [Ref+M]
- **With the Wi-Fi driver or `mac_init()`, CPU interrupt 0 is the Wi-Fi MAC.** It fires for every packet on air, and
  its handler takes far longer than a deadline allows. Keep it off the core that runs the ring. [Ref+M]
- Start `esp_timer` on core 0: its interrupt stays on the core that started it. [Ref+M]
- **Core 1 without FreeRTOS tasks owns its vector registers.** In a task they belong to coprocessor 3, which FreeRTOS
  saves per task and only on tasks pinned to a core. [IDF] Interrupt handlers must not use them. [Hyp]
- On the ESP32 two cores that fetch code from the same block of SRAM slow each other down (ESP32 §2.1). Here [Open].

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
| `0x60033d5c` control | 31 | run | [RE], [Ref+M] |
| | 30:28 | trigger source; 0 = bit 19 | [RE] |
| | 27:20 | source; 0 = IQ | [RE] |
| | 19 | trigger (snapshot): set, then clear | [RE], [Ref+M] |
| | 18 | done | [Ref+M] |
| | 17 | circular | [Ref+M] |
| | 16 | 16 MSa/s | [Ref+M] |
| | 15 | 40 MSa/s; bits 15 and 16 clear: 80 MSa/s | [Ref+M] |
| | 14:0 | count | [RE], [Ref+M] |
| `0x60033d60` index | 14:0 | write position; in a ring bits 13:0 | [Ref+M] |
| `0x60033d64` playback | | section 10.2 | [RE], [Ref+M] |
| `0x60033d90` lanes | 4 × 6 | `0x000c2040` (lanes 0, 1, 2, 3) = IQ | [RE], [Ref+M] |
| `0x600c101c` owner | 3:0 | bit n gives bank n to the engine, 0 gives all to the CPU | [IDF], [Ref+M] |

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

256 to 16 380 words. **The engine can stop early and still report nothing**, so check that the first and the last marker
are gone; checking all words takes 1.2 ms. [Ref+M]

→ capability: snapshots of 16 380 samples at 80, 40 and 16 MSa/s.

### 3.3 Gap-free harvest

Control = `0x80034000` (run, circular, 16 MSa/s, 16 384 words) without a trigger starts the ring. The engine writes
round a bank of 16 384 words, and the index runs on whichever bank it owns. **Changing the owner while the ring runs
moves the engine to another bank without losing a sample.** So it goes round three banks: one is filled, one is
filtered, one is spare. [Ref+M] One bank lasts 1.024 ms at 16 MSa/s.

- Procedure as on the ESP32 (ESP32 §3.3): turns shorter than the ring, marker words around the planned place of the
  exchange, the first word that is no marker shows the exact place. [Ref+M]
- **The exchange may come up to 2000 words (125 µs) late** with turns of 3072 words or more; `zsdr` measured
  at most 439 words with USB beside it, and 7 nearly always. [Ref+M]
- With turns of 1024 words the exchange has to come within 896 words. [Ref+M]
- Two banks are enough with turns of 1024 words. [Ref+M] Then 64 KiB stay free.

ESPIQ needs its own check that no word is lost or doubled at an exchange (ESP32 §3.4). [Open]

→ capability: gap-free RX input at 16 MSa/s.

---

## 4. Sample word

| Bits | Content | Tag |
|---|---|---|
| 9:0 | Q, two's complement | [Ref+M] |
| 19:10 | I, two's complement | [Ref+M] |
| 27:20 | gain index | [Ref] |

The order was found with a carrier: read the other way round, as `esp-sdr` does, the spectrum is mirrored. [Ref+M] It is
the same as on the ESP32 and the C6. **For transmission it is reversed** (10.2).

---

## 5. Native rates and aliasing

| Control bits 16:15 | Rate | CPU cycles per word |
|---|---|---|
| 0 | 80 MSa/s | 3 |
| 1 | 40 MSa/s | 6 |
| 2 | 16 MSa/s | 15 |

[Ref+M]

**Whether the lower rates filter is not settled.** On the ESP32 they only skip samples (ESP32 §5), and `esp-sdr` found
the same on the S2. `zsdr` reports a digital filter at 40 MSa/s: the signal of each symbol is spread over ±8 samples.
[Ref+M] Nobody has measured what folds in at 16 MSa/s. [Open] Until then the analog filter (7.2) has to protect the
band.

---

## 6. Tuning

### 6.1 Range

| Way | LO on air | Without a complaint of the PLL | Tag |
|---|---|---|---|
| direct | 2180 to 2793 MHz | 2193 to 2781 MHz | [Ref+M] |
| through the 5/6 divider (6.3) | 1817 to 2210 MHz | from 1828 MHz | [Ref+M] |

- `0x62:12[3:2]` compares the PLL with its window: 0 inside, 1 below, 2 above. Check it after tuning. [Ref+M]
- The ends differ from chip to chip, as on the ESP32 and the C6.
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
wait 3 ms. [Ref+M] On a Wi-Fi channel without an offset `set_chanfreq(mhz, 0)` alone is enough.

- Without the waiting time this takes 3.2 ms on a Wi-Fi channel and 3.8 ms elsewhere. [Ref+M]
- `set_rf_freq_offset` or `phy_set_freq` alone, for small steps, and tuning while the ring runs: both work on the ESP32
  and the C6 (ESP32 §6, C6 §6.2). Here [Open].
- `set_chanfreq` can take the capacitor code from a table made at the start instead of searching it. [RE]

### 6.3 5/6 divider

Bit 4 of the analog register `0x65:0`: LO = PLL / 1.2, for receiver and transmitter alike. Set the PLL to 1.2 times the
frequency. Use it below 2210 MHz. Change only this bit, switch it off before `set_chanfreq`, and on after the front end
is set up; without it a transmitter sends at 6/5 of the frequency. [Ref+M]

### 6.4 Analog registers

`rom_chip_i2c_readReg(block, host, reg)` at `0x40005cd0`, `rom_chip_i2c_writeReg(block, host, reg, value)` at
`0x40005cdc`. [IDF] They take no lock, and the PHY uses the same bus, so protect the accesses. The functions find the
right host themselves. [Ref]

| Block | Content | Tag |
|---|---|---|
| `0x62` | PLL: capacitor code in reg 5 and reg 7 bit 2; window in reg 12 (6.1) | [Ref+M] |
| `0x63` | PLL divider word, regs 3–5 | [RE] |
| `0x65` | reg 0 bit 4: 5/6 divider | [Ref+M] |
| `0x67` | analog filters (7.2, 10.5) | [RE], [Ref+M] |

Writing other registers of block `0x67` than those of this file disturbed reception until a restart. [Ref+M]

---

## 7. Gain, bandwidth, levels

### 7.1 Gain

`0x6001c02c`: index in bits 31:24, bit 23 (FORCE) forces it, cleared = AGC; bits 14:8 hold the largest calibrated index,
at most 82. `force_rx_gain(force, index, 0)` writes this register after two short steps in `0x6001c080[7:6]` and
`0x60006110[9:8]`. [RE]

- About 1 dB per step from index 28 to 60, not evenly: 6.1 dB from 60 to 56, 2.3 dB from 56 to 52. [Ref+M]
- Noise floor in dBFS per bin at index 0, 20, 40, 60, 82: −73, −71, −62, −57, −40. **Below index 50 the noise
  falls no further**, so each step down costs sensitivity. [Ref+M]
- **A forced gain gets lost now and then**; the AGC takes over, and the register does not show it. `zsdr` sets it again
  every 20 ms, which costs 14 to 51 µs. [Ref+M] On the ESP32 the cause is a race when FORCE is set, and keeping FORCE on
  avoids it (ESP32 §7.1). Whether that is the cause here too is [Open].
- The AGC winds up on a quiet band, 24 dB above index 60. [Ref+M] It is no use for IQ on the ESP32; here [Open].
- The DC offset grows with the gain: −61 dBFS at index 0, −34 at 82. [Ref+M]

### 7.2 Analog filter

Capacitor code in `0x67:4` (I) and `0x67:5` (Q), bits 5:0; keep bits 7:6. A higher code is narrower: 69 MHz between the
−3 dB points at code 0, 13 MHz at code 60; the PHY sets about 22 MHz. [Ref+M]

- The width goes with 1 / (code + 8), and the PHY's own code comes from a calibration of the chip. [RE] So the same code
  gives another width on another chip.
- A channel setup writes the PHY's values again, so set the code after tuning. [Ref]
- Leave the bandwidth argument of `set_chanfreq` at 0 for narrow signals. With 2 (40 MHz) receiver and transmitter
  together pass ±18 MHz within ±3 dB; with 0 a signal of 36 MHz is cut. [Ref+M]
- The attenuation beside the band is not measured. At 16 MSa/s it decides what folds in. [Open]

---

## 8. RX DSP on core 1

### 8.1 Cost of the parts

15 cycles per word at 16 MSa/s. Two references filter on core 1 with the vector unit. [Ref+M]

| Part | Cycles per word | Tag |
|---|---|---|
| Unpack 4 or more words into separate arrays of I and Q, 16 bits | 3.0 | [Ref+M] |
| Shift by a quarter of the rate | 1.6 | [Ref+M] |
| First stage: decimation by 8, 32 taps | 4.5 | [Ref+M] |
| Second stage: up to 256 taps, at a total decimation of 64 | 2.6 | [Ref+M] |
| All, with packing for the host | 12.7 to 13.3 | [Ref+M] |
| All, at a decimation of 32 (500 kSa/s) | 14.4 | [Ref+M] |

- `ee.vunzip.16` separates I and Q, `ee.vmulas.s16.accx` multiplies and adds 8 values. There is one accumulator, and the
  chain of additions through it limits the first stage, not the number of instructions. [Ref]
- The shift by 4 MHz moves the carrier and the noise around it out of the band: the LO then sits 4 MHz below the wanted
  frequency. [Ref+M]
- Vector loads ignore the lowest 4 bits of the address, so buffers need an alignment of 16 bytes. [IDF]
- **CIC2 instead of the first FIR**: the ESP32 needs 7.5 cycles for reading and CIC2 together (ESP32 §8.1), without a
  vector unit, against 9.1 for unpacking, shift and first stage here. Its assembly should run on the LX7 as well.
  [Hyp]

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

If the sums can be read while they grow, as on the C6, core 1 gets the samples at 1 to 2.5 MSa/s, already filtered from
80 MHz, and all three banks stay free. Nobody has tried it. [Open] It is the second choice: the ring is proven, gives
more bandwidth and has no restart every 410 µs.

### 8.3 Streams to the host

The rates of the other chips (ESP32 §8.3) follow from 16 MSa/s with whole factors:

| Rate, kSa/s | Decimation | Formats that USB carries |
|---|---|---|
| 20.833, 41.667, 62.5, 83.333 | 768, 384, 256, 192 | ci16, ci8 |
| 125, 166.667 | 128, 96 | ci16, ci8 |
| 250 | 64 | ci16 (1.0 MB/s), ci8 |
| 333.333 | 48 | ci8 |
| 400, 500 | 40, 32 | ci8 |

[Hyp] Proven by others: 250 kSa/s in ci16 for 60 s and 500 kSa/s in ci8 for 5 s, over USB-OTG. [Ref+M] 208.333 kSa/s, a
profile of the C5 and C6, is no whole fraction of 16 MSa/s.

---

## 9. Host link

### 9.1 USB

| | USB-OTG | USB-Serial/JTAG |
|---|---|---|
| Speed | Full-Speed, bulk | Full-Speed, bulk |
| To the host | 1.16 MB/s [Ref+M] | below 1 MB/s [Ref+M]; the same block reaches 1.08 MB/s on the C6 (C6 §9) |
| To the chip | 1.18 MB/s [Ref+M] | [Open] |
| Driver | TinyUSB, as on the S31, or own access to the FIFO | polled access of the C5 (C5 §9.3) |
| Flashing | needs download mode by button after a crash [Hyp] | always possible |

**Only one of them works at a time**, because they share the PHY: `0x60008120` bit 20 = 1 lets the software choose, bit
19 = 1 selects OTG, 0 Serial/JTAG. [IDF] **Both bits survive a software reset**, so after an app with OTG the port does
not come back as Serial/JTAG until the bits are cleared or the chip is reset by its pin. [Ref+M]

Recommendation: begin with USB-Serial/JTAG. The driver of the C5 and C6 exists, it carries every profile up to 400 kSa/s
in ci8, and flashing stays simple. OTG only adds 250 kSa/s in ci16 and 500 kSa/s in ci8. [Hyp]

### 9.2 UART

Three UARTs with FIFOs of 128 bytes, at most 5 Mbaud; UART0 at GPIO 43 (TX) and 44 (RX). UHCI and GDMA carry a UART
without the CPU, as on the C5 (C5 §9.4). [IDF]

---

## 10. TX

### 10.1 Chain on and off

Two ways are proven. Both need the tuning of 6.2 first.

**A: without a carrier** (`zsdr`) [Ref+M]

1. `rom_pbus_workmode()`, `rom_pbus_xpd_rx_on(0)`, `rom_pbus_xpd_tx_on(1)`
2. Level with `force_tx_gain()` (10.4), 5/6 divider if needed (6.3)
3. `force_txon_mode(1, 0, 0)`: **without it the transmitter stays off**, because no packet is waiting; only a weak line
   6 MHz beside the LO leaks out.
4. 50 µs to settle, then playback (10.2).
5. Off: playback register = 0, then the front end of the receiver (2.2) and the gain.

**B: through the vendor's carrier** (`esp32-iq-tx`) [Ref+M]

1. `esp_phy_wifi_tx_tone(1, channel, backoff)`: channel setup, chain on, carrier on. [RE]
2. **Switch off the tone generators**: clear bit 18 in `0x60006040`, `0x60006044` and `0x6000604c`. Otherwise the
   carrier goes out instead of the samples. `stop_tx_tone(0)` clears all three, `stop_tx_tone(1)` only the first.
   [RE], [Ref+M]
3. `rom_set_txclk_en(1)`, `rom_set_rxclk_en(0)`, `rom_dac_rate_set()`, playback.

Try A first: it radiates nothing but the samples and has its own level control.

- `force_txon_mode` sets `0x60006000` bit 1 and the index of the gain memory in bits 17:10. [RE]
- `rom_dac_rate_set(1)` belongs to 40 MSa/s, `(0)` to 80. [Ref+M] It changes `0x6000608c[27]`, `0x66:4[4]` and
  `0x67:2[4]`, and does nothing if `0x66:4[1]` is set. [RE] A does not call it. Whether it makes the signal at 40 MSa/s
  cleaner is [Open].
- The backoff of B is the level of the tone generators only [RE], so it should have no effect on the samples, as on the
  C6. [Hyp]
- A takes 143 to 156 µs from reception to transmission and 140 to 158 µs back; half of it is the gain. [Ref+M]

### 10.2 Playback engine `0x60033d64`

| Bits | Field | Tag |
|---|---|---|
| 31 | run | [RE], [Ref+M] |
| 19 | trigger: pulsed = one pass, held = loop | [Ref+M] |
| 18 | done, after a single pass | [RE], [Ref+M] |
| 15 | 1 = 80 MSa/s, 0 = 40 MSa/s | [Ref+M] |
| 13:0 | words, from the start of the bank | [RE], [Ref+M] |
| 27:20 | `dactrig` writes the low 8 bits of the count; no effect on the rate | [RE], [Ref+M] |
| 16 | no effect on the rate: nothing is slower than 40 MSa/s | [Ref+M] |

- Word: **I `[9:0]`, Q `[19:10]`**, signed. [Ref+M]
- Give the bank to the engine first (`0x600c101c`), and stop the capture (`0x60033d5c` = 0).
- A loop has no gap. A single pass started again leaves a hole of 1.35 µs. [Ref+M]
- **The engine plays whichever bank it owns at the moment**: changing the owner during a loop moves it to
  another bank at the same position. [Ref+M] This is the way to a stream (10.3).
- No register shows the read position. The clock is exact, so the CPU cycle counter gives it: 6 cycles per word at 40
  MSa/s. [Ref+M]
- `esp32-iq-tx` uses only lengths that are multiples of 256 words; `zsdr` plays 16 380. Which lengths loop
  without a fault is [Open].
- Espressif's `dactrig` overwrites bank 2 with a ramp, so write the register directly. [RE]

→ capability: tx loop of up to 16 380 samples at 80 or 40 MSa/s.

### 10.3 Stream from the host

Two banks at 40 MSa/s: the engine loops over one, the vector unit fills the other, and the owner changes at a time
computed from the cycle counter. 16 380 words last 410 µs. 250 kSa/s from USB ran for 66 s and 400 kSa/s in ci8 at full
rate. [Ref+M]

- That is the method of the C5 and C6 (C5 §10.9, C6 §10.4). All rates of 8.3 are whole fractions of
  40 MSa/s, so every RX rate is possible for TX. [Hyp]
- `zsdr` interpolates linearly from the input rate to 40 MSa/s, which leaves images. The halfbands of the C6 with ramps
  behind them (C6 §10.4) are better and fit: 6 cycles per word here, 4 there. [Hyp]
- **Late input plays the old bank again.** Fill with zeros ahead of time. [Hyp]
- The bank switch needs an overlap or a tested moment. Whether two owner bits at once (`0b110`) let the engine read a
  defined bank is [Open]; the C5 and C6 rely on such an overlap.

### 10.4 Level

`force_tx_gain(gain, bb, 0)` writes the first 14 slots of the gain memory with one value and switches the PHY's power
control off. [RE] The PHY's own table has 18 steps [RE]; `zsdr` numbers them from the weakest:

| Step | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|---|
| `gain` | 0 | 16 | 32 | 48 | 49 | 81 | 82 | 115 | 87 |
| Table, dB over step 0 | 0 | 6 | 9.5 | 12.25 | 17.5 | 21.25 | 23.75 | 29.5 | 33 |

| Step | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 | 17 |
|---|---|---|---|---|---|---|---|---|---|
| `gain` | 119 | 107 | 95 | 111 | 127 | 127 | 127 | 127 | 127 |
| `bb` | 0 | 0 | 0 | 0 | 0 | `0x80` | `0x100` | `0x20` | `0xa0` |
| Table, dB over step 0 | 35.25 | 37 | 38.5 | 40 | 41 | 43 | 45 | 47 | 49 |

`bb` is 0 for steps 0 to 8. Measured, the steps rise without exception and span 46 dB. [Ref+M]

→ capability: TX gain from step 0 (lowest) to 17. **Step 0 for every test.**

- The gain memory is read at the moment, so a level can change while it transmits. [Hyp]

### 10.5 Signal quality

| Item | Value | Tag |
|---|---|---|
| Carrier | −40 dBc | [Ref+M] |
| Image | −43 dBc | [Ref+M] |
| OFDM, 40 MSa/s, way B | EVM 5 %, all bits right | [Ref+M] |
| OFDM, 116 carriers | 26 to 29 dB MER at an RMS amplitude of 60 to 90 of 511, 16 dB at 120 | [Ref+M] |
| 40 instead of 80 MSa/s | 4 dB less MER | [Ref+M] |

- **The analog chain compresses long before full scale.** For a single tone the limit is not measured. [Open]
- The PHY corrects the mirror image in `0x6000607c`: `[4:0]` ±15 and `[10:5]` ±31; `rom_iq_corr_enable()` sets
  bits 11, 12, 27 and 28. [RE] On the C6 a calibration leaves wrong values there (C6 §10.2). Here [Open].
- Analog TX filter: `0x67:12` and `0x67:13`; code 63 narrows it to ±6 MHz, less than the PHY's ≈ 35 does not widen it.
  [Ref+M] The images of a stream lie closer to the carrier, so it does not help against them.

### 10.6 Why one reference does not transmit

`ESP32SDR` reports that playback ends with "done" and nothing but a carrier reaches the antenna. Its code uses the right
register, but leaves out two steps, so this is no limit of the chip [Ref], [Hyp]:

- **It never gives the bank to the engine**: the owner register keeps its value during playback. "Done" comes without
  a bank too on the S31, so it proves nothing.
- **It leaves the tone generators of the vendor's carrier on** (10.1 B step 2), so the carrier goes out instead of the
  samples. `esp32-iq-tx` saw exactly this until it cleared the three bits. [Ref+M]

### 10.7 TX safety rules

As on the other chips (C5 §10.10, ESP32 §10.6): every radiating path runs under the RTC watchdog and has a dead-man
stop. Which watchdog stage switches the transmitter off here has to be tested before the first long transmission.
[Open] Way B radiates a carrier between steps 1 and 2 and falls under the rules too.

---

## 11. What does not work

| Approach | Why not | Tag |
|---|---|---|
| Bank 3 for the engine | it holds the data of the ROM; the chip hangs | [Ref+M] |
| 40 MSa/s as continuous input | 6 cycles per word, 3 of them for unpacking alone | [Hyp] |
| Taking every 4th word instead of a sum of 4 | cheaper by 3.5 cycles, but folds the bands 4 MHz beside; about 3 dB less sensitivity | [Ref+M] |
| Turns of 1024 words with a sum of 4 in front | 90 % of the turns too late; none with 3072 | [Ref+M] |
| All filtering on core 0 beside the host link | only enough for rates below 16 MSa/s | [Ref] |
| Playback without `force_txon_mode` or the vendor's carrier | the transmitter stays off (10.1) | [Ref+M] |
| Playback slower than 40 MSa/s | no such setting (10.2) | [Ref+M] |
| Packet DMA of the MAC as an IQ source | `ESP32SDR` copied all known registers of a sending chip; no samples on air | [Ref+M] |
| "Done" as a proof that something was sent | it comes without a bank too (10.6) | [Hyp] |
| USB-OTG and USB-Serial/JTAG at the same time | one PHY (9.1) | [IDF] |
| An FFT kernel in the ROM | only the table is there | [Ref] |

---

## 12. Capability summary

What the sources promise. The firmware may report a value only after it has been measured here.

| Capability | S3 value | Basis |
|---|---|---|
| RX and TX frequency range | 1828 to 2781 MHz | §6.1 [Ref+M] |
| Tuning step | 1 kHz; the real frequency is known to 1 Hz | §6.2 [RE] |
| Retune time | 3.2 to 3.8 ms, plus 3 ms to settle | §6.2 [Ref+M] |
| Raw sample format | 10-bit signed I/Q, spectrum not mirrored | §4 [Ref+M] |
| RX snapshot | ≤ 16 380 samples at 80/40/16 MSa/s | §3.2 [Ref+M] |
| RX and TX streams | 20.8 to 250 kSa/s in ci16 and ci8, up to 500 kSa/s in ci8 | §8.3, §10.3 [Hyp] |
| RX gain | index 0 to 82, about 1 dB per step | §7.1 [Ref+M] |
| RX analog bandwidth | 13 to 69 MHz | §7.2 [Ref+M] |
| TX loop | ≤ 16 380 samples at 80 or 40 MSa/s | §10.2 [Ref+M] |
| TX gain | 18 steps over 46 dB | §10.4 [Ref+M] |
| TX purity | carrier −40 dBc, image −43 dBc | §10.5 [Ref+M] |
| Duplex | half; both at once not tested | [Open] |
| Host link | USB Full-Speed, 1.16 MB/s each way; UART0 | §9 [Ref+M], [IDF] |

---

## 13. Development setup and test method

### 13.1 Setup

- Before the first flash: read chip revision, flash and PSRAM with esptool, note VID and PID of all three sockets, back
  up the flash.
- Flash through USB-Serial/JTAG; boot messages on UART0, if one of the sockets is its bridge.
- Test method and levels of the HackRF as for the C6 (C6 §13). The harmonics of the crystal at every multiple of 40 MHz
  serve as a source without a transmitter there; whether the S3 receives them too is the first look at a snapshot.

### 13.2 Order of the first measurements

1. **Snapshot** at 80 MSa/s and 2.4 GHz: noise, order of I and Q, duration at all three rates. (3.2, 4, 5)
2. **Does it transmit?** Way A at step 0, a tone at +1 MHz from bank 2, received by the HackRF. If nothing comes, way B
   with the largest backoff. Then the watchdog that switches it off. (10.1, 10.7)
3. **Fold test** at 16 and 40 MSa/s with a carrier beyond half the rate, for several filter codes. It decides the first
   filter stage. (5, 7.2)
4. Ring over three banks at 16 MSa/s: phase of a carrier across the exchanges. (3.3)
5. Change of the bank during playback: two tones, moment of the change. (10.3)
6. Range, small tuning steps, tuning during a stream. (6)
7. Gain steps and lost FORCE. (7.1)
8. Throughput of USB-Serial/JTAG in both directions. (9.1)

---

## 14. Open questions

1. The board: sockets, bridges, flash, PSRAM, chip revision. (0.2)
2. Does it transmit on our board, and does it need `esp_phy_rftest_init()`? (2.2, 10.1)
3. Which watchdog reset stops the transmitter, and does `esp_restart()` return after the PHY test start? (2.2, 10.7)
4. Do the divided rates filter? Attenuation of the analog filter beside the band. (5, 7.2)
5. Is every sample there at an exchange of the banks, for RX and for TX? Two owner bits at once. (3.3, 10.3)
6. Which lengths loop without a fault? (10.2)
7. Tuning in small steps, and during a stream. (6.2)
8. Cause of the lost gain; usefulness of the AGC. (7.1)
9. Largest clean amplitude, correction of the mirror image, `rom_dac_rate_set`. (10.1, 10.5)
10. IQ estimator: can the sums be read while they grow? (8.2)
11. Throughput of USB-Serial/JTAG. (9.1)
12. Do the cores slow each other down when they fetch code from the same block? (2.3)
13. Full duplex and absolute level. (0.1)
