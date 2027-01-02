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
| BLE packet TX through the PHY test API | does not work (section 11) |
| Simultaneous RX and TX, absolute power | not tested [Open] |

### 0.2 Board

ESP32-C5HR8 rev v1.0, 16 MB flash, 8 MB PSRAM (quad, 40 MHz), 48 MHz crystal. One RISC-V HP core at 240 MHz plus the
LP core. Two USB sockets: native USB-Serial/JTAG (VID `303a`) and a CH343 USB-UART bridge on UART0 (VID `1a86`).
Toolchain: ESP-IDF v6.1, `riscv32-esp-elf-gcc` 15.2.0, esptool 5.7.0. [HW]

Reference instrument: a HackRF One as signal source or receiver (section 13).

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
| `CONFIG_ESP_CONSOLE_UART_DEFAULT=y`, `CONFIG_ESP_CONSOLE_SECONDARY_NONE=y` | boot messages and crash reports on UART0 (CH343); silent once ESPIQ has started, because UART0 is a link too | [HW] |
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

**Cold data goes to PSRAM** (`ESPIQ_COLD`). **3 KB of internal RAM are free when the firmware is ready**; nothing is
allocated afterwards. The boot log shows the number. With too little the firmware hangs in the start and the native USB
port with it, so that only a reset over the UART bridge helps. `CONFIG_LOG_TAG_LEVEL_IMPL_NONE=y` and
`CONFIG_RINGBUF_PLACE_ISR_FUNCTIONS_INTO_FLASH=y` together gain 3.3 KB, `CONFIG_GDMA_ISR_HANDLER_IN_IRAM=n` 0.4 KB. [HW]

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
  ends the transmitted signal. The bare LO leakage (≥ 25 dB below a tone at −14 dB) stays until the firmware has
  started again, ≈ 1.4 s. Probe use: `wdt_hal_init(WDT_RWDT)`, stage 0 = `WDT_STAGE_ACTION_RESET_SYSTEM`,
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
- **ESPIQ** (`chips/esp32c5/rx.c`) uses snapshots at 20, 40 and 80 MSa/s. The level is equal within
  0.6 dB between the rates and between ci16 and ci8, in both bands. 16 380 ci16 samples reach the host in ≈ 90 ms
  including the settings. Wi-Fi bursts can saturate a snapshot at 2440 MHz and gain 76. [HW]

### 3.4 Starting a ring

1. Buffers allocated, bank optionally filled with a sentinel (`0xa5a0055a`) for checking.
2. `adctrig(255, 0, 0, code × 2, …)` once (clocks, lanes, rate).
3. `SRAM_OWNER = 0x10600`, `fence rw,rw`, `DUMP_CTRL = ctrl`, then `DUMP_CTRL = ctrl | 0x80000000`. No trigger pulse is
   needed. Standard `ctrl = 0x20000 | 15000` = **`0x23a98`** (circular, 15 000 words).
4. The write index `DUMP_MODE[16:0]` advances in bursts of 8 words (at 80 MSa/s: +8 per ≈ 100 ns poll) and wraps at
   the ring length.
5. Stop: `DUMP_CTRL = 0`, restore the owner. [HW]

### 3.5 Bank behaviour

- With `0x10600` the engine writes **the same index into both banks** (15 000 words each). It never switches by itself.
  [HW]
- The bank the CPU does **not** share with the engine is readable during the run. The bank the engine owns returns
  garbage to the CPU (old data or a repeating 4-word pattern). [HW]
- **Rotation:** switching `0x10600 → 0x10400` mid-run freezes bank 1 at the switch index. It is readable at once. Bank 2
  continues, and the index runs on without a jump. `0x10600 → 0x10200` behaves the same way with the banks swapped. [HW]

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
6. Return the bank: `SRAM_OWNER = 0x10600`. Then wait 3 bursts (24 words) before the next step 2: `end` has to lie behind
   the first word this bank records again, or its next turn begins with old words. [Hyp]

With more than L − 16 new words the engine overwrites the oldest ones before step 2 takes effect: count them as lost.
[Hyp]

Gap-free if processing plus bookkeeping stays below one ring pass (750 µs at 20 MSa/s). Ring pass time: 187.5 µs at
80 MSa/s, 375 µs at 40, 750 µs at 20, 1.5 ms at 10, 3.75 ms at 4 MSa/s.

### 3.7 Verification

- The word count of a run gives exactly the nominal rate at 4, 8 and 10 MSa/s. probe: `LOOP` [HW]
- A carrier keeps its phase at 20 MSa/s under the load of the CIC2: no raw sample lost or doubled at any of 177
  hand-offs. script: `hrf20.py boundary` [HW]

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
≈ 47 raw LSB). Remove the mean of I and Q before an FFT, or the spike at 0 Hz dominates. [HW]

---

## 5. Native rates and aliasing

### 5.1 Rate codes

| Code | 0 | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|---|
| MSa/s | 80 | 40 | 20 | 10 | 8 | 4 |
| CPU cycles per word at 240 MHz | 3 | 6 | 12 | 24 | 30 | 60 |

The code goes to `adctrig` as `code × 2`. [HW]

### 5.2 The hardware dividers do not filter

Level of a carrier at the position it folds to, against the same carrier inside the band; the CIC2 is on. script:
`hrf20.py fold`, `fold20`, `fold10` [HW]

