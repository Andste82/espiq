# ESP32-C5: hardware access reference

Chip-specific facts and analysis results for the ESP32-C5. This file covers registers, bring-up, limits and measured
performance. It does not cover the host protocol (`PROTOCOL.md`) or how the firmware is built (`PLAN.md`). Where a
fact sets a device capability, it says so in one phrase (→ capability: …).

| Tag | Meaning |
|---|---|
| **[HW]** | Measured on the board described in section 0 with the probe firmware `tools/c5-probe/`. |
| **[RE]** | From our own disassembly of Espressif's binary libraries (ESP-IDF v6.1, `components/esp_phy/lib/esp32c5/`). |
| **[Ref]** | Read in a reference repository (section 0.3). Not verified on the board unless a [HW] line says so. |
| **[Hyp]** | Hypothesis or inference that has not been tested. |
| **[Open]** | Not known yet. Listed again in section 14. |

"probe: X" names the probe command that measured a fact. "script: Y" names the host script under
`tools/c5-probe/` (or `tools/c5-probe/scripts/`) that ran or evaluated the test.

---

## 0. Status, board, sources

### 0.1 Status (2026-12-22)

| Area | State |
|---|---|
| RX snapshot, all six rate codes | verified [HW] |
| Gap-free RX by bank rotation, 20 MSa/s with CIC2 decimation, streamed to the host | verified at sample level [HW] |
| Tuning on 2.4 and 5 GHz, 1 kHz offset steps, RX and TX | verified [HW] |
| TX: looped playback of arbitrary IQ from SRAM (80 MSa/s), 2.4 and 5 GHz | verified [HW] |
| TX: CPU-paced continuous stream from the host (1 MS/s output) | verified [HW] |
| BLE packet TX through the PHY test API | does not work (section 11) |
| Long runs (minutes), simultaneous RX and TX, absolute power | not tested [Open] |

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
  document can be checked against that source.
- **Vendor libraries** (`librftest.a`, `libphy.a`, `libbttestmode.a` of ESP-IDF v6.1), disassembled with
  `riscv32-esp-elf-objdump` → [RE].
- **Reference repositories** (facts read, no code copied) → [Ref]:
  `esp-sdr` (GPL-3.0, RX-only on the C5; its early C5 TX attempt, commit `e605684`, `main/c5_main.c`),
  `zsdr` (`github.com/cyber-murmel/zsdr`, GPL-3.0, Zephyr; `lib/zsdr/src/zsdr_priv.h`, `zsdr_replay.c`, `zsdr_paced.c`,
  SVD files in `doc/registers/`, among them `esp32c5.svd`), and `../ESP32SDR` (ESP32-S3, no licence file; facts only).
- `tools/c5-btdump`: a minimal BLE-controller build used only to compare registers (section 11.1).

The probe stream formats used during the analysis (`STREAM`, `TXF`) are probe-only and superseded by
`PROTOCOL.md`.

---

## 1. Chip summary

| Item | Value | Tag |
|---|---|---|
| Radio | Wi-Fi and BLE PHY; receiver and transmitter tune 2.4 and 5 GHz | [HW] |
| Raw RX samples | 10-bit signed I and Q from the PHY dump engine, 80/40/20/10/8/4 MSa/s | [HW] |
| Capture memory | two 128 KiB SRAM banks; the engine writes the upper 64 KiB half of each | [HW] |
| Gap-free RX | bank rotation (owner register ping-pong), CPU harvests the released bank | [HW] |
| Best continuous input rate | **20 MSa/s** (lower rates alias, section 5) | [HW] |
| RX DSP | on the CPU: CIC2 at 9.0 cycles/word plus optional halfbands | [HW] |
| Tuning | `phy_set_chanfreq(MHz)` plus an int16 kHz offset in `phy_param+30`, 1 kHz steps, RX and TX | [HW] |
| TX | looped playback of up to 16 383 IQ words at 80 or 40 MSa/s; CPU-paced writes to a DC register at ≤ 4 MS/s | [HW] / [Ref] (40 MSa/s) |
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
- **Any write to `0x4085f4f8..0x4085ffff` corrupts ROM heap state.** The crash appears later, at the next `malloc`
  (load access fault in ROM heap code, e.g. `0x4002d600`, MTVAL = one of our sample words; then CPU_LOCKUP reset). Two
  ways this happened: an RX ring of `0x8000` words with bank 2 owned, and TX playback patterns of 16 384 words written to
  `0x40850000`. Rules: an RX ring is at most **15 000 words**; a buffer starting at `0x40850000` holds at most
  **15 678 words** (`(0x4085f4f8 − 0x40850000) / 4`). [HW]

- **The lower halves of the banks are usable only while the CPU owns the bank.** Ownership covers the whole bank, not
  the half the engine writes. Test: patterns written and checked in both lower halves during a stream. While the engine
  owned the bank every read was wrong (4.7 of 4.7 million words); in a bank taken for the harvest none was, and the data
  had survived the engine's turn. So they suit scratch data within one harvest, not a permanent queue. [HW]
  ESPIQ puts the packed words of the first filter there (8.3).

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
| `CONFIG_ESP_SYSTEM_HW_STACK_GUARD=y` (default) | can stay on since 2.4 | [HW] |
| No Wi-Fi stack | the stack would take ≈ 45 KB of bank 0 and pull heap into bank 2 | [HW] |

### 2.4 The `linker.lf` trick

`librftest.a` holds 44.7 KB of `.bss` (Wi-Fi MAC test buffers: `txbuffer` 23.5 KB, `RX_ampdu_buff0_buf` 16 KB, …)
that this firmware never uses. In bank 0 they left the internal heap with 1 KiB, so the main task stack landed in LP SRAM
(`0x50001218..0x50003410`), and spilled locals there cost ≈ 200 cycles per loop iteration. Adding 600 B of static data
then broke the boot (`vApplicationGetIdleTaskMemory`). The fix: [HW]

```
[mapping:rftest_bss]
archive: librftest.a
entries:
    * (extram_bss)
```

Result: bank 0 use drops from 127 633 B to 81 575 B, internal heap ≈ 46 KiB, main stack at `0x408176xx` (HP SRAM). A
stack switch into a bank for hot loops is no longer needed. [HW]

**ESPIQ keeps LP SRAM out of the heap** (`CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP=n`). All stacks were in HP SRAM,
but only ≈ 4 KB of it was free after the boot; of the 19 940 bytes `MALLOC_CAP_INTERNAL` reported, 15 944 were LP SRAM.
The next larger stack would have gone there unnoticed; now its creation fails visibly. [HW]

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
8. `usb_serial_jtag_driver_install()` with RX buffer 8 KiB, TX buffer 4 KiB. Buffers of 32 + 16 KiB hang the boot
   in `usb_serial_jtag_driver_install` (the ring-buffer code needs internal memory).

ESPIQ adds one step at the end:

8. Switch the Wi-Fi MAC clock off: clear bit 9 (`MODEM_SYSCON_CLK_WIFIMAC_EN`) of `MODEM_SYSCON_CLK_CONF1`
   (`0x600a9c14`).
   From `esp_phy_rftest_init()` on, single DMA accesses fail otherwise: a read returns zero, a write is lost.
   BitScrambler loopback, 614 400 words per run: no error before that call, 14…127 isolated wrong words after it,
   sometimes a block of 1 024 more or a transfer that never ends. With the clock off 0 errors in 14.3 million words,
   also after tuning to 5500 and back to 2440 MHz. UART DMA showed the same zeros (≈ 1 of 3 000 bursts of 32 bytes). RX
   snapshots, streams and tuning work without this clock. [HW] Why the MAC disturbs the DMA is not known. [Open]

`librftest.a` references an application symbol `cmd_parse`. Provide a stub returning −1. [HW]

### 2.6 Memory rules for hot paths

| Rule | Reason | Tag |
|---|---|---|
| Never touch PSRAM in a hot loop | uncached PSRAM costs ≈ 115–120 cycles per 32-bit write and ≈ 70 per read (256 B write 7 660 cycles, read 4 430; probe: `TXD 2/3`). A PSRAM ring at 1 MS/s pacing never catches up | [HW] |
| Keep stacks and hot state in HP SRAM | LP SRAM stack cost ≈ 200 cycles per iteration (2.4) | [HW] |
| Allocate every buffer before the dump engine starts | a `heap_caps_malloc` after start crashed ("Instruction access fault", jump into `.bss`); cause not found [Open]. It may be the ROM overwrite of 2.2, which was still present then [Hyp] | [HW] |
| Size harvest buffers for a whole ring (15 000 words), not for period × rate | a late harvest can hold up to one ring; the overflow corrupted the heap and crashed at the next `malloc` | [HW] |
| Banks are normal-speed SRAM | reading a released bank costs the same as any SRAM, even while the engine writes the other bank (8.2) | [HW] |

### 2.7 Watchdogs

- Task WDT and interrupt WDT are off: loops that run with interrupts masked starve them. A task WDT left on fired after
  5 s and printed a register dump (`MCAUSE 0xdeadc0de`, text about `CONFIG_ESP_SYSTEM_USE_FRAME_POINTER`). The printing
  blocked the loop further and looked like a crash. [HW]
