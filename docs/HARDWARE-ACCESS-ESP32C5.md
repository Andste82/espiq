# ESP32-C5: hardware access reference

How the hardware of the ESP32-C5 has to be used, how ESPIQ uses it, and why. This file covers registers, bring-up,
limits and measured performance. It does not cover the host protocol (`PROTOCOL.md`) or how the firmware is built
(`PLAN.md`). Where a fact sets a device capability, it says so in one phrase (→ capability: …).

| Tag | Meaning |
|---|---|
| **[HW]** | Measured on the board described in section 0, with the probe firmware `tools/c5-probe/` or with ESPIQ. |
| **[RE]** | From our own disassembly of Espressif's binary libraries (ESP-IDF v6.1, `components/esp_phy/lib/esp32c5/`). |
| **[Ref]** | Read in a reference repository (section 0.3). Not verified on the board unless a [HW] line says so. |
| **[Hyp]** | Hypothesis or inference that has not been tested. |
| **[Open]** | Not known yet. Listed again in section 14. |

"probe: X" names the probe command that measured a fact. "script: Y" names the host script under
`tools/c5-probe/` (or `tools/c5-probe/scripts/`) that ran or evaluated the test.

---

## 0. Status, board, sources

### 0.1 Status

| Area | State |
|---|---|
| RX snapshot, all six rate codes | verified [HW] |
| Gap-free RX by bank rotation, 20 MSa/s with CIC2 decimation, streamed to the host | verified at sample level [HW] |
| Tuning on 2.4 and 5 GHz, 1 kHz offset steps, RX and TX | verified [HW] |
| TX: looped playback of arbitrary IQ from SRAM (80 MSa/s), 2.4 and 5 GHz | verified [HW] |
| TX: CPU-paced continuous stream from the host (1 MS/s output) | verified [HW] |
| TX: interpolated stream from the host through the playback engine (40 MSa/s output), 2.4 and 5 GHz | verified [HW] |
| Runs of 10 minutes, RX and TX | verified (8.9, 10.9) [HW] |
| BLE packet TX through the PHY test API | does not work (section 11) |
| Simultaneous RX and TX, absolute power | not tested [Open] |

### 0.2 Board

ESP32-C5HR8 rev v1.0, 16 MB flash, 8 MB PSRAM (quad, 40 MHz), 48 MHz crystal. One RISC-V HP core at 240 MHz plus the
LP core. Two USB sockets: native USB-Serial/JTAG (VID `303a`) and a CH343 USB-UART bridge on UART0 (VID `1a86`).
Toolchain: ESP-IDF v6.1, `riscv32-esp-elf-gcc` 15.2.0, esptool 5.7.0. [HW]

Reference instruments: a HackRF One (in WSL2 through usbipd) as signal source or receiver (section 13.3).

### 0.3 Sources

`tools/` holds local proof-of-concept code used for this analysis. It is not part of the repository (`.gitignore`), so
the probe firmware and scripts named in this document are not in a clone.

- **Probe firmware** `tools/c5-probe/main/probe.c` (line protocol over the native USB port), `main/txf.h` (TX frame
  receiver, host-tested in `tests/txf_test.c`), `sdkconfig.defaults`, `main/linker.lf`. Every register sequence in this
  document is in that source.
- **Vendor libraries** (`librftest.a`, `libphy.a`, `libbttestmode.a` of ESP-IDF v6.1), disassembled with
  `riscv32-esp-elf-objdump` → [RE].
- **Reference repositories** (facts read, no code copied) → [Ref]:
  `esp-sdr` (GPL-3.0, RX-only on the C5; C5 TX code in commit `e605684`, `main/c5_main.c`),
  `zsdr` (`github.com/cyber-murmel/zsdr`, GPL-3.0, Zephyr; `lib/zsdr/src/zsdr_priv.h`, `zsdr_replay.c`, `zsdr_paced.c`,
  SVD files in `doc/registers/`, among them `esp32c5.svd`), and `../ESP32SDR` (ESP32-S3, no licence file; facts only).
- `tools/c5-btdump`: a minimal BLE-controller build used only to compare registers (section 11.1).

The probe's stream formats (`STREAM`, `TXF`) are not those of `PROTOCOL.md`.

---

## 1. Chip summary

| Item | Value | Tag |
|---|---|---|
| Radio | Wi-Fi and BLE PHY; receiver and transmitter tune 2.4 and 5 GHz | [HW] |
| Raw RX samples | 10-bit signed I and Q from the PHY dump engine, 80/40/20/10/8/4 MSa/s | [HW] |
| Capture memory | two 128 KiB SRAM banks; the engine writes the upper 64 KiB half of each | [HW] |
| Gap-free RX | bank rotation (owner register ping-pong), CPU harvests the released bank | [HW] |
| Best continuous input rate | **20 MSa/s** (lower rates alias, section 5) | [HW] |
| RX DSP | on the CPU: CIC2 plus halfbands; the BitScrambler takes part of the first stage (8.3) | [HW] |
| Tuning | `phy_set_chanfreq(MHz)` plus an int16 kHz offset in `phy_param+30`, 1 kHz steps, RX and TX | [HW] |
| TX | looped playback of up to 16 383 IQ words at 80 or 40 MSa/s; streams by exchanging the banks at 40 MSa/s; CPU-paced writes to a DC register at ≤ 4 MS/s | [HW] |
| Host link | USB-Serial/JTAG (Full Speed, fixed CDC-ACM): ≈ 0.8 MB/s chip → host, ≈ 0.9 MB/s host → chip | [HW] |
| Modem register base | `0x600a0000`. Offsets inside the block match the ESP32-S31 block at `0x20100000` | [RE] |

---

## 2. Memory map, reservations, boot

### 2.1 Memory map (probe build)

| Region | Address | Size | Use | Tag |
|---|---|---|---|---|
| HP SRAM, bank 0 | `0x40800000..0x4081ffff` | 128 KiB | IRAM code ≈ 61 KB, `.data` ≈ 12 KB, `.bss` ≈ 8 KB, internal heap ≈ 46 KiB (main stack 6 KiB, USB driver buffers 12 KiB, tasks) | [HW] |
| HP SRAM, bank 1 | `0x40820000..0x4083ffff` | 128 KiB | dump/playback buffer; engine writes the upper half `0x40830000..0x4083ffff`; the lower half is not free either (2.2). With owner = 0 it is plain fast SRAM (TX stream ring) | [HW] |
| HP SRAM, bank 2 | `0x40840000..0x4085f4f7` | 125 KiB | dump/playback buffer; engine writes from `0x40850000` | [HW] |
| ROM-reserved | `0x4085f4f8..0x4085ffff` | 2.8 KiB | **ROM data (ROM heap state). Never write.** | [HW] |
| LP SRAM | `0x50000000..0x50003fe7` | 15 KiB | added to the heap by default (`CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP=y`); slow, keep nothing hot there. ESPIQ takes it out of the heap (2.4) | [HW] |
| PSRAM | mapped at `0x42xxxxxx` | 8 MB | general `malloc` heap, `librftest.a` `.bss`, large non-hot buffers | [HW] |
| Flash | `0x42000000..` (cached) | 16 MB | code (probe ≈ 161 KB), constants | [HW] |

### 2.2 Reserved regions and the ROM trap

```c
SOC_RESERVE_MEMORY_REGION(0x40820000, 0x40840000, c5_dump_bank);
SOC_RESERVE_MEMORY_REGION(0x40840000, 0x4085f4f8, c5_dump_bank2);
```

- A reservation up to `0x40860000` aborts the boot ("overlaps with 0x4085f4f8 - 0x40860000"). [HW]
- **Never write to `0x4085f4f8..0x4085ffff`: it holds the ROM's heap state.** The crash comes later, at the next
  `malloc` (load access fault in ROM heap code, then CPU_LOCKUP reset). So an RX ring has at most **15 000 words**, and
  a buffer starting at `0x40850000` at most **15 678 words** (`(0x4085f4f8 − 0x40850000) / 4`). [HW]
- **The lower halves of the banks are usable only while the CPU owns the bank.** Ownership covers the whole bank, not
  the half the engine writes. While the engine owns it, every read by the CPU is wrong; the contents survive the
  engine's turn. So the lower halves suit scratch data within one harvest, not a permanent queue. [HW] ESPIQ puts the
  BitScrambler's output there (8.3).

### 2.3 Build configuration that works

`tools/c5-probe/sdkconfig.defaults`:

| Option | Why | Tag |
|---|---|---|
| `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y` | exposes the RF test API (`esp_phy_rftest_*`, `esp_phy_wifi_tx_tone`, …) | [HW] |
| `CONFIG_SPIRAM=y`, `_MODE_QUAD`, `_SPEED_40M`, `CONFIG_SPIRAM_USE_MALLOC=y` | heap outside the banks | [HW] |
| ESPIQ: `CONFIG_SPIRAM_SPEED_80M=y`, `CONFIG_ESPTOOLPY_FLASHMODE_QIO=y` (flash at 80 MHz) | measured beyond the cache: PSRAM write 69, read 39 cycles per 32-bit word; flash read 40 instead of 66 with DIO; no errors in 48 MiB PSRAM, 24 MiB flash | [HW] |
| `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=0` | **mandatory**: 4 KB or 32 KB abort the boot ("Could not reserve internal/DMA pool") | [HW] |
| `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=0`, `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y` | keep allocations out of the small internal heap | [HW] |
| `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` + `main/linker.lf` | moves `librftest.a` `.bss` to PSRAM (2.4) | [HW] |
| `CONFIG_ESP_MAIN_TASK_STACK_SIZE=6144`, `CONFIG_HEAP_PLACE_FUNCTION_INTO_FLASH=y`, `CONFIG_ESP_TIMER_IN_IRAM=n`, `CONFIG_LOG_IN_IRAM=n` | IRAM/DRAM savings (≈ 1.5 KB IRAM; the remaining 61 KB IRAM are many small PHY, flash, clock and PSRAM functions, the largest 1.3 KB) | [HW] |
| `CONFIG_ESP_INT_WDT=n`, `CONFIG_ESP_TASK_WDT_EN=n` | masked hot loops starve both (2.7) | [HW] |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`, `CONFIG_COMPILER_OPTIMIZATION_PERF=y`, `CONFIG_FREERTOS_HZ=1000` | speed | [HW] |
| `CONFIG_ESP_CONSOLE_UART_DEFAULT=y`, `CONFIG_ESP_CONSOLE_SECONDARY_NONE=y` | console on UART0 (CH343); the native port carries only data | [HW] |
| `CONFIG_ESP_SYSTEM_HW_STACK_GUARD=y` (default) | works with the stacks in HP SRAM (2.4) | [HW] |
| No Wi-Fi stack | the stack would take ≈ 45 KB of bank 0 and pull heap into bank 2 | [HW] |

### 2.4 Keeping internal RAM free

**`.bss` of `librftest.a` goes to PSRAM.** The library holds 44.7 KB of `.bss` (Wi-Fi MAC test buffers: `txbuffer`
23.5 KB, `RX_ampdu_buff0_buf` 16 KB, …) that is never used here. In bank 0 it leaves only 1 KiB of internal heap. [HW]

```
[mapping:rftest_bss]
archive: librftest.a
entries:
    * (extram_bss)