| Input rate | Carrier offset | 2440 MHz | 5500 MHz |
|---|---|---|---|
| 4 MSa/s | ±4, +8 MHz | **−0.4…−0.7 dB** | **full level** |
| 8 MSa/s | ±8 MHz | **−0.6…−1.3 dB** | **full level** |
| 10 MSa/s | ±10 MHz | | **−4 dB** |
| 20 MSa/s | +4, +8, +10 MHz | ≤ −49 dB | below the noise |
| 20 MSa/s | ±20 MHz | −42 dB | ≤ −29 dB |

- The rates from 20 MSa/s down take each n-th sample without filtering. What the analog filter (7.2) passes folds into
  the band at multiples of the input rate. [HW]
- **Use 20 MSa/s as the input rate for any continuous receiver.** The CIC2 removes the region around ±10 MHz, the analog
  filter the one around ±20 MHz. Lower rates are for snapshots only, and the aliasing must be flagged there.
  → capability: rx continuous input 20 MSa/s; snapshot rates 80…4 MSa/s (unfiltered decimation below 20). [HW]

---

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

- `phy_set_chanfreq` takes MHz and retunes on 2.4 and 5 GHz. [HW]
- **The PLL reaches 2095 to 2690 and 4740 to 6330 MHz**, other chips a bit more or less (2140/2150–2716 MHz according to
  `zsdr` [Ref]). ESPIQ offers 2120–2680 and 4760–6280 MHz. Checked every 40 or 80 MHz with the harmonics of the
  crystal, which are received at every multiple of 40 MHz: each arrived within 0.4 kHz of its place. [HW]
- The analog register `0x63:11` (host 1) holds the capacitor code of the PLL: `0xff` at the lower end of its range, 0 at
  the upper one. [HW]
- `phy_set_chanfreq` sets the band flag (`phy_param[42]`) and runs the calibration of the band (`phy_band_change`) [RE].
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

The divider follows linearly: 1 MHz = 7 282 steps at 5500 MHz (≈ 137 Hz per step) and 16 384 steps at 2440 MHz (≈ 61 Hz
per step), also for negative offsets and across the carry into the integer part. Sub-kHz tuning would need our own SDM
values [Open]. [HW]

Accuracy, measured on RX (2440, 5500 MHz) and TX (2437, 5240 MHz) with offsets from 1 kHz to 1 MHz: ±80 Hz on RX, ±0.3
kHz on TX. The LO leakage moves along. The PHY test tone is no reference: its own position varies by up to 2.6 kHz from
call to call. script: `hrf20.py pll`, `txoff.py` [HW]

→ capability: tuning step 1 kHz on RX and TX, both bands; a channel is selected by tuning the LO to its centre (no DDC
needed); retune ≈ 1 ms. Validity of DC/gain calibration at large offsets is [Open] (the calibration runs on whole MHz).

### 6.3 Crystal offset, drift, receiver spurs

| Item | Value | Tag |
|---|---|---|
| Crystal offset against the HackRF | ≈ −5…−7 ppm | [HW] |
| Drift | 0.5 ppm in 20 s while transmitting (2.7 kHz at 5240 MHz), ≈ 2.4 ppm over hours | [HW] |
| Fixed receiver spurs | 5240 MHz: ±167 (−166.8) and ±335 kHz; 5500 MHz: −1333 kHz; decimated streams: ±16 kHz about 20 dB over noise. All belong to the receiver | [HW] |

Narrowband use needs a running frequency correction against a reference. [HW] → capability: `FREQ_CORR`; the LO stays on
its 1 kHz grid (6.2), and the frequency reported is the one reached.

---

## 7. Gain, bandwidth, levels

### 7.1 Gain register and AGC

| Item | Value | Tag |
|---|---|---|
| Register | `0x600a702c`; boot value `0x324051e0`, bits `[14:8]` = 81 (reported as the highest calibrated index). The AGC also uses 82 and 83; whether indices above `[14:8]` are calibrated is [Open] | [HW] |
| Force | `phy_force_rx_gain(1, idx)` sets `[31:24]` = idx and bit 23 = force; the index is then constant in all sample words (tested 70, 76). `phy_force_rx_gain(0, 82)` re-enables the AGC. probe: `GAIN f idx` | [HW]/[RE] |
| Tuning | `prepare_rx` (6.1) ends the forcing: force the index again after every retune | [HW] |
| AGC behaviour | the index changes mid-burst on strong signals; data are **not** normalised to the gain | [HW] |
| Step | ≈ 1 dB per index (noise per component: idx 79 → 71 LSB, 80 → 80, 82 → 102, 83 → 115) | [HW] |
| Typical values | 2.4 GHz with Wi-Fi traffic: AGC down to 75 at 2437 MHz; 5 GHz quiet: at the stop (82) | [HW] |
| During a TX tone | register reads `0x004052e0` (index 0, bit 23 clear) | [HW] |

A stream must either fix the gain or carry the gain index (bits `[27:20]`) with the data. Measurement streams run with
fixed gain. → capability: rx gain index, ≈ 1 dB steps, manual or AGC.

### 7.2 Bandwidth

Two settings decide: the mode of `phy_set_chanfreq(mhz, mode)`, 0 for 20 MHz and 1 for 40 MHz channels, and a 6-bit
capacitor code in the analog block `0x67`, host 1, registers 6 (I) and 7 (Q), bits `[5:0]`. [HW]