- **The RTC watchdog (RWDT) is the safety net.** It works with interrupts masked and resets the whole chip, which also
  switches a running TX chain off. Probe use: `wdt_hal_init(WDT_RWDT)`, stage 0 = `WDT_STAGE_ACTION_RESET_SYSTEM`,
  ticks = ms × `rtc_clk_slow_freq_get_hz()` / 1000; feed with `wdt_hal_feed` (write-protect off/on around each call).
  Every radiating command runs under a 15 s RWDT, `TXF` under 1.5 s fed every ≈ 1 ms (feed cost ≈ 350 cycles). Test:
  probe `WDTTEST 800` (hang with interrupts masked) resets after 0.8 s, `rst:0x9 (RTC_WDT_HPSYS)`. [HW]
- The uptime counter (`esp_timer`) survives an RWDT reset. Detect resets through the `rst:` line on UART0. [HW]

---

## 3. Dump engine and banks

### 3.1 Registers

The block at `0x600a9000` decodes only 5 address bits: it repeats every `0x20` bytes (`0x600a9028` reads as `0x600a9008`).
Real registers are `+0x00..+0x1c`. [HW]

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
`+0x1c` `0x02202221`. Other idle states seen: `DUMP_CTRL` = `0x00003ffc`, `DUMP_MODE` = `0x00be0000` (leftovers of the
last capture). **These registers keep their values across a chip reset**, so a "fresh" start can show the previous
capture's state. [HW]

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

- **ESPIQ firmware** (`chips/esp32c5/rx.c`, profiles 2 and 3, `tests/hw/snapshot.py`): orientation correct after the
  Q negation, level equal within 0.3 dB between 20 and 80 MSa/s and between ci16 and ci8, both bands. A 1 kHz step of
  the LO moves the line by 1 kHz within ±200 Hz (one snapshot resolves no better). 16 380 ci16 samples reach the host
  in ≈ 90 ms including the settings. Wi-Fi bursts saturate single snapshots at 2440 MHz and gain 76. [HW]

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

- With `0x10600` the engine writes **the same index into both banks** (15 000 words each). It never switches by itself. [HW]
- The bank the CPU does **not** share with the engine is readable during the run. The bank the engine owns returns
  garbage to the CPU (old data or a repeating 4-word pattern). [HW]
- **Rotation:** switching `0x10600 → 0x10400` mid-run freezes bank 1 at the switch index (example: 436 words written at
  index 449). It is readable at once and stays unchanged on a second read. Bank 2 continues, and the index runs on
  without a jump (340, 449, 768, 1264 at four polls). `0x10600 → 0x10200` behaves the same way with the banks swapped.
  probe: `ROT ctrl ownerA ownerB spin`, script: `rot.py` (e.g. `python rot.py "0x23a98 0x10600 0x10400 50"`). [HW]

### 3.6 Gap-free harvest procedure (verified)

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
  (baseband = LO − RF). Measured: carrier 70 kHz above the nominal LO appeared at −110.1 kHz, 210 kHz above at
  −250.1 kHz (−40 kHz crystal offset included). **Negate Q (or conjugate) to get the true spectrum.** `esp-sdr`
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

> Corrected belief: an earlier evaluation (before the fold test) concluded that 20 MSa/s brings no filter advantage over
> 4 MSa/s. That holds only for interferers just outside the band (section 8.8). For interferers at multiples of the
> hardware rate it is wrong.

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
3. A line at the calibration position (−12.8 kHz, 24–31 dB over the median) is present even with the HackRF idle;
   most likely the HackRF's own LO leakage. It sets part of the floor in the table above. [Hyp]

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

- `phy_set_chanfreq` takes MHz and retunes on 2.4 and 5 GHz (5 GHz verified: a CW at 5500 MHz appears, the control
  tune to 5240 MHz shows nothing). Tested RX frequencies: 2437, 2440, 5240, 5500 MHz. The full lock range is [Open]. [HW]
- Retune time on the chip: ≈ 0.7–1.1 ms per `prepare_rx`, the first call 1.3 ms. A retune after TX playback took 56 ms
  only while the ROM area was being corrupted (2.2); after the fix it takes 0.9 ms. [HW]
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
  `phy_chip_set_chan_offset(x)` stores `(x + 2) & ~3` (rounded to 4 kHz) plus `phy_param[146] × 8` if `phy_param[145]` is
  set (probably a crystal correction [Hyp]). `phy_correct_rfpll_offset` is an empty stub.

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

(±20 kHz were invalid RX points: out of band or in the DC zone.)

→ capability: tuning step 1 kHz on RX and TX, both bands; a channel is selected by tuning the LO to its centre (no DDC
needed); retune ≈ 1 ms. Validity of DC/gain calibration at large offsets is [Open] (the calibration runs on whole MHz).

### 6.3 Crystal offset, drift, receiver spurs

| Item | Value | Tag |
|---|---|---|
| Combined offset C5 vs HackRF | ≈ −5…−7 ppm (−40 kHz at 5500 MHz RX; −14.8 kHz at 2437 MHz TX; −28.7 kHz at 5240 MHz TX) | [HW] |
| Overnight drift | ≈ 2.4 ppm (calibration moved by 13 kHz at 5500 MHz) | [HW] |
| Short-term drift | 0.5 ppm in 20 s at 5240 MHz (2.66 kHz); 238 Hz at 5500 MHz over one run | [HW] |
| Fixed receiver spurs | 5240 MHz: ±167 (−166.8) and ±335 kHz; 5500 MHz: −1333 kHz; decimated streams: ±16 kHz about 20 dB over noise. All belong to the receiver | [HW] |

Narrowband use needs a running frequency correction against a reference. Calibrate against a reference carrier before
each precise measurement. [HW]

---

## 7. Gain, bandwidth, levels

### 7.1 Gain register and AGC

| Item | Value | Tag |
|---|---|---|
| Register | `0x600a702c`; boot value `0x324051e0`, bits `[14:8]` = 81 (reported as the highest calibrated index). Indices 82/83 were nevertheless used and read back (AGC at 5 GHz, `GAIN` tests); whether indices above `[14:8]` are calibrated is [Open] | [HW] |
| Force | `phy_force_rx_gain(1, idx)` sets `[31:24]` = idx and bit 23 = force; the index is then constant in all sample words (tested 70, 76). `phy_force_rx_gain(0, 82)` re-enables the AGC. probe: `GAIN f idx` | [HW]/[RE] |
| AGC behaviour | the index changes mid-burst on strong signals; data are **not** normalised to the gain | [HW] |
| Step | ≈ 1 dB per index (noise per component: idx 79 → 71 LSB, 80 → 80, 82 → 102, 83 → 115) | [HW] |
| Typical values | 2.4 GHz with Wi-Fi traffic: AGC down to 75 at 2437 MHz; 5 GHz quiet: at the stop (82) | [HW] |
| During a TX tone | register reads `0x004052e0` (index 0, bit 23 clear) | [HW] |

A stream must either fix the gain or carry the gain index (bits `[27:20]`) with the data. Measurement streams run with
fixed gain. → capability: rx gain index, ≈ 1 dB steps, manual or AGC.

### 7.2 Bandwidth

Analog channel filter: adjustable according to the reference [Ref]: two PHY channel modes (`phy_set_chanfreq(mhz, mode)`:
mode 0 ≈ 11–23 MHz, mode 1 ≈ 24–48 MHz; changing the mode needs a full RX preparation) and a 6-bit capacitor code in
analog I²C block `0x67`, host 1, registers 6 and 7 bits `[5:0]` (both written alike). **This project has not tested it**:
all measurements here ran in mode 0 with the PHY's default code [HW]. With that default the filter dampens ±10 MHz by
≈ 4 dB and ±20 MHz by ≥ 29 dB (section 5.2). The curve of the default setting, measured with 80 MSa/s snapshots, so
without folding (worst value of both signs and of 2440 and 5500 MHz): [HW]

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

Stream check (4 MSa/s, 5240 MHz): int16 dr 32 36.1 dB, int8 dr 32 34.7 dB, int8 dr 16 35.9 dB main line over median.
That is within the ≈ 1 dB run-to-run spread. → capability: int8 output loses ≤ 0.1 dB at shift 7. [HW]

---

## 8. RX DSP on the CPU

### 8.1 Budget

At 240 MHz the budget for read plus filter is 240 / fs_in cycles per word: 12 at 20 MSa/s, 6 at 40, 3 at 80 (table
5.1). Measured below are the read cost, the kernels and the full loop.

### 8.2 Read cost

probe: `RDBENCH n rate` (n = 2048, interrupts masked, best of 3, from internal heap, idle bank 1/2, PSRAM (8 KiB fits the
cache), bank 1 released while the engine writes bank 2 at 80 MSa/s, and bank 1 owned). [HW]

| Loop shape | Cycles per word |
|---|---|
| `volatile`, ring-wrap check per word (like `LOOP`) | 8.0 |
| `volatile`, linear | 4.0 |
| 8× unrolled, 8 × `lw` in asm, `memcpy` | 2.3–2.6 |

Identical for all memories, and identical from flash cache and IRAM. The banks are normal SRAM, also while the engine
runs.

> Corrected belief: the first rotation measurements reported 19–25 cycles/word "read cost" and limited gap-free RX to
> 10 MSa/s. That time included copying 2 × W check windows per harvest to PSRAM at ≈ 115 cycles/word. With W = 64 the
> plain read loop runs gap-free at 20 MSa/s (9.1 cycles/word incl. windows, 80 % load); 40 MSa/s fails (155 %, 7 late
> harvests). Do not copy raw words to PSRAM.

### 8.3 Fast CIC2 kernel (`cic2f_run`, R = 32)

Verified in `probe.c` [HW]:

- Mask gain/status, convert both fields to offset binary in one step: `u = (v & 0xfffff) ^ 0x80200` (I + 512, Q + 512).
- Integrator pair 1 runs on the whole `u` (P = I + 1024·Q, modulo 2³²), pair 2 on `u & 0x3ff` (I only).
- Comb at every 32nd word; then `I = xi − 524288`, `Q = ((xp − xi) >> 10) − 524288` (offset 512 · 1024 removed). Exact
  because I and Q outputs are < 2²⁰ (1023 · 1024), so P never wraps.
- Blocks of 32 words, inner loop 8× unrolled, no per-word branch, 8 instructions per word. The ring is split into at
  most two linear pieces before the call (`cic2f_ring`). State (phase, integrators, combs) persists across calls, so
  pieces of any size work.
- Output: int32 pairs, gain R² = 1024 (raw × 1024).
- probe: `CICTEST src n`: 0 mismatches against the plain reference on 12 000 random words and on real bank data
  (after the first two output pairs, the offset start transient). **9.0 cycles/word** (reference 13.7) from internal
  SRAM.

- ESPIQ (`espiq_dsp`): with the loop fully unrolled (32 words, no inner branch) **8.61 cycles/word** instead of 8.93, in
  the same benchmark, output identical. [HW]
- The C5 core is `rv32imac` without Zba/Zbb, SIMD or hardware loops, so no instruction shortens the 8 per word further.
- **Pairs** (`espiq_dsp/src/cic2.c`, in use since 2026-12-23): neighbouring words are added first (a boxcar of 2), then
  a CIC2 with R = 16 or 12 pairs follows. Cycles per raw word, output bit-exact with the model: [HW]

  | Input | Kernel | Before (CIC2 with R = 32) |
  |---|---|---|
  | raw words, the CPU adds the pairs | 7.62 | 8.61 |
  | pairs from the BitScrambler, 16 bits per rail in one word | 3.73 (R = 12: 3.70) | 4.8 with packed words |

  The boxcar rejects less than a CIC2 near ±10 MHz: 46.2 instead of 51.1 dB for ±31 kHz, 42.5 instead of 43.2 dB for
  ±48 kHz (calculated). The weakest fold of every profile lies elsewhere and does not change.
- **The BitScrambler adds the pairs** (`chips/esp32c5/pack.c`, `pack.bsasm`) in a GDMA loopback, with its two counters:
  4 instructions per pair, all 10 bits kept. **12.1 cycles per raw word**, also while the CPU reads the same bank, 0
  wrong. [HW] The program has no instruction left for a jump: after instruction 7 it goes on with 0 (tested, not
  documented). [HW] The first word it writes is junk. I has to come without sign extension, else its borrows run into Q
  when the CPU adds whole words.
- 20 MSa/s leaves 12 cycles per word, so it takes 3/4 of each harvest and the CPU filters the first quarter raw
  meanwhile. The result goes to the lower half of the bank being read (2.2). Interrupts are masked, so the CPU polls the
  owner bits of the receive descriptors, 256 pairs each.
- Other BitScrambler programs measured in the same loopback, 64-byte bursts: packing I and Q of single words with
  inverted sign bits 13.8 (15.2 with 32-byte bursts, 18.2 with 16; the first version in ESPIQ), 8-bit I/Q without adding
  10.3, pairs with 7 bits per rail 10.0 cycles per raw word. The AHB (40 MHz, 6 CPU cycles per clock) is the limit. [HW]
- A lookup table for the sign bits did not work: its address is taken from output bits 16 upwards (TRM), not from the
  highest ones as the IDF text says; ours lay on 23…31. Corrected version not tested. [Open]

### 8.4 Second stage and scaling

- R > 32: a second CIC2 with R2 = dr / 32 at the low rate. Together exactly one CIC2 with R = dr (noble identity).
- int16 output = raw × 32: shift by `2·log2(dr) − 5` (`>> 11` at dr 256). Full scale ±512 raw = ±16 384.
- int8 = int16 >> shift (default 7), rounded (`+ (1 << (shift−1))`) and saturated to −128…127. [HW]

### 8.5 Halfband stages (optional, dr 256)

Chain: CIC2 R = 32 (625 kSa/s) → CIC2 R = 2 with `>> 7` (gain 4 · 1024 → raw × 32; 312.5 kSa/s) → `hbw` (156.25 kSa/s)
→ `hbf` (78.125 kSa/s). Q14 coefficients from scipy `remez`, centre tap 0.5 (`× 8192`), round `+ 8192`, `>> 14`; only
odd-offset side taps are stored. [HW]

| Filter | Taps | Pass / stop (of its input rate) | Ripple | Stop band | Q14 side taps |
|---|---|---|---|---|---|
| `hbw` (11) | 11 | 0.1 / 0.4 | 0.006 dB | 68.5 dB | `4892, −952, 159` |
| **`hbw7`** | 7 | 0.1 / 0.4 | 0.073 dB | 47.4 dB | `4755, −694` |
| `hbf` (31) | 31 | 0.2 / 0.3 | 0.025 dB | 56.8 dB | `5172, −1612, 844, −488, 282, −154, 76, −34` |
| **`hbf23`** | 23 | 0.2 / 0.3 | 0.097 dB | 45.0 dB | `5161, −1580, 796, −431, 223, −118` |
| `hbf27` | 27 | 0.2 / 0.3 | 0.048 dB | 51.1 dB | `5167, −1598, 823, −462, 255, −130, 63` |

Chain variants (probe `STREAM … fir`, `FIRTEST n dr variant`): **1** = `hbw` + `hbf` (11 + 31), **2** = `hbw7` + `hbf23`,
**3** = `hbw7` + `hbf27`. Ripple and stop band are those of the quantised Q14 coefficients (calculation). The short
filters use plain rounding (DC gain off by < 0.05 dB); forcing the exact DC sum costs ≈ 5 dB of stop band.
**Variant 2 is the chosen default** (lowest load, alias rejection into the usable band equal to variant 1; 8.6, 8.8).

At 156.25 kSa/s (`dr` 128) two chains were built, both bit-exact against the host model: [HW]

- `fir` 2/3 at `dr` 128: CIC2 32 → `>> 5` → `hbw7` at 625 kSa/s → `hbf23`/`hbf27`. This avoids a total CIC2 R = 64,
  which folds into ±62.5 kHz at only −25 dB (calculation). Cost 1.97 / 2.07 cycles per input word; in `STREAM` the
  chain plus output took ≈ 29 000 cycles (max 42 000), the whole harvest ≈ 100 %: **does not fit** (half the
  harvests late, ring overruns).
- **`fir` 4**: CIC2 32 → CIC2 2 → `hbf23` → 156.25 kSa/s. 1.52 cycles per input word. The CIC2 R = 64 limits the
  usable band: it folds into ±48 kHz at ≤ −30.2 dB and into ±50 kHz at −29.6 dB (calculation), so `usable_bw` is
  96 kHz.

- The total CIC2 R = 64 folds the bands around k × 312.5 kHz into ±31.25 kHz at ≤ −38.5 dB (calculation).
- probe: `FIRTEST n dr variant`: bit-exact against an integer host model for every chain variant. [HW]
- Cost per output (first design, 39-tap `hbf`): `hbw` ≈ 76 cycles, `hbf` 170–210; the final 31-tap `hbf` is cheaper. A halfband directly at 625 kSa/s was too expensive,
  hence the CIC2 R = 2 stage. Chain cost of the final design, measured standalone (`FIRTEST`, input in several pieces): **1.84 cycles per input word, ≈ 22 000 cycles per 12 000-word harvest**. Inside `STREAM` (one call per harvest) the same work plus output formatting measured 18 100 cycles (table below). [HW]
- Chain cost per input word (`FIRTEST`, standalone, all three variants bit-exact against the host model): variant 1
  1.79, **variant 2 1.51**, variant 3 1.56 cycles. Variant 2 saves ≈ 3 400 cycles per 12 000-word harvest. [HW]

**Product code** (`firmware/components/espiq_dsp`, measured 2026-12-22 with a temporary benchmark: 12 000 words in blocks
of 2048, 200 passes, interrupts masked, words read from bank 1, engine and radio off). Output identical to the host
build for every chain. Load = share of the 12 cycles per word at 20 MSa/s: [HW]

| Chain | Cycles per word, mean / max | Load |
|---|---|---|
| CIC2 R = 32 alone | 8.97 / 8.97 | 74.7 % |
| CIC2 32 → CIC2 8, ci16 (no halfbands) | 9.74 / 9.75 | 81.2 % |
| profile 0: CIC2 2 + `hbw7` + `hbf23`, ci16 | 10.54 / 10.55 | 87.8 % |
| profile 0, ci8 | 10.55 / 10.55 | 87.8 % |
| profile 1: CIC2 2 + `hbf23`, ci8 | 10.62 / 10.63 | 88.5 % |

From the heap in bank 0 every chain takes 0.1 cycles per word more. The conversion to the wire format is included
(0.09 cycles per word in profile 0, 0.17 in profile 1). Bank switching, framing and USB are not.

### 8.6 Measured loads

`LOOP` (no USB, 20 harvests per line unless noted): [HW]

| Rate | Processing | Cycles/word | Load (max) | Late harvests |
|---|---|---|---|---|
| 20 MSa/s | read only (W = 64) | 9.1 | 80 % | 0 |
| 20 MSa/s | old per-word CIC2 | 20.3–21.9 | 205–211 % | 17–18 |
| **20 MSa/s** | **`cic2f`** (20 + 60 + 60 harvests) | **8.9–9.8** | **76–84 %** | **0** (rate 20.0002 MSa/s) |
| 40 MSa/s | `cic2f` | 10.1 | 188 % | 39 |