```

In the probe this lowers the use of bank 0 from 127 633 B to 81 575 B. [HW]

**LP SRAM stays out of the heap** (`CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP=n`). Otherwise FreeRTOS puts stacks
there without a warning when HP SRAM is short, and spilled locals on such a stack cost ≈ 200 cycles per loop iteration.
Without it the creation of the task fails visibly. `MALLOC_CAP_INTERNAL` counts LP SRAM (15 944 bytes) as internal. [HW]

**Cold data goes to PSRAM** (`ESPIQ_COLD`). ≈ 1.2 KB of internal RAM are free when the firmware is ready; nothing is
allocated afterwards. [HW]

### 2.5 Boot and bring-up without the Wi-Fi stack

Probe `app_main` (verified order) [HW]:

1. `nvs_flash_init()` (erase and retry on `ESP_ERR_NVS_NO_FREE_PAGES` / `ESP_ERR_NVS_NEW_VERSION_FOUND`).
2. `esp_wifi_power_domain_on()`
3. `esp_phy_rftest_config(1)`
4. `esp_phy_rftest_init()`
5. `esp_phy_test_start_stop(0)`
6. `modem_clock_module_enable(PERIPH_BT_MODULE)`. **Required:** without the BT modem clock every `adctrig` register
   access waits for a bus timeout. It also clocks the BLE baseband registers (`0x600a1xxx`) enough to read them.
7. `prepare_rx(2437, 0)` (section 6.1).
8. `usb_serial_jtag_driver_install()` with RX buffer 8 KiB, TX buffer 4 KiB. Buffers of 32 + 16 KiB hang the boot: the
   ring-buffer code needs internal memory.

ESPIQ adds one step at the end:

8. Switch the Wi-Fi MAC clock off: clear bit 9 (`MODEM_SYSCON_CLK_WIFIMAC_EN`) of `MODEM_SYSCON_CLK_CONF1`
   (`0x600a9c14`).
   Otherwise single DMA accesses fail from `esp_phy_rftest_init()` on: a read returns zero, a write is lost (14…127
   wrong words of 614 400 in a BitScrambler loopback, about 1 of 3 000 bursts of a UART DMA), or a transfer never ends.
   With the clock off there is no error in 14.3 million words. RX, TX and tuning do not need this clock. [HW] Why the
   MAC disturbs the DMA is not known. [Open]

`librftest.a` references an application symbol `cmd_parse`. Provide a stub returning −1. [HW]

### 2.6 Memory rules for hot paths

| Rule | Reason | Tag |
|---|---|---|
| Never touch PSRAM in a hot loop | uncached PSRAM costs ≈ 115–120 cycles per 32-bit write and ≈ 70 per read (256 B write 7 660 cycles, read 4 430; probe: `TXD 2/3`). A PSRAM ring at 1 MS/s pacing never catches up | [HW] |
| Keep stacks and hot state in HP SRAM | LP SRAM stack cost ≈ 200 cycles per iteration (2.4) | [HW] |
| Allocate every buffer before the dump engine starts | `heap_caps_malloc` while the engine runs can crash ("Instruction access fault"); cause [Open] | [HW] |
| Size harvest buffers for a whole ring (15 000 words), not for period × rate | a late harvest can hold up to one ring | [HW] |
| Banks are normal-speed SRAM | reading a released bank costs the same as any SRAM, even while the engine writes the other bank (8.2) | [HW] |

### 2.7 Watchdogs

- Task WDT and interrupt WDT are off: loops that run with interrupts masked starve them. The task WDT's report (`MCAUSE
  0xdeadc0de`) looks like a crash, and printing it blocks the loop further. [HW]
- **The RTC watchdog (RWDT) is the safety net.** It works with interrupts masked and resets the whole chip, which also
  switches a running TX chain off. Probe use: `wdt_hal_init(WDT_RWDT)`, stage 0 = `WDT_STAGE_ACTION_RESET_SYSTEM`,
  ticks = ms × `rtc_clk_slow_freq_get_hz()` / 1000; feed with `wdt_hal_feed` (write-protect off/on around each call).
  A feed costs ≈ 350 cycles. Everything that radiates runs under it. The reset shows as `rst:0x9 (RTC_WDT_HPSYS)`. [HW]
- The uptime counter (`esp_timer`) survives an RWDT reset. Detect resets through the `rst:` line on UART0. [HW]

---

## 3. Dump engine and banks

### 3.1 Registers

The block at `0x600a9000` decodes only 5 address bits: it repeats every `0x20` bytes (`0x600a9028` reads as
`0x600a9008`). Real registers are `+0x00..+0x1c`. [HW]

| Address | Name | Fields | Writable mask | Tag |
|---|---|---|---|---|
| `0x600a9004` | `DUMP_CTRL` | `[16:0]` word count, bit 17 circular (ring), bit 19 trigger pulse (not needed for the ring), bit 18 not writable (reads as a status bit; the S31 disassembly calls the same bit "done" [RE]), bit 22 done (read-only), **bit 31 run** | `0x803bffff` (bit 18 and bit 22 not writable) | [HW]/[RE] |
| `0x600a9008` | `DUMP_MODE` | `[16:0]` **current write index** (read, runs live), `[20:17]` source (3 = TX playback, 4.1/10.4), `[24:21]` rate divider | – | [HW]/[RE] |
| `0x600a900c` | playback control | TX (section 10.4) | `0x8ffbffff` | [HW] |
| `0x600a9010` | unknown | – | `0x8003ffff` | [HW] |
| `0x600a9014` | unknown | – | `0x0000ffff` | [HW] |
| `0x600a9018` | lane select | `adctrig` writes `24 \| 25<<6 \| 26<<12 \| 27<<18 \| 0x1000000` = `0x016da658` | – | [HW]/[RE] |
| `0x600a901c` | unknown | idle `0x02202221` | `0x0fffffff` | [HW] |
| `0x60095004` | `SRAM_OWNER` | which bank half belongs to the engine (3.2) | – | [HW] |

Idle values after RX prepare: `+0x00` 0, `+0x04` 0, `+0x08` `0x007e0000`, `+0x0c..+0x14` 0, `+0x18` `0x016da658`,
`+0x1c` `0x02202221`. **These registers keep their values across a chip reset**, so after a start they can show the
state of the last capture. [HW]

Vendor code touches the block only in `adctrig` (`+0x4`, `+0x8`, `+0x18`) and reads `0x600a9c04`/`0x600a9c18`.
`libphy.a` never touches `+0x4`/`+0x8`; no library touches `+0xc`. `set_dump_mode(m)` clears `0x600a08cc[22:19]` and
sets `0x600a70b8[2:0]` to 0 (to 1 for `m == 0`). [RE]

### 3.2 Owner register `0x60095004`

| Value | Effect | Tag |
|---|---|---|
| `0` | engine writes nothing (banks are plain SRAM) | [HW] |
| `0x00000200` | bank 1, writes from `0x40820000` | [HW] |
| `0x00010200` | bank 1, **upper** half (from `0x40830000`). `adctrig` sets this during a snapshot | [HW] |
| `0x00010400` | bank 2, upper half (from `0x40850000`) | [HW] |
| `0x00010600` | **both** upper halves at once, same write index | [HW] |
| `0x00010000` alone | nothing | [HW] |

Bit 9 = bank 1, bit 10 = bank 2, bit 16 = upper half. `adctrig` resets the owner to 0 at the end; a ring needs our own
write. [HW] Ring use of the lower halves (all 128 KiB per bank) is untested [Open].

### 3.3 Snapshot (`adctrig`)

- Call `adctrig(n − 1, 0, 0, code × 2, 0, 0, 0, 0, 0)` from `librftest.a`; samples land at `0x40830000`, at most
  **16 380** words. Rate codes in 5.1. probe: `SNAP n code`. [HW]
- The first argument is the count − 1, the fourth the rate code × 2. Argument 3 = 1 would start a TX tone
  (`phy_pbus_xpd_dpd_path`, `phy_pbus_force_test`, `phy_start_tx_tone_step`); argument 3 = 2, or argument 2 = 5 or 6,
  fires `trig_tx_frame` in the wait loop (loopback measurement). The calls above use neither branch. [RE]
- Duration = n / rate + 35…180 µs overhead. All six codes deliver 16 380 words without guard errors. [HW]
- `adctrig(255, 0, 0, code × 2, …)` is also the cheap way to set clocks, lanes and the rate divider before starting a
  ring by hand. [HW]
- probe: `OWNSNIFF code` samples the owner register from a 20 µs timer ISR while `adctrig` runs → `0x10200`. [HW]

- **ESPIQ** (`chips/esp32c5/rx.c`) uses snapshots for profiles 2 and 3 (20 and 80 MSa/s). The level is equal within 0.3
  dB between the two rates and between ci16 and ci8, in both bands. 16 380 ci16 samples reach the host in ≈ 90 ms
  including the settings. Wi-Fi bursts can saturate a snapshot at 2440 MHz and gain 76. [HW]

### 3.4 Starting a ring

1. Buffers allocated, bank optionally filled with a sentinel (`0xa5a0055a`) for checking.
2. `adctrig(255, 0, 0, code × 2, …)` once (clocks, lanes, rate).
3. `SRAM_OWNER = 0x10600`, `fence rw,rw`, `DUMP_CTRL = ctrl`, then `DUMP_CTRL = ctrl | 0x80000000`. No trigger pulse is
   needed. Standard `ctrl = 0x20000 | 15000` = **`0x23a98`** (circular, 15 000 words).
4. The write index `DUMP_MODE[16:0]` advances in bursts of 8 words (at 80 MSa/s: +8 per ≈ 100 ns poll) and wraps at
   the ring length.
5. Stop: `DUMP_CTRL = 0`, restore the owner. [HW]

probe: `RING ctrl owner setup polls rate skip`, script: `ring2.py`.

### 3.5 Bank behaviour

- With `0x10600` the engine writes **the same index into both banks** (15 000 words each). It never switches by itself.
  [HW]
- The bank the CPU does **not** share with the engine is readable during the run. The bank the engine owns returns
  garbage to the CPU (old data or a repeating 4-word pattern). [HW]
- **Rotation:** switching `0x10600 → 0x10400` mid-run freezes bank 1 at the switch index. It is readable at once. Bank 2
  continues, and the index runs on without a jump. `0x10600 → 0x10200` behaves the same way with the banks swapped.
  probe: `ROT ctrl ownerA ownerB spin`, script: `rot.py` (e.g. `python rot.py "0x23a98 0x10600 0x10400 50"`). [HW]

### 3.6 Gap-free harvest procedure

Ring L = 15 000 words, owner `0x10600`, harvest period P (e.g. 600 µs at 20 MSa/s = 12 000 words, 144 000 cycles).
Per harvest h (probe `LOOP` / `STREAM`) [HW]:

1. Wait for `t0 + (h+1)·P` on the cycle counter. If more than P/8 late, flag the harvest as late.
2. Read `ia = DUMP_MODE & 0x1ffff`, then release one bank: `0x10400` (keep bank 2 recording, read bank 1) on even h,
   `0x10200` on odd h; `fence rw,rw`.
3. `end = (ia − 8) mod L` (8 words of margin for the write burst). New words: `prev_end … end` (cyclic).
4. Cross-check: words expected from elapsed cycles × rate. If they exceed the count by about a ring length or more, more
   than one ring pass has elapsed and samples are lost (flag 2, "kflag").
5. Process the words from the released bank (`0x40830000` or `0x40850000`, same index in both).
6. Return the bank: `SRAM_OWNER = 0x10600`.

Gap-free if processing plus bookkeeping stays below one ring pass (750 µs at 20 MSa/s). Ring pass time: 187.5 µs at
80 MSa/s, 375 µs at 40, 750 µs at 20, 1.5 ms at 10, 3.75 ms at 4 MSa/s.

### 3.7 Verification

| Test | Result | Tag |
|---|---|---|
| Counting (`LOOP`, 4/8/10 MSa/s, 40–60 harvests) | 479 993…479 994 of 480 000 words; derived rates exactly 4.0000/8.0000/10.0000 MSa/s; never more than one ring pass between harvests | [HW] |
| Phase at boundaries, 4 and 8 MSa/s (HackRF CW at −1000.4 kHz, gain 76) | boundary − control = 0.01 sample (4 MSa/s, 59 × 3 boundaries), 0.04 sample (8 MSa/s); max single deviation 0.08 / 0.30 rad against 1.57 / 0.79 rad per sample | [HW] |
| **Raw boundary test at 20 MSa/s under CIC2 load** (`LOOP 2 60 600 64 4`, CW at −2.0 MHz, HackRF amplitude 127) | **no raw sample lost or doubled at any of 177 hand-offs**; max deviation 0.40 rad against 0.63 rad for one sample; mean difference −0.05…+0.04 sample. script: `hrf20.py boundary` | [HW] |

→ capability: gap-free RX input up to 20 MSa/s.

---

## 4. Sample word, mirroring, gain and status bits

### 4.1 Word layout

| Bits | Content | Tag |
|---|---|---|
| `[9:0]` | I, 10-bit two's complement | [HW] |
| `[19:10]` | Q, 10-bit two's complement | [HW] |
| `[27:20]` | gain index at the time of the sample (8 bit) | [HW] |
| `[31:28]` | slow PHY status bits: mostly 2, in long runs 11, rarely 0, 1, 4, 5, 7, 8, 9. No relation to amplitude, nor (with fixed gain) to the gain index. **Mask them off.** Meaning [Open] | [HW] |

The same I/Q layout is used for TX playback and the paced DC register (section 10).

### 4.2 Spectrum mirroring

- **RX is mirrored:** with I = `[9:0]`, Q = `[19:10]`, RF above the LO appears at negative baseband frequency
  (baseband = LO − RF).  **Negate Q (or conjugate) to get the true spectrum.** `esp-sdr`
  documents the same `(I, −Q)` [Ref]. [HW]
- **TX is not mirrored:** a positive rotation (I = cos, Q = sin) radiates above the carrier (section 10.4). [HW]

### 4.3 DC

Snapshots and streams carry an uncorrected DC offset (stream mean ≈ 1500 in the int16 = raw × 32 scale at default gain,
≈ 47 raw LSB). Remove the mean of I and Q before an FFT, or the spike at 0 Hz dominates. The HackRF evaluations exclude
±3 kHz around DC (`hrf20.py`, `avoid_dc`). [HW]

---

## 5. Native rates and aliasing

### 5.1 Rate codes

| Code | 0 | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|---|
| MSa/s | 80 | 40 | 20 | 10 | 8 | 4 |
| CPU cycles per word at 240 MHz | 3 | 6 | 12 | 24 | 30 | 60 |

The code goes to `adctrig` as `code × 2`. [HW]

### 5.2 The hardware dividers do not filter

Test: CW carrier at k × fs_in + 20 kHz. If the divider only skips samples, the carrier folds to +20 kHz at full level.
Amplitude 20, gain 76, 5500 MHz. script: `hrf20.py fold`, `fold20`, `fold10`. [HW]

| Setting | Carrier offset | Strongest output line | Result |
|---|---|---|---|
| 4 MSa/s, CIC2 dr 32 | +0.02 MHz (ref) | 39.0 dB over median | – |
| | +2.02 MHz (fs/2) | 19.8 dB (receiver spur) | not folded to the centre; lands at −1.98 MHz, removed by the CIC2 |
| | **+4.02 / −3.98 / +8.02 MHz** | **40.2 / 39.9 / 39.2 dB** | **folds at full level** |
| 8 MSa/s, dr 64 | +0.02 MHz (ref) | 39.1 dB | – |
| | **+8.02 / −7.98 MHz** | **40.6 / 37.3 dB** | **folds at full level** |
| 10 MSa/s, dr 128 | **+10.02 / −9.98 MHz** | **−4.4 / −3.9 dB** relative to in-band | **folds; analog filter gives only ≈ 4 dB at 10 MHz** |
| | +12.02 MHz | −28.5 dB | lands at 2.02 MHz, CIC2 removes it |
| | +20.02 / −19.98 / +30.02 MHz | −29 dB | floor |
| 20 MSa/s, dr 256 | +4.02 / +8.02 / +10.02 MHz | ≤ 22 dB (spurs) | no folding |
| | +20.02 / −19.98 / +40.02 MHz | −29…−31 dB at +20 kHz | no folding (measurement floor ≈ 30 dB) |

Conclusions:

1. At 4, 8 and 10 MSa/s the hardware takes every n-th sample without filtering. Everything the analog filter passes
   folds into the band at multiples of fs_in. [HW]
2. Analog filter (default setting, mode 0): ≈ 4 dB attenuation at ±10 MHz, ≥ 29 dB at ±20 MHz (measurement floor)
   [HW]. The filter is adjustable down to ≈ 11 MHz according to `esp-sdr` [Ref], untested here (section 7.2).
3. The 20 MSa/s setting skips samples as well (section 7.2). The analog filter attenuates enough at 20 MHz. [HW]
4. **Use 20 MSa/s as the input rate for any continuous receiver.** At 20 MSa/s the CPU CIC2 removes the ±10 MHz
   region and the analog filter removes ±20 MHz. Lower rates are fine for snapshots only, and the alias problem must
   be flagged there. → capability: rx continuous input 20 MSa/s; snapshot rates 80…4 MSa/s (unfiltered decimation
   below 20). [HW]

For interferers just outside the band (8.8) the input rate makes no difference; at multiples of the hardware rate it
decides.

---

### 5.3 The same tests in the 2.4 GHz band (2440 MHz)

`scripts/hrf20.py --mhz 2440 cal off fold fold20 alias`, same set-up as 5.2 (HackRF CW, amplitude 20, gain 76),
calibration offset +12.8 kHz. The reference carrier was 57–64 dB above the median (5 GHz: 39–48 dB), so the
measurement floor is lower, about −45…−55 dB. All carriers stayed inside 2420–2480 MHz. [HW]

| Profile | Carrier offset | Level at the folded position, vs in-band carrier |
|---|---|---|
| 4 MSa/s, `dr` 32 | +4.02 / −3.98 / +8.02 MHz | **−0.4 / −0.7 / −0.7 dB (folds)** |
| | +2.02 MHz (fs/2) | −44.5 dB (folds to −1.98 MHz, CIC2 removes it) |
| 8 MSa/s, `dr` 64 | +8.02 / −7.98 MHz | **−0.6 / −1.3 dB (folds)** |
| | +4.02 MHz (fs/2) | −43.9 dB |
| 20 MSa/s, `dr` 256 | +4.02 / +8.02 / +10.02 MHz | −49.0 / −55.3 / −51.5 dB (floor) |
| | +20.02 / −19.98 MHz | **−41.6 / −42.5 dB** (a weak folded line is visible: the analog filter's attenuation at ±20 MHz) |
| | −39.98 MHz | −50.6 dB (floor) |

Near-band interferers (CIC2 alone, `alias` part): 4 MSa/s `dr` 32: +80 kHz folds at −13.1 dB, ≥ 120 kHz ≤ −28 dB;
20 MSa/s `dr` 256: +50 kHz folds at −12.5 dB, +120 kHz −26.0 dB, +200 kHz −34.3 dB, ≥ 400 kHz ≤ −36 dB;
20 MSa/s `dr` 128 (ci8): +80 kHz −7.4 dB (band edge), +120 kHz −21.9 dB, +200 kHz −28.0 dB, ≥ 400 kHz ≤ −29 dB.

Conclusions [HW]:

1. The 2.4 GHz band behaves like the 5 GHz band: 4 and 8 MSa/s fold signals at k × fs in at full level; 20 MSa/s with
   the CIC2 is clean. With the better floor here, the alias rejection of 20 MSa/s from ±20 MHz is **≈ 42 dB**
   (analog filter), from everything else tested ≥ 49 dB.
2. The CIC2's near-band weakness is the same in both bands (−7…−13 dB at 1.3–2 × the band edge), so the halfband
   option (section 8) matters equally in both; the halfband chains are fold-tested in both bands in section 8.8.
3. A line at the calibration position (−12.8 kHz, 24–31 dB over the median) is present even with the HackRF idle,
   probably its own LO leakage. It sets part of the floor in the table above. [Hyp]

## 6. Tuning

### 6.1 Channel setting

`prepare_rx(mhz, mode)` in the probe (verified sequence) [HW]:

```c
phy_set_chanfreq(mhz, mode);   /* mode 0 */
phy_stop_tx_tone(1);
phy_pbus_workmode();
phy_pbus_xpd_tx_off();
phy_pbus_xpd_rx_on(1);
phy_set_rxclk_en(1);
```

- `phy_set_chanfreq` takes MHz and retunes on 2.4 and 5 GHz. Tested RX frequencies: 2437, 2440, 5240, 5500 MHz. The full
  lock range is [Open]. [HW]
- Retune time on the chip: ≈ 0.7–1.1 ms per `prepare_rx`, the first call 1.3 ms, 0.9 ms after TX playback. [HW]
- After any TX command, run `prepare_rx` again before receiving. [HW]
- `phy_pbus_workmode` calls `phy_pbus_force_mode(0)`. `phy_pbus_xpd_tx_off` uses PBUS blocks 9, 10 and 7 and checks
  `phy_param + 0x2a`. [RE]

### 6.2 kHz offset: `phy_param+30`

Disassembly (`libphy.a`) [RE]:

- `phy_chip_set_chan(chan, mode)`, called from `phy_set_chanfreq`, reads `int16 phy_param[+30]` and passes it as the
  offset down `phy_set_channel_rfpll_freq_new` → `phy_set_rf_freq_offset(mode, freq, offset)` → `phy_set_rfpll_freq` →
  `phy_rfpll_set_freq(freq, mode, offset, buf)`.
- Frequency word = `(MHz << 18) + (offset << 18) / 1000`, so the **offset is in kHz**. `phy_write_rfpll_sdm(buf)` then
  writes 4 bytes of the sigma-delta divider over internal I²C: block `0x63` (99), host 1, registers 2–5.
- `phy_set_freq(chan, offset)` stores `offset` in `phy_param+30` and calls `phy_chip_set_chan(chan, phy_param[291])`.
  `phy_chip_set_chan_offset(x)` stores `(x + 2) & ~3` (rounded to 4 kHz) plus `phy_param[146] × 8` if `phy_param[145]`
  is set (probably a crystal correction [Hyp]). `phy_correct_rfpll_offset` is an empty stub.

**Use:** write the int16 directly, then retune: [HW]

```c
extern uint8_t phy_param[];
*(volatile int16_t *)(phy_param + 30) = off_khz;   /* stays set for all later retunes, RX and TX */
prepare_rx(mhz, 0);
```

probe: `PLLOFF mhz off_khz [mode]` (probe limit ±20 000 kHz; field range ±32 767 kHz). Read-back:
`phy_chip_i2c_readReg(0x63, 1, 2..5) & 0xff`.

SDM bytes measured without RF [HW]:

| Offset (kHz) | 5500 MHz | 2440 MHz |
|---|---|---|
| 0 | `01631c71` | `01620000` |
| +1 | `01631c79` | `01620010` |
| +2 | `01631c80` | `01620020` |
| +4 | `01631c8e` | `01620041` |
| +10 | `01631cba` | `016200a3` |
| +100 | `01631f49` | `01620666` |
| +1000 | `016338e3` | `01624000` |
| −1000 | `01630000` | `0161c000` |

Linear: 1 MHz = 7 282 steps at 5500 MHz (≈ 137 Hz per step) and 16 384 steps at 2440 MHz (≈ 61 Hz per step). Negative
offsets and the carry into the integer part are correct (one step of rounding at 5500/−1000). Sub-kHz tuning would need
our own SDM values [Open].

**HackRF verification** (CW fixed, C5 LO moved; RX stream 78 kSa/s, ±39 kHz; mirrored baseband, so the line moves by
+offset). script: `hrf20.py cal pll`, `hrf20.py --mhz 2440 cal pll`, `scripts/txoff.py`. [HW]

| Path | Offsets tested | Accuracy |
|---|---|---|
| RX 5500 MHz | 0, ±1, +3, ±10 kHz; ±1000 kHz (HackRF moved along) | ±80 Hz (crystal drift during the run: 238 Hz between start and end at offset 0) |
| RX 2440 MHz | 0, ±1, +3, ±10 kHz; ±1000 kHz | −83…+56 Hz |
| TX 2437 MHz, IQ playback (`PLAY2 6 200 1500 0x10600 0 8192 64 1 15 50`) | 0, +100, +1000 kHz | −7 / +32 Hz; LO leakage moves along |
| TX 5240 MHz, IQ playback (`PLAY2 5240 …`) | 0, ±100, +1000 kHz | ±0.3 kHz after linear drift correction (2.66 kHz drift over 20 s) |
| TX 2437 MHz, PHY test tone (`TXTONE 6 200 1500`) | ±10, ±100, +1000 kHz | up to 2.6 kHz error, caused by the test tone itself (its position varies from call to call), not by the PLL |

→ capability: tuning step 1 kHz on RX and TX, both bands; a channel is selected by tuning the LO to its centre (no DDC
needed); retune ≈ 1 ms. Validity of DC/gain calibration at large offsets is [Open] (the calibration runs on whole MHz).

### 6.3 Crystal offset, drift, receiver spurs

| Item | Value | Tag |
|---|---|---|
| Combined offset C5 vs HackRF | ≈ −5…−7 ppm (−40 kHz at 5500 MHz RX; −14.8 kHz at 2437 MHz TX; −28.7 kHz at 5240 MHz TX) | [HW] |
| Overnight drift | ≈ 2.4 ppm (13 kHz at 5500 MHz) | [HW] |
| Short-term drift | 0.5 ppm in 20 s at 5240 MHz (2.66 kHz); 238 Hz at 5500 MHz over one run | [HW] |
| Fixed receiver spurs | 5240 MHz: ±167 (−166.8) and ±335 kHz; 5500 MHz: −1333 kHz; decimated streams: ±16 kHz about 20 dB over noise. All belong to the receiver | [HW] |

Narrowband use needs a running frequency correction against a reference. Calibrate against a reference carrier before
each precise measurement. [HW]

---

## 7. Gain, bandwidth, levels

### 7.1 Gain register and AGC

| Item | Value | Tag |
|---|---|---|
| Register | `0x600a702c`; boot value `0x324051e0`, bits `[14:8]` = 81 (reported as the highest calibrated index). The AGC also uses 82 and 83; whether indices above `[14:8]` are calibrated is [Open] | [HW] |
| Force | `phy_force_rx_gain(1, idx)` sets `[31:24]` = idx and bit 23 = force; the index is then constant in all sample words (tested 70, 76). `phy_force_rx_gain(0, 82)` re-enables the AGC. probe: `GAIN f idx` | [HW]/[RE] |
| AGC behaviour | the index changes mid-burst on strong signals; data are **not** normalised to the gain | [HW] |
| Step | ≈ 1 dB per index (noise per component: idx 79 → 71 LSB, 80 → 80, 82 → 102, 83 → 115) | [HW] |
| Typical values | 2.4 GHz with Wi-Fi traffic: AGC down to 75 at 2437 MHz; 5 GHz quiet: at the stop (82) | [HW] |
| During a TX tone | register reads `0x004052e0` (index 0, bit 23 clear) | [HW] |

A stream must either fix the gain or carry the gain index (bits `[27:20]`) with the data. Measurement streams run with
fixed gain. → capability: rx gain index, ≈ 1 dB steps, manual or AGC.

### 7.2 Bandwidth

Analog channel filter: adjustable according to the reference [Ref]: two PHY channel modes (`phy_set_chanfreq(mhz,
mode)`: mode 0 ≈ 11–23 MHz, mode 1 ≈ 24–48 MHz; changing the mode needs a full RX preparation) and a 6-bit capacitor
code in analog I²C block `0x67`, host 1, registers 6 and 7 bits `[5:0]` (both written alike). Not verified on the board:
ESPIQ uses mode 0 with the PHY's default code. With that default the filter dampens ±10 MHz by ≈ 4 dB and ±20 MHz by ≥
29 dB (section 5.2). The curve of the default setting, measured with 80 MSa/s snapshots, so without folding (worst value
of both signs and of 2440 and 5500 MHz): [HW]

| Offset (MHz) | ±4 | ±6 | ±8 | ±10 | ±12 | ±14 | ±16 | ±18 | ±20 | ≥ ±24 |
|---|---|---|---|---|---|---|---|---|---|---|
| Attenuation (dB) | ≤ 0.5 | ≤ 0.9 | ≤ 1.3 | 4.2 | 10.4 | 18.0 | 25.1 | 33.1 | 41.2 | ≥ 59 |

At 20 MSa/s the carrier folds with exactly this attenuation (±12 MHz: −11.6 dB), so the 20 MSa/s setting skips samples
like the lower rates; only the analog filter protects it.

Whether a narrower setting makes 10 MSa/s (or lower) clean enough for continuous profiles is [Open]. The usable
output bandwidth is set by the CPU decimation (section 8).

### 7.3 Levels and linearity (4 MSa/s, CW at −30.4 kHz, 5500 MHz)

| Level | Raw amplitude | Decimated (counts / as raw) | Gain |
|---|---|---|---|
| L0 (weak) | 10.5 LSB | 313 / 11.9 LSB | 82 |
| L1 (+20 dB) | 124.9 LSB | 3154 / 120.2 LSB | 82, briefly 79/80/83 |

Raw and decimated agree (counts = raw × 32 × CIC2 droop 0.82 at 30 kHz). Step: 21.5 dB raw, 20.1 dB decimated. No
clipping at 125 LSB (min/max −406/317). Carrier-to-noise in 125 kHz at L1: 15.1 dB. Other lines ≥ 27 dB below the
carrier. Sensitivity and absolute input level are not calibrated [Open]. [HW]

### 7.4 Output quantisation

8-bit output after the CIC2 (counts = raw × 32, int8 = counts >> shift, rounded and saturated). Loss of
carrier-to-noise against int16: [HW]

| Shift | L0 | L1 |
|---|---|---|
| 6 | 0.0 dB (0.02 % clipped) | −0.1 dB (0.11 % clipped) |
| **7** (±512 raw → ±128) | **0.1 dB** | **0.0 dB** |
| 8 | 0.4 dB | 0.1 dB |
| 9 | 1.4 dB | 0.5 dB |
| 10 | 4.8 dB | 1.8 dB |

→ capability: int8 output loses ≤ 0.1 dB at shift 7. [HW]

---

## 8. RX DSP on the CPU

### 8.1 Budget

At 240 MHz the budget for read plus filter is 240 / fs_in cycles per word: 12 at 20 MSa/s, 6 at 40, 3 at 80 (table
5.1). Measured below are the read cost, the kernels and the full loop.

### 8.2 Read cost

probe: `RDBENCH n rate` (n = 2048, interrupts masked, best of 3, from internal heap, idle bank 1/2, PSRAM (8 KiB fits
the cache), bank 1 released while the engine writes bank 2 at 80 MSa/s, and bank 1 owned). [HW]

| Loop shape | Cycles per word |
|---|---|
| `volatile`, ring-wrap check per word (like `LOOP`) | 8.0 |
| `volatile`, linear | 4.0 |
| 8× unrolled, 8 × `lw` in asm, `memcpy` | 2.3–2.6 |

Identical for all memories, and identical from flash cache and IRAM. The banks are normal SRAM, also while the engine
runs.

Do not copy raw words to PSRAM in the harvest loop: ≈ 115 cycles per word are ten times the budget. [HW]

### 8.3 First stage: pairs and CIC2

Code: `espiq_dsp/src/cic2.c` (generic), `chips/esp32c5/pack.c` and `pack.bsasm` (BitScrambler). The core is `rv32imac`
without Zba/Zbb, SIMD or hardware loops, so the work per word has to shrink, not the instructions.

**Both rails in one register.** `u = (v & 0xfffff) ^ 0x80200` masks the gain bits and turns I and Q into offset binary
(I + 512, Q + 512) in one step. One addition then serves both. Integrator pair 1 runs on the whole `u` (P = I + 1024·Q,
modulo 2³²), pair 2 on `u & 0x3ff` (I only). The comb recovers `I = xi − 524288`, `Q = ((xp − xi) >> 10) − 524288`. That
is exact because the outputs are below 2²⁰, so P never wraps. The state persists, so blocks of any size work.

**Pairs.** Neighbouring words are added first (a boxcar of 2), then a CIC2 with R = 16 pairs (R = 12 for profile 6)
follows. That halves the work of the CIC2. Cycles per raw word, output bit-exact with the model: [HW]

| Input | Pairs, then CIC2 | One CIC2 with R = 32 |
|---|---|---|
| raw words, the CPU adds the pairs | 7.62 | 8.61 |
| pairs from the BitScrambler, 16 bits per rail in one word | 3.73 (R = 12: 3.70) | – |

The boxcar rejects less than a CIC2 near ±10 MHz: 46.2 instead of 51.1 dB for ±31 kHz, 42.5 instead of 43.2 dB for
±48 kHz (calculated). The weakest fold of every profile lies elsewhere, so this costs nothing.

**The BitScrambler adds the pairs** in a GDMA loopback, with its two counters: 4 instructions per pair, all 10 bits
kept, **12.1 cycles per raw word**, also while the CPU reads the same bank. [HW]

- 20 MSa/s leaves 12 cycles per word. So it takes 3/4 of each harvest, and the CPU filters the first quarter raw
  meanwhile. The result goes to the lower half of the bank being read (2.2).
- Interrupts are masked, so the CPU polls the owner bits of the receive descriptors, 256 pairs each.
- The program has no instruction left for a jump: after instruction 7 it goes on with 0 (not documented). [HW]
- The first word it writes is junk.
- I has to come without sign extension, else its borrows run into Q when the CPU adds whole words.
- The limit is the AHB (40 MHz, 6 CPU cycles per clock), not the program. Use bursts of 64 bytes: packing single words
  takes 13.8 cycles with them, 15.2 with 32 and 18.2 with 16 bytes. [HW]
- The address of its lookup table is taken from output bits 16 upwards (TRM), not from the highest ones as the IDF text
  says.

### 8.4 Second stage and scaling

- R > 32: a second CIC2 with R2 = dr / 32 at the low rate. Together exactly one CIC2 with R = dr (noble identity).
- int16 output = raw × 32: shift by `2·log2(dr) − 5` (`>> 11` at dr 256). Full scale ±512 raw = ±16 384.
- int8 = int16 >> shift (default 7), rounded (`+ (1 << (shift−1))`) and saturated to −128…127. [HW]

### 8.5 Halfband stages and chains

The last decimations by 2 use halfband filters: the CIC2 alone lets signals from 1.3–2 × the band edge fold in at
−8…−12 dB (8.7). Q14 coefficients from scipy `remez`, centre tap 0.5 (`× 8192`), round `+ 8192`, `>> 14`; only
odd-offset side taps are stored. Ripple and stop band are those of the quantised coefficients (calculation).

| Filter | Taps | Pass / stop (of its input rate) | Ripple | Stop band | Q14 side taps |
|---|---|---|---|---|---|
| `hbw7` | 7 | 0.1 / 0.4 | 0.073 dB | 47.4 dB | `4755, −694` |
| `hbf23` | 23 | 0.2 / 0.3 | 0.097 dB | 45.0 dB | `5161, −1580, 796, −431, 223, −118` |

Longer filters (11, 27 and 31 taps, stop band up to 68 dB) change nothing in the usable band: there the analog filter at
±20 MHz sets the limit (8.8). Plain rounding is used (DC gain off by < 0.05 dB); forcing the exact DC sum costs ≈ 5 dB
of stop band.

| Profile | Chain from 20 MSa/s | Output | Usable band | Why this band |
|---|---|---|---|---|
| 0 | pairs → CIC2 16 → CIC2 2 → `hbw7` → `hbf23` | 78.125 kSa/s ci16, ci8 | 62.5 kHz | pass band of `hbf23` |
| 1, 4 | pairs → CIC2 16 → CIC2 2 → `hbf23` | 156.25 kSa/s ci8 (1), ci16 (4) | 96 kHz | the CIC2 with a total R = 64 folds into ±48 kHz at ≤ −30.2 dB |
| 5 | pairs → CIC2 16 → `hbf23` | 312.5 kSa/s ci8 | 187.5 kHz | 30 dB |
| 6 | pairs → CIC2 12 → `hbf23` | 416.667 kSa/s ci8 | 250 kHz | 30 dB |

A halfband directly at 625 kSa/s costs more than a CIC2 there (1.97 instead of 1.52 cycles per input word for the
chain), so profiles 0, 1 and 4 have the CIC2 with R = 2 in between. All chains are bit-exact with the integer model on
the host. [HW]

### 8.6 USB during a stream and the output queue

**Interrupts are masked and the FIFO is polled** (9.3). With the driver ≈ 15 000 cycles per harvest go to its copy and
its interrupts, with single bursts of up to 50 000 cycles; then the filter misses its deadlines. Polling costs none of
that. Chip, PHY and USB-Serial/JTAG run for 10 minutes and more with masked interrupts. [HW]

**The FIFO is served between filter blocks of 768 words.** It takes one packet of 64 bytes per call and reports room
only when the host has fetched all of it, so the distance of the calls limits the data rate. With profile 5 in ci16
(1.25 MB/s offered, more than USB carries): [HW]

| Words per block | Payload at the host |
|---|---|
| 1536 | 757 kB/s |
| 1024 | 798 kB/s |
| 768 | 826 kB/s |
| 512 | 845 kB/s |

Profile 6 needs 0.83 MB/s. It is served every 384 words and between the filter stages as well
(`espiq_rx_chain_cfg_t.idle`); with one call per 768 words 4.6 % of its samples are lost. These calls cost ≈ 7 % load,
so only profiles above 0.7 MB/s use them. [HW]

**The queue links buffers, it does not copy** (`espiq_transport/src/frame_out.c`). The filter writes into BLOC buffers
of the frame size in use, and the queue hands exactly these to the FIFO. There are two kinds: [HW]

- **16 KiB in internal RAM**, used first. Traffic to PSRAM slows the filter's reads from the banks, so hot buffers stay
  internal. They cover ≈ 50 ms in profile 0; a host (usbip, WSL) can pause for longer.
- **256 KiB in PSRAM**, used only while the internal ones are taken. PSRAM has to run at 80 MHz. Pauses of 300 ms cost
  no sample in profiles 0, 4 and 5.

After a pause the backlog can only shrink with what USB carries beyond the stream. Profile 6 uses 0.83 of ≈ 0.85 MB/s,
so its backlog shrinks slowly, and several pauses of the host in a row can fill the queue: samples are lost then. It is
marked experimental for that reason.

### 8.7 Signal quality of the decimated stream (HackRF CW, gain 76, 5500 MHz)

script: `hrf20.py inband`, `alias`. [HW]

- **In band** (CW at +20 kHz): line at +19.6 kHz, 36–40 dB over median in all settings. The phase is continuous across
  packets.
- **Out of band** (strongest output line relative to the in-band carrier):

| Carrier | 4 MSa/s, dr 32 (±62.5 kHz) | 20 MSa/s, dr 256 (±39 kHz) | 20 MSa/s, dr 128 int8 (±78 kHz) |
|---|---|---|---|
| +50 kHz | −3.7 dB (in band) | **−11.5 dB, folded to −29 kHz** | −2.4 dB (in band) |
| +80 kHz | **−12.4 dB, folded to −46 kHz** | floor | −7.6 dB, folded to −77 kHz |
| +120 kHz | floor | floor | **−21.6 dB, folded to −37 kHz** |
| +200 kHz … +6.4 MHz | floor | floor | floor |

"Floor" = no line above the receiver's fixed spurs at ≈ −27 dB (measurement limit). The weak spot of CIC2-only output is
1.3–2 × the band edge (−8…−12 dB). The halfband chains (8.5) remove it.

### 8.8 Alias rejection with and without halfbands

`scripts/hrf20.py --mhz <f> cal firalias`: 20 MSa/s → 78.125 kSa/s ci16, first stage one CIC2 with R = 32, carrier
stepped from +20 kHz (reference, in band) outward. Measured is the line power **at the position the carrier must fold
to** (±400 Hz), relative to the reference. "≤ x (floor)" = no line there (< 12 dB over the median); x is then the noise
in the window. Variant 2 is the chain of profile 0. The pass band of the halfband chains is ±31.25 kHz, their stop band
starts at ±46.9 kHz (output Nyquist ±39.06 kHz). [HW]

2440 MHz (reference 50–65 dB over the median):

| Carrier → folds to | CIC2 | HB variant 1 (11 + 31) | **HB variant 2 (7 + 23)** | HB variant 3 (7 + 27) |
|---|---|---|---|---|
| +35 kHz (in the transition band, not folded) | −3.9 | −1.2 | −1.5 | −1.7 |
| +45 kHz → −33.1 kHz (outside `usable_bw`) | −8.5 | −30.9 | **−26.9** | −29.5 |
| +50 kHz → −28.1 kHz | −11.4 | ≤ −48.7 (floor) | ≤ −46.1 (floor) | ≤ −51.3 (floor) |
| +60 kHz → −18.1 kHz | −20.2 | ≤ −41.4 (floor) | −46.4 | ≤ −46.7 (floor) |
| +80 kHz → +1.9 kHz | −46.8 (CIC2 zero at 78.125 kHz) | ≤ −37.7 (floor) | −47.1 | ≤ −44.9 (floor) |
| +120 kHz → −36.3 kHz | −25.3 | ≤ −40.9 (floor) | −41.2 | ≤ −42.1 (floor) |
| +200 kHz → −34.4 kHz | −34.3 | ≤ −55.1 (floor) | ≤ −53.8 (floor) | ≤ −52.9 (floor) |
| +400 kHz, +1.6 MHz | ≤ −51 (floor) | ≤ −44.8 (floor) | ≤ −54.8 (floor) | ≤ −42.5 (floor) |
| +20.02 MHz → +20 kHz | −38.8 | −39.0 | −38.5 | ≤ −39.4 (floor) |
| −19.98 MHz → +20 kHz | ≤ −40.9 (floor) | −45.6 | ≤ −41.5 (floor) | ≤ −41.9 (floor) |

5500 MHz (reference 34–41 dB over the median, so the floor is ≈ −27…−35 dB):

| Carrier → folds to | CIC2 | HB variant 1 | **HB variant 2** | HB variant 3 |
|---|---|---|---|---|
| +35 kHz | −4.1 | −0.8 | −1.5 | −1.4 |
| +45 kHz → −33.1 kHz | −9.4 | ≤ −28.4 (floor) | **−24.7** | ≤ −27.0 (floor) |
| +50 kHz → −28.1 kHz | −12.3 | ≤ −33.2 (floor) | ≤ −34.3 (floor) | ≤ −33.9 (floor) |
| +60 kHz → −18.1 kHz | −20.4 | ≤ −31.0 (floor) | ≤ −31.7 (floor) | ≤ −30.5 (floor) |
| +120 kHz … ±20 MHz | ≤ −26…−36 (floor) | floor | floor | floor |

At 5500 MHz the C5 itself shows fixed lines near +1.5…2 kHz and +9.5 kHz (18 and 13 dB over the median with no
carrier at all, `--dry`); the +80 kHz and +400 kHz points fold onto them and are left out of the table.

Results [HW]:

1. All three halfband variants remove the CIC2's near-band weakness: interferers that fold into `usable_bw` (from
   ≥ 46.9 kHz) are at ≤ −41 dB at 2440 MHz (−12…−25 dB with CIC2 alone), mostly below the floor. The worst
   measured case for every variant is the analog filter at ±20 MHz (≈ −38.5 dB), which no digital filter changes.
2. The variants differ only in the transition band (39–46.9 kHz), which folds to 31.25–39 kHz, outside
   `usable_bw`: −31 dB (1), −29.5 dB (3), −27 dB (2) at +45 kHz.
3. Usable band: ±31.25 kHz (−1.2…−1.7 dB at 35 kHz, so ≈ ±35 kHz with ≤ 2 dB droop).
4. → capability, **profile 0 = CIC2 + HB variant 2** at 78.125 kSa/s: `usable_bw` 62.5 kHz, `alias_cdb` 3850
   (38.5 dB, analog filter at ±20 MHz). CIC2 alone would have `alias_cdb` ≈ 1100 (folding from +50 kHz at −11 dB).
5. At 5500 MHz the floor limits the proof to ≈ 26–36 dB depending on the point. Section 8.9 shows the 38.5 dB there by
   way of the analog filter.

156.25 kSa/s ci8 (`dr` 128), 2440 MHz, same method; usable band ±48 kHz (`fir` 4 is the chain of profiles 1 and 4): [HW]

| Carrier → folds to | CIC2 R = 128 | **CIC2 2 + `hbf23` (`fir` 4)** |
|---|---|---|
| +45 / +60 / +70 kHz (not folded) | −1.9 / −4.0 / −5.7 | −0.9 / −1.4 / −3.8 |
| +110 kHz → −46.3 kHz | −17.2 | ≤ −39.2 (floor) |
| +120 kHz → −36.3 kHz | −21.9 | ≤ −42.3 (floor) |
| +160 kHz → +3.8 kHz | ≤ −52 (floor) | ≤ −40.9 (floor) |
| +200 kHz → +43.8 kHz | −28.2 | ≤ −39.4 (floor) |
| **+270 kHz → −42.5 kHz** (CIC2 R = 64 weak spot) | −33.7 | **−31.9** |
| +300 / +450 / +590 kHz, +1.6 MHz | floor (≤ −40) | floor (≤ −41) |
| +20.02 / −19.98 MHz → +20 kHz | −37.5 / −44.8 | −40.5 / −45.5 |

The worst measured fold with `fir` 4 is the CIC2 R = 64 at +270 kHz (−31.9 dB; −30.2 dB expected at the ±48 kHz
band edge). → capability: `fir` 4 at 156.25 kSa/s ci8: `usable_bw` 96 kHz, `alias_cdb` ≈ 3000; CIC2 alone:
`alias_cdb` ≈ 1700 (folding from +110 kHz at −17 dB).

At 5500 MHz (reference 37 dB over the median) the same profiles show no fold above the floor (≈ −23…−29 dB) with
`fir` 4, except at +160 kHz (→ +3.75 kHz, −13 dB) and +300 kHz (→ −12.5 kHz, −22.5 dB). Both lines are there
without a carrier as well (`--dry`: 15.3 and 12.6 dB over the median, 0.1–0.4 kHz off the fold position): C5 spurs
near DC, not aliases. CIC2 alone: +110 / +120 kHz fold at −16.7 / −20.3 dB, as at 2440 MHz. 5500 MHz confirms the
CIC2 result but cannot resolve 30 dB; the `alias_cdb` of `fir` 4 rests on the 2440 MHz run and the calculation. [HW]

### 8.9 Continuous RX in ESPIQ

`chips/esp32c5/rx.c`, `espiq_core/src/stream.c`. A harvest starts as soon as 8192 words are there, not on a fixed
period: that leaves 45 % of the ring for delays. Host commands are executed between harvests. Lost ring passes are found
by the clock (3.6) and advance the sample index, so a gap is visible to the host.

| Profile | Load, mean | Longest harvest with commands and retunes (full ring: 180 000 cycles) |
|---|---|---|
| 0 (78.125 kSa/s ci16) | 67.5 % | 100 000 (without) |
| 1 (156.25 kSa/s ci8) | 68.0 % | 138 000 |
| 4 (156.25 kSa/s ci16, experimental) | 70.3 % | 128 000 |
| 5 (312.5 kSa/s ci8, experimental) | 76 % | 153 000 |
| 6 (416.667 kSa/s ci8, experimental) | 91.5 % | 129 000 |

All [HW]. The load is the CPU time from a harvest's start to its end without the waiting for the BitScrambler, during
which the transport is served. In profile 6 the FIFO is filled mostly inside that time, in the others mostly outside.
`DATA_CRC` adds ≈ 2 percentage points in profiles 0 and 1.

- **No sample is lost or doubled at the bank hand-offs:** 12.0000 cycles per word over 74.6 million words, and the phase
  of a carrier steps by less than 0.5 samples at every hand-off (mean −0.005, sd 0.13). Runs of 10 minutes keep every
  deadline. [HW]
- **Tuning and gain:** 1 kHz steps are exact within ±200 Hz, the gain changes by 0.9…1.2 dB per index step from 40 to
  76. [HW]

| Worst fold into `usable_bw` | 2440 MHz | 5500, 5600 MHz |
|---|---|---|
| Profile 0, digital folds (±50 kHz … ±10 MHz) | ≤ −39.1 dB | no line; noise limits the proof to −34.8…−41 dB per point |
| Profile 0, ±20 MHz | −40.2…−42.4 dB | −40.3…−42.9 dB, as attenuation of the analog filter at 80 MSa/s; at the fold itself HackRF spurs (−13…−17 dB) hide it |
| Profile 1 | −30.7…−33.5 dB (±270 kHz) | −32.6 dB (−270 kHz) |
| Profile 4 | −31.2…−32.6 dB (±270 kHz) | −31.4, −31.5 dB (+270 kHz) |
| Profile 5 | −31.3 dB (−540 kHz) at 2494 MHz | −33.0, −30.9 dB (−300 kHz) |
| Profile 6 | −32.1 dB (+715 kHz) at 2494 MHz | −31.7, −30.9 dB (−715 kHz) |

  At 5 GHz the analog filter, which limits profile 0, reaches the 38.5 dB as well, and the 30 dB required by `PLAN.md` 1
  hold at every point measured. A halfband is needed in profile 5 too: without one 312.5 kSa/s reaches only 17 dB. [HW]
- **Strong Wi-Fi bursts disturb the analog input:** inside the Wi-Fi channels the level of a carrier varies by up to 9
  dB from one 20 ms window to the next; at 2494 MHz and at 5 GHz it stays within ±0.2 dB. [HW]
- **8 bits and weak signals:** the noise can be far smaller than one ci8 step (128 of ci16): sd 43 at gain 70 and 81 at
  gain 76 at 2440 MHz. ci8 then shows hundreds of equal samples in a row, and a line of −54 dBFS can vanish. For weak
  signals raise the gain or use ci16. [HW]
- The C5's own lines at ±8.1 kHz reach −31…−35 dB relative to the test carrier at 5500 MHz. [HW]
- **Commands during a stream:** `PING` round trip mean 1.6 ms, max 5.3 ms. A live `FREQ` costs ≈ 2 ms of samples in the
  mean, 3.3 ms at most (waiting samples, ring stop, tune, restart). [HW]

> Trap: `adctrig` prints through stdio. With interrupts masked the stdio lock calls `abort()`. Call it before masking.

> Trap: `phy_set_chanfreq` while the ring runs hangs the chip, with interrupts masked or not. Stop the ring first
> (`DUMP_CTRL = 0`), tune, start it again. [HW]

> Trap: FreeRTOS catches up on every tick missed while interrupts were masked, ≈ 0.53 µs each at 1000 Hz. After 240 s of
> streaming that is 122 ms. So stop its counter (systimer counter 1) while interrupts are masked. [HW]

---

## 9. USB-Serial/JTAG

### 9.1 Facts

- Fixed-function Full-Speed CDC-ACM + JTAG, 64-byte packets. No vendor bulk endpoints. [HW]
- Host path in all tests: Windows → usbipd → WSL2 (`/dev/ttyACM*`). Host-side numbers include that path. [HW]

### 9.2 Throughput, driver mode

Chip → host, probe `TPUT 0 kb chunk`, counting pattern, verified without loss (script: `tput.py`): [HW]

| Amount | Chunk | Host | Chip side |
|---|---|---|---|
| 1 MiB (3 runs) | 4096 B | 803–811 kB/s | 925–942 kB/s |
| 512 KiB | 4096 B | 745 kB/s | 935 kB/s |
| 512 KiB | 1024 B | 729 kB/s | 934 kB/s |
| 256 KiB | 512 B | 607 kB/s | 902 kB/s |

Host → chip, probe `SINK n` (600 000 B; chip reads blocking with `usb_serial_jtag_read_bytes(…, 1 tick)`; script:
`sink.py`): [HW]

| Host write size | Chip-side rate |
|---|---|
| 1024 B | 322 kB/s |
| 4096 B | 457 kB/s |
| 16 384 B | **502 kB/s** |

The limit is the driver, not the port: reading the FIFO directly gives 900–928 kB/s (10.9). [HW]

→ capability: chip → host ≈ 0.8 MB/s, host → chip ≈ 0.5 MB/s with the driver, ≈ 0.9 MB/s without.

### 9.3 Polled mode (interrupts masked)

ESPIQ polls the port in every stream. In RX all interrupts are masked; in TX only the port's own is off, because the
output runs in a timer interrupt (10.9). [HW]

- RX: mask interrupts for the whole stream (`portSET_INTERRUPT_MASK_FROM_ISR()` …
  `portCLEAR_INTERRUPT_MASK_FROM_ISR()`).
- TX direction: queue packets in an internal-RAM software queue (allocated before the engine starts). Pump
  it from the loop: if `usb_serial_jtag_ll_txfifo_writable()`, `usb_serial_jtag_ll_write_txfifo(p, ≤ 64)`, then
  `usb_serial_jtag_ll_txfifo_flush()`. Pump between the filter's blocks and while waiting for the next harvest (8.6).
  After the stream, drain the queue, then unmask.
- `usb_serial_jtag_ll_write_txfifo` reads the status register before every byte: ≈ 56 cycles per byte including the
  caller. So write `USB_SERIAL_JTAG.ep1.val` directly, up to 64 bytes after one `txfifo_writable()`: ≈ 25 cycles per
  byte. It is safe if every write ends with a flush: the FIFO then reports room only after the host fetched all of it.
  [HW]
- RX direction: `usb_serial_jtag_ll_read_rxfifo(buf, n)`. **Reading 64 bytes at once costs ≈ 5 500 cycles (≈ 86 cycles
  per byte)**, which at 1 MS/s pacing delays 23 output slots. Read **1 byte per output slot** (≈ 86 of ≈ 210 spare
  cycles). An empty poll costs ≈ 28 cycles.
- A 32-byte status write costs ≈ 2 300 cycles on average (max ≈ 7 000).
- Before entering the masked loop: `usb_serial_jtag_wait_tx_done()` and drain the driver's RX buffer. After leaving it:
  drain the hardware RX FIFO (`usb_serial_jtag_ll_rxfifo_data_available`).
- **Never touch the FIFOs while the driver ISR is active.** The chip then hangs until a reset over the UART bridge.
- Masking interrupts while still using the driver loses packets.

### 9.4 Other measured costs

| Operation | Cost | Tag |
|---|---|---|
| `usb_serial_jtag_read_bytes(256 B, 0)` inside a 1 MS/s loop | mean 258–332, max 985–5 702 cycles (≤ 25 µs) | [HW] |
| driver `usb_serial_jtag_write_bytes` of a 32-byte status from a hot loop | up to 18 000 cycles, plus long after-effects: unusable in a paced loop | [HW] |
| ESPIQ firmware, BLOC `bloc_alloc` + `bloc_set_len` + `bloc_add_header` + `bloc_release` (1036-byte blocks, code in flash) | mean 87, max 836 cycles (first call: cache miss); ≈ 400 bytes of code for the functions used | [HW] |
| ESPIQ frame header (`espiq_frame_finish`, CRC-8) | ≈ 100 cycles | [HW] |
| ESPIQ CRC-32 over 1024 bytes (4-bit table, 64 bytes) | 16 500 cycles ≈ 16 cycles/byte: too slow for `DATA_CRC` in the fast profiles | [HW] |
| ESPIQ `PING` round trip, host → C5 → host (driver mode, Linux over usbip) | mean 0.77 ms, max 1.35 ms (200 pings) | [HW] |

---

## 10. TX

### 10.1 Vendor library facts

- `dactrig` (0x5c bytes) only fills `0x40830000..0x4083ffff` with a ramp (`(i >> 3) + 0x100`), waits 10 ms and prints a
  line. It touches no register. `fedump_wr_txmem`, `fedump_rd_txmem`, `fedump_rd_rxmem` are empty (`ret`). [RE]
- Tone and frame tools exist: `phy_start_tx_tone_step`, `start_tx_tone`, `esp_phy_wifi_tx_tone`, `tx_a_frame`,
  `test_tx_frame`, `set_tx_pwr_index`, `phy_dumptone_test`, `phy_dac_rate_set`, `phy_dac_scale_set`. [RE]
- `phy_set_txclk_en(en)` / `phy_set_rxclk_en(en)`: `0x600a0890` bits `[17:16]` / `[15:14]` = `en ? 3 : 0`. [RE]
- `phy_force_rx_gain`: `0x600a702c` `[31:24]` index, bit 23 force. [RE]
- `phy_pbus_force_test(blk, mode, val)`: `0x600a0884 = (v & ~0x1fffc) | (mode << 15) | (val << 6) | (blk << 2) | 2`.
  [RE]
- `phy_dac_rate_set` on the C5 ignores its argument: an I²C write to analog block 102 (field value 0) and clears bits 3
  and 2 of `0x600a0448` (S31: `0x20100448[1:0]` from `v & 1`). [RE]
- `phy_start_tx_tone_step` clears `0x600a040c[1:0]` (test signal instead of the data path) and sets tone parameters in
  `0x600a0428/041c/0420`. `phy_stop_tx_tone` clears bit 18 of `0x600a041c/0420`, sets `0x600a040c[1:0] = 3` (data path)
  and calls `phy_dac_scale_set(1)`. This is why "tone on, tone off" leaves a chain that radiates the DAC data path. [RE]
- `force_txon_mode(en, mode, pwr)` forces the chain on through `phy_force_pwr_index` and `force_txon` twice, and
  records the state in `phy_param[0x11]`. [RE]
- `esp_phy_wifi_tx_tone(1, chan, backoff)` accepts a channel 1…14 or a frequency in **MHz** (e.g. 5240). Backoff unit:
  0.25 dB. [HW]

### 10.2 Chain-on recipe

Verified sequence (probe `PLAY2`, `PACED`, `TXF`) [HW]:

```c
/* on */
esp_phy_test_start_stop(3);
esp_phy_tx_contin_en(true);
esp_phy_wifi_tx_tone(1, chan_or_mhz, backoff);   /* starts the chain, ~100 ms */
phy_stop_tx_tone(1);                              /* hands the DAC to the data path, chain stays on */
/* off */
esp_phy_wifi_tx_tone(0, chan_or_mhz, backoff);
esp_phy_tx_contin_en(false);
esp_phy_test_start_stop(0);
/* then prepare_rx() before receiving again */
```

- Chain-on takes ≈ 100 ms. Do it before the host starts streaming: bytes arriving meanwhile can be lost. [HW]
- **After chain-on the backoff argument has no effect** on the level (160/200/240 within ±1 dB at amplitudes 25, 50,
  100 and 400). Only the digital amplitude sets the level. [HW]
- Playback does **not** radiate while the tone is still running (tone not stopped). [HW]
- The PLL offset (6.2) applies to the chain. [HW]

Register changes between RX and tone-on (probe `TXDIFF chan backoff`): only modem registers change; the dump block and
the owner register do not. Modem blocks `0x600a0400..0x600a0b00` mirror every `0x100`, `0x600a0000..0x600a03ff` every
`0x80`. [HW]

| Register | RX | Tone on | Note |
|---|---|---|---|
| `0x600a0890` | `0x0080c050` | `0x4083c050` | bit 30 and `[17:16]` = 3 (TX clock) |
| `0x600a0884` | `…400c` | `…400d` | bit 0 (PBUS access) |
| `0x600a0894..08a4`, `08b8` | RX profile | TX profile | PBUS data, back to RX at tone end |
| `0x600a702c` | `0x324052e0` | `0x004052e0` | gain register |
| `0x600a704c..7078`, `0x600a0?0c..?1c` | | changed | TX configuration; bit 18 set in `?1c` |

### 10.3 Digital scale and DC registers

| Register | Fields | Observed | Tag |
|---|---|---|---|
| `0x600a0c04` scale | `[23:16]` and `[15:8]`, one byte each for I and Q | after `phy_stop_tx_tone`: `0x00ffff00` (full scale); probe sets 15 → `0x000f0f00` | [Ref]/[HW] |
| `0x600a0c08` DC injection | I `[9:0]`, Q `[19:10]`, bit 26 enable, bit 25 I/Q swap | `0x0e000000` during the chain (bits 25, 26, 27 set) | [Ref]/[HW] |

Scale 0 and 15 gave the same level at amplitude 400 (saturated). The scale is not a simple gain factor; its effect at
small amplitudes is [Open]. `zsdr` uses 15 because full scale overdrives [Ref]. All probe TX paths set 15 and restore
the original value afterwards. [HW]

### 10.4 Playback engine `0x600a900c`

Fields [HW] / [Ref] (`zsdr`):

| Bits | Field | Tag |
|---|---|---|
| 31 | RUN | [HW] |
| `[27:20]` | repeat count | [Ref] (writable [HW]) |
| 19 | LOOP | [HW] |
| 18 | DONE (status; not writable, no effect) | [Ref] / [HW] |
| 17 | HALF: 40 MSa/s instead of 80; the level is 5–6 dB lower than at 80 | [HW] |
| 14, 16 | overdrive the receiver at the usual level: not to be used | [HW], meaning [Open] |
| 15 | no visible effect | [HW] |
| `[13:0]` | word count (max 16 383). It is n, not n − 1: n − 1 gives a phase jump per pass | [HW] |

Writable mask `0x8ffbffff`. The divider bits of `DUMP_MODE` do not change the playback rate, so there is nothing below
40 MSa/s. [HW] During playback the register reads `0x80082000`
unchanged. No visible read pointer runs (`0x600a9010`/`+0x14`/`DUMP_CTRL` stay 0). [HW]

Recipe (probe `PLAY2 chan bo ms owner half cnt per sign scale amp`) [HW]:

1. `SRAM_OWNER = 0`. Write IQ words (I `[9:0]`, Q `[19:10]`) from `0x40830000` and/or `0x40850000`. From `0x40850000`,
   at most 15 678 words (2.2).
2. Chain on (10.2), scale `0x600a0c04 = (v & ~0x00ffff00) | (15 << 16) | (15 << 8)`.
3. `DUMP_MODE = (v & ~0x01fe0000) | (3 << 17)` (source 3, divider 0).
4. `SRAM_OWNER = owner` (below).
5. `0x600a900c = 0`, then `0x600a900c = cnt | 0x80000 | 0x80000000 | (half ? 0x20000 : 0)`.
6. Stop: `0x600a900c = 0`, `SRAM_OWNER = 0`, restore `0x600a0c04`, `DUMP_MODE`, `DUMP_CTRL`, chain off.

Bank selection (probe `PLAY3`, tone A in bank 1, tone B in bank 2, 80 MSa/s) [HW]:

| Owner | Plays |
|---|---|
| `0x10200` | bank 1 upper half only |
| `0x10400` | bank 2 upper half only |
| `0x10600` | both at once, apparently summed (both tones present, each ≈ 4–5 dB lower) |
| `0x200`, `0x400` | nothing (lower halves are not played) |

- The engine starts every pass at word 0 of the selected bank. One pass of 16 383 words = 205 µs at 80 MSa/s
  (410 µs at 40 MSa/s). [HW]
- Rate: the line offset follows exactly 80 MSa/s / period (periods 32, 64, 128 → +2.500, +1.250, +0.625 MHz), and
  reversing the rotation gives −1.250 MHz. **Playback rate 80 MSa/s, not mirrored.** [HW]
- **Owner switch during playback** (`0x10200 → 0x10400`): the output goes on at the same index of the other bank,
  without a phase step if that bank holds the continuation. [HW]
- Streaming at 80 MSa/s would need 3 cycles per word for read, write and loop: not practical. At 40 MSa/s with
  interpolation on the CPU it works (10.9). [HW]

→ capability: tx loop of a preloaded buffer, ≤ 16 383 samples (15 678 in bank 2), 80 or 40 MSa/s.

### 10.5 Levels and spectral purity (2.4 GHz, channel 6, scale 15, count 8192, period 64)

Level curve (probe `PLAY2`, backoff 200, HackRF LNA 0 / VGA 0): [HW]

| Digital amplitude (of 511) | 6 | 25 | 100 | 400 |
|---|---|---|---|---|
| Line at carrier + 1.25 MHz (dB over median) | 40.6 | 52.4 | 66.5 | 72.0 |
| Step vs previous (expected 12.0 dB for ×4) | | +11.8 | +14.1 | **+5.5** |
| 5th harmonic at carrier + 6.25 MHz | – | – | – | −22 dB |

Linear within ≈ 2 dB from 6 to 100; saturation and harmonics at 400. **Linear range: amplitude below ≈ 150 (≈ 30 % of
the 10-bit range).** Probe TX commands cap the amplitude at 200 (paced paths clamp to ±200). [HW]

Purity at small amplitudes (dBc relative to the main line, ±15 kHz windows): [HW]

| Amplitude | LO leakage | Image (carrier − 1.25 MHz) | Carrier + 2.5 MHz | Median floor |
|---|---|---|---|---|
| 25 | −27 | −30 | −31 | −54 |
| 50 | −35…−36 | −33…−35 | −38…−40 | −61…−63 |
| 100 | −42 | −35…−36 | −43…−44 | −68…−69 |

- LO leakage falls with amplitude: a fixed absolute residue (DC offset), independent of amplitude [Hyp].
- The image stays at −30…−36 dBc. A good part probably comes from the HackRF's own image rejection (typically
  30–40 dB), so no statement about the C5 alone is possible [Hyp].
- The measurement floor (−54…−69 dBc) is the HackRF 8-bit ADC. Absolute power in dBm is unknown (no calibrated
  receiver) [Open].
- Practical result: amplitude 50–100 gives ≈ 40 dBc LO suppression and ≈ 35 dBc image (measurement limit). That is
  enough for narrowband experiments, not for certification-grade measurements.

PHY test tone (probe `TXTONE chan backoff ms`, channel 6, backoff 120 = 30 dB): line at −3.0148 MHz from the HackRF
centre (expected −3.000), 76 dB over median, HackRF clipped at close range. [HW]

### 10.6 5 GHz TX

`PLAY2 5240 200 1000 …` (amplitude 50, scale 15; HackRF at 5243 MHz) [HW]:

- Line at LO + 1.25 MHz; reversed rotation → LO − 1.25 MHz (same orientation as 2.4 GHz). Frequency offset
  −28.7 kHz (≈ −5.5 ppm).
- HackRF LNA 16 / VGA 16: main line 56.7 dB over median, LO leakage −30 dBc, image −35…−40 dBc, line at LO + 2.5 MHz
  −36 dBc, nothing else above −34 dBc.
- Verified at 5240 MHz only. DFS channels (5500 MHz) and 5745–5825 MHz are not used for transmitting (10.10).

→ capability: tx on 2.4 and 5 GHz (5 GHz verified at 5240 MHz).

### 10.7 CPU-paced TX through `0x600a0c08`

The DAC holds the last value written to the DC register (zero-order hold). Recipe (probe `PACED chan bo ms cyc per amp
sgn`) [HW]:

1. `SRAM_OWNER = 0`, `0x600a900c = 0`; chain on (10.2); scale 15.
2. `base = rd(0x600a0c08) & ~0xfffff` (keeps bits 25–27).
3. Every `cyc` cycles: `0x600a0c08 = base | (I & 0x3ff) | ((Q & 0x3ff) << 10)`, timed by `next += cyc` on the cycle
   counter (a fixed time base absorbs late writes without phase drift).
4. End: write `base`, restore the scale, chain off.

| Rate | Cycles/sample | Line | Late (> half period) | Max late | Hold images (±fs) |
|---|---|---|---|---|---|
| 1 MS/s | 240 | 77.7 dB | 0.6 % | 9.6 µs | −25 dBc (sinc theory −23.5) |
| 2 MS/s | 120 | 80.9 dB | 0.9 % | 5.7 µs | −30 dBc |
| 3 MS/s | 80 | 81.7 dB | 1.5 % | 5.9 µs | ≈ −31 dBc |
| 4 MS/s | 60 | 81.8 dB | 3.7 % | 5.9 µs | ≈ −28 dBc |

Sample counts exactly time × rate. The late writes (interrupts enabled in `PACED`) cause short timing jitter. probe
`TXB`: one loop iteration (linear interpolation + register write) costs 27 cycles in isolation, with or without the
chain on. [HW]

→ capability: tx continuous paced output up to 4 MS/s (hold images −25…−31 dBc without further interpolation).

### 10.8 Rules for a stream from the host

- **The device reports credit, the host obeys.** Without it a full ring stops reading and bytes are lost; a host cannot
  pace evenly enough by its own clock. (`PROTOCOL.md` 10) [HW]
- **The samples for the output lie in SRAM, not in PSRAM.** With owner = 0 a bank is fast SRAM (342 cycles to write 256
  B, 289 to read); PSRAM cannot keep up (2.6). [HW]
- **Reading USB must not delay the output.** Reading 64 bytes takes ≈ 5 500 cycles with the vendor function (9.3). In a
  CPU-paced output (10.7) that breaks the phase, so read 1 byte per slot there; the playback engine (10.9) does not have
  this problem. [HW]
- **Neither the radio nor the output slows USB down.** [HW]
- **Every TX path needs a dead-man timeout plus the RWDT.** A sender without data otherwise radiates until a reset. [HW]

### 10.9 Streamed TX through the playback engine

ESPIQ streams this way: `chips/esp32c5/tx.c`, `espiq_dsp/src/tx_interp.c`. The engine keeps the sample clock, so
interrupts and USB cannot disturb the phase as they do in 10.7, and at 40 MSa/s the images lie far away. All values [HW]
at 240 MHz unless tagged.

**Ring.** A ring of 15 360 words runs through both banks at 40 MSa/s (`HALF`). The engine plays one bank while the CPU
fills the other. Both hold the same 768 words around the hand-off, so the owner register may be written anywhere in
there: ± 600 words leave no phase step.

**Timer.** A gptimer times the hand-off. Use a free-running counter with absolute alarms: automatic reload loses 2.4
ticks per period, and the hand-off drifts out of the overlap. The smallest margin is then ≈ 180 words.

**Interpolation.** Two halfbands, then linear ramps to 40 MSa/s. The CPU writes the ramps: the BitScrambler would need
44.4 M words/s, the AHB carries at most 40 M. [HW-derived] A ramp has 16, 8 or 4 steps of 8
words; in profile 6 there is time for 2 steps of 12 words only.

**USB.** The FIFO holds one packet of 64 bytes, and the host can send the next one only when it is empty. At 833 kB/s a
packet may wait ≈ 8 µs. So the engine's interrupt also takes packets, every 4 µs, while it writes the ramps. Read the
packet's length from the length register instead of asking before each byte: 24 instead of 42 cycles per byte. The port
then receives up to 928 kB/s.

**No copy.** Payload goes from the FIFO into BLOC blocks, and the interpolation reads it there.

| Profile | Load of the output interrupt |
|---|---|
| 0: 78.125 kSa/s ci16 | 53–60 % |
| 1: 156.25 kSa/s ci8, 4: ci16 | 72–73 % |
| 5: 312.5 kSa/s ci8 | 75–76 % |
| 6: 416.7 kSa/s ci8 | 83 % |

Profiles 2 (20 MSa/s) and 3 (80 MSa/s) are loops (10.4). The 20 MSa/s loop is doubled once by a halfband and played at
40 MSa/s, because the engine has no lower rate.

| Relative to a tone at −14 dB | 2440 MHz | 5240 MHz |
|---|---|---|
| Carrier | −26…−50 dBc | −24…−30 dBc |
| Mirror image (receiver included, 10.5) | −31…−33 dBc | −34…−38 dBc |
| Strongest image at a multiple of the rate, within ± 1 MHz | ≤ −45 dBc | ≤ −45 dBc |

The level follows `DIG_GAIN` within ≈ 1 dB per 6 dB step.

**Images of profile 6.** Its short ramps leave images at ± 3.333 MHz: −27 dBc for a tone at 160 kHz (band edge 166.7
kHz), −26 dBc calculated. `alias_cdb` is therefore 2600. For the other streams it is calculated (3100) [Open].

**The host has to write at least 16 KiB at a time in profile 6.** Every `write()` ends with a USB packet that is not
full. With 2 KiB per write only ≈ 409 of 416.7 kSa/s arrive and the device runs dry after 6–8 s; from 8 KiB on its
reserve stays above 47 000 of 63 488 samples. `libespiq` puts 8 frames of 2 KiB into one write. Profile 5 does not
depend on it.

**After an underrun the host leaves a gap.** Profile 6 uses ≈ 90 % of the port, so it cannot catch up. `libespiq` jumps
ahead by half a reserve, and the device plays zeros meanwhile.

**Switching off.** The transmitter goes off on stop, on a fault, when nothing comes from the host (`PROTOCOL.md` 10.4;
the carrier is gone within 0.8 s after the host process dies) and by the RWDT, which also ends a loop.

→ capability: tx stream from the host up to 416.7 kSa/s ci8 or 156.25 kSa/s ci16, output at 40 MSa/s.

### 10.10 TX safety rules

Minimum level, short bursts, HackRF as the receiver at close range, never into an antenna at power. Every radiating
command under the RWDT (2.7), argument limits in firmware (amplitude ≤ 200, duration limits, 5 GHz frequency whitelist),
and a dead-man stop on streams. After an exception, `abort()`, `esp_restart()` or a hang with interrupts masked during
a transmission the chip restarts by itself and is ready within 3.6 s; the carrier is then gone. [HW]

---

## 11. What does not work

### 11.1 BLE packets through the PHY test API

- `esp_phy_ble_tx` → `esp_ble_tx_func` (`libbttestmode.a`) → `ble_tx(tx_num, chan, len, type, rate + 1, txpwr, 0, 300,
  0, 0)`. The `syncw` argument is dropped (`a4` overwritten first). The access address comes from the global `AA`. [RE]
- `ble_tx`: `phy_chip_set_chan(14, 0)`, `phy_set_clk_conf(2)` (an empty stub in `librftest`), `ble_tx_init`, then per
  packet `ble_tx_start`, `ble_tx_check_status`, `phy_bt_track_pll_cap`, ≥ 100 µs gap (`ets_delay_us(200)`). [RE]
- Test-engine registers `0x600a1000..0x600a15ff`: `0x600a150c[7:0]` power (≤ 15), `0x600a1514` rate word,
  `0x600a151c`/`0x600a1524[7:0]` access address, `0x600a153c` = `0x555555` (CRC init), `0x600a1554` = `chan | 0x40`
  (whitening), `0x600a1830` = TX buffer pointer, start via `0x600a1100/1110/1200/1000` (`0x600a1000` = 1). Buffer
  patterns: type 0 `0x55`, 1 `0x0F`, 4 `0xFF`, 2 PRBS9, otherwise ascending. [RE]; values confirmed after `ble_tx_init`
  (e.g. AA `0x71764129`, `0x600a1554` = `0x66` on channel 38, `0x600a1830` = `0x00014014`). [HW]
- Results: without chain-on nothing radiates. After a BLE tone start/stop (`esp_phy_bt_tx_tone(1, ch, 255)`,
  `phy_stop_tx_tone(1)`) the baseband keys the carrier in packet rhythm (287 µs bursts every 746 µs), but
  **unmodulated**: payloads PRBS9, `0xFF` and `0x0F` all sit at the same frequency (±50 kHz, no ±250 kHz GFSK).
  `esp_btbb_enable()` does not change that. Replaying the Nimble controller init (`modem_clock_module_mac_reset`,
  `esp_phy_modem_init`, `esp_phy_enable(PHY_MODEM_BT)`) stops even the bursts. The baseband reports every packet as sent
  (`ok=N bad=0`). probe: `BLETX`, `BLEPKT`, `BTTONE`; scripts: `bletx.py`, `blepkt.py`, `bletrain.py`, `bledec.py`. [HW]
- The real BLE controller (`tools/c5-btdump`) produces real GFSK (68 own advertising packets decoded, AA `0x8E89BED6`,
  whitening `0x66`; script `bleadv.py`). It uses a different engine in `0x600a1800..0x600a1b00` with RAM descriptors.
  The PHY registers `0x600a0400..0x600a0b00` match the probe's idle state except for calibration values. Its
  configuration words alone do not enable modulation. [HW]
- `esp_phy_bt_tx_tone` (`bt_zb_tx_tone`: `phy_set_freq`, `force_txon_mode`, `phy_start_tx_tone_step`) works: line
  86 dB over median at 2441.990 MHz. It bypasses the BLE baseband. [HW]

→ capability: no BLE packet TX without the BLE controller. BLE-like signals only through IQ TX (section 10).

### 11.2 Examined and rejected

Measured or worked out, and not worth another try unless the reason changes. Budget at 20 MSa/s: 12 cycles per word.

**Receive**

| Approach | Why not | Tag |
|---|---|---|
| 4/8/10 MSa/s as continuous input | the dividers do not filter, so signals fold in at full level (5.2) | [HW] |
| 40 MSa/s as continuous input | leaves 6 cycles per word; one CIC2 on the CPU needs 10.1 in the full loop (188 % load) | [HW] |
| Raw stream to the host | 80 MB/s against 0.85 MB/s | [HW] |
| Third-order CIC as first stage | 68.6 cycles per word in plain C: twelve state variables do not fit into the registers | [HW] |
| The BitScrambler takes the whole input | 12.1 cycles per word, no reserve; so it takes 3/4 (8.3) | [HW] |
| BitScrambler with 7 bits per rail | faster (10.0 cycles per word), but drops 3 of 10 bits | [HW] |
| BitScrambler with 8-bit I/Q, no adding | 10.3 cycles per word, drops 2 bits and leaves the adding to the CPU | [HW] |
| Halfbands longer than `hbw7` and `hbf23` | more load, no better alias rejection in the usable band (8.8) | [HW] |
| `hbw7` directly at 625 kSa/s for 156.25 kSa/s | wider usable band, but 1.97 instead of 1.52 cycles per word; with the first stage on the CPU alone ≈ 100 % load | [HW] |
| 312.5 kSa/s without a halfband | only 17 dB alias rejection | [HW] |
| 312.5 kSa/s with 16 or 12 bits | 1.25 and 0.94 MB/s, USB carries ≈ 0.85 | [HW-derived] |

**Host link and memory**

| Approach | Why not | Tag |
|---|---|---|
| USB driver during a stream | its interrupts take up to 50 000 cycles at a time, deadlines are missed; suspending the scheduler does not help | [HW] |
| Interrupts masked, driver kept | the driver cannot send, packets are lost | [HW] |
| Direct FIFO access while the driver's interrupt is on | the chip hangs (9.3) | [HW] |
| UART with DMA instead of USB | 600 kB/s at 6 Mbaud, less than USB. The CH343 on the board ends there, and 5, 8 and 10 Mbaud gave no usable data. The CPU load is only 1–4 %, so it is an option if load matters more than rate | [HW] |
| Output queue only in PSRAM | costs load all the time (93.6 instead of 91.2 % with the first stage on the CPU alone) and overruns in the tightest profile; as a second queue it costs nothing (8.6) | [HW] |
| Output queue of 32 KiB in internal RAM | does not fit | [HW] |
| Lower bank halves as a permanent buffer | the CPU reaches them only while it owns the bank (2.2) | [HW] |
| Flash and PSRAM at 120 MHz | works in short tests (PSRAM write 47, read 27, flash 28 cycles per word, no errors in 48 MiB), but brings nothing during a stream. ESP-IDF calls more than 80 MHz experimental and does not list this flash chip (`464018`). PSRAM at 120 MHz with flash at 40 MHz is refused by the build | [HW] |

**Transmit**

| Approach | Why not | Tag |
|---|---|---|
| Host stream through the DC register (10.7) | the CPU keeps the sample clock, so every USB access shows in the phase; at most ≈ 200 kSa/s ci8 | [HW] |
| Playback below 40 MSa/s | the engine has no such rate; the divider has no effect (10.4) | [HW] |
| Filling the ring at 80 MSa/s | 3 cycles per word for everything (10.4) | [HW-derived] |
| BitScrambler writes the ramps | needs 44.4 M words/s, the AHB carries 40 M (10.9) | [HW-derived] |
| Hand-off timed with automatic reload | drifts by 2.4 ticks per period (10.9) | [HW] |
| Longer ramps in profile 6 | cleaner, but no time is left to serve USB | [HW] |
| Level through the tone's backoff | no effect once the chain is on (10.2) | [HW] |
| Vendor IQ playback API | there is none (`dactrig` is a stub, `fedump_*_txmem` are empty) | [RE] |

---

## 12. Capability summary

| Capability | C5 value | Basis |
|---|---|---|
| RX frequency range | 2.4 GHz and 5 GHz bands; verified 2437, 2440, 5240, 5500 MHz; full lock range [Open] | §6.1 [HW] |
| TX frequency range | 2.4 GHz (ch 1–13, 2437 verified) and 5 GHz (5240 verified; probe whitelist 5180/5200/5240) | §10.6 [HW] |
| Tuning step | 1 kHz (int16 kHz offset, ±32 767 kHz), RX and TX | §6.2 [HW] |
| Retune time | ≈ 0.7–1.3 ms; during a stream ≤ 3.3 ms of samples lost | §6.1, §8.9 [HW] |
| Frequency accuracy | crystal −5…−7 ppm vs reference, drift ≈ 0.5 ppm / 20 s, ≈ 2.4 ppm overnight: needs calibration | §6.3 [HW] |
| Raw sample format | 10-bit signed I/Q, RX spectrum mirrored (negate Q) | §4 [HW] |
| RX snapshot | ≤ 16 380 samples at 80/40/20/10/8/4 MSa/s (no anti-alias filter below 20) | §3.3, §5 [HW] |
| RX continuous input | 20 MSa/s, gap-free at sample level | §3.7 [HW] |
| RX output to host | 78.1 kSa/s ci16 with halfbands (default, alias rejection 38.5 dB, 62.5 kHz usable) or 156 kSa/s ci8 with `hbf23` (≈ 30 dB, 96 kHz usable); up to 416.7 kSa/s ci8 (≈ 30 dB, 250 kHz usable); 125 kSa/s ci16 from 4 MSa/s (aliasing) | §8.6, §8.9 [HW] |
| RX output bit depth | ci16 (raw × 32) or ci8 (shift 7, ≤ 0.1 dB loss) | §7.4 [HW] |
| RX gain | index ≈ 1 dB/step, manual (`phy_force_rx_gain`) or AGC; per-sample gain bits | §7.1 [HW] |
| RX analog bandwidth | default (mode 0): −4 dB at ±10 MHz, ≤ −29 dB at ±20 MHz [HW]; adjustable 11–48 MHz per reference, untested [Ref] | §5.2, §7.2 |
| TX loop buffer | ≤ 16 383 samples (15 678 in bank 2), 80 or 40 MSa/s | §10.4 [HW] |
| TX continuous stream | from the host ≤ 156.25 kSa/s ci16 / ≤ 416.7 kSa/s ci8, output at 40 MSa/s | §10.9 [HW] |
| TX level control | digital amplitude only; linear below ≈ 150/511; backoff ineffective; absolute power unknown | §10.5 [HW] |
| TX purity | LO leakage −27…−42 dBc, image −30…−40 dBc (HackRF-limited) | §10.5 [HW] |
| Full duplex (RX while TX) | not tested | [Open] |
| Host link | USB-Serial/JTAG FS: ≈ 0.84 MB/s up, ≈ 0.83 MB/s down during a stream | §9, §10.9 [HW] |
| BLE packet TX | no | §11.1 [HW] |
| Safety | RTC watchdog reset works with IRQs masked and stops the carrier | §2.7 [HW] |

---

### 12.1 Per band

The C5 has two bands. What is known per band:

| Item | 2.4 GHz band | 5 GHz band |
|---|---|---|
| Tuning | `phy_set_chanfreq(mhz, 0)`, kHz offset verified on RX (2440 MHz) and TX (2437 MHz) [HW] | same call, kHz offset verified on RX (5500 MHz) and TX (5240 MHz) [HW] |
| Lock range | 2140/2150–2716 MHz [Ref] (zsdr); RX reception 2200–2650 MHz [Ref] (esp-sdr) | 4734–5900 MHz [Ref] (zsdr); RX reception 5180–5800 MHz [Ref] (esp-sdr) |
| Fold test (rate dividers, analog filter) | measured at 2440 MHz (section 5.3) [HW]: 20 MSa/s ≈ 42 dB from ±20 MHz, 4/8 MSa/s fold | measured at 5500 MHz (section 5.2) [HW] |
| CIC2 / halfband alias rejection | measured at 2440 MHz (sections 5.3, 8.8) [HW] | measured at 5500 MHz (sections 8.7, 8.8) [HW] |
| RX gain | index ≈ 1 dB/step; per-band maximum not measured [Open] | AGC sat at index 82 with weak signals [HW]; maximum [Open] |
| TX | `TXTONE`, `PLAY2` on channels 1–13 [HW] | `PLAY2` at 5240 MHz [HW]; the probe allows only 5180/5200/5240 MHz (own policy: band 5150–5250 MHz, indoor use in the EU) |
| TX level limit (linear range) | measured at 2437 MHz (section 10.5) [HW] | similar at amplitude 50 (section 10.6) [HW]; full curve [Open] |
| Band change | `phy_set_chanfreq` sets the band flag (`phy_param[42]`) and runs the band-specific calibration (`phy_band_change`) [RE]; duration of a band change not measured [Open] | |
| Frequency drift | — | 0.5 ppm in 20 s ≈ 2.7 kHz during TX tests (section 6) [HW] |

→ capability: two `CAP_FREQ_RANGE` items per stream (one per band); profiles claim a band only after their fold and
alias tests ran in it. Profile 0 is measured in both bands (sections 8.8, 8.9); at 5 GHz the digital folds are only
shown to lie below the noise at −34.8 dB or better.

## 13. Development setup and test method

### 13.1 Ports and flashing

| Topic | Finding | Tag |
|---|---|---|
| Two sockets | CH343 (UART0, VID `1a86`): console, crash logs and **reliable flashing** (`idf.py -p /dev/ttyACMx flash`). Native USB-Serial/JTAG (VID `303a`): probe/data protocol | [HW] |
| Native only | unreliable as a console: after a crash the port stays silent until it is plugged in again | [HW] |
| Port numbers | `ttyACM0`/`ttyACM1` can swap after an usbipd re-attach. Find ports by vendor id: `/sys/class/tty/ttyACMn/device/../idVendor` (all scripts use `probe_port()`) | [HW] |
| WSL2 / usbipd | the device detaches at every reset: run `usbipd attach --wsl --busid <ID> --auto-attach` on Windows for both sockets. Error "VBoxUSBMon": rename a leftover `VBoxUSBMon.sys` and reboot | [HW] |
| HackRF over usbipd | `hackrf_transfer` sometimes delivers nothing ("Couldn't transfer any bytes for one second"). Check that every capture is complete before evaluating | [HW] |
| DTR/RTS | toggling them from pyserial boots the chip into ROM download mode (`boot:0x49`). Reset with `esptool --after hard-reset read-mac` or through the CH343 bridge | [HW] |
| Register state | dump/modem registers survive a reset (3.1) | [HW] |
| Probe parser | arguments go through `strtoul(…, 0)`: addresses **need the `0x` prefix**. The parser takes at most 16 tokens | [HW] |
| Quiet log | the probe sets `esp_log_level_set("*", NONE)` after `@READY`; silence on UART is not a hang | [HW] |
| Evaluation | Python with numpy and pyserial in a dedicated virtual environment | [HW] |

### 13.2 Probe commands (reference)

| Command | Purpose |
|---|---|
| `PING`, `INFO`, `WHERE`, `RESET` | liveness, heap figures, heap/stack addresses |
| `RD a`, `WR a v`, `MEM a n`, `FILL a n v` | register and memory access |
| `PREP mhz mode`, `PLLOFF mhz khz [mode]`, `GAIN f idx` | tuning, kHz offset, gain |
| `SNAP n code`, `OWNSNIFF code`, `RING …`, `ROT …` | snapshot and engine experiments |
| `LOOP rate H period W mode`, `RDBENCH n rate`, `CICTEST src n`, `FIRTEST n dr variant` | harvest loop, read cost, kernel checks |
| `STREAM rate H period [fmt shift dr fir mode]` | full RX path to the host |
| `TPUT kind kb chunk`, `SINK n` | USB throughput |
| `TXTONE`, `TXDIFF`, `PLAY`, `PLAY2`, `PLAY3`, `PACED`, `TXS`, `TXF` | TX (radiating) |
| `TXD`, `TXB`, `WDTTEST` | TX loop diagnostics without RF; watchdog test |
| `BLETX`, `BTTONE`, `BLEREG`, `BLEPKT` | BLE experiments |

### 13.3 HackRF test method

- **Source mode** (C5 receives): `hackrf_transfer -c <amp> -f <Hz> -s <sr> -x <txvga>`, CW, amplitude 20 (127 for the
  raw boundary test), TX VGA 0 dB, RF amp off, a few seconds at most, ≈ 1 m distance. C5 gain fixed at 76. script:
  `scripts/hrf20.py [--mhz] [--amp] [--txvga] [--gain] part…` with parts `off` (noise and spurs), `cal`, `inband`,
  `boundary`, `alias`, `fold`, `fold20`, `fold10`, `pll`; `--dry` runs without transmitting.
- **Calibrate every session** (`cal`): CW at the nominal frequency, measure the combined crystal offset, and correct all
  later carrier positions (it differs by tens of kHz at 5500 MHz).
- **Receiver mode** (C5 transmits): `hackrf_transfer -r`, 10 MSa/s, 2–3 MHz beside the C5 LO so that carrier, tone and
  image fall at distinct frequencies; LNA/VGA 0/0 at 2.4 GHz, 16/16 at 5 GHz. Strongest line with ≈ 9.5 Hz bins
  (`txoff.py`).
- **Phase continuity:** for gap tests, compare the phase of a CW across a boundary (windows just before and after)
  against equally spaced pairs inside contiguous data. A lost sample shows as a step of 2π f / fs (e.g. 0.63 rad at
  −2 MHz, 20 MSa/s). For TX, phase steps per 205 µs HackRF block (rms, robust MAD, outliers > 0.25 rad; `phase2.py`).
- **Fold test:** carrier at k × fs_in + 20 kHz (section 5.2).
- **Foreign signals:** Wi-Fi devices nearby disturb single measurements. Repeat a doubtful one with a stronger carrier
  (`--amp 40`): a real fold keeps its distance to it. At 5500 MHz amplitude 20 is not always enough to prove 30 dB.
- **TX ring tests** need a tone whose period does not divide the ring (7 samples), else stale samples go unnoticed. To
  see a data rate that is slightly too low, a stream has to run for more than 10 s.
- **Clock:** measure rates against `CLOCK_MONOTONIC_RAW`. Under WSL2 `CLOCK_MONOTONIC` can run several percent fast.

---

## 14. Open questions

1. Meaning of sample bits `[31:28]`. (4.1)
2. Ring and playback in the lower 64 KiB halves; use of the full 128 KiB per bank for RX. (3.2)
3. PLL lock range on both bands; sub-kHz tuning by writing SDM values; settling time after a retune; DC and gain
   calibration validity at large offsets. (6)
4. Sensitivity and absolute RX level; absolute TX power in dBm. (7.3, 10.5)
5. Narrower analog filter settings, which could make lower input rates usable. (7.2)
6. Whether `malloc` is safe while the dump engine runs. (2.6)
7. Why the Wi-Fi MAC clock disturbs DMA. (2.5)
8. TX: meaning of bits 14 and 16 of `0x600a900c`; whether `0x10600` really sums both banks (and whether the level tables
   taken with `0x10600` reflect a doubled amplitude); function of `0x600a9010/14/1c`; meaning of the scale register at
   small amplitudes; bit 25 (I/Q swap per [Ref]) being set in the default `0x600a0c08` state. (10.3, 10.4)
9. TX image rejection of the C5 alone (needs a better receiver than the HackRF). (10.5)
10. TX images at the band edge of profiles 0, 1, 4 and 5. (10.9)
11. Full duplex: RX capture while the TX chain is on. (12)
12. BLE GFSK packets through the controller's engine (`0x600a1800+`) without the full controller. (11.1)
13. TX at other 5 GHz frequencies (regulatory constraints apply). (10.6)