- The PHY writes the codes once at its start, here `0x0e` and `0x0f`. A retune leaves them alone, so read them before
  a change and write them back. [HW]
- In mode 0 the code can only make the filter narrower: with code 0 it is still 4 dB down at ±12 MHz and 12 dB at ±15.
  [HW]
- Changing the mode needs the whole sequence of 6.1. ESPIQ switches to mode 1 only for a snapshot, waits 3 ms, and
  switches back. [HW]

Mode 1, level against ±1.5 MHz, from the noise at 2590 and 5410 MHz (the better of both, since the noise floor hides
the rest): [HW]

| Code | ±10 MHz | ±12 | ±15 | ±18 | ±20 | ±22 | ±25 | ±30 |
|---|---|---|---|---|---|---|---|---|
| 0 | 0 dB | −1 | −1 | −2 | −2 | −3 | −6 | −14 |
| 8 | 0 | −1 | −1 | −2 | −4 | −6 | −11 | −20 |
| 16 | 0 | −1 | −1 | −5 | −8 | −11 | −16 | −24 |
| 24 | 0 | −1 | −3 | −9 | −12 | −15 | −20 | −26 |
| 40 | 0 | −3 | −8 | −15 | −19 | −21 | −24 | −28 |

| Snapshot | Mode, code | Usable, level at its edge | Folds into it |
|---|---|---|---|
| 80 MSa/s | 1, 0 | ±20 MHz, −2.5 dB | ≤ −24 dB, limited by the noise |
| 40 MSa/s | 1, 40 | ±12 MHz, −2 dB | ≤ −24 dB, limited by the noise |
| 20 MSa/s | 0, default | ±8 MHz, −1.3 dB | ≤ −10 dB |

All [HW]. Streams use mode 0 with the default code, measured with 80 MSa/s snapshots, so without folding (worst value of
both signs and of 2440 and 5500 MHz): [HW]

| Offset (MHz) | ±4 | ±6 | ±8 | ±10 | ±12 | ±14 | ±16 | ±18 | ±20 | ≥ ±24 |
|---|---|---|---|---|---|---|---|---|---|---|
| Attenuation (dB) | ≤ 0.5 | ≤ 0.9 | ≤ 1.3 | 4.2 | 10.4 | 18.0 | 25.1 | 33.1 | 41.2 | ≥ 59 |

At 20 MSa/s the carrier folds with exactly this attenuation (±12 MHz: −11.6 dB), so the 20 MSa/s setting skips samples
like the lower rates; only the analog filter protects it.

Whether a narrower setting makes 10 MSa/s (or lower) clean enough for continuous profiles is [Open]. The usable
output bandwidth is set by the CPU decimation (section 8).

### 7.3 Levels and linearity

A step of 20 dB at the input gives 21.5 dB in the raw samples and 20.1 dB in the decimated ones. A carrier with 125 LSB
does not clip. Counts after the CIC2 = raw × 32 × droop (0.82 at 30 kHz with 4 MSa/s). Sensitivity and absolute input
level are not calibrated [Open]. [HW]

### 7.4 Output quantisation

8-bit output after the CIC2 (counts = raw × 32, int8 = counts >> shift, rounded and saturated). Loss of
carrier-to-noise against int16, for a weak carrier L0 (10 LSB raw) and one 20 dB stronger, L1: [HW]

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

**Pairs.** Neighbouring words are added first (a boxcar of 2), then a CIC2 with R = 12, 15 or 20 pairs
follows. That halves the work of the CIC2. Cycles per raw word, output bit-exact with the model: [HW]

| Input | Pairs, then CIC2 | One CIC2 with R = 32 |
|---|---|---|
| raw words, the CPU adds the pairs | 7.62 | 8.61 |
| pairs from the BitScrambler, 16 bits per rail in one word | 3.73 | – |

The boxcar rejects less than a CIC2 near ±10 MHz: 46.2 instead of 51.1 dB for ±31 kHz, 42.5 instead of 43.2 dB for
±48 kHz (calculated). The weakest fold of every chain lies elsewhere, so this costs nothing.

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

- A second CIC2 at the low rate, R2 = 2, 4 or 8. Together exactly one CIC2 with R = R1 · R2 pairs (noble identity).
- int16 output = raw × 32: times 2²⁰ / R², then `>> 16`; the product stays below 2³¹. Full scale ±512 raw = ±16 384.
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

| Rate, kSa/s | CIC2 on pairs | second CIC2 | Halfbands | Usable band | Worst fold, calculated |
|---|---|---|---|---|---|
| 20.833 | 15 | 8 | `hbw7`, `hbf23` | 16.7 kHz | −38 dB |
| 41.667 | 15 | 4 | the same | 33.3 kHz | −38 dB |
| 62.5 | 20 | 2 | the same | 50 kHz | −38 dB |
| 83.333 | 15 | 2 | the same | 66.7 kHz | −38 dB |
| 125 | 20 | – | the same | 100 kHz | −38 dB |
| 166.667 | 15 | – | the same | 133 kHz | −38 dB |
| 208.333 (ci16) | 12 | 2 | `hbf23` | 128 kHz | −30 dB |
| 250 (ci8) | 20 | – | `hbf23` | 150 kHz | −31 dB |
| 333.333 (ci8) | 15 | – | `hbf23` | 200 kHz | −31 dB |
| 416.667 (ci8) | 12 | – | `hbf23` | 250 kHz | −31 dB |