`STREAM 2 1600 600 fmt shift dr [fir mode]` (20 MSa/s, P = 600 µs = 144 000 cycles, 1600 harvests ≈ 1 s, 5240 MHz),
driver-mode USB: [HW]

| Format | dr | Output | Host rate | Work mean / max | Late | Lost |
|---|---|---|---|---|---|---|
| int16 | 256 | 78.1 kSa/s | 334 kB/s | 85 % / 93 % | 0 | 0 (2 runs) |
| int8 | 128 | 156 kSa/s | 335 kB/s | 86 % / 93 % | 0 | 0 (2 runs) |
| int16 | 128 | 156 kSa/s | 647 kB/s | 95 % / 101 % | 0 | 0 (at the limit) |
| int8 | 64 | 312 kSa/s | 643 kB/s | 98 % / 129 % | 16 | 7 packets |
| int16 | 32 (4 MSa/s in) | 125 kSa/s | 529 kB/s | 17 % / 21 % | 0 | 0 |

Profile per harvest (`@PROF`: bookkeeping, CIC2 kernel, second stage/FIR, packet + USB), dr 256, int16, mean (max): [HW]

| Mode | FIR | Kernel | 2nd stage / FIR | USB | Total | Late / lost |
|---|---|---|---|---|---|---|
| 0 normal (driver) | off | 112 700 (138 500) | 4 800 | 4 400 (8 300) | 85 % (103 %) | 0 / 0 |
| 1 IRQs masked in compute (test) | off | 107 300 (109 700) | 4 800 | 4 700 | 81 % | 0 / **339 packets** (driver ISR cannot send) |
| 3 scheduler suspended | on | 116 300 (168 700) | 18 100 | 4 400 | 96 % (136 %) | 24 / 0 |
| 0 normal | on | 116 200 (169 200) | 18 100 | 4 400 (11 100) | 96 % (136 %) | 11 / 0 |
| **4 IRQs masked, polled FIFO** | **on** | 114 200 (119 500) | 18 100 | **290** (350) | **92 % (100–102 %)** | **0 / 0 (5 runs)** |
| **4** | off | 111 500 (125 800) | 4 700 | 290 | **81 % (93 %)** | 0 / 0 (2 runs) |

Halfband variants in mode 4 (`STREAM 2 1600 600 0 7 256 <variant> 4`, 3 runs each): [HW]

| Variant | Total mean | Total max | Late / lost |
|---|---|---|---|
| 1 (11 + 31) | 92.5 % | 100–107 % | 0 / 0 |
| **2 (7 + 23)** | **90.4 %** | **96–98 %** | 0 / 0 |
| 3 (7 + 27) | 91 % | 98.5–100 % | 0 / 0 |

The maxima come from the FIFO pump, not from the CIC2 or the halfbands. With the pump timed separately (`@PROF` field
`pump`, `@PROF2`, 10-minute run below): CIC2 kernel 108 400 cycles mean, 111 000 max, **≤ 9.10 cycles per word in
every harvest**, 11 770–12 230 words per harvest; pump 6 000 mean, **16 700 max**. The pump writes the FIFO byte by
byte (≈ 30 cycles per byte; 200 bytes per harvest at 78 kSa/s ci16 ≈ 6 000 cycles). Its maximum is a catch-up: after
a host-side pause each of the six pump calls inside the kernel moves a full 64-byte packet. Variant 2 leaves a 2–4 %
worst-case reserve; a late harvest is absorbed by the ring (L = 15 000 words ≈ 1.25 harvests at P = 600 µs).

**10-minute run** (`scripts/longstream.py --secs 600`: 2440 MHz, gain 76, no carrier, variant 2, mode 4, 1 000 000
harvests, interrupts masked for the whole 10 minutes): 1 000 000 frames without a gap, 0 late, 0 ring overruns,
0 queue drops, work 90.6 % mean / 99.4 % max. Noise power 58.4…59.3 dB and DC (I −453…−323, Q +263…+411) stable
over the run, one 10 s block with a short strong signal (max |v| 15 244, external). The chip, PHY and USB-Serial/JTAG
survive 10 minutes with masked interrupts. [HW]

Software queue of the polled mode (`sq`) [HW]:

| Queue | Result (30–60 s runs) |
|---|---|
| 8 KiB internal (≈ 24 ms) | 70 packets dropped in 30 s: the host side (usbip, WSL) pauses for longer at times |
| 64 KiB in PSRAM | no drops, but the kernel slowed to up to 30.8 cycles/word: 270 late harvests, 5 ring overruns |
| **16 KiB internal (≈ 50 ms)** | 0 drops in 30 s and in 10 minutes at 78 kSa/s; 32–318 drops in 60 s runs at 156 kSa/s ci8 (same byte rate), so host pauses > 50 ms occur |

32 KiB did not fit the internal heap (≈ 44 KiB free); the queue has to be allocated before the filter buffers
(fragmentation). PSRAM traffic during the stream slows the kernel's bank reads: hot buffers stay internal. How deep
the queue must be depends on the host, not the chip; see section 14.

**ESPIQ: 16 KiB internal plus a spill queue of 256 KiB in PSRAM**, used only while the internal one is full or the spill
queue is not yet empty. PSRAM at 80 MHz instead of the 40 MHz of the table above. The host's reader was held with
SIGSTOP during a 5 s stream: [HW]

| Queue | Load, profile 0 / 4 | Lost with a pause of 100 / 300 ms |
|---|---|---|
| 16 KiB internal only | 91 % / 95.5 % | profile 0: 2 816 samples at 100 ms, 10 752 at 200 ms |
| 256 KiB in PSRAM only, 40 MHz | 95.4 % / overruns | profile 4 loses without any pause |
| 256 KiB in PSRAM only, 80 MHz | 93.6 % / overruns | profile 0: none at 600 ms; profile 4 loses without any pause |
| **16 KiB internal + spill, 80 MHz** | **91.2 % / 95.3 %** | **profiles 0, 1, 5: none; profile 4: 2 808 / 8 892** |

Profile 4 has too little time left to empty the spill queue; the samples are lost as ring overruns after the pause.
Since the BitScrambler does part of the filter (8.3) it loses nothing at 300 ms either. [HW]

**Without the copy** (`espiq_transport/src/frame_out.c`, 2026-12-23): the queue links the BLOC buffers the filter wrote
into, 16 of the default size in internal RAM, then buffers in PSRAM. The load stays the same within 0.3 percentage
points (the copy was only 0.3 %), 3.7 KB of internal RAM become free, and pauses of 300 ms lose nothing in profiles 0, 4
and 5. [HW] At stream start the memory is cut into buffers of the frame size in use, so no size wastes any.

156.25 kSa/s ci8 in mode 4 (`STREAM 2 100000 600 1 7 128 <fir> 4`, 60 s): [HW]

| Chain | Kernel | Chain + output | Total mean / max | Late / overruns |
|---|---|---|---|---|
| `fir` 2 (hbw7 at 625 kSa/s + hbf23) | 91 800 | 28 900 (42 500) | ≈ 100 % / 135 % | 49 985 / 12 462 |
| `fir` 3 (hbw7 + hbf27) | 89 300 | 30 100 (45 500) | ≈ 100 % / 140 % | 43 015 / 14 266 |
| **`fir` 4 (CIC2 2 + hbf23)** | 108 800 | 17 100 (18 100) | **92 % / 104 %** | **0 / 0** |

In driver mode about 15 000 cycles per harvest go to the driver: the ring-buffer copy (≈ 4 400) and USB interrupts
during compute (mean 5 000–9 000, spikes up to ≈ 50 000 cycles = 200 µs, also with the scheduler suspended). Mode 4
removes both. In mode 4 the kernel is fed in 2048-word pieces with a FIFO pump in between. [HW]

→ capability: rx output 78 kSa/s ci16 (CIC2 + halfband variant 2, 2–4 % worst-case reserve, or CIC2 alone) or
156 kSa/s ci8 (CIC2 + `hbf23`, `fir` 4, or CIC2 alone) from 20 MSa/s; 156 kSa/s ci16 at the limit; 312 kSa/s ci8
does not fit.

> Trap: a third-order CIC in a plain C per-word loop cost 68.6 cycles/word (twelve state variables, register spills),
> far more than linear scaling suggests. Boxcar and CIC2 per-word loops are also far slower than `cic2f`.

### 8.7 Signal quality of the decimated stream (HackRF CW, gain 76, 5500 MHz)

script: `hrf20.py inband`, `alias`. [HW]

- **In band** (CW at +20 kHz): line at +19.6 kHz, 36–40 dB over median in all settings. Phase step at 1599 packet
  boundaries +0.013 ± 0.24 rad (dr 256) and +0.002 ± 0.37 rad (dr 128), the same as at arbitrary points.
- **Out of band** (strongest output line relative to the in-band carrier):

| Carrier | 4 MSa/s, dr 32 (±62.5 kHz) | 20 MSa/s, dr 256 (±39 kHz) | 20 MSa/s, dr 128 int8 (±78 kHz) |
|---|---|---|---|
| +50 kHz | −3.7 dB (in band) | **−11.5 dB, folded to −29 kHz** | −2.4 dB (in band) |
| +80 kHz | **−12.4 dB, folded to −46 kHz** | floor | −7.6 dB, folded to −77 kHz |
| +120 kHz | floor | floor | **−21.6 dB, folded to −37 kHz** |
| +200 kHz … +6.4 MHz | floor | floor | floor |

