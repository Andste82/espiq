# ESP32-C6: hardware access reference

How the radio of the ESP32-C6 has to be used for IQ receive and transmit, and why. This file covers registers, bring-up,
limits and measured performance. It does not cover the host protocol (`PROTOCOL.md`) or how the firmware is built
(`PLAN.md`). Where a fact sets a device capability, it says so in one phrase (→ capability: …). "C5 §n" points to
`HARDWARE-ACCESS-ESP32C5.md`, whose dump engine is closely related. The code is in
`firmware/chips/esp32c6/`.

| Tag | Meaning |
|---|---|
| **[HW]** | Measured on the board described in section 0, with the probe firmware of section 0.3. |
| **[IDF]** | Defined in the headers or sources of ESP-IDF v6.1. |
| **[RE]** | From our own disassembly of Espressif's binary libraries (ESP-IDF v6.1) and of the ROM. |
| **[Ref]** | Read in a reference repository (section 0.3). Not verified on the board unless a [HW] line says so. |
| **[Ref+M]** | As [Ref], and the authors report a measurement on a C6. |
| **[Hyp]** | Hypothesis, inference or calculation that has not been tested. |
| **[Open]** | Not known yet. Listed again in section 14. |

---

## 0. Status, board, sources

### 0.1 Status

| Area | State |
|---|---|
| RX snapshot, all four rates | verified [HW] |
| RX streams through the IQ estimator, up to 400 kSa/s | verified without a gap at the host [HW] |
| RX ring over two banks | switching in time verified [HW]; gap-free at sample level only per reference [Ref+M] |
| Tuning, 1 kHz steps, RX | verified [HW] |
| TX: looped playback, 80 and 40 MSa/s | verified on air [HW] |
| TX: change of the bank during playback, writes to the DC register | verified for 2 s with samples from memory [HW] |
| TX streams up to 416.7 kSa/s | verified without a gap over one minute, on air [HW] |
| Transmitter off when the host falls silent | verified [HW] |
| Simultaneous RX and TX, absolute power | not tested [Open] |

All measurements come from one board.

### 0.2 Board

ESP32-C6 (QFN40) rev v0.2, 4 MB flash, 40 MHz crystal, no PSRAM. One RISC-V HP core at 160 MHz plus the LP core. Two USB
sockets: native USB-Serial/JTAG (VID `303a`) and a CH343 USB-UART bridge on UART0 (VID `1a86`). Toolchain: ESP-IDF v6.1,
`riscv32-esp-elf-gcc` 15.2.0, esptool 5.7.0. [HW]

### 0.3 Sources

`tools/` holds local proof-of-concept code. It is not part of the repository (`.gitignore`), so the probe is not in a
clone.

- **Probe firmware** `tools/c6-probe/main/probe.c`: line protocol over the native USB port; reads and writes registers,
  calls functions by address, and holds the timed loops.

| Source | Version |
|---|---|
| ESP-IDF | tag `v6.1`, commit `fff9895c82` |
| `libphy.a`, `librftest.a` for the C6 | `esp-phy-lib` `5695f4f3` (submodule of IDF v6.1); SHA256 `5ebda577…`, `7e426894…` |
| `esp32c6_rev0_rom.elf` | `esp-rom-elfs` 20241011 |
| `zsdr` (GPL-3.0) | commit `0dbb78be`; `doc/dev/registers-esp32c6.md`, `lib/zsdr/src/`. Boards: XIAO ESP32C6, WHY2025 badge |
| `esp-sdr` (GPL-3.0) | commit `3ab3b65`; `main/targets/esp32c6/`, `main/common/ring_capture.c`; receive only |

Only facts were taken from the GPL sources, no code.

---

## 1. Chip summary

| Item | Value | Tag |
|---|---|---|
| CPU | one RV32IMAC core, at most 160 MHz, no SIMD, no FPU; plus the LP core | [IDF], [Ref] |
| RAM | 512 KiB HP SRAM in four blocks of 128 KiB, 16 KiB LP SRAM; no PSRAM | [IDF] |
| Crystal | 40 MHz only | [IDF] |
| Radio | 2.4 GHz; receives from 1840 to 2880 MHz (section 6) | [HW] |
| Raw samples | 10-bit I and Q at 80, 40, 26.67 or 16 MSa/s | [HW] |
| RX engines | dump engine (snapshot, ring over two blocks); IQ estimator (hardware sums at 80 MHz) | [HW] |
| TX engines | playback from SRAM at 80 or 40 MSa/s, also over two blocks; CPU-paced writes to the DC register | [HW] |
| Host link | USB-Serial/JTAG, Full Speed, the same block as on the C5; UART up to 5 Mbaud | [IDF] |
| Others | GDMA, PARLIO with 16 lines each way, SDIO slave; no BitScrambler | [IDF] |
| Duplex | half | [Hyp] |

**The decisive difference to the C5 is computing time:** 160 instead of 240 MHz, and no BitScrambler to add the sample
pairs (C5 §8.3).

---

## 2. Memory, boot

### 2.1 Map

| Block | Address | Use | Tag |
|---|---|---|---|
| 0 | `0x40800000..0x4081ffff` | program image: IRAM, `.data`, `.bss` | [Ref] |
| 1 | `0x40820000..0x4083ffff` | dump bank (owner bit 9), if the image fits block 0 | [Ref+M] |
| 2 | `0x40840000..0x4085ffff` | dump bank (owner bit 10); the one `adctrig` uses | [RE], [Ref+M] |
| 3 | `0x40860000..0x4087c60f` | never the engine's: heap, stacks, queues | [IDF] |
| 3, end | `0x4087c610..0x4087ffff` | stack, `.data` and `.bss` of the ROM; the IDF adds the part it can to the heap after the start | [IDF] |