All chains are bit-exact with the integer model on the host. [HW]

### 8.6 USB during a stream and the output queue

**Interrupts are masked and the FIFO is polled** (9.3). With the driver ≈ 15 000 cycles per harvest go to its copy and
its interrupts, with single bursts of up to 50 000 cycles; then the filter misses its deadlines. Polling costs none of
that. Chip, PHY and USB-Serial/JTAG tolerate masked interrupts for the whole stream. [HW]

**The FIFO is served between filter blocks of 720 words**, a multiple of 24, 30 and 40. It takes one packet of 64 bytes
per call and reports room only when the host has fetched all of it, so the distance of the calls limits the data rate.
With more offered than USB carries (1.25 MB/s): [HW]

| Words per block | Payload at the host |
|---|---|
| 1536 | 757 kB/s |
| 1024 | 798 kB/s |
| 768 | 826 kB/s |
| 512 | 845 kB/s |

416.7 kSa/s in ci8 needs 0.83 MB/s. It is served every 360 words and between the filter stages as well
(`espiq_rx_chain_cfg_t.idle`); with one call per 768 words 4.6 % of its samples are lost. These calls cost ≈ 7 % load,
so only profiles above 0.7 MB/s use them. [HW]

**The queue links buffers, it does not copy** (`espiq_transport/src/frame_out.c`). The filter writes into BLOC buffers
of the frame size in use, and the queue hands exactly these to the FIFO. There are two kinds: [HW]

- **16 KiB in internal RAM**, used first. Traffic to PSRAM slows the filter's reads from the banks, so hot buffers stay
  internal. They cover ≈ 50 ms at 0.3 MB/s; a host can pause for longer.
- **256 KiB in PSRAM**, used only while the internal ones are taken. PSRAM has to run at 80 MHz. Pauses of 300 ms cost
  no sample up to 0.63 MB/s.

After a pause the backlog can only shrink with what USB carries beyond the stream. 416.7 kSa/s in ci8 uses 0.83 of ≈ 0.85 MB/s,
so its backlog shrinks slowly, and several pauses of the host in a row can fill the queue: samples are lost then.

### 8.7 Weak spot of the CIC2

A CIC2 alone lets carriers just above the band edge fold in: at 78.1 kSa/s from +50 kHz at −11.5 dB, at 156.25 kSa/s
from +80 kHz at −7.6 dB and from +120 kHz at −22 dB. The halfband chains (8.5) remove that. script: `hrf20.py alias`
[HW]

### 8.8 Alias rejection with and without halfbands

20 MSa/s → 78.125 kSa/s ci16. Level of a carrier at the position it folds to, against one in the pass band; "floor" = no
line there, the value is the noise. Variant 2 is the pair of halfbands of 8.5. Pass band ±31.25 kHz, stop band from ±46.9 kHz.
2440 MHz. script: `hrf20.py firalias` [HW]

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

1. Every halfband variant brings the folds into the usable band to ≤ −41 dB. What remains is the analog filter at
   ±20 MHz (≈ −38.5 dB), which no digital filter changes.
2. The variants differ only in the transition band, which folds outside the usable band. So the shortest one is used.
3. → capability: with both halfbands 80 % of the rate is usable. Alias rejection 38.5 dB; CIC2 alone would have
   ≈ 11 dB.

5500 MHz behaves alike as far as its higher noise shows it (≈ −30 dB). [HW]

156.25 kSa/s ci8 (`dr` 128), 2440 MHz, same method; usable band ±48 kHz: [HW]

| Carrier → folds to | CIC2 R = 128 | **CIC2 R = 64 + `hbf23`** |
|---|---|---|
| +45 / +60 / +70 kHz (not folded) | −1.9 / −4.0 / −5.7 | −0.9 / −1.4 / −3.8 |
| +110 kHz → −46.3 kHz | −17.2 | ≤ −39.2 (floor) |
| +120 kHz → −36.3 kHz | −21.9 | ≤ −42.3 (floor) |
| +160 kHz → +3.8 kHz | ≤ −52 (floor) | ≤ −40.9 (floor) |
| +200 kHz → +43.8 kHz | −28.2 | ≤ −39.4 (floor) |
| **+270 kHz → −42.5 kHz** (CIC2 R = 64 weak spot) | −33.7 | **−31.9** |
| +300 / +450 / +590 kHz, +1.6 MHz | floor (≤ −40) | floor (≤ −41) |
| +20.02 / −19.98 MHz → +20 kHz | −37.5 / −44.8 | −40.5 / −45.5 |

The worst measured fold with the halfband is the weak spot of the CIC2 at +270 kHz (−31.9 dB; −30.2 dB expected at the
±48 kHz band edge). → capability: with one halfband 60 % of the rate is usable. Alias rejection ≈ 30 dB; CIC2 alone:
≈ 17 dB (folding from +110 kHz).

### 8.9 Continuous RX in ESPIQ

`chips/esp32c5/rx.c`, `espiq_core/src/stream.c`. A harvest starts as soon as 8192 words are there, not on a fixed
period: that leaves 45 % of the ring for delays. Host commands are executed between harvests. Lost ring passes are found
by the clock (3.6) and advance the sample index, so a gap is visible to the host.