"Floor" = no line above the receiver's fixed spurs at ≈ −27 dB (measurement limit). The weak spot of CIC2-only output is
1.3–2 × the band edge (−8…−12 dB). The halfband chain (8.5) addresses that; see 8.8.

### 8.8 Alias rejection of CIC2 alone vs CIC2 + halfbands (HackRF, both bands)

`scripts/hrf20.py --mhz <f> cal firalias`: 20 MSa/s → 78.125 kSa/s ci16, `STREAM 2 300 600 0 7 256 <fir> 4` (polled
mode), 300 harvests per point, carrier stepped from +20 kHz (reference, in band) outward. Measured is the line power
**at the position the carrier must fold to** (±400 Hz), relative to the reference. "≤ x (floor)" = no line there
(< 12 dB over the median); x is then the noise in the window. The pass band of the halfband chains is ±31.25 kHz, their
stop band starts at ±46.9 kHz (output Nyquist ±39.06 kHz). [HW]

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
carrier at all, `--dry`); the +80 kHz and +400 kHz points fold onto them and are left out of the table. At 2440 MHz a
fixed line sits at the calibration position (nominal 2440.000 MHz on the HackRF clock, ≈ 9 dB below the reference
after the HackRF was re-attached); measuring at the fold position instead of the strongest line removes it from the
result. 96 runs, one with 4 frames missing on the host side (`late` 0, so no chip-side loss; 24 repeat runs of
variant 2 clean); no late harvest in any run.

Results [HW]:

1. All three halfband variants remove the CIC2's near-band weakness: interferers that fold into `usable_bw` (from
   ≥ 46.9 kHz) are at ≤ −41 dB at 2440 MHz (−12…−25 dB with CIC2 alone), mostly below the floor. The worst
   measured case for every variant is the analog filter at ±20 MHz (≈ −38.5 dB), which no digital filter changes.
2. The variants differ only in the transition band (39–46.9 kHz), which folds to 31.25–39 kHz, outside
   `usable_bw`: −31 dB (1), −29.5 dB (3), −27 dB (2) at +45 kHz.
3. Usable band: ±31.25 kHz (−1.2…−1.7 dB at 35 kHz, so ≈ ±35 kHz with ≤ 2 dB droop).
4. → capability, **profile 0 = CIC2 + HB variant 2** at 78.125 kSa/s: `usable_bw` 62.5 kHz, `alias_cdb` 3850
   (38.5 dB, analog filter at ±20 MHz), 2–4 % worst-case CPU reserve (8.6). CIC2 alone at 78.125 kSa/s:
   `alias_cdb` ≈ 1100 (folding from +50 kHz at −11 dB); it stays available as a non-default profile.
5. **Caveat for 5 GHz:** the 38.5 dB are measured at 2440 MHz only. At 5500 MHz no fold into `usable_bw` was seen, but
   the floor limits the proof to ≈ 26–36 dB depending on the point (≈ 30 dB at ±20 MHz, section 5.2). That profile 0
   reaches 38.5 dB, or at every point the 30 dB required by `PLAN.md` 1, in the 5 GHz band is therefore not shown
   by these runs. Section 8.9 closes most of this gap.

156.25 kSa/s ci8 (`dr` 128), 2440 MHz, same method; usable band ±48 kHz (8.5): [HW]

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


### 8.9 ESPIQ firmware: continuous RX

`chips/esp32c5/rx.c` and `espiq_core/src/stream.c`, measured 2026-12-22/23. Differences from the probe's `STREAM`: a
harvest starts as soon as 8192 words are there, not on a fixed period (45 % of the ring stays free for delays); host
commands are executed between harvests; lost ring passes are found by the clock (3.6) and advance the sample index.

| Profile | Load, mean | One CIC2, CPU alone | Longest harvest with commands and retunes (full ring: 180 000 cycles) |
|---|---|---|---|
| 0 (78.125 kSa/s ci16) | 67.5 % | 91.3 % | 100 000 (without) |
| 1 (156.25 kSa/s ci8) | 68.0 % | 92.0 % | 138 000 |
| 4 (156.25 kSa/s ci16, experimental) | 70.3 % | 95.5 % | 128 000 |
| 5 (312.5 kSa/s ci8, with halfband, experimental) | 76 % | impossible | 153 000 |
| 6 (416.667 kSa/s ci8, with halfband, experimental) | 91.5 % | impossible | 129 000 |

All [HW]. The load is the CPU time from a harvest's start to its end without the waiting for the BitScrambler, during
which the transport is served. In profile 6 the FIFO is filled mostly inside that time, in the others mostly outside.

The load includes filter, framing, FIFO and command polling, without `DATA_CRC`. `DATA_CRC` added 2.2 percentage points
in profiles 0 and 1 (measured with the previous kernel: 93.1 → 95.3 % and 93.8 → 96.0 %, no loss in runs of 10 s). [HW]

**Block size.** The USB FIFO takes one 64-byte packet per call and is served once per filter block, so the block limits
the data rate. Profile 4 loses samples with 2048 words per block (98.3 % load without loss with 1536, 99.0 % with 1280,
99.9 % with 1024; previous kernel). ESPIQ used 1536, since the pairs 768. 312.5 kSa/s with a halfband
lost 8…18 % at every size (kernel without BitScrambler). [HW]

**USB limit under full filter load**, with the first BitScrambler version: profile 5 forced to ci16 (1.25 MB/s offered,
lab firmware without spill queue), payload that reached the host in 7 s: [HW]

| Words per block | Payload at the host | Load |
|---|---|---|
| 1536 | 757 kB/s | 73.6 % |
| 1024 | 798 kB/s | 75.2 % |
| 768 | 826 kB/s | 78.0 % |
| 512 | 845 kB/s | 83.1 % |

Writing the FIFO costs ≈ 1 620 cycles per 64-byte packet (25 per byte, 8 % load at 760 kB/s): it takes one register
write per byte. The copy of each frame into the queue costs 0.92 cycles per byte (0.3 % load). [HW]

The FIFO reports room only when the host has fetched all 64 bytes, so every cycle until the next service is lost.
Profile 6 needs 0.84 MB/s: with one call per 768 words 4.6 % of the samples were lost, with a call every 384 words and
between the filter stages none, and at most 7 KB waited. [HW] These calls cost ≈ 7 % load, so only profiles above 0.7
MB/s use them (`espiq_rx_chain_cfg_t.idle`). After a pause of the host the backlog shrinks slowly: a pause of 250 ms
lost nothing, but several in a row can.

- **Counting:** 74 612 294 words in 895 346 631 cycles, which is 12.0000 cycles per word: no word lost over 8 896 bank
  hand-offs. [HW]
- **Boundaries (T4):** temporary diagnostic firmware kept 16 raw words on each side of 177 hand-offs, carrier 2 MHz off
  centre (one sample = 0.62 rad). In the 145 with an undisturbed carrier the step was −0.005 samples in the mean,
  sd 0.13, never above 0.5: nothing lost or doubled. In 7 the HackRF carrier was missing, in 25 it was disturbed. [HW]
- **Quality** (`tests/hw/stream_quality.py`, amplitude 20): orientation correct, 1 kHz steps within ±200 Hz, gain
  0.9…1.2 dB per index step from 40 to 76. [HW]

| Worst fold into `usable_bw` | 2440 MHz | 5500, 5600 MHz |
|---|---|---|
| Profile 0, digital folds (±50 kHz … ±10 MHz) | ≤ −39.1 dB | no line; noise limits the proof to −34.8…−41 dB per point |
| Profile 0, ±20 MHz | −40.2…−42.4 dB | −40.3…−42.9 dB, as attenuation of the analog filter at 80 MSa/s; at the fold itself HackRF spurs (−13…−17 dB) hide it |
| Profile 1 | −30.7…−33.5 dB (±270 kHz) | −32.6 dB (−270 kHz, amplitude 40) |
| Profile 4 | −31.2…−32.6 dB (±270 kHz) | −31.4, −31.5 dB (+270 kHz, amplitude 40) |
| Profile 5 without halfband (until 2026-12-23) | −17.6…−18.7 dB (±220 kHz) at amplitude 40 | −17.1…−17.7 dB at amplitude 40 |
| Profile 5 with halfband, amplitude 40 | −31.3 dB (−540 kHz) at 2494 MHz | −33.0, −30.9 dB (−300 kHz) |
| Profile 6, amplitude 40 | −32.1 dB (+715 kHz) at 2494 MHz | −31.7, −30.9 dB (−715 kHz) |

  So at 5 GHz the limiting mechanism of profile 0, the analog filter, reaches the 38.5 dB as well, and the 30 dB
  required by `PLAN.md` 1 hold at every point measured. [HW]
- **Wi-Fi in the wide profiles:** at 2440 and 2450 MHz the level of the carrier jumped by up to 9 dB between single
  captures of profiles 5 and 6 (20…26 ms long), and with it the worst fold (−29.7 dB). At 2494 MHz, above the Wi-Fi
  channels, and at 5 GHz it stayed within ±0.2 dB. So strong Wi-Fi bursts disturb the analog input there. [HW]