- The ROM's data lies in block 3. The trap of the C5 (C5 §2.2) does not exist here: both dump banks are free to their
  end. [IDF]
- **Both banks are only free without the Wi-Fi driver.** With it an image fills blocks 0 and 1. [Ref+M] A test
  firmware with PHY, `librftest.a` and USB driver ends at `0x4081af00`. With both banks reserved 126 KB of heap remain,
  108 KB of them in one piece. [HW]
- `librftest.a` has 44.9 KB of `.bss` [RE], included above. There is no PSRAM to move it to (C5 §2.4).

### 2.2 Owner register `0x60095004`

`HP_SYSTEM_SRAM_USAGE_CONF_REG` [IDF]:

| Bits | Field | Effect | Tag |
|---|---|---|---|
| `[11:8]` | `SRAM_USAGE` | bit 8 + n gives block n to the engine, for capture and playback; 0 gives all to the CPU | [HW] |
| 16 | `MAC_DUMP_ALLOC` | adds an offset of 64 KiB: the upper half of the block | [HW] |

- `adctrig` sets `[11:8]` = 4 (block 2) and leaves bit 16 as it is; it clears `[11:8]` at the end. [RE] So samples
  land at `0x40840000`, not in the upper half as on the C5.
- **The engine owns the whole block**, not only the 64 KiB it writes. CPU stores to it are lost and loads return wrong
  data. [Ref+M]
- After every write to the register: `fence rw,rw`, then read it back. The switch must have landed before the engine
  starts. [Ref]
- **Two owner bits at once (`0x600`): the engine writes the same samples into both blocks.** [HW] The
  rotation of ESPIQ on the C5 (C5 §3.5) is built on this; that no sample is lost here is not verified. [Hyp]

### 2.3 Build configuration that works

`tools/c6-probe/sdkconfig.defaults` [HW]:

| Option | Why |
|---|---|
| `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y` | links the RF test API (`esp_phy_wifi_tx_tone`, `force_rx_gain`, …) |
| `CONFIG_ESP_CONSOLE_UART_DEFAULT=y`, `CONFIG_ESP_CONSOLE_SECONDARY_NONE=y` | boot messages and crash reports on UART0; silent once ESPIQ has started, because UART0 is a link too |
| `CONFIG_LOG_TAG_LEVEL_IMPL_NONE=y`, `CONFIG_RINGBUF_PLACE_ISR_FUNCTIONS_INTO_FLASH=y`, `CONFIG_GDMA_ISR_HANDLER_IN_IRAM=n` | internal RAM: without them the start fails for lack of memory |
| `CONFIG_ESP_INT_WDT=n`, `CONFIG_ESP_TASK_WDT_EN=n` | loops with interrupts masked starve both |
| `CONFIG_ESP_SYSTEM_MEMPROT_FEATURE=n`, `CONFIG_ESP_SYSTEM_PMP_IDRAM_SPLIT=n` | the CPU may read and write everywhere |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160=y`, `CONFIG_COMPILER_OPTIMIZATION_PERF=y`, `CONFIG_FREERTOS_HZ=1000` | speed |
| No Wi-Fi stack | it would need the dump banks (2.1) |

- `SOC_RESERVE_MEMORY_REGION(0x40820000, 0x40860000, …)` keeps the heap out of both banks. A linker script with
  `ASSERT(_iram_end <= 0x40820000)` and the same for `_bss_end` stops a build whose image grows into them. [HW]

### 2.4 Bring-up without the Wi-Fi stack

1. **Reset the modem at the start:** `modem_syscon_ll_reset_all()`, `modem_lpcon_ll_reset_all()`. The modem keeps its
   state over a chip reset. After an 802.15.4 program the noise floor was 25 dB higher and the PLL 8 MHz off. [Ref+M]
2. PHY without the Wi-Fi driver: Wi-Fi power domain and modem clock on, `esp_phy_enable(PHY_MODEM_WIFI)`,
   `phy_wifi_enable_set(1)`; takes 80 ms. [HW] The way of the C5 through `esp_phy_rftest_init()` (C5 §2.5) takes 101
   ms and gives the same level. [HW]
3. Tune (6.2).
4. Front end: `ram_stop_tx_tone(1)`, `pbus_workmode()`, `rom_pbus_xpd_tx_off()`, `ram_pbus_xpd_rx_on(1)`,
   `set_rxclk_en(1)`. [HW] The last sets `0x600a0910[15:14]` = 3. [RE]
5. Filter (7.2), gain (7.1), 3 ms to settle.

`librftest.a` needs a function `cmd_parse` from the program. [Ref]

On the C5 the clock of the Wi-Fi MAC makes DMA transfers fail (C5 §2.5). On the C6 it is bit 9 of `0x600a9814` [IDF],
which step 1 of 3.2 switches on. The UART uses the GDMA here (9.1); whether this clock disturbs it is not known. [Open]

### 2.5 Watchdog

The RTC watchdog works with interrupts masked and ends a transmission: stage 0 = `WDT_STAGE_ACTION_RESET_RTC`, 4 s; no
carrier 5.8 s after the last command of the host. The chip then logs on to USB again. [HW] Whether
`WDT_STAGE_ACTION_RESET_SYSTEM`, which ESPIQ uses on the C5 (C5 §2.7), is enough here is [Open].

---

## 3. Dump engine

### 3.1 Registers

| Address | Name | Fields | Tag |
|---|---|---|---|
| `0x600a9004` | `DUMP_CTRL` | `[14:0]` count, `[16:15]` divider, 17 circular, 18 done, 19 trigger, 31 run | [RE], [HW] |
| `0x600a9008` | `DUMP_MODE` | `[14:0]` write index while a ring runs, `[18:15]` source: 15 = raw IQ | [RE], [HW] |
| `0x600a900c` | playback | section 10.2 | [HW] |
| `0x600a9014` | lane select | `[24:0]` = `0x000c2040` (lanes 0, 1, 2, 3) for IQ | [RE], [HW] |
| `0x600a9018`, `…901c` | selectors of the diagnostic bus | the value for IQ is unknown | [Ref], [Open] |
| `0x600a20b4` | gate | bit 0 = 0 before every capture | [RE], [HW] |

**Three differences to the C5:** the lane select is at `+0x14` instead of `+0x18`, the source field starts at bit 15
instead of 17, and the rate is in `DUMP_CTRL`, not in `DUMP_MODE`. Bits `[23:21]` of `DUMP_MODE`, the rate field of the
C5, do not hold a written value. [Ref+M]

### 3.2 Snapshot

1. Clocks on, before every capture: `0x600a9804` = `0xffffffff`, `0x600a9814` = `0x0007ffff`, `0x600a980c` =
   `0xffffffff`.
2. `DUMP_CTRL` = 0; lanes; source 15; gate bit 0 = 0.
3. Owner `[11:8]` = 4, fence, read back.
4. With `c` = count | divider << 15: `DUMP_CTRL` = `c | 1<<18` (clears an old "done"), then `c | 1<<31`, then
   `c | 1<<31 | 1<<19`, then `c | 1<<31`.
5. Wait for bit 18, with a timeout.
6. `DUMP_CTRL` = 0, owner back, fence, read back.

Works as written. [HW] `adctrig` mode 0 uses the same source, gate, owner and trigger pulse [RE]. Tested with 16 380
samples. With bit 17 set the capture does not finish. [Ref+M]

→ capability: snapshots of 16 380 samples at 80, 40, 26.67 and 16 MSa/s.

### 3.3 Ring

- `DUMP_CTRL` = `0x80024000 | divider << 15`: circular, 16 384 words. The length stays 16 384 whatever the count says.
  Only the lower 64 KiB of the block are written. [Ref+M]
- `DUMP_MODE[13:0]` is the word written next, bit 14 toggles with every round. It reads 0 after the stop. [Ref+M]
- One round takes 205 µs at 80, 410 µs at 40 and 1.02 ms at 16 MSa/s.
- **Gap-free by rotation:** switching the owner between blocks 1 and 2 while the ring runs. The index goes on without a
  jump. 120 s at 80 MSa/s without an error. [Ref+M] Unlike in ESPIQ on the C5, one block at a time belongs to the
  engine, and marker words written ahead into the next block show where its part begins.
- The code at the switch must be in IRAM; a miss of the flash cache comes too late. [Ref+M]
- Switching through `0x600` (both blocks) to the other block, 400 half rounds at 16 MSa/s: every switch in time; one
  switch takes 107 cycles, the first 1000. [HW]
- **Tuning is allowed while the ring runs**, with `phy_set_freq` and with the whole sequence of 6.2. On the C5 it hangs
  the chip (C5 §8.9). [HW]
- Only adding up samples in groups of 8, without any filter, costs 6.9 cycles per sample. [HW]

---

## 4. Sample word

**Q in bits `[9:0]`, I in `[19:10]`**, signed; gain index in `[27:20]`. A tone above the LO has a positive frequency.
[HW] `esp-sdr` gives I and Q the other way round. For transmission the order is reversed (10.2).

---

## 5. Native rates and aliasing

| `DUMP_CTRL[16:15]` | Divider | Rate | CPU cycles per sample | Tag |
|---|---|---|---|---|
| 0 | 1 | 80 MSa/s | 2 | [HW] |
| 1 | 2 | 40 MSa/s | 4 | [HW] |
| 2 | 3 | 26.67 MSa/s | 6 | [HW] |
| 3 | 5 | 16 MSa/s | 10 | [HW] |

- **The dividers skip samples and do not filter.** At 40 MSa/s a sender at +25 MHz appeared at −15 MHz with its full
  level. [Ref+M] So the analog filter (section 7.2) has to be narrower than the rate.
- `adctrig` never writes the divider and does not read the argument that selects the rate on the C5. A rate other than
  80 MSa/s needs own register writes. [RE]

---

## 6. Tuning

### 6.1 Range

| Way | LO in MHz | Tag |
|---|---|---|
| direct | 2200 to 2880 | [HW] |
| through the 5/6 divider (6.3) | 1840 to 2400 | [HW] |

Checked every 40 MHz with the harmonics of the crystal: each arrived within 0.1 kHz of its place. 2160, 2920 and, with
the divider, 1800 and 2440 failed. `0x62:12[3:2]` tells whether the PLL is inside its window: 0 inside, 1 below, 2
above. The edges differ from chip to chip: here 2180 to 2912 MHz [HW], on another chip 2140 to 2884 [Ref+M]. Check the
field after tuning.

**A harmonic of the crystal is received at every multiple of 40 MHz**, among them 2400, 2440 and 2480 MHz, about 47 dB
above the noise of a 150 Hz wide bin. [HW]

### 6.2 Functions

- `chip_v7_set_chan(chan_or_mhz, bw)` is the complete channel setup with calibration. It converts MHz into a channel
  number (`mhz2ieee`), so **frequencies off the Wi-Fi grid are lost**. [RE]
- `phy_set_freq(mhz, offset)` sets the PLL directly. It stores the offset as int16 in `phy_param+32` and passes the
  crystal selector `phy_param[81]`. [RE]
- An offset set before does not shift the next `chip_v7_set_chan`. [HW]
- `phy_set_freq` alone is enough for a small step: 0.26 ms, and the receiver goes on. [HW]
- The offset is in kHz; steps of 1 kHz are exact to ≈ 0.1 kHz. [HW] If `phy_param[423]` is not 0, the same function
  divides it by 10 more, so its unit is 100 Hz. [RE] Who sets this byte is [Open].
- PLL step 114 Hz: `f = 3 × 40 MHz × (16 + W / 2^20)`. [RE]

Sequence [HW]: divider off; `chip_v7_set_chan(2412, 0)`; `phy_set_freq(mhz, khz)`; front end (section 2.4); divider if
needed; wait 3 ms.

### 6.3 5/6 divider

Bit 3 of the analog register `0x62:16` (host 1): LO = PLL / 1.2, for receiver and transmitter alike. Set the PLL to 1.2
times the frequency. Use it below 2200 MHz. Change only this bit, switch it off before
`chip_v7_set_chan`, and on after the front end is set up. [HW]

### 6.4 Analog registers

`rom_chip_i2c_readReg(block, host, reg)` at `0x400012b8`, `rom_chip_i2c_writeReg(block, host, reg, value)` at
`0x400012c0`. [IDF] The PHY uses the same bus, so protect the accesses.

| Block | Content |
|---|---|
| `0x62` | PLL: capacitor code in reg 5 and reg 7 bit 2; reg 12 `[3:2]` window: 0 inside, 1 below, 2 above |
| `0x63` | PLL divider word, regs 3–6 |
| `0x67` | analog filters (section 7.2) |

[Ref+M]

---

## 7. Gain and bandwidth

### 7.1 Gain

`force_rx_gain(force, index, 0)` writes only `0x600a702c`: `[31:24]` index, bit 23 force. [RE] Bits `[14:8]` hold the
largest calibrated index; it must be below 80. [Ref]

- **The front-end calls of 2.4 step 4 cancel a forced gain.** Set the gain after them, also after every retune. [HW]
- 0.9 dB per step from index 53 to 79, and about the same from 40 to 52. **Between 52 and 53 the level jumps**, by
  −6 dB at 1850 MHz, 0 at 2050 to 2150 and +6 to +9 at 2250 to 2500 MHz. Two measurements at the same frequency differed
  by up to 5 dB, so no table corrects it. Below 40 the source was too weak. [HW]
- Without a forced gain the AGC uses 78 to 79. [HW]
- The DC offset grows with the gain: 35 at index 60, 96 at 70, 244 at 79 (full scale 512). So 79 leaves only half of
  the range. It is steady within 0.1 s after a change of the gain. [HW]
- A forced gain gets lost now and then, after some thousand transmissions. `zsdr` sets it again before a capture.
  [Ref+M]

### 7.2 Analog filter

Capacitor code in `0x67:4` (I) and `0x67:5` (Q), bits `[5:0]`; keep bits 7:6. Width between the −3 dB points, from the
noise at 2484 MHz [Ref+M]:

| Code | 0 | 4 | 8 | 12 | 16 | 24 | 32 | 40 | 48 | 60 |
|---|---|---|---|---|---|---|---|---|---|---|
| MHz | 54 | 48 | 39 | 33 | 28 | 23 | 20 | 17 | 15 | 12 |

| Rate | Code | Usable, level at its edge | Folds into it |
|---|---|---|---|
| 80 MSa/s | 8 | ± 20 MHz, −2.5 dB | ≤ −24 dB |
| 40 MSa/s | 18 | ± 15 MHz, −3.5 dB | ≤ −27 dB |
| 16 MSa/s | 60 | ± 4 MHz, +1 dB | ≤ −31 dB; 40 dB to the centre |

All [HW]. A wider filter does not help at 80 MSa/s: with code 0 what lies at ± 50 MHz folds in at −17 dB.

- Measured with a tone at 2484 MHz, relative to ± 1 MHz [HW]:

| Offset | 10 MHz | 15 MHz | 20 MHz | 25 MHz | 30 MHz | 35 MHz | 45 MHz |
|---|---|---|---|---|---|---|---|
| code 0 | −1 dB | −4 dB | −3 dB | −3 dB | −5 dB | −5 dB | −11 dB |
| code 8 | −1 dB | −1 dB | −2 dB | −8 dB | −18 dB | −27 dB | −40 dB |
| code 13 | 0 | −1 dB | −9 dB | −21 dB | −31 dB | −40 dB | −51 dB |
| code 18 | 0 | −4 dB | −20 dB | −32 dB | −42 dB | −48 dB | −53 dB |
| code 24 | 0 | −13 dB | −30 dB | −42 dB | −50 dB | −52 dB | −52 dB |

  Code 60 is 16 dB down at 8 MHz and 31 dB at 10 MHz. The channel setup itself leaves a code near 24.

- Leave the bandwidth argument of `chip_v7_set_chan` at 0: the 40 MHz mode ignores the code and is 16 to 21 dB down at
  ± 25 MHz. [Ref+M]
- A channel setup can write the PHY's own values again (`filter_dcap_set` writes regs 4–7 and 12–15 from `phy_param`),
  so set the code after tuning. [RE], [Hyp]

---

## 8. RX DSP

### 8.1 IQ estimator: the first filter stage in hardware

A calibration unit of the PHY that sums the receive samples **at the full 80 MHz in hardware**. The CPU can read the
sums while they grow. The difference of two readings is a boxcar filter with decimation: the first filter stage costs no
computing time. [HW]

| Address | Fields | Tag |
|---|---|---|
| `0x600a0470` | `[27:26]` mode = 1 | [RE], [HW] |
| `0x600a0474` | `[20:19]` source = 2, `[16:2]` count − 1, bit 1 start, bit 0 enable | [RE], [HW] |
| `0x600a0488`, `…048c` | sum of I, sum of Q, signed, × 64; a tone above the LO has a positive frequency | [HW] |
| `0x600a0490` | sum of I² + Q², ÷ 8 | [RE], [Ref+M] |
| `0x600a0494`, `…0498`, `…049c` | sums of I², Q² and I·Q, ÷ 4 | [Ref+M] |
| `0x600a04a0` | bit 16: done | [RE] |

- Start: enable, wait 1 µs, start. [RE]
- **A run ends after 32 768 inputs (410 µs); after that the sums stand still.** Restart it earlier, by writing enable
  (start = 0) and directly after it enable and start. No other order works: without the first write, or with enable
  = 0 in between, all later sums are 0. [HW]
- **A restart directly after a reading loses 17.4 ± 0.1 inputs.** The number is constant, so the first sum can be scaled
  up: at 64 inputs per sum by 64 / 46.6. [HW] Uncorrected, the DC offset and every signal get a gap of 27 % of one sum
  at each restart.
- I and Q are two reads, so they are apart in time. Reading Q, I, Q and averaging Q should remove it.
  [Ref] The remaining skew is not measured. [Open]
- Cost of a loop in plain C with interrupts masked, storing 32-bit I and Q: 80 cycles with Q, I, Q; 64 with one read
  each. One register read costs 6 to 11 cycles. [HW]

| Sum rate | Cycles | One read each | Q, I, Q |
|---|---|---|---|
| 1.25 MSa/s | 128 | in time | in time |
| 2 MSa/s | 80 | in time | in time, nothing left |
| 2.5 MSa/s | 64 | in time, nothing left | too slow |

[HW]

- The sums run on while the dump engine works, so the estimator can also serve as a level meter for an AGC. [Ref+M]
- **A late reading is not a lost sample.** The part missing in one difference is in the next, so the error is a first
  difference, small near the centre of the band. [Hyp]
- **The noise rises towards the LO.** Relative to the noise beyond 125 kHz, at gain index 70 [HW]:

| Offset | 1–3 kHz | 3–10 kHz | 10–31 kHz | 31–62 kHz | 62–125 kHz |
|---|---|---|---|---|---|
| Noise | +19 dB | +15 dB | +10 dB | +6 dB | +3 dB |

Weakest rejection of the boxcar, for signals that fold into the usable band (calculated from sin(x)/x):

| Sum rate | Inputs per sum | CPU cycles | ± 31.25 kHz | ± 62.5 kHz | ± 125 kHz |
|---|---|---|---|---|---|
| 1 MSa/s | 80 | 160 | −29.8 dB | −23.6 dB | −17.1 dB |
| 1.25 MSa/s | 64 | 128 | −31.8 dB | −25.6 dB | −19.2 dB |
| 2 MSa/s | 40 | 80 | −36.0 dB | −29.8 dB | −23.6 dB |
| 2.5 MSa/s | 32 | 64 | −37.9 dB | −31.8 dB | −25.6 dB |

Measured at 1.25 MSa/s with a tone that folds to 91.6 kHz, in brackets the calculated value: −22.9 (−23.4) dB from 1.34
MHz, −24.0 (−29.1) dB from 2.59 MHz, −38.9 (−32.5) dB from 3.84 MHz. [HW] The reason for the difference at 2.59 MHz is
[Open].

### 8.2 Reading the sums without the CPU: REGDMA

REGDMA (PAU, base `0x60093000`) is the unit that saves registers before a deep sleep. It works through a linked list in
SRAM and can copy registers to memory at any time. [IDF], [HW]

| Word of a node | Content |
|---|---|
| 0 | `[9:0]` number of words, `[19:16]` mode: 0 copy, 2 write, 3 wait; bit 31: last node |
| 1 | address of the next node |
| 2 | register |
| 3 | write, wait: value |
| 4 | copy: address in memory; write, wait: mask |

- Start: reset and clock in PCR `0x600960f4`, 1 to `+0x04`, address of the list to `+0x0c`, then to `+0x00` first bit 4
  (register to memory), then bits 4 and 3 (start). [HW]
- **A list whose last node points to the first one, without bit 31, runs forever.** Only the reset ends it. [HW]
- The source of a copy and the target of a write have to be registers. [HW]

| Node | CPU cycles, undisturbed [HW] |
|---|---|
| copy 1 / 2 / 4 / 8 words from `0x600a0488` | 92 / 96 / 124 / 173 |
| copy 1 word from the MCPWM | 108 |
| write to the estimator | 104 |

- **The CPU's own register accesses slow the list down**, up to 115 cycles for a copy of 2 words, so its pace is not
  constant. Memory accesses of the CPU do not, and the list does not slow the CPU down. [HW]
- So every group of 7 readings begins with a copy of the time: timer 0 of the MCPWM, 16 bits at 160 MHz. A group takes
  784 cycles, about 807 with USB beside it. [HW]
- Two write nodes restart the estimator (8.1) every 64 groups. Between the last reading before and the start 115.5
  inputs are lost. [HW]

### 8.3 Streams to the host

The readings are 48 inputs apart, with 104 across the time stamp, and the running sum is taken as linear in between. A
second-order CIC on it is the second difference of its integral, so it needs an interpolation only at its own outputs
and any output period is possible. One to four halfbands follow.

| Rate, kSa/s | Usable | Formats | Period of the CIC, cycles | Halfbands | Worst fold, calculated | CPU load [HW] |
|---|---|---|---|---|---|---|
| 20.833 | 16.7 kHz | ci16, ci8 | 480 | 4 | −44 dB | 62 % |
| 41.667 | 33.3 kHz | ci16, ci8 | 480 | 3 | −46 dB | 62 % |
| 62.5 | 50 kHz | ci16, ci8 | 640 | 2 | −38 dB | 55 % |
| 83.333 | 66.7 kHz | ci16, ci8 | 480 | 2 | −38 dB | 62 % |
| 125 | 100 kHz | ci16, ci8 | 320 | 2 | −38 dB | 73 % |
| 166.667 | 100 kHz | ci16, ci8 | 480 | 1 | −31 dB | 56 % |
| 208.333 | 125 kHz | ci16, ci8 | 384 | 1 | −31 dB | 62 % |
| 250 | 150 kHz | ci8 | 320 | 1 | −31 dB | 64 % |
| 333.333 | 200 kHz | ci8 | 240 | 1 | −31 dB | 74 % |
| 400 | 240 kHz | ci8 | 200 | 1 | −31 dB | 84 % |

- **166.667 kSa/s with two halfbands is too slow in ci16.** The load is 81 % in ci8; in ci16 USB needs the rest, the
  filter falls behind and the ring overruns every 1 to 2 s. Test a rate for several seconds. [HW]
- No sample is missing: 400 kSa/s checked over one minute, the others over 4 s. [HW]
- Droop at the band edge at most 0.8 dB (calculated). Rejection of folding signals 27 dB or better;
  the noise hid more. [HW]
- **USB decides the highest rate, not the filter.** The FIFO holds one packet, so the next one can only be written when
  the CPU looks after the host has fetched the last. Looking costs ≈ 90 cycles, because it reads a register. The
  filter works on 6 groups at a time and looks after every second one: fewer groups cost more CPU, more let USB wait;
  looking after every group overloads the CPU. [HW]
- **The throughput depends on the data**: bit stuffing makes small negative values the slowest. With a look after 3
  groups and constant bytes: 989 kB/s for `00`, 911 for `FF FD`, 871 for `FF`. Test a rate with a weak signal: at
  416.7 kSa/s it loses up to 3 % while a strong one passes. [HW]

---

## 9. USB-Serial/JTAG

The block is the same as on the C5, so the polled access and its rules apply (C5 §9.3). Polled with interrupts masked:
1.08 MB/s to the host if the CPU does nothing else (8.3), 0.8 MB/s to the chip. Receiving costs 28 cycles per byte
when the FIFO is read until the status bit says it is empty. [HW]

### 9.1 UART0 with DMA

UHCI and GDMA, as on the C5 (C5 §9.4). Up to 4 Mbaud streams are free of gaps: 83.333 kSa/s in ci16 and 166.667 kSa/s in
ci8, both ways. **At 6 Mbaud receive streams fail**: 250 kSa/s in ci8 loses about 1 % of the frames in every second run,
and with 125 kSa/s in ci16 the chain of the sampler (8.2) stands still for more than 2 048 cycles several times in
seconds, so the filter has to start again. The IDF allows 5 Mbaud. [HW] Cause of both [Open].

---

## 10. TX

### 10.1 Chain on and off

1. `esp_phy_wifi_tx_tone(1, mhz, backoff)`: tunes to a Wi-Fi channel, switches the chain on and starts a carrier.
   `backoff` in quarter dB. [RE] It rounds to the channel grid: 2437 to 2441 all give channel 6. [Ref+M]
2. Stop only the carrier; the chain stays on. The two outputs need different settings (`0x600a0414[1:0]`, source of the
   DAC):

| Output | Carrier off | DAC source | Tag |
|---|---|---|---|
| playback (10.2) | clear bit 18 in `0x600a0420` and `0x600a0424` | 0 | [HW] |
| DC register (10.3) | `ram_stop_tx_tone(1)`, which clears the same bits | 3 | [HW] |

3. `phy_set_freq(mhz, khz)` for the exact frequency. A second channel setup would switch the chain off again. [Ref]
   After `ram_stop_tx_tone` this leaves the chain on. [HW]
4. Off: `esp_phy_wifi_tx_tone(0, …)`, then the whole receiver setup (2.4, steps 3–5). The receiver then works as
   before. [HW]

- Step 3 moves the PLL over the whole range of the receiver (10.4), whatever channel step 1 has used. [HW]
- Step 1 radiates a carrier until step 2. Use the largest backoff.
- **The backoff has no effect on the samples afterwards**: 84 and 60 give the same level within 1.5 dB. [HW] The output
  stage has a setting of its own (10.2).

### 10.2 Playback engine `0x600a900c`

| Bits | Field | Tag |
|---|---|---|
| 31 | run; no trigger pulse needed | [HW] |
| 19 | loop until run is cleared | [HW] |
| 18 | done, after a single pass | [Ref+M] |
| 15 | 1 = 80 MSa/s, 0 = 40 MSa/s (on the C5 it is bit 17, inverted) | [HW] |
| `[13:0]` | words, up to 16 383, from the start of the block | [Ref+M] |
| `[27:20]` | repeat count on the C5; no effect on the length of a single pass here, keep 0 | [HW] |
| 14, 16, 17 | no effect on the rate, nor have the dividers of 3.1: nothing is slower than 40 MSa/s | [HW] |

- Word: I `[9:0]`, Q `[19:10]`. A tone comes out on the expected side. The carrier is 36 dB down for
  amplitude 100. [HW]
- Needed: clocks as in 3.2 step 1, block 2 given to the engine (owner `[11:8]` = 4), chain on (10.1). Without the clocks
  "done" comes on time, but nothing is radiated. [Ref+M]
- No Espressif code uses this register. [RE]
- **The owner can change between blocks 1 and 2 during playback.** With the same tone in both, switched every 0.1 to 1
  ms at any position, nothing is added to the spectrum down to −43 dBc; with two tones both appear. [HW]

→ capability: tx loop of up to 16 383 samples at 80 or 40 MSa/s.

**Linear up to an amplitude of 300 of 511**, twice as far as the C5. 2447 MHz, vendor's tone at back-off 84, tones at
+1.0 and +1.3 MHz, amplitude of the peak: [HW]

| Amplitude | 25 | 100 | 200 | 300 | 350 | 400 | 500 |
|---|---|---|---|---|---|---|---|
| Gain, relative to 100 | 0 dB | 0 | 0 | −1.4 dB | −2 dB | −2 dB | −4 dB |
| Third order, two tones | −49 dBc | −48 dBc | −48 dBc | −44 dBc | −37 dBc | −32 dBc | −24 dBc |
| Carrier | −25 dBc | −37 dBc | −43 dBc | −46 dBc | −49 dBc | −53 dBc | −59 dBc |

**Output stage**: `rom_pbus_force_test(5, 1, 0x1c0 + pa)`, `pa` 0 to 63, also while it transmits. The chain of 10.1
leaves `pa` 22. Level at 2494 MHz, amplitude 15, within ±1 dB; at 2750 MHz up to 5 dB more: [HW]

| `pa` | 0 | 1 | 2 | 3 | 4 | 6 | 8 | 12 | 14 | 18 | 22 | 26 | 30 | 31 | 35 | 39 | 47 | 55 | 63 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| dB over `pa` 0 | 0 | 6 | 10 | 12 | 14 | 17 | 6 | 19 | 22 | 17 | 25 | 20 | 28 | 28 | 25 | 30 | 32 | 33 | 35 |

At full amplitude `pa` above 22 is not tested. At 2100 MHz more than `pa` 16 brings only 3 dB. [HW]

ESPIQ uses 150 for full scale: the filters of 10.4 can overshoot to 306, which is then still clean.

**Mirror image: −26 dBc, ≈ −48 dBc with the PHY's own correction**, which its calibration leaves switched to other
values. After every channel setup, in `0x600a0450`: [HW]

| Bits | Content | Tag |
|---|---|---|
| `[5:0]` | amplitude, bits `[12:7]` of the 16-bit word at `phy_param + 0xd0` | [RE] |
| `[12:6]` | phase, bits `[6:0]` of the same word | [RE] |
| 13 | 1 = correction on | [RE] |
| 14 | 0; with 1 the two values have no effect | [HW] |

- 2447 MHz [HW]:

| Amplitude | 73 | 18 | 12 | 7 | 3 |
|---|---|---|---|---|---|
| Image, without the correction | −26 dBc | −26 | −26 | −26 | −25 |
| Image, with it | −48 dBc | −39 | −34 | −28 | −19 |
| Carrier, without | −35 dBc | −24 | −18 | −15 | −7 |
| Carrier, with | −41 dBc | −30 | −26 | −22 | −8 |

- The error itself hardly changes from 2300 to 2480 MHz; at 2000 and
  2700 MHz ≈ −35 dBc is left, calculated from it.
- **The correction rounds to whole DAC steps**, so the image gets worse below an amplitude of ≈ 6. Leave it on there
  too: the carrier is the stronger line and gets weaker with it.

**Carrier: no fixed value removes it.** It is a constant offset of 0.7 to 1.5 DAC steps at 2300 to 2700 MHz, but every
start of the chip gives another one, because the PHY calibrates anew: Q between −1.0 and +0.3 in five starts. [HW]

### 10.3 DC register `0x600a0444`

I `[9:0]`, Q `[19:10]`; keep the upper bits. The DAC holds the last value. The CPU writes it at the sample rate.
[HW] Writes from memory are in time up to 2.5 MSa/s (64 cycles each). [HW] `zsdr` streams 125 kSa/s from USB this way.
[Ref+M]

The hold leaves images at multiples of the write rate. Tone at 50 kHz [HW]:

| Write rate | First pair | Second pair |
|---|---|---|
| 1 MSa/s | −26, −27 dBc | −32, −34 dBc |
| 1.25 MSa/s | −28, −29 dBc | −34, −38 dBc |
| 2.5 MSa/s | −34, −38 dBc | not measured |

### 10.4 Stream from the host

Playback at 40 MSa/s with a ring in blocks 1 and 2, handed over in an overlap as on the C5 (C5 §10.9). One word lasts
only 4 CPU cycles. All values [HW].

| Rate, kSa/s | Formats | Words per sample | Interpolation | Load of the interrupt |
|---|---|---|---|---|
| 20.833 | ci16, ci8 | 1920 | two halfbands, ramps of 4 steps | 58 % (ci16) |
| 41.667 | ci16, ci8 | 960 | the same | 53 % (ci16) |
| 62.5 | ci16, ci8 | 640 | the same | 62 % (ci16) |
| 83.333 | ci16, ci8 | 480 | the same | 65 % (ci16) |
| 125 | ci16, ci8 | 320 | the same | 64 % (ci16) |
| 166.667 | ci16, ci8 | 240 | the same | 74 % (ci16) |
| 208.333 | ci16, ci8 | 192 | the same | 85 % (ci16) |
| 250 | ci8 | 160 | one halfband, ramps of 4 steps | 64 % |
| 333.333 | ci8 | 120 | the same | 74 % |
| 400 | ci8 | 100 | the same, steps of 12 and 13 words | 83 % |
| 416.667 | ci8 | 96 | the same | 85 % |

- **Unroll the loops that repeat a word.** A plain loop needs more than the 4 cycles of a word: the interrupt then never
  ends, and USB dies with it.
- **The filter of the C5 is too slow here**: 341 cycles per sample at 96 words, of 384. One halfband with ramps between
  its outputs takes 240, with both rails in one word. Calculated at full scale: nothing above −66 dB in the band;
  images −38 dB for a tone at 0.1 of the rate, −28 dB at 0.3, −23 dB at 0.4.
- **16 bits do not fit into a word with both rails**, so the first halfband takes them one by one. Its output, limited
  to an amplitude of 200, does fit, and the second one with 4 coefficients (19 and −3 of 32) serves both at once.
  Calculated at full scale: nothing above −69 dB in the band; images −44 dB at 0.1 of the rate, −32 dB at 0.4.
- **Overlap at least 768 words.** The interrupt can be 500 words late, because the control task masks interrupts while
  it reads a packet. ESPIQ uses 896, rounded up to whole samples.
- **USB**: 16.6 cycles per byte with the packet's length from its register, 28 when asking before every byte. The port
  then takes 917 kB/s, 852 with nothing but `FF` (8.3); looking only every 1600 cycles costs 7 %.
- **The interrupt has to take every packet**, also the end and the head of a frame, and leave those to the task in a
  small queue. Waiting for the task instead costs 0.1 ms per frame, 5 % at 400 kSa/s. Shorter interrupts do not cure
  that and cost 5 % CPU.
- Weak spot: a stream of nothing but −1 runs at 800 kB/s, not at 833 (416.7 kSa/s in ci8, 208.3 in ci16).
- 98 KB of buffers hold 58 ms at 400 kSa/s.
- Works from 1845 to 2875 MHz, below 2210 MHz with the 5/6 divider (6.3).

### 10.5 TX safety rules

Every radiating path runs under the RTC watchdog (2.5) and has a dead-man stop, as on the C5 (C5 §10.10). The carrier of
10.1 step 1 falls under them too.

---

## 11. What does not work

| Approach | Why not | Tag |
|---|---|---|
| Ring as continuous input for filters on the CPU | at 16 MSa/s 10 cycles per sample, ≈ 11 needed with the filters of the C5 | [Hyp] |
| Rate field of the C5 in `DUMP_MODE`, rate argument of `adctrig` | neither exists on the C6 (3.1, 5) | [RE], [Ref+M] |
| Restarting the estimator with a single write | all later sums are 0 (8.1) | [HW] |
| Q, I, Q reads at 2.5 MSa/s | 80 cycles needed, 64 there (8.1) | [HW] |
| Reading the sums in a timer interrupt at 1.25 MSa/s | 88 of 128 cycles gone; 78.125 kSa/s in ci16 is the limit, noise 3 dB higher than with 8.2 | [HW] |
| Wait nodes as the clock of REGDMA | they look only every 32 to 40 cycles; the jitter gives lines at −42 dB, −30 dB with USB beside it | [HW] |
| Endless run of the estimator | no count and no control bit gives one | [HW] |
| Finer correction of the slower groups in the filter | does not lower the lines 50 dB below the DC offset | [HW] |
| Forcing the gain before the front-end calls | they cancel it (7.1) | [HW] |
| Setting the TX level with the backoff | no effect on the samples (10.1) | [HW] |
| Wi-Fi driver beside a ring over two banks | its image needs one of them (2.1) | [Ref+M] |
| REGDMA as a TX engine: a list of copies from memory to the DC register | one value per 97 cycles, and the pace changes with every register access of the CPU; images only 20 to 25 dB down | [HW], [Hyp] |

---

## 12. Capability summary

| Capability | C6 value | Basis |
|---|---|---|
| RX frequency range | 1840 to 2880 MHz | §6.1 [HW] |
| TX frequency range | 1845 to 2875 MHz | §10.4 [HW] |
| Tuning step | 1 kHz | §6.2 [HW] |
| Retune time | 0.26 ms for a small step; 3 ms to settle after a full setup | §6.2 [HW] |
| Raw sample format | 10-bit signed I/Q, spectrum not mirrored | §4 [HW] |
| RX snapshot | ≤ 16 380 samples at 80/40/26.67/16 MSa/s | §3.2, §5 [HW] |
| RX stream | 20.8 to 208.3 kSa/s in ci16 and ci8, 250, 333.3 and 400 kSa/s in ci8 | §8.3 [HW] |
| RX gain | 0.9 dB per step from index 53 to 79, manual or AGC | §7.1 [HW] |
| RX analog bandwidth | 12 to 54 MHz | §7.2 [Ref+M] |
| TX loop | ≤ 16 383 samples at 80 or 40 MSa/s | §10.2 [HW] |
| TX stream | 20.8 to 208.3 kSa/s in ci16 and ci8, 250, 333.3, 400 and 416.7 kSa/s in ci8 | §10.4 [HW] |
| TX purity | carrier −36 dBc, image ≈ −48 dBc | §10.2 [HW] |
| Duplex | half duplex; both at once not tested | [Open] |
| Host link | USB-Serial/JTAG: 1.08 MB/s to the host, 0.8 MB/s to the chip; UART0 to 4 Mbaud | §9 [HW] |

---

## 13. Development setup and test method

- Flash through the native port. Boot messages are on UART0. [HW]
- **HackRF as source:** CW, amplitude 40…60, TX VGA 0, amplifier off. **As receiver:** 1 MHz beside the LO, so that
  carrier, tone and image fall on different frequencies; LNA 16, VGA 14, 8 MSa/s.
- **The harmonics of the crystal are a test signal** at every multiple of 40 MHz (6.1). They need no transmitter and
  have no frequency error against the chip. Keep other measurements away from them.

---

## 14. Open questions

1. Estimator: skew between I and Q; rejection of the fold at 2.59 MHz. (8.1)
2. Noise near the LO: does a DC calibration or another PHY setting lower it? (8.1)
3. Rotation of the ring as on the C5: is every sample there? (3.3)
4. Absolute level of the transmitter. (10.2)
5. Gain steps below index 40; how often a forced gain gets lost. (7.1)
6. Which watchdog reset stops the transmitter. (2.5)
7. DMA errors caused by the Wi-Fi MAC clock. (2.4, 9.1)
8. Who sets `phy_param[423]`, the unit of the offset. (6.2)
9. Diagnostic bus: selector for IQ, as a way to the PARLIO and the GDMA. (3.1)
10. Full duplex. (12)