| Rate | Load, mean | Longest harvest (full ring: 180 000 cycles) |
|---|---|---|
| 20.833 kSa/s ci16 | 61 % | 105 000 |
| 41.667 kSa/s ci16 | 64 % | 100 000 |
| 62.5 kSa/s ci16 | 64 % | 103 000 |
| 83.333 kSa/s ci16 | 69 % | 100 000 |
| 125 kSa/s ci16 | 70 % | 100 000 |
| 166.667 kSa/s ci16 | 77 % | 101 000 |
| 208.333 kSa/s ci16 | 85 % | 102 000 |
| 250 kSa/s ci8 | 71 % | 100 000 |
| 333.333 kSa/s ci8 | 78 % | 102 000 |
| 416.667 kSa/s ci8 | 93 % | 107 000 |

All [HW]. The load is the CPU time from a harvest's start to its end without the waiting for the BitScrambler, during
which the transport is served. At 416.7 kSa/s the FIFO is filled mostly inside that time, at the others mostly outside.

- **No sample is lost or doubled at the bank hand-offs:** 12.0000 cycles per word over 74.6 million words, and the phase
  of a carrier steps by less than 0.5 samples at every hand-off (mean −0.005, sd 0.13). [HW]
- **Tuning and gain:** 1 kHz steps are exact within ±200 Hz, the gain changes by 0.9…1.2 dB per index step from 40 to
  76. [HW]

| Worst fold into `usable_bw` | 2440 MHz | 5500, 5600 MHz |
|---|---|---|
| One halfband | −30.7…−33.5 dB | −30.9…−33 dB |
| Two halfbands, digital folds | ≤ −39.1 dB | no line; noise limits the proof to −34.8…−41 dB per point |
| Two halfbands, ±20 MHz | −40.2…−42.4 dB | −40.3…−42.9 dB, as attenuation of the analog filter at 80 MSa/s |

  At 5 GHz the analog filter, which limits the chains with two halfbands, reaches the 38.5 dB as well. One halfband is
  needed at the fast rates too: without one 312.5 kSa/s reaches only 17 dB. [HW]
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

### 9.2 Throughput, driver mode

| Direction | Rate | Block size |
|---|---|---|
| chip → host | ≈ 800 kB/s; 607 kB/s with 512 B | 4096 B per write |
| host → chip | 502 kB/s; 457 with 4096 B, 322 with 1024 B | 16 384 B per write |

script: `tput.py`, `sink.py` [HW]

For host → chip the limit is the driver, not the port: reading the FIFO directly gives 900–928 kB/s (10.9). [HW]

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
- **After a full packet of 64 bytes send an empty one if nothing else follows:** `txfifo_flush()` with nothing written, as
  soon as the FIFO is writable. The host's driver holds a full packet back until a shorter one comes; the last answer of
  a stream then waits until the host sends again. The vendor driver does this by itself. [HW]
- RX direction: `usb_serial_jtag_ll_read_rxfifo(buf, n)`. **Reading 64 bytes at once costs ≈ 5 500 cycles (≈ 86 cycles
  per byte)**, which at 1 MS/s pacing delays 23 output slots. Read **1 byte per output slot** (≈ 86 of ≈ 210 spare
  cycles). An empty poll costs ≈ 28 cycles.
- A 32-byte status write costs ≈ 2 300 cycles on average (max ≈ 7 000).
- Before entering the masked loop: `usb_serial_jtag_wait_tx_done()` and drain the driver's RX buffer. After leaving it:
  drain the hardware RX FIFO (`usb_serial_jtag_ll_rxfifo_data_available`).
- **`usb_serial_jtag_wait_tx_done()` can return too early** when two writes follow each other: the write takes the "idle"
  semaphore before it queues its bytes, and the interrupt of the bytes before gives it back in between. [IDF] On the S3
  the last write then arrived after the whole stream, in 3 of 2000 starts. [HW] So also wait until the driver has
  switched off `SERIAL_IN_EMPTY` in the interrupt enable register; it does that only when its buffer is empty.
- **Never touch the FIFOs while the driver ISR is active.** The chip then hangs until a reset over the UART bridge.
- Masking interrupts while still using the driver loses packets.

### 9.4 UART0 with DMA

UHCI and GDMA move the bytes, 6 Mbaud through the CH343, which cannot do more. Streams up to 125 kSa/s in ci16 and 250
kSa/s in ci8 run both ways, in RX with interrupts masked and the DMA's descriptors polled. Without flow control single
frames get lost on the way to the host, more of them at 6 than at 4 Mbaud. The interrupt of the DMA needs a lower level
than that of the TX engine. [HW]

### 9.5 Other measured costs

| Operation | Cost | Tag |
|---|---|---|
| `usb_serial_jtag_read_bytes(256 B, 0)` inside a 1 MS/s loop | mean 258–332, max 985–5 702 cycles (≤ 25 µs) | [HW] |
| driver `usb_serial_jtag_write_bytes` of a 32-byte status from a hot loop | up to 18 000 cycles, plus long after-effects: unusable in a paced loop | [HW] |
| ESPIQ firmware, BLOC `bloc_alloc` + `bloc_set_len` + `bloc_add_header` + `bloc_release` (1036-byte blocks, code in flash) | mean 87, max 836 cycles (first call: cache miss); ≈ 400 bytes of code for the functions used | [HW] |
| ESPIQ frame header (`espiq_frame_finish`, CRC-8) | ≈ 100 cycles | [HW] |
| ESPIQ CRC-32 over 1024 bytes (4-bit table, 64 bytes) | 16 500 cycles ≈ 16 cycles/byte: too slow for the samples of the fast profiles | [HW] |
| ESPIQ `PING` round trip, host → C5 → host (driver mode) | mean 0.77 ms, max 1.35 ms | [HW] |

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
  100 and 400). The output stage has a setting of its own (10.5). [HW]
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
- A finite number of passes: a timer has to stop the engine, some µs late. Passes written one behind the other, with
  silence behind them for the timer to strike in, are exact. [HW]