- **Foreign signals:** Wi-Fi devices nearby disturb single measurements (once a foreign line was taken for the carrier).
  Repeat a doubtful one with `--amp 40`: a real fold keeps its distance to the carrier, everything else moves away. At
  5500 MHz amplitude 20 is not always enough to prove 30 dB (noise −28…−32 dB), amplitude 40 is (−35…−37 dB). [HW]
- **8 bits and weak signals:** the noise can be far smaller than one ci8 step (128 of ci16): sd 43 at gain 70 and 81 at
  gain 76 in profile 4 at 2440 MHz, 23 in quiet moments. ci8 then shows up to 309 equal samples in a row; ci16 data
  rounded to 8 bits on the host does the same, so the receiver is alive. In profile 5 at
  5500 MHz a line of −54 dBFS at gain 60 shows at −62 dBFS or not at all; profile 0 in ci16 shows it correctly. [HW]
- The C5's own lines at ±8.1 kHz reach −31…−35 dB relative to the test carrier at 5500 MHz. [HW]
- **Commands during a stream:** `PING` round trip mean 1.6 ms, max 5.3 ms. A live `FREQ` costs ≈ 2 ms of samples in the
  mean, 3.3 ms at most (waiting samples, ring stop, tune, restart). [HW]

**Endurance (T6)**, 10 minutes per output format, every sample index checked by the host (`tests/hw/rx_stream.c`): [HW]

| Run | Samples | Gaps, dropped, missed deadlines |
|---|---|---|
| Profile 0, ci16, 2440 MHz | 46 874 624 | 0 |
| Profile 0, ci8, 5500 MHz | 46 874 624 | 0 |
| Profile 1, ci8, 2440 MHz | 93 747 200 | 0 |
| Profile 5, ci8, 5500 MHz, final firmware of 2026-12-22 | 187 496 960 | 0 |
| Profile 4, ci16, 2440 MHz, same | 93 748 736 | 0 |
| Profile 1, ci8, 2440 MHz, same | 93 749 760 | 0 |
| Profile 0, ci16, 2440 MHz, same, first run | 46 874 624 | 256 dropped: the 16 KB USB queue was full, i.e. the host read nothing for about 50 ms; cause on the host not proven |
| Profile 0, ci16, 2440 MHz, same, repeated | 46 874 368 | 0 |
| Profile 4, ci16, 2440 MHz, BitScrambler + spill queue, 2026-12-23 | 93 749 760 | 0 |
| Profile 5, ci8, 5500 MHz, same | 187 500 032 | 0 |
| Profile 6, ci8, 5500 MHz, pair filter, 2026-12-23 | 249 997 312 | 0 |
| Profile 6, ci8, 2440 MHz, same | 249 993 216 | **6 656 dropped** (16 ms), 0 missed deadlines; cause not proven, see below |
| Profile 6, ci8, 2440 MHz, repeated with the PC otherwise idle | 249 992 704 | 0 lost, 0 missed deadlines |
| Profile 5, ci8, 5500 MHz, same | 187 494 400 | 0 |
| Profile 0, ci16, 2440 MHz, same | 46 874 368 | 0 |

Profile 6 needs 0.83 MB/s of the ≈ 0.85 MB/s that USB-Serial/JTAG carries. After a host pause the queue therefore empties
only slowly, and several pauses add up until the queue is full. That fits the loss above (the CPU was never late), but it
was not observed directly [Hyp]. Profile 6 stays experimental.

The runs up to the repeated one had the 16 KB queue without the spill queue (8.6). In an
earlier 10-minute run of profile 0 the longest harvest took 100 800 cycles and the USB queue held at most 4 208 of
16 384 bytes.

> Trap: `adctrig` prints through stdio. With interrupts masked the stdio lock calls `abort()`. Call it before masking.

> Trap: `phy_set_chanfreq` while the ring runs hangs the chip, with interrupts masked or not. Stop the ring first
> (`DUMP_CTRL = 0`), tune, start it again. [HW]

> Trap: FreeRTOS catches up on every tick missed while interrupts were masked, ≈ 0.53 µs each at 1000 Hz. The first
> retune after 240 s of streaming lost 122 ms that way. Its counter (systimer counter 1) therefore stands still while
> interrupts are masked; the gap is then 1.1 ms after 1…32 s alike. [HW]

> Trap in the test setup: under WSL2 `CLOCK_MONOTONIC` ran 7.4 % fast for hours while the system time was being
> corrected, which looked like 6.5 % missing samples. Measure rates against `CLOCK_MONOTONIC_RAW`.

One unexplained event: a single capture at 5600 MHz contained almost constant samples (2026-12-22). It did not come back
in more than 1 500 captures; the tests now report and keep such a capture. [Open]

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

`vTaskDelay(1)` polling instead of a blocking read: at most 460 kB/s.

The limit is the driver, not the port: reading the FIFO directly gives 900–928 kB/s (10.9). [HW]

→ capability: chip → host ≈ 0.8 MB/s, host → chip ≈ 0.5 MB/s with the driver, ≈ 0.9 MB/s without.

### 9.3 Polled mode (interrupts masked)

Used by `STREAM` mode 4 (RX) and `TXF` (TX). [HW]

- Mask interrupts for the whole stream (`portSET_INTERRUPT_MASK_FROM_ISR()` … `portCLEAR_INTERRUPT_MASK_FROM_ISR()`).
- TX direction: queue packets in an internal-RAM software queue (probe: 8 KiB, allocated before the engine starts). Pump
  it from the loop: if `usb_serial_jtag_ll_txfifo_writable()`, `usb_serial_jtag_ll_write_txfifo(p, ≤ 64)`, then
  `usb_serial_jtag_ll_txfifo_flush()`. Pump between 2048-word kernel pieces and while waiting for the next harvest.
  Cost per harvest ≈ 290 cycles (driver: ≈ 4 400 plus interrupts). After the stream, drain the queue (probe: ≤ 0.5 s),
  then unmask.
- `usb_serial_jtag_ll_write_txfifo` reads the status register before every byte: ≈ 56 cycles per byte including the
  caller. Writing `USB_SERIAL_JTAG.ep1.val` directly, up to 64 bytes after one `txfifo_writable()`, brought the load of
  the whole receiver from 96 to 93 %. It is safe if every write ends with a flush: the FIFO then reports room only after
  the host fetched all of it. [HW]
- RX direction: `usb_serial_jtag_ll_read_rxfifo(buf, n)`. **Reading 64 bytes at once costs ≈ 5 500 cycles (≈ 86 cycles
  per byte)**, which at 1 MS/s pacing delays 23 output slots. Read **1 byte per output slot** (≈ 86 of ≈ 210 spare
  cycles). An empty poll costs ≈ 28 cycles.
- A 32-byte status write costs ≈ 2 300 cycles on average (max ≈ 7 000).
- Before entering the masked loop: `usb_serial_jtag_wait_tx_done()` and drain the driver's RX buffer. After leaving it:
  drain the hardware RX FIFO (`usb_serial_jtag_ll_rxfifo_data_available`).
- **Never touch the FIFOs while the driver ISR is active.** Probe `TPUT 1` (direct FIFO writes with the driver installed
  and interrupts enabled) hung the chip until a reset over the UART bridge.
- Masking interrupts while still using the driver loses packets (mode 1: 339 lost).

### 9.4 Other measured costs

| Operation | Cost | Tag |
|---|---|---|
| `usb_serial_jtag_read_bytes(256 B, 0)` inside a 1 MS/s loop | mean 258–332, max 985–5 702 cycles (≤ 25 µs) | [HW] |
| driver `usb_serial_jtag_write_bytes` of a 32-byte status from a hot loop | up to 18 000 cycles, plus long after-effects: unusable in a paced loop | [HW] |
| ESPIQ firmware, BLOC `bloc_alloc` + `bloc_set_len` + `bloc_add_header` + `bloc_release` (1036-byte blocks, code in flash) | mean 87, max 836 cycles (first call: cache miss); ≈ 400 bytes of code for the functions used | [HW] |
| ESPIQ frame header (`espiq_frame_finish`, CRC-8) | ≈ 100 cycles | [HW] |
| ESPIQ CRC-32 over 1024 bytes (4-bit table, 64 bytes) | 16 500 cycles ≈ 16 cycles/byte: too slow for `DATA_CRC` at stream rates; a 1 KiB table or the ROM CRC is to be measured (phase 1) | [HW] |
| ESPIQ `PING` round trip, host → C5 → host (driver mode, Linux over usbip) | mean 0.77 ms, max 1.35 ms (200 pings) | [HW] |

> Corrected belief: a "71 ms stall in the USB read" during the first TX stream test was not USB. It was the PSRAM ring
> (each 256-B PSRAM write ≈ 32 µs against a 16 µs budget) plus the task watchdog printing.

---

## 10. TX

### 10.1 Vendor library facts

- `dactrig` (0x5c bytes) only fills `0x40830000..0x4083ffff` with a ramp (`(i >> 3) + 0x100`), waits 10 ms and prints a
  line. It touches no register. `fedump_wr_txmem`, `fedump_rd_txmem`, `fedump_rd_rxmem` are empty (`ret`). [RE]
- Tone and frame tools exist: `phy_start_tx_tone_step`, `start_tx_tone`, `esp_phy_wifi_tx_tone`, `tx_a_frame`,
  `test_tx_frame`, `set_tx_pwr_index`, `phy_dumptone_test`, `phy_dac_rate_set`, `phy_dac_scale_set`. [RE]