- Streaming at 80 MSa/s would need 3 cycles per word for read, write and loop: not practical. At 40 MSa/s with
  interpolation on the CPU it works (10.9). [HW]

→ capability: tx loop of a preloaded buffer, ≤ 16 383 samples (15 678 in bank 2), 80 or 40 MSa/s.

### 10.5 Levels and spectral purity (2.4 GHz, channel 6, scale 15, count 8192, period 64)

Level curve (probe `PLAY2`): [HW]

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

- LO leakage falls with amplitude: it is a constant offset, 0.9 DAC steps at 2447 and 1.6 at 5240 MHz. **No fixed
  value removes it**: every start of the chip gives another one, at 2447 MHz I between −0.9 and +0.7 in three starts.
  [HW]
- **Use amplitude 50 to 100:** ≈ 40 dBc LO suppression. [HW]
- **Output stage**: `phy_pbus_force_test(6, 1, 0x1c0 + pa)` at 2.4 GHz, block 10 instead of 6 at 5 GHz, `pa` 0 to 63,
  also while it transmits. [HW] The chain of 10.2 leaves `pa` 39 at 2494 MHz and 25 at 5500 MHz. [HW]

  | `pa` | 0 | 1 | 2 | 3 | 4 | 6 | 8 | 12 | 16 | 20 | 25 | 28 | 30 | 31 | 39 | 47 | 55 | 63 |
  |---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
  | 2494 MHz, dB | 0 | 6 | 10 | 12 | 13 | 17 | 6 | 20 | 9 | 24 | – | 26 | 29 | 30 | 33 | 34 | 36 | 38 |
  | 5500 MHz, dB | −15 | 3 | 9 | – | 15 | – | 21 | – | 26 | – | 30 | – | – | 33 | – | 36 | – | 38 |

  Measured at an amplitude of 15. The two rows have no common reference. At full amplitude `pa` above 39 is not tested.
- Absolute power is unknown (no calibrated receiver) [Open].

**Mirror image: ≈ −50 dBc with the PHY's own correction**, which its calibration leaves without effect. After every
start of the chain, in `0x600a0c0c`: [HW]

| Bits | Content | Tag |
|---|---|---|
| `[5:0]` | amplitude, first byte of the pair (signed) | [RE] |
| `[12:6]` | phase, second byte | [RE] |
| 13 | 1 = correction on | [RE] |
| 14 | 0; with 1 the values have no effect | [HW] |

The pairs lie in `phy_param`: at 164 for 2.4 GHz, from 194 on for 5240, 5320, 5560, 5640, 5755, 5835 and 5885 MHz.
[RE] Those at 168 and 208 belong to another setting of the chain and are worse: −42 dBc at 5240 MHz. [HW]

| Image, tone ± 1 MHz | without | with |
|---|---|---|
| 2447 MHz, amplitude 75 | −31 dBc | −50…−52 dBc |
| 5240 MHz, amplitude 75 | −36 dBc | −55…−56 dBc |
| 5320, 5560, 5640, 5755, 5835, 5885 MHz, amplitude 73 | −35…−36 dBc | −46…−58 dBc |
| Second board: 2447, 5240, 5755 MHz, amplitude 73 | −45, −37, −40 dBc | −56, −53, −48 dBc |
| 2447 MHz, amplitude 5 | −31 dBc | −31 dBc: the correction rounds to whole DAC steps |

All [HW]. The table of purity above and those of 10.6 and 10.9 are without it.

### 10.6 5 GHz TX

Verified at 5240 MHz with amplitude 50: same orientation of the spectrum as at 2.4 GHz, LO leakage −30 dBc, image
−35…−40 dBc, line at LO + 2.5 MHz −36 dBc. [HW]

The streamed tone at 2402, 2482, 5155, 5200, 5745 and 5865 MHz: phase unbroken, image −31…−35 dBc; LO leakage −35…−37
dBc at 2.4 GHz and −23 dBc at 5 GHz. [HW]

→ capability: tx on the same bands as rx. A tone at −30 dB arrived at its place and on its side at 9 frequencies from
2120 to 2680 MHz and at 11 from 4760 to 5990 MHz, off the Wi-Fi grid too; the image was at −28 to −39 dBc. [HW] Above
6000 MHz the HackRF does not receive. A second C5 received the tone at the right place at nine frequencies from 6010 to
6279 MHz, at 6279 MHz 12 dB weaker than at 5990 MHz (transmitter, receiver and antennas together). [HW]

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
  pace evenly enough by its own clock. (`PROTOCOL.md` 7.2) [HW]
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
fills the other. Both hold the same words around the hand-off, so the owner register may be written anywhere in there.
768 words are enough (± 600 leave no phase step). They have to be a multiple of the ramp, so the rates whose ramp does
not divide 768 use 960; at 416.7 kSa/s the longer overlap costs samples.