- `phy_set_txclk_en(en)` / `phy_set_rxclk_en(en)`: `0x600a0890` bits `[17:16]` / `[15:14]` = `en ? 3 : 0`. [RE]
- `phy_force_rx_gain`: `0x600a702c` `[31:24]` index, bit 23 force. [RE]
- `phy_pbus_force_test(blk, mode, val)`: `0x600a0884 = (v & ~0x1fffc) | (mode << 15) | (val << 6) | (blk << 2) | 2`. [RE]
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

- Chain-on takes ≈ 100 ms. Do it before the host starts streaming; with the driver active, bytes arriving during that
  time were lost. [HW]
- **After chain-on the backoff argument has no effect** on the level (160/200/240 within ±1 dB at amplitudes 25, 50,
  100 and 400). Only the digital amplitude sets the level. [HW]
- Playback does **not** radiate while the tone is still running (tone not stopped). [HW]
- The earlier variant (`tone(0)` after 100 ms plus `0x600a0890[11:8] = 0xe`) also radiates but is not needed. [HW]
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
- **Owner switch during playback** (`0x10200 → 0x10400` after 400 ms, same tone and phase in both banks): phase step per
  205 µs block rms 0.033 rad (0.029 without the switch), max 0.138 rad, no outlier above 0.25 rad (≈ 2.5 samples). Grossly
  phase-continuous when the new bank holds the continuation; single-sample resolution not reached. [HW]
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

Linear within ≈ 2 dB from 6 to 100; saturation and harmonics at 400. **Linear range: amplitude below ≈ 150 (≈ 30 % of the
10-bit range).** Probe TX commands cap the amplitude at 200 (paced paths clamp to ±200). [HW]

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
  −36 dBc, nothing else above −34 dBc. At LNA 0 / VGA 0 the HackRF's own image was only 3.6 dB below the main line.
- The probe allows only 5180, 5200 and 5240 MHz on 5 GHz (5150–5250 MHz; EU indoor only), amplitude ≤ 200,
  duration ≤ 1.5 s. Only 5240 MHz was transmitted. DFS (5500 MHz) and 5745–5825 MHz were never transmitted.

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
`TXB`: one loop iteration (linear interpolation + register write) costs 27 cycles in isolation, with or without the chain
on. [HW]

→ capability: tx continuous paced output up to 4 MS/s (hold images −25…−31 dBc without further interpolation).

### 10.8 Streamed TX from the host

Findings from `TXS` and `TXF` (framed, credit-controlled stream; probe-only format;
host client `scripts/txf_host.py`) [HW]:

- **Ring in a bank, not in PSRAM:** with owner = 0, bank 1 (`0x40820000`, 128 KiB = 32 768 ci16 samples) is fast SRAM
  and free during paced TX. Bank-RAM writes (342 cycles per 256 B) and reads (289) are uncritical. A PSRAM ring cannot
  keep up (2.6).
- **Neither the radio nor the DC writes slow down USB reading** (`TXD 7`: 505–510 kB/s with the chain on or off).
- **Without flow control the host stream is lost:** a full ring stops reading, the driver buffer overflows (70–90 % of
  bytes arrived at 400 kB/s). Host pacing from Python/WSL is too uneven. Credit-based flow control (chip reports its
  fill level) is required.
- **Pre-buffered bursts** (`TXS … pre=1`, up to 250 000 samples in PSRAM, then play): 62.5 kSa/s × 16 = 1 MS/s, 3 s,
  0 underruns, 2 999 985 of 3 000 000 outputs, duration 3.0000 s, carrier phase step rms 0.047 rad per 205 µs block, no
  outlier except at the start.
- **`TXF` loop** (interrupts masked, FIFOs polled, linear interpolation ×`interp`, output clamp ±200, status every 5 ms,
  RWDT fed every 1024 outputs): frames and credit verified with `under=0 lost=0 late=0 crc_err=0` at 62.5 kSa/s ×16
  (ci16) and 62.5/125 kSa/s ×16/×8 (ci8, ×256 on the chip). **250 kSa/s ci8 (500 kB/s) fails: host → chip is at its
  limit**, so ≈ 200 kSa/s ci8 is the practical bound. 125 kSa/s ci16 is untested [Open].
- **Phase quality:** the 64-byte FIFO read was the cause of phase errors (step rms 0.37–0.47 rad, 78 % of outputs on
  time). With 1 byte per slot: 16 bit 98.6 % on time, 146 outliers > 0.25 rad in 14 466 blocks, step rms 0.087 rad;
  8 bit 98.7 %, 99 outliers, 0.072 rad. Without any USB service (ring prefilled): robust spread 0.020 rad. The remaining
  late outputs (status ≈ 9.5 µs every 5 ms, frame ends) are not broken down yet [Open]. script: `phase2.py`.
- **Fault injection** at the chip (3 s, 733 frames): every 50th frame dropped → `lost` = 14 × 256, timing exact; every
  40th duplicated → `late` = 18 × 256, data unchanged; one flipped bit in every 60th → `crc_err=12`, those frames zeroed;
  host stall 100 ms → no underrun (190 ms lead); host stall 400 ms → dead-man stop after 200 ms without a frame, chain
  off. Host-side receiver test: `tests/txf_test.c`.
- Without a time limit, a sender with missing data ran on indefinitely (line 92 dB over noise until reset). Every TX path
  needs a dead-man timeout plus the RWDT.
- Reserve at 1 MS/s output: ≈ 14 %. [HW]

→ capability: tx stream from the host ≤ ≈ 100 kSa/s ci16 or ≈ 200 kSa/s ci8 input, interpolated to ≤ 1 MS/s (verified
at 1 MS/s output).

### 10.9 Streamed TX through the playback engine (firmware)

The firmware does not pace the DC register (10.7). It plays a ring of 15 360 words through both banks at 40 MSa/s
(`HALF`); code: `chips/esp32c5/tx.c`, `espiq_dsp/src/tx_interp.c`. All values [HW] at 240 MHz unless tagged.

**Ring.** The engine plays one bank while the CPU fills the other. Both hold the same 768 words around the hand-off
(overlap), so the owner may change anywhere in there: a shift of ± 600 words left no phase step. A tone whose period
fits the ring hides stale samples, so the test tone has 7 samples per period.

**Timer.** The hand-off is timed by a gptimer. With automatic reload it loses 2.4 ticks per period and drifts out of the
overlap (8365 of 8681 hand-offs late). With a free-running counter and absolute alarms: late 0, smallest margin
192–252 words.

**Interpolation.** Two halfbands, then linear ramps to 40 MSa/s. Cycles per input sample: 280 for ci16, 197 for ci8
(before both I and Q were packed into one register); ramps per point: 242 (16 steps of 8 words), 132 (8 × 8), 67 (4 ×
8). The BitScrambler cannot write the ramps: the AHB carries at most 40 M words/s, 44.4 M would be needed. [HW-derived]

**USB.** The FIFO holds one packet of 64 bytes, and the host can only send the next one when it is empty. At 833 kB/s a
packet may wait ≈ 8 µs. So the engine's interrupt also takes packets, every 4 µs, while it writes the ramps. Reading the
packet length from the length register instead of asking before each byte: 24 instead of 42 cycles per byte. A receive
loop without a transmitter reaches 928 kB/s without a wrong byte.

| Profile | Load of the output interrupt | 2440 MHz | 5240 MHz |
|---|---|---|---|
| 0: 78.125 kSa/s ci16 | 53–60 % | pass | pass |
| 1: 156.25 kSa/s ci8, 4: ci16 | 72–73 % | pass | pass |
| 5: 312.5 kSa/s ci8 | 75–76 % | pass | pass |
| 6: 416.7 kSa/s ci8 | 83 % | pass (with large writes, below) | pass |
| 2: loop 20 MSa/s, 3: loop 80 MSa/s | – | pass | pass |

"Pass" is `tests/hw/tx_signal.py` with 7 s per streamed profile at −14 dB: frequency, unbroken phase, no lost sample,
carrier gone afterwards. The level follows `DIG_GAIN` (two steps of 6 dB: 5.5–6.8 dB at 2440 MHz, 5.1 and 6.3 dB at
5240 MHz). When the host process is killed, the carrier is gone within 0.8 s.

| Relative to the tone | 2440 MHz | 5240 MHz |
|---|---|---|
| Carrier | −26…−50 dBc | −24…−30 dBc |
| Mirror image (HackRF included, 10.5) | −31…−33 dBc | −34…−38 dBc |
| Strongest image at a multiple of the rate, within ± 1 MHz | ≤ −45 dBc | ≤ −45 dBc |

Profile 6 has ramps of only two steps, 12 words each, so there are further images at ± 3.333 MHz. Tone at 160 kHz (the
band edge is 166.7 kHz), 2440 MHz: −27.2 dBc below and −36.2 dBc above the carrier (one measurement each; the
calculation gives −26 dBc for both). `alias_cdb` of this profile is therefore 2600. For the other streamed profiles it
is calculated (3100), not measured at the band edge [Open].

**Write size on the host.** Profile 6 needs 833 kB/s. With one frame of 2 KiB per `write()` only ≈ 409 of 416.7 kSa/s
arrive: the reserve of 63 488 samples shrinks steadily and is used up every 6–8 s. Tests of 5 s do not show that; a run
of 10 minutes had 227 126 samples of underrun. Every write ends with a USB packet that is not full (12 of 64 bytes).

| Frames per write, profile 6, 26 s | Smallest reserve after the start | Underrun |
|---|---|---|
| 1 | used up | 2 211 |
| 4 | 47 355 samples | 0 |
| 8 (the library) | 51 624 samples | 0 |

The smallest reserve is read from every third line of a log with one line per 2 s. An application that hands over less
than 16 KiB at a time loses this advantage. Profile 5 keeps its reserve with single frames too.

**Pauses.** After an underrun the library leaves a gap and builds a new reserve: a pause of 0.3 s in profile 6 cost
79 057 samples of underrun and 24 272 discarded, then the stream went on.

**Watchdog.** With the feeding removed, the RTC watchdog resets the chip during a loop (`RTC_WDT_HPSYS`). The
receiver delivered nothing in that run, so the end of the carrier rests on 2.7.

**Memory.** ≈ 1.2 KB of internal RAM are free when the firmware is ready. Nothing is allocated afterwards.

**Endurance.** Profile 6, 2440 MHz, 10 minutes, 8 frames per write: 250 000 000 samples, 0 lost, 0 discarded, late 0.
The 177 samples of underrun lie behind the last sample, before the stop arrived. Profile 5, the same way: 187 500 000
samples, 0 lost, 0 discarded, 19 samples of underrun, again at the end (the chip's own count of late hand-offs was not
recorded in this run). The other profiles ran for up to 30 s.

→ capability: tx stream from the host up to 416.7 kSa/s ci8 or 156.25 kSa/s ci16, output at 40 MSa/s.

### 10.10 TX safety rules (as practised)

Minimum level, short bursts, HackRF as the receiver at close range, never into an antenna at power. Every radiating
command under the RWDT (2.7), argument limits in firmware (amplitude ≤ 200, duration limits, 5 GHz frequency whitelist),
and a dead-man stop on streams. After a forced RWDT reset the carrier is gone. [HW]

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
  `phy_stop_tx_tone(1)`) the baseband keys the carrier in packet rhythm (287 µs bursts every 746 µs), but **unmodulated**:
  payloads PRBS9, `0xFF` and `0x0F` all sit at the same frequency (±50 kHz, no ±250 kHz GFSK). `esp_btbb_enable()` does
  not change that. Replaying the Nimble controller init (`modem_clock_module_mac_reset`, `esp_phy_modem_init`,
  `esp_phy_enable(PHY_MODEM_BT)`) stops even the bursts. The baseband reports every packet as sent (`ok=N bad=0`). probe:
  `BLETX`, `BLEPKT`, `BTTONE`; scripts: `bletx.py`, `blepkt.py`, `bletrain.py`, `bledec.py`. [HW]
- The real BLE controller (`tools/c5-btdump`) produces real GFSK (68 own advertising packets decoded, AA `0x8E89BED6`,
  whitening `0x66`; script `bleadv.py`). It uses a different engine in `0x600a1800..0x600a1b00` with RAM descriptors. The
  PHY registers `0x600a0400..0x600a0b00` match the probe's idle state except for calibration values. Copying the
  controller's configuration words into the probe did not enable modulation. [HW]
- `esp_phy_bt_tx_tone` (`bt_zb_tx_tone`: `phy_set_freq`, `force_txon_mode`, `phy_start_tx_tone_step`) works: line
  86 dB over median at 2441.990 MHz. It bypasses the BLE baseband. [HW]

→ capability: no BLE packet TX without the BLE controller. BLE-like signals only through IQ TX (section 10).

### 11.2 Other dead ends

| Item | Result | Tag |
|---|---|---|
| Direct USB FIFO access while the driver ISR runs | chip hangs (9.3) | [HW] |
| 4/8/10 MSa/s as continuous input | unfiltered decimation, folds (5.2) | [HW] |
| 40 MSa/s gap-free with filtering | `cic2f` needs ≤ 6 cycles/word; measured 10.1 (188 % load) | [HW] |
| Raw stream to the host | 20 MSa/s × 4 B = 80 MB/s against 0.8 MB/s; on-chip decimation is mandatory | [HW] |
| TX playback on the ESP32-S3 | reported as not radiating although the engine signals "done" (`../ESP32SDR`); on the C5 it radiates | [Ref] / [HW] |
| Vendor IQ playback API | none (`dactrig` stub, empty `fedump_*_txmem`) | [RE] |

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
| RX output to host | 78.1 kSa/s ci16 with halfbands (default, alias rejection 38.5 dB, 62.5 kHz usable) or 156 kSa/s ci8 with `hbf23` (≈ 30 dB, 96 kHz usable); 10 minutes gap-free in polled mode; up to 416.7 kSa/s ci8 (≈ 30 dB, 250 kHz usable; 16 ms lost in one of three 10-minute runs); 125 kSa/s ci16 from 4 MSa/s (aliasing) | §8.6, §8.9 [HW] |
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
| Native only | unreliable as a console: after crashes the port stayed silent and logs came only after re-plugging | [HW] |
| Port numbers | `ttyACM0`/`ttyACM1` can swap after an usbipd re-attach. Find ports by vendor id: `/sys/class/tty/ttyACMn/device/../idVendor` (all scripts use `probe_port()`) | [HW] |
| WSL2 / usbipd | the device detaches at every reset: run `usbipd attach --wsl --busid <ID> --auto-attach` on Windows for both sockets. Error "VBoxUSBMon": rename a leftover `VBoxUSBMon.sys` and reboot | [HW] |
| HackRF over usbipd | `hackrf_transfer` sometimes delivers nothing ("Couldn't transfer any bytes for one second"). Check that every capture is complete before evaluating | [HW] |
| DTR/RTS | toggling them from pyserial boots the chip into ROM download mode (`boot:0x49`). Reset with `esptool --after hard-reset read-mac` or through the CH343 bridge | [HW] |
| Register state | dump/modem registers survive a reset (3.1) | [HW] |
| Probe parser | arguments go through `strtoul(…, 0)`: addresses **need the `0x` prefix**. `RD 600a1000` read decimal address 600 and reset the chip. The parser takes at most 16 tokens (an earlier limit of 10 silently truncated `PLAY2`) | [HW] |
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

- **Source mode** (C5 receives): `hackrf_transfer -c <amp> -f <Hz> -s <sr> -x <txvga>`, CW, amplitude 20 (127 for the raw
  boundary test), TX VGA 0 dB, RF amp off, a few seconds at most, ≈ 1 m distance. C5 gain fixed at 76. script:
  `scripts/hrf20.py [--mhz] [--amp] [--txvga] [--gain] part…` with parts `off` (noise and spurs), `cal`, `inband`,
  `boundary`, `alias`, `fold`, `fold20`, `fold10`, `pll`; `--dry` runs without transmitting.
- **Calibrate every session** (`cal`): CW at the nominal frequency, measure the combined crystal offset, and correct all
  later carrier positions (offsets seen: −40, −38.3 kHz at 5500 MHz; later sessions +25.1/+27.8 kHz; +10.7 kHz at
  2440 MHz, in the respective script convention).
- **Receiver mode** (C5 transmits): `hackrf_transfer -r`, 10 MSa/s, 2–3 MHz beside the C5 LO so that carrier, tone and
  image fall at distinct frequencies; LNA/VGA 0/0 at 2.4 GHz, 16/16 at 5 GHz. Strongest line with ≈ 9.5 Hz bins
  (`txoff.py`).
- **Phase continuity:** for gap tests, compare the phase of a CW across a boundary (windows just before and after)
  against equally spaced pairs inside contiguous data. A lost sample shows as a step of 2π f / fs (e.g. 0.63 rad at
  −2 MHz, 20 MSa/s). For TX, phase steps per 205 µs HackRF block (rms, robust MAD, outliers > 0.25 rad; `phase2.py`).
- **Fold test:** carrier at k × fs_in + 20 kHz (section 5.2).

---

## 14. Open questions

1. Meaning of sample bits `[31:28]`. (4.1)
2. Ring and playback in the lower 64 KiB halves; use of the full 128 KiB per bank for RX. (3.2)
3. (answered: the 20 MSa/s divider skips samples, 7.2)
4. PLL lock range on both bands; sub-kHz tuning by writing SDM values; settling time after a retune; DC and gain
   calibration validity at large offsets. (6)
5. Sensitivity and absolute RX level; absolute TX power in dBm. (7.3, 10.5)
6. Worst-case CPU reserve of the default halfband chain (variant 2): 7 % in the mean with the cheaper FIFO write. (8.9)
7. Queue depth the host needs (usbip on WSL pauses > 50 ms; native Linux/Windows untested). The single capture of
   constant samples. Channel and gain changes and commands during a stream are answered. (8.6, 8.9)
8. Cause of the `malloc`-after-engine-start crash (possibly the ROM overwrite). (2.6)
9. TX: meaning of bits 14 and 16 of `0x600a900c`; whether `0x10600` really sums both banks
   (and whether the level tables taken with `0x10600` reflect a doubled amplitude); function of `0x600a9010/14/1c`;
   meaning of the scale register at small amplitudes; bit 25 (I/Q swap per [Ref]) being set in the default
   `0x600a0c08` state. (10.3, 10.4)
10. TX image rejection of the C5 alone (needs a better receiver than the HackRF). (10.5)
11. `TXF`: remaining late outputs (status write), upper rate limit, 125 kSa/s ci16, runs > 10 s. (10.8)
12. Full duplex: RX capture while the TX chain is on. (12)
13. BLE GFSK packets through the controller's engine (`0x600a1800+`) without the full controller. (11.1)
14. TX at other 5 GHz frequencies (regulatory constraints apply). (10.6)