**Timer.** A gptimer times the hand-off. Use a free-running counter with absolute alarms: automatic reload loses 2.4
ticks per period, and the hand-off drifts out of the overlap. The smallest margin is then ≈ 180 words.

**Interpolation.** Two halfbands, then linear ramps to 40 MSa/s. The CPU writes the ramps: the BitScrambler would need
44.4 M words/s, the AHB carries at most 40 M. [HW-derived] A ramp has 4 steps, at the slowest rates up to 16; with an
odd number of words for two steps they are held alternately, 7 and 8 for example. Loops of a length the compiler does
not know are too slow, and the interrupt then never ends: unroll them. The limit is tested once per block instead of per
value.

**USB.** The FIFO holds one packet of 64 bytes, and the host can send the next one only when it is empty. At 833 kB/s a
packet may wait ≈ 8 µs. So the engine's interrupt also takes packets, every 4 µs, while it writes the ramps; heads
and ends of frames go to the task through a small queue. Looking more often costs more CPU time than it gains. Read the
packet's length from the length register instead of asking before each byte: 24 instead of 42 cycles per byte. The port
then receives up to 928 kB/s.

**No copy.** Payload goes from the FIFO into BLOC blocks, and the interpolation reads it there.

| Rate | Load of the output interrupt |
|---|---|
| 20.833 kSa/s ci16 | 41 % |
| 41.667 kSa/s ci16 | 55 % |
| 62.5 kSa/s ci16 | 52 % |
| 83.333 kSa/s ci16 | 59 % |
| 125 kSa/s ci16 | 64 % |
| 166.667 kSa/s ci16 | 77 % |
| 208.333 kSa/s ci16 | 72 % |
| 250 kSa/s ci8 | 63 % |
| 333.333 kSa/s ci8 | 78 % |
| 416.667 kSa/s ci8 | 90 % |

20, 40 and 80 MSa/s are loops (10.4). The 20 MSa/s loop is doubled once by a halfband and played
at 40 MSa/s, because the engine has no lower rate.

| Relative to a tone at −14 dB | 2440 MHz | 5240 MHz |
|---|---|---|
| Carrier | −26…−50 dBc | −24…−30 dBc |
| Mirror image (receiver included, 10.5) | −31…−33 dBc | −34…−38 dBc |
| Strongest image at a multiple of the rate, within ± 1 MHz | ≤ −45 dBc | ≤ −45 dBc |

The level follows `GAIN` within ≈ 1 dB per 6 dB step.

**Images far out**, calculated for a tone at 0.38 of the rate: 416.7 kSa/s −32 dBc at ± 6.67 MHz, 208.3 kSa/s −32 dBc
at ± 3.33 MHz. [HW-derived]

**The host has to write at least 16 KiB at a time at 416.7 kSa/s.** Every `write()` ends with a USB packet that is not
full. With 2 KiB per write only ≈ 409 of 416.7 kSa/s arrive and the device runs dry after 6–8 s; from 8 KiB on its
reserve stays above 47 000 of 63 488 samples. `libespiq` puts 8 frames of 2 KiB into one write. Slower streams do
not depend on it.

**After an underrun the host leaves a gap.** 416.7 kSa/s uses ≈ 90 % of the port, so it cannot catch up. `libespiq` jumps
ahead by half a reserve, and the device plays zeros meanwhile.

**Switching off.** The transmitter goes off on stop, on a fault, when nothing comes from the host (`PROTOCOL.md` 7.4;
the carrier is gone within 0.8 s after the host process dies) and by the RWDT, which also ends a loop.

→ capability: tx stream from the host up to 416.7 kSa/s ci8 or 208.3 kSa/s ci16, output at 40 MSa/s.

### 10.10 TX safety rules

Every radiating path runs under the RWDT (2.7) and has a dead-man stop; the firmware limits the amplitude (≤ 200). After
an exception, `abort()`, `esp_restart()` or a hang with interrupts masked during a transmission the chip restarts by
itself and is ready within 3.6 s; the carrier is then gone. [HW]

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
| 312.5 kSa/s without a halfband | only 17 dB alias rejection | [HW] |
| 312.5 kSa/s with 16 or 12 bits | 1.25 and 0.94 MB/s, USB carries ≈ 0.85 | [HW-derived] |

**Host link and memory**

| Approach | Why not | Tag |
|---|---|---|
| USB driver during a stream | its interrupts take up to 50 000 cycles at a time, deadlines are missed; suspending the scheduler does not help | [HW] |
| Interrupts masked, driver kept | the driver cannot send, packets are lost | [HW] |
| Direct FIFO access while the driver's interrupt is on | the chip hangs (9.3) | [HW] |
| UART with DMA to go beyond USB | 600 kB/s at 6 Mbaud, less than USB (9.4) | [HW] |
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
| Longer ramps at 416.7 kSa/s | cleaner, but no time is left to serve USB | [HW] |
| Level through the tone's backoff | no effect once the chain is on (10.2) | [HW] |
| Vendor IQ playback API | there is none (`dactrig` is a stub, `fedump_*_txmem` are empty) | [RE] |

---

## 12. Capability summary

| Capability | C5 value | Basis |
|---|---|---|
| RX frequency range | 2120 to 2680 and 4760 to 6280 MHz | §6.1 [HW] |
| TX frequency range | the bands of RX; measured up to 5990 MHz | §10.6 [HW] |
| Tuning step | 1 kHz (int16 kHz offset, ±32 767 kHz), RX and TX | §6.2 [HW] |
| Retune time | ≈ 0.7–1.3 ms; during a stream ≤ 3.3 ms of samples lost | §6.1, §8.9 [HW] |
| Frequency accuracy | crystal −5…−7 ppm vs reference, drift ≈ 0.5 ppm / 20 s, ≈ 2.4 ppm overnight: needs calibration | §6.3 [HW] |
| Raw sample format | 10-bit signed I/Q, RX spectrum mirrored (negate Q) | §4 [HW] |
| RX snapshot | ≤ 16 380 samples at 80/40/20/10/8/4 MSa/s (no anti-alias filter below 20) | §3.3, §5 [HW] |
| RX continuous input | 20 MSa/s, gap-free at sample level | §3.7 [HW] |
| RX output to host | 20.8 to 166.7 kSa/s in ci16 and ci8 (80 % of the rate usable, alias rejection 38 dB), 208.3 kSa/s in ci16 and 250 to 416.7 kSa/s in ci8 (60 %, ≈ 30 dB) | §8.5, §8.9 [HW] |
| RX output bit depth | ci16 (raw × 32) or ci8 (shift 7, ≤ 0.1 dB loss) | §7.4 [HW] |
| RX gain | index ≈ 1 dB/step, manual (`phy_force_rx_gain`) or AGC; per-sample gain bits | §7.1 [HW] |
| RX analog bandwidth | ±10 MHz at −4 dB by default, up to ±20 MHz at −2.5 dB [HW] | §5.2, §7.2 |
| TX loop buffer | ≤ 16 383 samples (15 678 in bank 2), 80 or 40 MSa/s | §10.4 [HW] |
| TX continuous stream | from the host ≤ 208.3 kSa/s ci16 / ≤ 416.7 kSa/s ci8, output at 40 MSa/s | §10.9 [HW] |
| TX level control | 38 dB with the output stage, the rest with the digital amplitude; linear below ≈ 150/511; backoff ineffective; absolute power unknown | §10.5 [HW] |
| TX purity | LO leakage −27…−42 dBc, image ≈ −50 dBc | §10.5 [HW] |
| Full duplex (RX while TX) | not tested | [Open] |
| Host link | USB-Serial/JTAG FS: ≈ 0.84 MB/s up, ≈ 0.83 MB/s down during a stream | §9, §10.9 [HW] |
| BLE packet TX | no | §11.1 [HW] |
| Safety | RTC watchdog reset works with IRQs masked and stops the carrier | §2.7 [HW] |

→ capability: two `CAP_FREQ_RANGE` items per stream (one per band).

---

## 13. Development setup and test method

- **Flash and read crash logs through the CH343** (UART0, VID `1a86`). Until ESPIQ has started it has 115 200 baud, then
  the rate of the link. The native port stays silent after a crash until
  it is plugged in again. [HW]
- Toggling DTR/RTS of the native port boots the chip into ROM download mode (`boot:0x49`). Reset through the CH343. [HW]
- Dump and modem registers survive a reset (3.1). [HW]
- **HackRF as source:** CW, amplitude 20, TX VGA 0, amplifier off; C5 gain fixed at 76. Measure the crystal offset
  first, it is tens of kHz at 5500 MHz. **As receiver:** 2–3 MHz beside the LO, so that carrier, tone and image fall on
  different frequencies; LNA/VGA 0/0 at 2.4 GHz, 16/16 at 5 GHz.
- **Gap test:** compare the phase of a carrier across a boundary with equally spaced pairs inside contiguous data. A
  lost sample is a step of 2π f / fs.
- **Fold test:** carrier at k × input rate + 20 kHz. Repeat a doubtful line with a stronger carrier: a real fold keeps
  its distance to it, a foreign signal does not.
- **TX ring test:** use a tone whose period does not divide the ring (7 samples), else stale samples go unnoticed.

---

## 14. Open questions

1. Meaning of sample bits `[31:28]`. (4.1)
2. Ring and playback in the lower 64 KiB halves; use of the full 128 KiB per bank for RX. (3.2)
3. Sub-kHz tuning by writing SDM values; settling time after a retune; DC and gain
   calibration validity at large offsets. (6)
4. Sensitivity and absolute RX level; absolute TX power in dBm. (7.3, 10.5)
5. Lower input rates for streams with a narrower analog filter. (7.2)
6. Whether `malloc` is safe while the dump engine runs. (2.6)
7. Why the Wi-Fi MAC clock disturbs DMA. (2.5)
8. TX: meaning of bits 14 and 16 of `0x600a900c`; whether `0x10600` really sums both banks (and whether the level tables
   taken with `0x10600` reflect a doubled amplitude); function of `0x600a9010/14/1c`; meaning of the scale register at
   small amplitudes; bit 25 (I/Q swap per [Ref]) being set in the default `0x600a0c08` state. (10.3, 10.4)
9. TX images at the band edge. (10.9)
10. Full duplex: RX capture while the TX chain is on. (12)
11. BLE GFSK packets through the controller's engine (`0x600a1800+`) without the full controller. (11.1)
