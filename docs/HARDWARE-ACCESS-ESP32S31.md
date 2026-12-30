# ESP32-S31: hardware access reference

Chip-specific facts for IQ receive and transmit on the **ESP32-S31**. This file holds only what is particular to
this chip: addresses, bit fields, values, call sequences, limits and analysis results. The host protocol is in
`PROTOCOL.md`, the implementation plan in `PLAN.md`. Where a fact decides what the chip can offer, a short
"→ capability" note names the protocol capability it maps to.

**Only lines with [HW] are verified on hardware by this project** (revision v0.0, IDF v6.1): receiver
and transmitter over RF-SRAM, the DMA path over PARLIO, tuning, gain, filter and USB. Periodic playback (5.4) is not.

## Source tags

| Tag | Meaning |
|---|---|
| **[IDF]** | Address, name and bit field defined in ESP-IDF v6.1 headers. Independent source. |
| **[IDF-Block]** | Only the register block (base address, name) is in ESP-IDF; the individual register is not. |
| **[RE]** | Own static disassembly of Espressif's S31 binaries (`libphy.a`, `librftest.a`, ROM ELF). Primary source for the undocumented registers; not checked on the chip. |
| **[Ref]** | Taken from the reference repositories only (`esp-sdr`, `esp32-iq-tx`). Not independently confirmed. |
| **[Ref+M]** | As [Ref], with a measurement (RF or counters) reported by the reference authors. |
| **[Hyp]** | Own inference. May be wrong. |
| **[Open]** | Unknown; must be settled on hardware. |
| **[HW]** | Confirmed on hardware by this project. |

**Precedence:** where [RE] contradicts or refines a [Ref] statement, [RE] wins for what Espressif's code does; the
[Ref] value is still listed when the reference relies on it. Conflicts are marked [Open].

Mask notation: `a |= m` read, set mask bits, write back; `a &= ~m` clear mask bits; `a = (a & ~m) | v` replace
field. "Barrier" means a memory barrier (`fence`) after the write.

---

## 0. Status and sources

| Source | Version |
|---|---|
| ESP-IDF | tag `v6.1`, commit `fff9895c82d744c7237be8847347bdd1b07c6643` (Apache-2.0/MIT), checkout `/home/user/dev/esp-idf` |
| `esp-sdr` (ESPARGOS, GPL-3.0) | commit `9b61e74`; pins ESP-IDF `master` `26dd2948925d44f41e3bb614fb044b7a0839a242`; RX (snapshot, bank rotation, PARLIO stream) |
| `esp32-iq-tx` (whstudio123, GPL-3.0) | commit `cf88cb6`; pins ESP-IDF `master` `624ded6069c4399e190d62b39ea67d2789ea496f`; TX (loop and periodic playback) |
| `esp32s31/libphy.a` | `esp-phy-lib` `20f1db053a0e6cb9f1c09d255c43bf42483041d0` (as used by `esp32-iq-tx` and IDF `master`), SHA256 `116c7c3a55e2ddfd7937edad2667b5d64717f1967519a0201ca6354246f0b1a2` (matches the `esp32-iq-tx` README); local `/home/user/dev/esp-phy-lib-s31-20f1db0/` |
| `esp32s31/libphy.a` | `esp-phy-lib` `b88e4b76e090ae59c51cb00b916d38def895b396` (as used by `esp-sdr`), SHA256 `d4218e359b9716c616cbf116172f44d9195d4f2e020fad73279067e92d08e580`; local `/home/user/dev/esp-phy-lib-s31-b88e4b7/` |
| `librftest.a`, `libbttestmode.a`, `libbtbb.a` | same two `esp-phy-lib` commits |
| `esp32s31_rev0_rom.elf` | `esp-rom-elfs` release `20260528`, archive SHA256 `caa463d3cbef2430a5a35847c1d9f2f152403b17a802050927ff60c8da54fe46` (checked against the release checksum file); local `/home/user/dev/esp-rom-elfs-20260528/` |

Notes on the sources:

- The `esp-phy-lib` versions were taken from the submodule pointers of the two pinned IDF `master` commits. IDF `v6.1`
  brings a third one, `5695f4f`: `esp32s31/libphy.a` with SHA256
  `37a56eb83a54cf4378c121ff131befbc10a4490347ffe36317d66d95483578e7`. All PHY functions named here exist with it. [HW]
- The [IDF] cross-check was done against `v6.1`, not against the pinned `master` commits.
- Method for [RE]: `llvm-objdump` 18, `--triple=riscv32`. The libraries are not stripped (function names present).
  Absolute register addresses were computed from `lui` constants plus offset; accesses through pointers or
  structures are **not** covered by this scan. Argument meanings are inferred from use, not from prototypes.
- The ROM PHY addresses in `components/esp_rom/esp32s31/ld/esp32s31.rom.phy.ld` are **jump-table entries**; the
  function bodies are elsewhere in the ROM ELF (e.g. `phy_set_rxclk_en` at `0x2f827cf6`). [RE]
- Values and orders from [Ref] come from GPL-3.0 sources; only facts were taken. The tag column allows filtering
  them out later and replacing them with own measurements.

---

## 1. Chip summary

| Item | Fact | Tag |
|---|---|---|
| CPU | RISC-V (32-bit), two cores; the reference stops the second core during RX path setup | [RE] (ISA), [Ref] (cores) |
| CPU clock | 320 MHz (`CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_320`) | [HW] |
| Crystal | PHY selector `phy_param[0x4f]`: 1 → 26 MHz, 2 → 32 MHz, 3 → 48 MHz, other (incl. 0) → 40 MHz; the board has 40 MHz | [RE], [HW] |
| RF-SRAM | two groups of 128 KiB at `0x2f040000` (A) and `0x2f060000` (B); top of B is ROM-reserved (section 2) | [Ref], B size [RE] |
| PSRAM | 16 MB on the Function-CoreBoard, octal, runs at 200 MHz | [HW] |
| Ethernet PHY | YT8531 on the Function-CoreBoard | [Ref] |
| USB | USB-OTG **High-Speed** (480 Mbit/s); the only chip of the family with HS (section 7) | [Ref] |
| RX engines | data-dump engine into RF-SRAM (snapshot, bank ring); diagnostic bus → GPIO matrix → PARLIO → GDMA (continuous stream) | [Ref], [RE] |
| TX engine | RF-SRAM playback: loop and continuous (5.3, 5.5); periodic (5.4) | [HW]; periodic [Ref+M] |
| ESP-IDF support | reference builds use `--preview` on IDF `master`; IDF `v6.1` release contains the S31 SoC headers | [Ref], [IDF] |

---

## 2. Memory map and reservations

### 2.1 Register blocks

Source: `components/soc/esp32s31/`. [IDF]

| Block | Base | IDF name | Note |
|---|---|---|---|
| Modem (whole) | `0x20100000` | `MODEM_BASE` | |
| Frontend Coex | `0x20100000` | `DR_REG_FE_BASE` / `REG_FECOEX_BASE` | |
| Frontend Data (FEDATA) | `0x20100400` | `REG_FEDATA_BASE` | |
| Frontend Control (FECTRL) | `0x20100800` | `REG_FECTRL_BASE` | |
| Frontend Data WiFi | `0x20100c00` | `REG_FEDATAWIFI_BASE` | |
| AGC | `0x20107000` | `AGC_BASE` | |
| BB TX | `0x20107400` | `BB_TX_BASE` | |
| NRX | `0x20107800` | `NRX_BASE` | |
| BB | `0x20107c00` | `BB_BASE` | |
| BRX | `0x20108000` | `BRX_BASE` | |
| Modem Datadump | `0x20109000` | `DR_REG_MODEM_DATADUMP_BASE` | registers not defined [IDF-Block] |
| Modem Widgets | `0x20109400` | `DR_REG_MODEM_WIDGETS_BASE` | header `modem/modem_widgets_reg.h` |
| Modem SysCon | `0x20109c00` | `DR_REG_MODEM_SYSCON_BASE` / `MODEM_SYSCON` | header `modem/modem_syscon_reg.h` |
| Modem Power | `0x2010d000` | `MODEM_PWR_BASE` | |
| Analog I²C master | `0x2010f800` | `MODEM_PWR_BASE + 0x2800` | `I2C_ANA_MST_*` |
| PAU (REGDMA) | `0x20341000` | `DR_REG_PAU_BASE` | |
| PARLIO | `0x2038e000` | `DR_REG_PARL_IO_BASE` | |
| Timer Group 0 | `0x20580000` | `DR_REG_TIMERG0_BASE` | |
| HP System | `0x20586000` | `DR_REG_HP_SYS_BASE` | |
| LP System | `0x20700000` | `DR_REG_LP_SYS_BASE` | |
| ROM PHY jump table | `0x2f801000…` | `esp32s31.rom.phy.ld` | section 6.1 |

Undocumented registers used below (e.g. `0x201070b8` → AGC, `0x20100890` → FECTRL, `0x2010041c` → FEDATA) are
assigned to blocks by these bases only. [IDF-Block]

### 2.2 RF-SRAM and reserved regions

| Range | Use | Tag |
|---|---|---|
| `0x2f040000 … 0x2f05ffff` | Group A, 128 KiB | [Ref] |
| `0x2f060000 … 0x2f07ffff` | Group B, 128 KiB; Espressif's `adctrig` uses `0x2f060000`, length `0x20000` bytes | [Ref], [RE] |
| `0x2f040000 … 0x2f07f170` | reserved from heap and linker by both references (`esp-sdr`: wraps `soc_get_available_memory_regions`; `esp32-iq-tx`: `SOC_RESERVE_MEMORY_REGION`). Static data (IRAM, data, BSS) must end below `0x2f040000` (`esp-sdr` checks this in its linker script). | [Ref] |
| `0x2f07f170 … 0x2f080000` | ROM end, reserved by the SDK; do not reserve again | [Ref] |
| upper limit of usable B | `esp-sdr` checks that a buffer of `(26 624 + 4) × 4` bytes from `0x2f060000` stays below `0x2f07afb0`. Conservative usable length from `0x2f060000`: **27 628 words** (to `0x2f07afb0`); the other limit (`0x2f07f170`) gives < 31 836 words | [Ref], **conflict** [Open] |
| `0x2f07f9e4` | ROM heap lock pointer; lies in the RF group, hence `CONFIG_HEAP_TLSF_USE_ROM_IMPL=n` is mandatory | [Ref] |
| `0x2f07fc40` | ROM pointer to `phy_param` (PHY state structure) | [RE] |
| `0x2f050000` | `esp-sdr` snapshot repack buffer (group A, when the gate gives only B to RF) | [Ref] |

- A group belongs at any time either to the **CPU** or to the **RF block**. While RF owns it, CPU reads return
  invalid values and CPU writes are lost. [Ref]
- Opening the diagnostic path (stream RX, section 3.8) briefly enables the RF-SRAM writer, so the region from
  `0x2f060000` must stay reserved in stream mode too, although samples do not pass through it. [Ref]

### 2.3 Ownership gate `0x20586114`

`HP_SYSTEM_TCM_DATA_DUMP_CTRL_REG`, field `[31:0]` `TCM_DATA_DUMP_EN`, described as "hp tcm_data dump switch"
(32 single switches). [IDF] The group mapping is not in the IDF:

| Value | Effect | Tag |
|---|---|---|
| `0xff000000` (bits `[31:24]`) | RF owns group B (`0x2f060000`, 128 KiB); CPU has A | [HW] |
| `0x00ff0000` (bits `[23:16]`) | RF owns group A (`0x2f040000`); CPU has B | [HW]; no vendor use found [RE] |
| `0xffff0000` | RF owns both; a snapshot is written into both | [HW] |
| `0x00000000` | CPU owns both | [Ref+M] |
| single bits (e.g. `0xfe000000`) | partial release; the CPU sees interleaved words, no contiguous window. Not usable. | [Ref], not usable [HW] |
| bits `[15:0]` | **never set them**: with `0x0000ff00` the program stops, its own memory (presumably `0x2f020000` on) is gone | [HW] |

- **The register survives a restart of the chip.** [HW] The firmware has to clear it as early as possible, and no
  code may hang or crash while RF owns a group:
  - `0x0000ff00`: the program starts over and over. Way out: `esptool --no-stub --after no-reset write-mem 0x20586114
    0`, then a reset.
  - `0xff000000`: **the ROM itself crashes**, its data is in group B; not even the download mode starts. Way out:
    write 0 over JTAG with the system bus of the debug module (OpenOCD, `riscv dmi_write` to `sbcs`, `sbaddress0`,
    `sbdata0`), which needs no CPU.
- **Safety net: RTC watchdog with `WDT_STAGE_ACTION_RESET_RTC`.** It clears the gate, the chip starts normally after a
  hang at `0xff000000`. `WDT_STAGE_ACTION_RESET_SYSTEM` does not clear it, the ROM crashes as described. [HW]
- **While RF owns group B, no ROM function that uses ROM data may run**, not even `esp_rom_delay_us`, and interrupts
  stay masked until the gate is back at 0. [HW] Exception for the other core: 3.7.
- Use whole bytes only. After the write, a barrier, then a short settling time (RX side of the reference: 16
  sample periods). [Ref]
- Switching groups is a **single register write** and works while the RF engine runs (RX). [Ref+M]
- In Espressif's code only `adctrig` (`librftest.a`) writes the gate; `libphy.a` and the ROM do not (for
  `lui`-based addressing). [RE]

---

## 3. RX capture paths

Three paths exist. Paths 1 (3.6) and 2 (3.7) use the data-dump engine and RF-SRAM; path 3 (3.8) uses the diagnostic
bus and PARLIO.

### 3.1 Registers: HP System `0x20586000` [IDF]

| Address | IDF name | Field | Use |
|---|---|---|---|
| `0x20586004` | `HP_SYSTEM_CLK_EN_REG` | bit 0 `REG_CLK_EN` | stream RX: set |
| `0x20586028` | `HP_SYSTEM_MODEM_DIAG_EN_REG` | `[15:0]` route `hp_probe_out[15:0]` as `modem_diag[15:0]`; `[31:16]` route `lcd_data_out[15:0]` as `modem_diag[31:16]` | stream RX: `0xffffffff` |
| `0x2058603c` | `HP_SYSTEM_TCM_RAM_PWR_CTRL0_REG` | bit 0 `TCM_CLK_FORCE_ON` | dump and TX init: set |
| `0x20586050` | `HP_SYSTEM_PROBEA_CTRL_REG` | `[15:0]` `PROBE_A_MOD_SEL`, `[23:16]` `PROBE_A_TOP_SEL`, bit 28 `PROBE_GLOBAL_EN` | stream RX: set bit 28 |
| `0x20586114` | `HP_SYSTEM_TCM_DATA_DUMP_CTRL_REG` | gate, section 2.3 | |

### 3.2 Registers: Modem SysCon `0x20109c00` [IDF]

| Address | IDF name | Bits | Use [Ref] |
|---|---|---|---|
| `0x20109c04` | `MODEM_SYSCON_CLK_CONF_REG` | 31 `CLK_DATA_DUMP_EN`; **21 `CLK_DATA_DUMP_MUX`** (reset 1); 22 `CLK_ETM_EN`; 12 `CLK_I2C_MST_SEL_160M`; 9–11 `…_INV_ENA` | TX init: `0xffffffff`; TX rate: bit 21 per rate (5.2); RX: `0xffffffff`, then set bits 31 and 21 |
| `0x20109c08` | `MODEM_SYSCON_CLK_CONF_FORCE_ON_REG` | 31 `CLK_DATA_DUMP_FO` | set bit 31 |
| `0x20109c0c` | `MODEM_SYSCON_CLK_CONF_POWER_ST_REG` | `[31:28]` `CLK_MODEM_APB_ST_MAP`, `[27:24]` `CLK_MODEM_PERI_ST_MAP`, `[23:20]` `CLK_WIFI_ST_MAP`, `[19:16]` `CLK_BT_ST_MAP`, `[15:12]` `CLK_FE_ST_MAP`, `[11:8]` `CLK_ZB_ST_MAP` | clear `[31:24]` and `[15:12]`, then `| 0x44004000` (APB = 4, PERI = 4, FE = 4) |
| `0x20109c10` | `MODEM_SYSCON_MODEM_RST_CONF_REG` | 31 `RST_DATA_DUMP`; 12 `RST_FE_ADC`; 11 `RST_FE_DAC` | pulse bit 31 (set, clear): reset of the data-dump block |
| `0x20109c14` | `MODEM_SYSCON_CLK_CONF1_REG` | 21 `CLK_FE_DAC_EN`; 20 `CLK_FE_ADC_EN`; 15 `CLK_FE_APB_EN`; 14 `CLK_FE_160M_EN`; 13 `CLK_FE_80M_EN`; 12 `CLK_FE_40M_EN`; 11 `CLK_FE_20M_EN`; 10 `CLK_WIFI_APB_EN` | set mask `0xe400` (bits 15, 14, 13, 10) |
| `0x20109c18` | – | bit 1 read by `phy_pbus_workmode` | the only `0x20109xxx` register the ROM touches [RE] |

Espressif's `rftest_open_clk` enables **all** modem clocks (`0x20109c0c = 0xffffffff`, `0x20109c14 = 0xffffffff`);
the references set only the subset above. [RE]

### 3.3 Registers: Modem Datadump `0x20109000` (not defined in the IDF)

| Address | Field | Function | Tag |
|---|---|---|---|
| `0x20109004` | `[16:0]` | count field; Espressif writes `(n + 1) & 0x1ffff` (17 bit) | [RE] |
| | `[21:0]` | the references treat the low 22 bits as ring length (mask `0x803fffff`), overwriting `[21:17]` | [Ref]; conflict with [RE], [Open] |
| | bit 17 | aperture (continuous, wraps at the ring) mode; the references **set** it (the finite mode writes at SRAM offset 0); Espressif **clears** it (finite mode) | [Ref] / [RE] |
| | bit 18 | references: reset pulse (write with, then without bit 18). Espressif: **done flag** (read) | [Ref] / [RE] |
| | bit 19 | trigger pulse for a snapshot (set, clear) | [Ref], [RE] (mode 0) |
| | bits 21:20 | Espressif clears them; the references do not touch them | [RE] |
| | bits `[30:22]` | implementation-specific; must not be cleared or the writer stalls (e.g. `0x03c00000`). Keep the read value on every write. | [Ref] |
| | bit 31 | writer running (start/stop) | [Ref], [RE] |
| `0x20109008` | `[20:17]` | capture point / mode; dump and play use 3 (Espressif mode 5 also sets 3) | [Ref], [RE] |
| | `[24:21]` | rate divider (tables in 3.4 and 5.2); Espressif writes `rate > 1 ? rate >> 1 : 0` | [Ref+M], [RE] |
| | `[16:0]` read | capture write pointer: index in `[15:0]`, bit 16 = the ring has wrapped at least once | [HW]; during playback it reads 0, there is no readable position [HW] |
| `0x2010900c` | low bits | playback count, 16 384 works | [HW] |
| | bit 19 | loop; without it the buffer plays once | [HW] |
| | bit 31 | start/enable; **the RX start clears this bit** | [HW] |
| `0x20109018` | `[23:0]` | four 6-bit lane fields `f0 [5:0]`, `f1 [11:6]`, `f2 [17:12]`, `f3 [23:18]`; default 24, 25, 26, 27 | [Ref], [RE] |
| | bit 24 | set | [Ref], [RE] |

- `esp-sdr` names `0x2010900c` "DUMP_MAC" in the capture path, `esp32-iq-tx` names it "PLAY"; same address. [Ref]
- **`0x2010900c` appears in none of the four S31 libraries and not in the ROM.** [RE]

### 3.4 Espressif's dump function `adctrig` [RE]

`librftest.a`, object `mac_common.o`. The only Espressif code that drives `0x20109004/08/18` and the gate.

Parameters (from use): `n` (a0) count; `mode` (a1) capture point; `b` (a2, mode 7 only) low byte of `0x20104e3c`;
`rate` (a3); `gmode` (a5) gain handling (1 = fixed, 2 = delay while waiting, 3 = alternate two gains); `gain_a`
(a6), `gain_b` (a7); on the stack `delay_us`, `print`.

1. `0x20109008[24:21] = rate > 1 ? rate >> 1 : 0`.
2. `0x20109c04 = 0xffffffff`.
3. `0x20100800 |= 0x4`.
4. `0x20109004[16:0] = (n + 1) & 0x1ffff`; clear bit 17 (cleared a second time before the mode selection).
5. `0x20109018` lanes and bit 24 (lane table below).
6. Gate `= 0xff000000`.
7. `0x20109004 &= ~0x00300000` (bits 21:20).
8. Gain: `gmode == 1`: `0x2010702c[31:24] = gain_a`, then set bit 23. `gmode == 3`: the same with `gain_b`.
9. Mode: `0x20109008[20:17]` and extra writes (table below).
10. `0x20109004 |= 0x80000000` (start).
11. `mode == 0` only: `0x20109004 |= 0x80000`, then `&= ~0x80000` (trigger). `mode == 12`: `ble_rx_start(0, 0)`
    instead. Other modes wait for an external trigger.
12. Wait until `0x20109004` bit 18 (done) is set or `0x2010d800 − start > 1 000 000` (time counter). `gmode == 3`
    alternates `gain_b`/`gain_a` per pass; `gmode == 2` waits `delay_us`.
13. Read `0x20109008` (end pointer, `& 0xffff` for the log).
14. `0x20109004 &= ~0x80000000` (stop); gate `= 0`.
15. Optional log: start `0x2f060000`, length `0x20000`.

| `mode` | `0x20109008[20:17]` | Extra writes |
|---:|---:|---|
| 0 | `0xf` | `0x201020b4 &= ~1` |
| 1 | 1 | `0x201020b4 &= ~1` |
| 2 | 0 | `0x201020b4 &= ~1` |
| 3 | 1 | `0x201020b4 &= ~1` |
| 4 | 2 | `0x201020b4 &= ~1` |
| 5 | 3 | `0x201020b4 &= ~1` (the RX reference uses field value 3) |
| 6 | 4 | `0x201020b4 &= ~1` |
| 7 | 5 | `0x201020b4 &= ~1`; `0x20104e3c |= 0x100`; low byte of `0x20104e3c` = `b` |
| 8–11 | `mode & 0xf` | `0x201020b4 &= ~1` |
| 12 | 9 | `0x20109c04 &= ~0x200000` (mux bit 21 off); `0x201020b4 |= 1`; `0x201020ac = (v & 0x1fffffff) | 0x40000000` |
| > 12 | `mode & 0xf` | `0x201020b4 &= ~1` |

| `mode` | f0 | f1 | f2 | f3 |
|---|---:|---:|---:|---:|
| default | 24 | 25 | 26 | 27 |
| 11 | 20 | 21 | 22 | 23 |
| 12 | 20 | 21 | 8 | 11 |

Names of the capture points are unknown. [Open]

### 3.5 Common dump-mode setup

Small vendor functions in `librftest.a` [RE]:

| Function | Register effect |
|---|---|
| `set_dump_mode(x)` | `0x201008cc &= ~0x00780000`; `0x201070b8 = (v & ~7) | (x == 0 ? 1 : 0)` |
| `rftest_open_clk` | `0x20109c04 |= 0xfffff000`; `0x20109c14 = 0xffffffff`; `0x20109c0c = 0xffffffff`; `0x2010f018`, `0x2010f01c`, `0x2010f020` (block `MODEM_LPCON`) `= 0xffffffff` |
| `rftest_init` (excerpt) | `0x205871e0 = 0x3d`; modem peripheral clock on; `rftest_open_clk`; `0x20109c04 |= 0x1000`; `0x205048c4 = 0`; then `phy_init`, `mac_init` |

So `0x201008cc` and `0x201070b8` are dump-specific (`set_dump_mode`). [RE] `0x20100800 |= 0x4` is done by
`adctrig` and both references; its purpose is [Open].

### 3.6 Path 1: snapshot into RF-SRAM

Sequence [Ref]:

1. Gate `= 0xff000000`; barrier.
2. `0x20109008 = (v & ~0x01fe0000) | (div << 21) | (3 << 17)`.
3. `0x20109004 = (reset_ctrl & ~0x803fffff) | capacity | 0x20000 | 0x40000`; then the same without `0x40000`.
4. `0x20109004 |= 0x80000000` (start); `|= 0x80000`; `&= ~0x80000` (trigger).
5. Poll the write pointer `0x20109008 & 0x1ffff` until `≥ count + 256`; timeout 3 000 000 cycles.
6. `0x20109004 &= ~0x80000000`; gate `= 0`.

- `reset_ctrl` is the value of `0x20109004` read during init after the clock steps and before writing ring
  parameters; its bits `[30:22]` are kept on every write. [Ref]
- The first 256 samples are settling and are discarded. [Ref]
- Divider and rate:

| `0x20109008[24:21]` | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Clock divided by | 1 | 2 | 3 | 4 | 6 | 8 | 9 | 10 | 12 | 20 | 24 |
| MSa/s with `0x20109c04` bit 21 = 1 | 80 | 40 | 26.7 | 20 | 13.3 | 10 | 8.9 | 8 | 6.7 | 4 | 3.3 |
| MSa/s with bit 21 = 0 | 32 | 16 | 10.7 | 8 | 5.3 | 4 | 3.6 | 3.2 | 2.7 | 1.6 | 1.3 |

Measured with the write pointer; 11 to 15 act like 0. [HW]

- **At 16 MSa/s the receiver does not sample evenly**: the distances are 81.25, 56.25, 56.25 and 56.25 ns, over and
  over, the same in snapshots and in streams. Only the place in this pattern changes from start to start. A signal at
  the offset f from the LO therefore has images at f ± 4 and f ± 8 MHz: −30 dB at 1 MHz, −24 at 2, −18 at 4, −14 at 6.
  So nothing is filtered down from 16 MSa/s; 20 MSa/s is even, and so is transmitting at 16 MSa/s. [HW]

- The ring parameter may be larger than 16 384: 20 000, 26 624 and 31 000 words are written to the end. The capacity is
  set by the usable size of group B (section 2.2). [HW]
- → capability: RX `PF_SNAPSHOT`, rates 80/40/20/10/8/4 MSa/s, up to ~27 628 samples.

### 3.7 Path 2: gap-free bank rotation in RF-SRAM

The writer runs once and cycles through a ring of 16 384 words; the gate decides which group it writes. Each group
serves one half of the ring: A the words 0 to 8191, B 8192 to 16 383. [HW]

1. Mask interrupts. `ctrl = (reset_ctrl & ~0x803fffff) | 16384 | 0x20000`.
2. `0x20109008 = (v & ~0x01fe0000) | (div << 21) | (3 << 17)`; `0x20109004 = ctrl | 0x40000`; `0x20109004 = ctrl`.
3. Gate `= 0x00ff0000` (group A to RF); `0x20109004 = ctrl | 0x80000000`.
4. Per half: when the pointer is 128 words before the end of the half, gate `= 0xffff0000`: **the writer fills both
   groups**. When it has passed the end, gate `=` the group of the next half. The released half is complete; read it.
5. End: `0x20109004 = ctrl` (writer off), gate `= 0`, only then interrupts on.

- **Switch off the packet watchdog of the PHY**: `0x20107c3c` and `0x20107c40`, clear bits 31 and 30. Without Wi-Fi
  packets it resets the baseband every 139.27 ms, and the samples stand still for 1.75 µs, in every RX path. One of
  the two registers is enough; the PHY may set them again when it tunes [Ref]. [HW]
- **Step 4 needs the overlap.** The switch itself is exact to the sample, no word is lost or doubled at 4 to 80 MSa/s.
  But the CPU switches a few words after the boundary, and those words would be missing in the next half. [HW]
- 20 MSa/s: 4 s without a lost sample, checked by the phase of a carrier over 511 boundaries. At 40 MSa/s no loss was
  seen, at a lower resolution. At 80 MSa/s the CPU keeps up, the phase is not checked. [HW]
- Reading a half (8192 words, sum of all) takes 19 700 cycles, 2.4 per word: 15 % of one core at 20 MSa/s, 60 % at
  80 MSa/s. [HW]
- The internal SRAM is not cached, the CPU sees the samples at once. [HW]
- Gives the full 10 bits, needs neither pins nor PARLIO.
- **Split of the cores: rotation on core 0, everything else on core 1**, for RX and TX. **Only core 1 has the vector
  unit**; the rotation does not need it, filters and demodulation do. On core 1 a late answer costs nothing: 8 MB of
  buffer hold 200 ms. [HW]
  - Live with the PC at 20 MSa/s with 8 bits and 16 MSa/s with 10 bits, RX and TX: no sample lost, no phase step at the
    boundaries. Core 0 has at least 22 000 cycles left per half.
  - **FreeRTOS counts its time on core 0.** With interrupts masked for the whole stream every delay and timeout on
    core 1 stands still. So let the interrupts in once per half, after the packing and only if 8000 cycles are left:
    that takes 2000 cycles at most, and `vTaskDelay(1)` on core 1 returns within 2.5 ms.
  - The capture task needs the highest priority, or the tick hands core 0 to another task. USB, its interrupts and
    `esp_timer` belong on core 1 (section 8).
  - Load of core 1 at 20 MSa/s: copying for USB 9 %, FM demodulation (method of 3.8) 55 %.
  - Rotation and demodulation both on core 1 fill it to 94 % at 20 MSa/s, although the vector unit packs there.
- **The buffer belongs into PSRAM**: the PC pauses for up to 25 ms now and then, internal SRAM holds only a few ms. With
  8 MB a pause of 150 ms costs nothing. Core 0 packs straight into PSRAM; cycles per half, of 131 000 at 20 MSa/s: 8
  bits 95 000 to 108 000, with claimed cache lines (section 7) 69 000 (63 600 into internal SRAM); 10 bits, 5 bytes
  for 2 samples, up to 129 000, with claimed lines 78 000 (42 100). [HW]
- **A task that uses the vector unit on core 0** is moved to core 1 by FreeRTOS without a message. FPU and vector unit
  are switched on by their first instruction through an exception: use them once before masking the interrupts. [HW]
- **During a stream neither core may run code that needs ROM data in group B.** The PHY library breaks this once per
  second (timer of the PLL tracking, crash): call `phy_track_pll_deinit()` once after `esp_phy_enable()`. [HW]
- **Tuning during a stream**: end the capture and close the gate, tune on core 1, wait 1 ms, start again. 1.7 ms are
  lost, 2.6 ms below 2340 MHz (6.4). The time that passed gives the index of the next sample: 16 CPU cycles per
  sample at 20 MSa/s, exactly, as both clocks come from one crystal. The gain can change without a break, by
  register. [HW]
- **Before every restart of the software the writer has to stop and the gate to close**, also behind a crash: otherwise
  the ROM crashes (2.3). Every way ends in `esp_restart_noos()`, wrapped with `--wrap`; for a hang the RTC watchdog.
  Checked with crash, restart, hang and reset by USB in the middle of a stream. [HW]
- **The PLL holds without the tracking**: over 14 s and 4 °C the frequency stayed within 1 kHz. The capacitor has room
  from −10 to +15 codes around the one the PHY chooses. [HW] Over larger changes of temperature: [Open].
- **The cache functions of ROM and IDF (`esp_cache_msync`) crash during a stream**: they find their table through
  `0x2f07ffbc` in group B. Use the registers: `CACHE_SYNC_MAP_REG` = 16, `CACHE_SYNC_ADDR_REG`, `CACHE_SYNC_SIZE_REG`,
  then `CACHE_SYNC_CTRL_REG` = 1 (invalidate) or 4 (write back, twice: erratum), and wait for `CACHE_SYNC_DONE`. [HW]
- **Filtering on core 1**: core 0 unpacks to 16 bits in internal RAM, the odd and the even samples apart, 57 700 cycles
  per half. Core 1 decimates with halfbands (section 7.1): from 20 MSa/s to 10, 5, 2.5 and 1.25. Two halves in
  internal RAM are enough, if core 1 never does anything else for more than about 0.2 ms at a time. [HW]
- With the CIC and halfbands of the C5 (C5 §8) core 0 filters alone, 83 500 cycles per half at 20 MSa/s: enough for
  decimation by 60 and more. [HW]
- → capability: RX profile `PF_CONTINUOUS` via bank ring, rates as 3.6.

### 3.8 Path 3: continuous stream (diagnostic bus → GPIO matrix → PARLIO → GDMA)

The receiver exposes 10-bit I and 10-bit Q on an internal diagnostic bus. The upper 8 bits of each are looped
back through the GPIO matrix onto 16 pins and captured by PARLIO (16 bit wide) with GDMA into RAM. Capture needs
no CPU. Only 8 bits per component because PARLIO is 16 bits wide. [HW]

**When to use it** [HW]: only if the chip has to compute so much that core 0 is needed too. The bank rotation keeps it
busy with masked interrupts at any rate (3.7).

| At 20 MSa/s | Bank rotation (3.7) | PARLIO |
|---|---|---|
| Load of the cores, live to the PC | core 0 100 %, core 1 9 % | one 19 %, of it 11 % interrupts of the DMA; the other 1 % (USB) |
| Bits per component | 10 | 8 |
| RF-SRAM | both groups | only group B for a moment at the start; group A is free, for the DMA ring too |
| Pins | none | 17, unconnected |

- Without a job for the samples core 1 is loaded with 11 % at 20 MSa/s, 22 % at 40 and 44 % at 80. No loss at 80
  MSa/s, not even while core 0 copies 460 MB/s in internal RAM or into PSRAM. So core 0 is free for a network or for
  the protocol.
- **Demodulation on the chip works at 20 MSa/s**: FM with 60 kHz deviation, 1 kHz tone, 33 dB SNR, 9.4 cycles per
  sample, core 1 at 70 % with everything. First stage: complex FIR of 32 taps, one output for 8 samples, with the
  vector instructions (`esp.vmulas.s8.xacc`, assembler option `+xespv`). Plain C with a sum of 8 needs 19.6 cycles per
  sample and ends at 16 MSa/s.
- It is for reception only. A modulator on the chip has to fill the RF-SRAM (5.5): 16 cycles per sample at 20 MSa/s,
  7.6 of them for unpacking alone.

**Modem Widgets `0x20109400`** (`modem/modem_widgets_reg.h`) [IDF]:

| Address | Name | Field | Stream RX writes [Ref] |
|---|---|---|---|
| `0x20109400` | `MODEM_WIDGETS_CLK_CONF_REG` | bit 0 `CLK_EN` | set bit 0 |
| `0x20109404` | `MODEM_WIDGETS_MODEM_DIAG_FIX_SEL_REG` | bit 10 `DIAG_BUS_FIX_LOW_EN`, `[9:5]` `FIX_SEL_LOW`, `[4:0]` `FIX_SEL_HIGH` | `BIT(10) | (22 << 5)` |
| `0x20109408` | `MODEM_WIDGETS_MODEM_DIAG_EXCHANGE_REG` | `[3:0]` `EXCHANGE0_SEL` … `[15:12]` `EXCHANGE3_SEL` | `0x32f2` (EX3 = 3, EX2 = 2, EX1 = 0xf, EX0 = 2) |

Meaning of source 22 and of the exchange values: [Open].

**GPIO matrix signals** (`soc/gpio_sig_map.h`) [IDF]: `HP_PROBE_TOP_OUT0_IDX … OUT7_IDX` = 118 … 125;
`LCD_DATA_OUT_PAD_OUT0_IDX … OUT3_IDX` = 154 … 157; `HP_PROBE_TOP_OUT8_IDX … OUT15_IDX` = 204 … 211.

**Pin routing**: any 16 free pins in `GPIO_MODE_INPUT_OUTPUT` and one for the clock, nothing connected to them. [HW]
**Not 33 and 34, these are the USB-Serial/JTAG** (the reference uses them and loses the port). [HW] A free pin follows
the weak pull up and pull down; check it before the outputs are switched on.

| Pin index `j` | Output signal |
|---:|---|
| 0–5 | `HP_PROBE_TOP_OUT(j + 2)` (probe 2–7) |
| 6–7 | `HP_PROBE_TOP_OUT8 + (j − 6)` (probe 8, 9) |
| 8–11 | `HP_PROBE_TOP_OUT8 + (j − 4)` (probe 12–15) |
| 12–15 | `LCD_DATA_OUT_PAD_OUT0 + (j − 12)` (LCD 0–3) |

PARLIO data bit `k` reads pin index `k XOR 8`. [HW]

**Clock**: `CLKOUT_SIG_REF_80M` on the clock pin, from there into PARLIO as external clock (`PARLIO_CLK_SRC_EXTERNAL`,
`free_clk`). **The sampling edge changes with every start of the chip**, on the wrong one single samples are wild. So
measure both edges (`esp_rom_gpio_connect_in_signal`, inverted or not) at 80 MSa/s with noise: mean square of the
second difference over the mean square is 0.06 to 0.16 on the right edge, 3 to 5 on the wrong one. [HW]

**Other registers touched**: `0x20107c04` (BB + 0x04): clear mask `0x400000ff` (bits 0–7 and 30), purpose [Open].

**Start sequence** (second CPU halted, inside a critical section), after it the packet watchdog off (3.7) [HW]:

1. Gate `= 0xff000000`; barrier.
2. `0x201008cc &= ~0x00780000`.
3. `0x201070b8 = (v & ~7) | 1`.
4. `0x20100800 |= 0x4`.
5. `0x20109c04 = 0xffffffff`.
6. `0x2010900c &= ~0x80000000`.
7. `0x2058603c |= 1`.
8. `0x20109c04 |= 0x80200000` (bits 31, 21).
9. `0x20109c08 |= 0x80000000`.
10. `0x20109c14 |= 0xe400`.
11. `0x20109c0c = (v & ~0xff00f000) | 0x44004000`.
12. `0x20109c10 |= 0x80000000`; then `&= ~0x80000000`.
13. `0x20109008 = (v & ~0x01fe0000) | (3 << 17)` (divider 0).
14. `0x20109018 = (v & ~0xffffff) | 24 | (25 << 6) | (26 << 12) | (27 << 18) | 0x1000000`.
15. `ctrl = (0x20109004 & ~0x803fffff) | 16383 | 0x20000`; `0x20109004 = ctrl | 0x40000`; `0x20109004 = ctrl`.
16. `0x20586004 |= 1`.
17. `0x20586050 |= 0x10000000`.
18. `0x20109400 |= 1`.
19. `0x20109408 = 0x32f2`.
20. `0x20109404 = 0x400 | (22 << 5)`.
21. `0x20107c04 &= ~0x400000ff`.
22. `0x20586028 = 0xffffffff`.
23. `0x20109004 = ctrl | 0x80000000`.
24. Wait 64 NOP loop iterations.
25. Gate `= 0`; barrier.

Then set the divider (`parlio_ll_rx_set_clock_div`, 80 MSa/s divided by a whole number), enable the unit, reset its
FIFO, start the soft delimiter, start reception with `partial_rx_en`. [HW]

**PARLIO configuration** [HW]: 16-bit data width; no valid pin; soft delimiter, positive edge; LSB first;
partial-receive callback; DMA burst 64; queue depth 1; ring of 64 512 bytes, reported in regions of up to 4092 bytes.

- **The newest region reported may still be receiving DMA writes**; a region is complete only once the next one is
  reported. [Ref]
- Rates: 80 MSa/s divided by 1, 2, 4, 5, 8 and 16 checked. [HW] The lower rates take every n-th sample, **no digital
  decimation**: below 80 MSa/s everything the analog filter (6.5) lets through folds in.
- → capability: RX profile `PF_CONTINUOUS`, format `CI8`, up to 20 MSa/s over USB.

**Stop** [HW]: stop the soft delimiter; `parlio_rx_unit_trigger_fake_eof`; disable the PARLIO unit. Nothing else is
undone: data-dump writer, clocks, PBUS and diagnostic settings stay as they are. The TX init (5.1) builds all states
it needs itself. [Hyp]

---

## 4. Sample formats and sign

| Path | Word | Layout | Tag |
|---|---|---|---|
| RX stream (PARLIO) | 16 bit per sample | byte 0 = I[9:2], byte 1 = Q[9:2], signed 8 bit each, usable directly as `I + jQ`, a signal above the LO has a positive frequency | [HW] |
| RX snapshot / bank ring (RF-SRAM) | 32 bit | two 10-bit signed values in `[9:0]` and `[19:10]`; `[26:20]` is the gain index in force for this sample, `[31:27]` a state of the AGC. **I is `[19:10]`, Q is `[9:0]`**; the other way round the spectrum is mirrored | [HW] |
| TX playback (RF-SRAM) | 32 bit | I (10 bit signed) in `[9:0]`, Q (10 bit signed) in `[19:10]`, the other way round than RX; `I + jQ` with a positive frequency lies above the LO; `[31:20]` = 0 | [HW] |


---

## 5. TX paths

### 5.1 Switching between RX and TX [HW]

Bring-up as for RX (6.5), clocks as 3.8, steps 2 to 14. The vendor's test tone is not needed: without
`esp_phy_rftest_init()` `esp_phy_wifi_tx_tone()` hangs, and with IDF v6.1 `esp_phy_rftest_init()` does not return.

**Transmitter on** (15 µs):

1. Mute: `0x2010900c = 0`; gate `= 0`; `0x20100890 = (v & ~0xf00) | 0x800`; barrier.
2. `0x2010041c &= ~0x40000`; `0x20100420 &= ~0x40000` (tone generator off, else it sends instead of RF-SRAM [Ref+M]).
3. `phy_pbus_debugmode()`; `phy_pbus_xpd_tx_on(pa, bb)`;
   `phy_pbus_set_dco(phy_param + 168 + 8 * phy_txbbgain_to_index(bb))`.
4. `phy_dac_rate_set(0)`; `phy_set_txclk_en(1)`; `phy_set_rxclk_en(0)`; `0x201070dc &= ~0x10000`.
5. Mirror image correction (5.7).

**Back to reception** (17 µs), the order matters:

1. `phy_pbus_debugmode()`; `phy_pbus_xpd_tx_off()`; then mute.
2. `phy_set_txclk_en(0)`; `phy_pbus_xpd_rx_on(1)`; `phy_set_rxclk_en(1)`.
3. `phy_pbus_workmode()`; `0x20109c04` as for RX; force the gain again, `workmode` sets the index to `0x32`.

- **Transmitter off before `phy_pbus_workmode()`**, or the carrier goes out about 16 dB stronger for 40 to 80 ms.
- **Receiver on before `phy_pbus_workmode()`**, or it stays deaf for up to 150 ms: constant samples, DC near 100 LSB.
- In this order the reception is complete from the first 7.5 µs on, level and DC included.
- **Every radiating path runs under the RTC watchdog** with `WDT_STAGE_ACTION_RESET_RTC` (2.3): the engine plays on
  without the CPU.

### 5.2 Rate matrix

The table of 3.6 holds for playback too. [HW] for 16, 20, 32, 40 and 80 MSa/s.

→ capability: TX native rates 80/40/32/20/16 MSa/s and below, format: 10-bit I/Q word.

### 5.3 Loop playback [HW]

1. Gate `= 0`; write the words into group A or B; barrier.
2. Transmitter on (5.1).
3. `0x20109c04` bit 21 and `0x20109008[24:21]` for the rate, `0x20109008[20:17]` = 3.
4. Gate `= 0x00ff0000` (A) or `0xff000000` (B); `0x20100890 = (v & ~0xf00) | 0xe00`.
5. `0x2010900c = count | 0x80000 | 0x80000000`; barrier.

End: back to reception (5.1). Clearing the start bit alone does not silence the carrier. [Ref]

- Loop length: a multiple of 256 samples is the conservative rule. [Ref]
- **New content without a break**: write it into group B, gate `= 0xff000000`, 64 cycles, write it into group A as well,
  gate `= 0x00ff0000`. The source has to lie elsewhere: while the engine has group B the CPU cannot read it.
- **A number of rounds**: the engine does not count, the CPU cycle counter stops it, exact to 0.1 µs over 70 ms. If all
  rounds fit into the memory with silence behind them, let the stop fall into the silence.
- → capability: TX profile `PF_LOOP`, `max_samples` 16 384; longer signals by 5.5.

### 5.4 Periodic playback (Timer → ETM → REGDMA) [Ref]

REGDMA writes registers only; it does not move IQ data.

Registers:

| Address / object | IDF name | Use | Tag |
|---|---|---|---|
| `0x20580024` | `TIMG_T1CONFIG_REG(0)` | bit 31 `T1_EN`, bit 10 `T1_ALARM_EN`, bit 29 `T1_AUTORELOAD`, bit 30 `T1_INCREASE`, `[28:13]` `T1_DIVIDER` | [IDF] |
| `0x20580044` | `TIMG_T1LOAD_REG(0)` | write triggers reload | [IDF] |
| `0x2070015c` | `LP_SYSTEM_REG_BACKUP_DMA_CFG2_REG` (`lpsysreg.backup_dma_cfg2`) | entry address of the next REGDMA chain | address [IDF], role [Ref] |
| `0x20341000` | `PAU_REGDMA_CONF_REG` | = 0 | [IDF] |
| `0x20341004` | `PAU_REGDMA_CLK_CONF_REG` | `clk_en` = 1 | [IDF] |
| `0x20341008` | `PAU_REGDMA_ETM_CTRL_REG` | = 0 | [IDF] |
| `0x20341018` | `PAU_INT_ENA_REG` | = 0 | [IDF] |
| `0x20341020` | `PAU_INT_CLR_REG` | = 3 | [IDF] |
| ETM task 297 | `REGDMA_TASK_START0` | starts the REGDMA chain; trigger peripheral `ETM_TRIG_PERIPH_MODEM` | [IDF] |
| GPTimer | IDF driver | 20 MHz, two timers, ETM event `ALARM_MATCH`, ETM task `EN_ALARM` | [Ref] (use), [IDF] (driver) |

Timers: two GPTimers, 20 MHz, counting up; per reference comment they are hardware timers T0 and T1 of group 0.
ETM: each timer's `ALARM_MATCH` → `REGDMA_TASK_START0`; plus timer 0 event → timer 0 `EN_ALARM` (re-arm).
Alarm values: timer 0 = `period_us × 20`, auto-reload; timer 1 = `(ceil(count × 10⁶ / rate) + 20) × 20`, one-shot.
Both counters 0 before start. Writing `T1LOAD` triggers the reload (reference writes 1; the load value was set to
0 before).

REGDMA node: five 32-bit words: `[0]` = `2 << 16` (last node additionally `| 0x80000000`), `[1]` = next node (last:
0), `[2]` = target address, `[3]` = value, `[4]` = mask.

Chain ON (timer 0 alarm):

| # | Target | Value | Mask |
|---|---|---|---|
| 1 | `0x2010900c` | 0 | all |
| 2 | `0x20586114` | `0xff000000` | all |
| 3 | `0x20100890` | `0xe00` | `0xf00` |
| 4 | `0x2010900c` | `count | 0x80000000` (no loop bit) | all |
| 5 | `0x20580024` | 0 | `0x80000000` |
| 6 | `0x20580044` | 1 | all |
| 7 | `0x20580024` | `0x80000400` | `0x80000400` |
| 8 | `0x2070015c` | address of chain OFF | all (last node) |

Chain OFF (timer 1 alarm):

| # | Target | Value | Mask |
|---|---|---|---|
| 1 | `0x2010900c` | 0 | all |
| 2 | `0x20586114` | 0 | all |
| 3 | `0x20100890` | `0x800` | `0xf00` |
| 4 | `0x20580024` | 0 | `0x80000000` |
| 5 | `0x2070015c` | address of chain ON | all (last node) |

Each chain sets the entry point of the next event, so ON and OFF alternate.

PAU setup before start: bus clock on; `PAU_REGDMA_CONF = 0`; `PAU_REGDMA_ETM_CTRL = 0`; `PAU_REGDMA_CLK_CONF.clk_en
= 1`; `PAU_INT_ENA = 0`; `PAU_INT_CLR = 3`; wait, work and backup timeouts 1023 each; read interval 1; link count
`SOC_PM_PAU_LINK_NUM − 1`; link address = chain ON. Then enable the ETM channels, start timer 0.

Stop: stop timer 0; disable ETM channel ON; wait 3 ms plus 1 tick (lets the last chain OFF run); disable ETM
channel OFF; mute.

Constraint: `period ≥ duration + 25 µs`.

→ capability: periodic TX bursts (period ≥ duration + 25 µs). Not in the protocol.

### 5.5 Continuous TX by gate rotation [HW]

The counterpart of 3.7: loop over 16 384 words, group A plays the words 0 to 8191, B 8192 to 16 383. The gate changes
while the engine runs, the CPU refills the released group.

1. Fill both halves, **each group also with the first 64 or more samples of the next half** (in A from word 8192, in B
   from word 0). Without this overlap every change leaves a dip of about 1 µs.
2. Interrupts masked, start as 5.3 with count 16 384 and group A.
3. The position is not readable (3.3), the **CPU cycle counter** gives the pace: 20 cycles per sample at 16 MSa/s, 16
   at 20 MSa/s, counted from the start. CPU and engine clock do not drift apart.
4. Half the overlap after each boundary: change the gate, refill the released group.

- **Live from the PC**: USB writes into PSRAM (section 7), core 1 copies from there into internal RAM, core 0 converts
  and plays. Cycles core 0 needs per half with 64 samples of overlap, 8 bits with the level set by two tables of 256
  words: 91 200, always the same, of 131 072 at 20 MSa/s and 163 840 at 16 MSa/s. 1.6 ms of samples in internal RAM
  are enough. Copying takes core 1 52 800 cycles per half on average, 40 % at 20 MSa/s. No underrun, no phase step at
  the changes.
- **Core 0 must not read from PSRAM at 20 MSa/s.** With the level it needs all of the time on average, and with the
  next block fetched ahead by the cache (`CACHE_L1_DCACHE_PRELOAD_CTRL_REG`) 75 to 80 %, but 120 000 to 200 000 cycles
  now and then. Without the level (a fixed shift): 108 000 at most. 10 bits (5 bytes for 2 samples, packed as in 3.7)
  from PSRAM at 16 MSa/s: 134 000. Better: core 1 unpacks to 16 bits and sets the level with the vector unit, then core
  0 only converts, 66 000, less than with 8 bits.
- **10 bits pay off for weak signals**: a tone 32 dB below full scale has its strongest spurious line at −43 dBc with 10
  bits, at −25 dBc with 8.
- A pause of the PC of 60 ms passes with 390 blocks (8 MB) filled before the start. At 16 MSa/s with 10 bits USB
  carries only 10 % more than the stream needs, so the buffer refills slowly.
- **End the stream with a short USB packet, and do not wait for data again before the next start.** Otherwise the
  transfer already waiting keeps the block length of the old format and swallows the first blocks of the new one.
- An empty buffer has to be filled with zeros, the engine never stops by itself.
- **Filtering on core 1** (section 7.1) from 10 MSa/s down to 20.8 kSa/s: 78 000 to 113 000 cycles per half including
  the copy from PSRAM, core 0 only converts, 66 000. Two halves of 16-bit samples in internal RAM are enough. Images at
  most −52 dBc. The first halves of the ring need more samples than these two hold: start when they are full again.
- → capability: TX profile `PF_CONTINUOUS`, 20 MSa/s with 8 bits, 16 MSa/s with 10 bits, the same as RX.

### 5.6 Duplex

Half duplex, switching in 17 µs (5.1). RX and TX share the LO, the bus of the analog part, the gate, the rate divider
and the clock; the RX start ends the playback. [HW] Both at once is not possible with one engine. [Hyp]

→ capability: duplex `half`.

### 5.7 Level and purity [HW]

`phy_pbus_xpd_tx_on(pa, bb)`: `pa` 0 to 63, `bb` a bit mask. Neither is monotonic, a table is needed:

| `pa` | 0 | 1 | 2 | 3 | 4 | 6 | 8 | 12 | 16 | 20 | 24 | 25 | 26 | 28 | 30 | 31 | 39 | 47 | 55 | 63 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| dB over `pa` 0 | 0 | 6 | 10 | 12 | 14 | 17 | 6 | 20 | 10 | 23 | 12 | 18 | 21 | 26 | 28 | 29 | 31 | 33 | 34 | 34 |

| `bb` | 0 | 1 | 2 | 4 | 8 | 16 | 32 | 64 | 128 | 160 | 256 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| dB over `bb` 0 | 0 | 0 | 6 | 10 | 6 | 3 | 6 | 1 | 2 | 8 | 4 |

- The library's own value for `pa` is 31 (`phy_param[18]`). The level in dBm is not measured.
- **Linear up to ±300** of ±511: two tones of the same level have their third-order products below −50 dBc up to there,
  −42 dBc at ±400, −28 dBc at ±500. `pa` and `bb` 0.
- Third-order products at ±300 with more `pa`, `bb` 0: up to 12 below −50 dBc, 20 −43, 28 −41, 30 −26, 31 −12 dBc. At
  half the amplitude `pa` 30 has −38 dBc.
- **`bb` stays 0.** With `pa` 31 it adds distortion (−34 to −37 dBc already at ±60), and from `bb` 2 at ±300 the chip
  resets.
- `pa` above 31 is measured at an amplitude of 30 only, not at full amplitude.
- → capability: TX level over 34 dB by the output stage, the rest by the amplitude.
- **`pa` while it transmits**: `phy_pbus_force_test(5, 1, 0x1c0 + pa)`, no gap in the stream. The samples in the ring
  still have the old level, so for about 1 ms the output is off by up to the distance of two settings.
- The analog filter of the transmitter has registers of its own (6.5).
- Carrier at the LO: −50 dBc at an amplitude of 100, −36 dBc at 30, `pa` and `bb` 0.
- **Mirror image: −30 dBc, −52 dBc with the PHY's own correction**, which its calibration leaves without effect.
  `0x20100c0c`: bit 13 = 1 (on), bit 14 = 0, `[12:6]` = `phy_param[208]`, `[5:0]` = `phy_param[209]`. Bytes swapped or
  bit 14 set: −24 and −30 dBc. −42 to −54 dBc over `pa`, `bb` and amplitude, −42 to −52 dBc from 2400 to 2900 MHz, at
  2750 MHz −31 dBc.
- **Frequency range: 2180 to 2910 MHz**, the same as RX, below 2340 and above 2900 MHz with the capacitor set by hand
  (6.4). At 5300 and 5800 MHz the PLL locks, but nothing comes out.

Signal over the band, `pa` and `bb` 0, amplitude 100, received with an ESP32-C5 (its own errors included):

| MHz | 2180 | 2220 | 2260 | 2300 | 2350 | 2400 | 2450 | 2494 | 2550 | 2600 | 2680 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| Received level, dBFS | −18 | −18 | −16 | −11 | −7 | −5 | −5 | −5 | −8 | −13 | −23 |
| Mirror image, dBc | −45 | −46 | −50 | −50 | −50 | −55 | −56 | −55 | −49 | −47 | −45 |
| Carrier at the LO, dBc | −49 | −47 | −50 | −51 | −48 | −57 | −54 | −54 | −52 | −50 | −49 |

The phase stays within 0.4 to 0.6° rms over 0.4 ms. From 2700 to 2910 MHz, measured with a HackRF: mirror image −28 to
−45 dBc, limited by the level that arrived.

---

## 6. Tuning, gain, bandwidth, DC and calibration

### 6.1 PHY functions

Most functions are in the chip ROM; addresses (jump-table entries) from `esp32s31.rom.phy.ld` [IDF]. The IDF gives
no prototypes; arguments come from the reference calls [Ref], refined by [RE] where noted.

| Function | ROM address | Calls (arguments) | Register effect [RE] |
|---|---|---|---|
| `phy_pbus_workmode` | `0x2f801348` | `()` | `0x20100884` bit 0 clear; `0x2010088c` bit 26 set; if `0x20109c18` bit 1: 1 µs, `0x2010702c[31:24] = 0x32`, set bit 23, 2 µs, clear bit 23 |
| `phy_pbus_debugmode` | `0x2f801344` | `()` | `0x2010088c` bit 26 clear; `0x20100884` bit 0 set |
| `phy_pbus_xpd_tx_off` | `0x2f801618` | `()` | `force_test` `(4,1,0)`, `(5,1,0)`, `(1,1,0)`, `(1,2,0)`, `(0,1,0)` |
| `phy_pbus_xpd_rx_on` | `0x2f801614` | `(1)` | `force_test` `(4,1,0)`, `(4,2,1)`, `(5,1,0)`, `(0,1,0x40)`, `(0,2,byte)`, `(1,1,0x189)`, `(1,2,x)`; `byte` = byte 2 of the structure at pointer `0x2f07fc40` |
| `phy_pbus_xpd_rx_off` | `0x2f801610` | `()` | `force_test` `(0,1,0)`, `(1,1,0)`, `(1,2,0)` |
| `phy_pbus_xpd_tx_on` | `0x2f80161c` | `(pa, bb)` | `force_test` `(0,1,0x80)`, `(0,2,0)`, `(4,2,0)`, `(1,1,0x7c)`, `(1,2,bb)`, `(4,1,0xb)`, `(5,1,0x1c0 + pa)` |
| `phy_pbus_rd` | `0x2f801340` | `(block 0..5, mode 1..2)` → value | reads a 9-bit field from PBUS memory (address `phy_pbus_rd_addr`, shift `phy_pbus_rd_shift`) |
| `phy_pbus_force_test` | `0x2f80133c` | `(block, mode, value 9 bit)` | `0x20100884 = (v & 0xfffe0001) | (mode << 15) | (val << 6) | (blk << 2) | 0x2`; then read `0x20100890` bit 31: if 0, clear `0x20100884` bit 1 again |
| `phy_set_rxclk_en` | `0x2f801400` | `(0|1)` | `0x20100890[15:14] = en ? 3 : 0` |
| `phy_set_txclk_en` | `0x2f8013fc` | `(0|1)` | `0x20100890[17:16] = en ? 3 : 0` |
| `phy_dac_rate_set` | `0x2f801310` | TX init `(0)` | `0x20100448[1:0]` = both `v & 1` |
| `phy_force_rx_gain` | `0x2f801458` | `(force 0|1, index)` | `0x2010702c[31:24] = idx`; bit 23 = `force` |
| `phy_rfrx_sat_rst` | `0x2f801648` | `(1)` AGC, `(0)` manual | `0x20107068 = 0x404`; `0x2010705c`: `en` → `|= 0xd1080000`, then `[18:0] = 0x800`; else `&= 0x2ef7ffff`, then `[18:0] = 0x400` |
| `phy_i2c_readReg` / `phy_i2c_writeReg` | `0x2f8012ec` / `0x2f8012f4` | `(block, host, reg[, value])` | section 6.2 |
| `phy_loopback_mode_en` | `0x2f8015f8` | `(0)` | |
| `phy_bb_bss_cbw40_dig` | `0x2f8013bc` | `(0)` | |
| `phy_bb_cbw_chan_cfg` | `0x2f801460` | `(0)` | |
| `phy_wifi_fbw_sel` | `0x2f801428` | `(0)` | |
| `phy_set_freq` | `0x2f801670` | `(MHz, 0)`; second argument is a kHz offset [RE] | section 6.3 |
| `phy_set_channel_rfpll_freq` | `0x2f801668` | `(MHz, xtal, mode)` per [Ref]; `(chan, xtal, offset)` per [RE] ([Open]); wrapped by `esp-sdr` | section 6.3 |
| `phy_write_gain_mem` | `0x2f8013b8` | `(a, b, c, index)`; wrapped by `esp-sdr` | `0x20100848 = a`; `0x2010084c = b`; `0x20100850 = c`; `0x20100844 = (v & 0xfff00000) | (i << 11) + 0x80000` |

Not in the ROM linker script (binary libraries, reachable only through ESP-IDF):

| Function | Library | Use |
|---|---|---|
| `force_rx_gain(force, idx, 0)` | `librftest.a` | TX init `(1, 10, 0)`. Effect: `0x2010702c[31:24] = idx`; clear bit 23; 5 µs; bit 23 = `force` [RE] |
| `phy_chip_set_chan(MHz, 0)` | `libphy` | set channel (6.3) |
| `phy_set_rx_gain_table(MHz, 0)` | `libphy` | rebuild RX gain and DC tables (6.5) |
| `phy_set_rx_gain_cal_dc_new(a, b, c, d)` | `libphy` | DC measurement (6.5); wrapped by `esp-sdr` |

Other vendor functions [RE]: `rx_init_gain(g)`: `0x2010713c[24:18] = g`; `0x20107094[8:2] = g`. `txon_set`:
`0x20100890 |= 0x3000`; then `[9:8] = 0b10`; then `|= 0xc00` (result `[13:12] = 3`, `[11:8] = 0xe`).

Public IDF API (`esp_phy_cert_test.h`, `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y`) [IDF]:

| Function | Effect |
|---|---|
| `esp_phy_rftest_config(1)` | enter RF test mode |
| `esp_phy_rftest_init()` | RF init |
| `esp_phy_test_start_stop(v)` | "Test start/stop … used to stop transmitting or receiving state"; 3 before TX/RX, 0 to end |
| `esp_phy_wifi_tx_tone(start, chan, backoff)` | CW tone; `backoff` in 0.25 dB steps; channel 1–14 |
| `esp_wifi_power_domain_on()` | Wi-Fi power domain |

Private ABI `phy_param` (byte array of the binary PHY, pointer at `0x2f07fc40`) [Ref], [RE]:

| Offset | Content | Tag |
|---|---|---|
| `+0x20` | frequency offset in kHz (16 bit), written by `phy_set_freq` | [RE] |
| `+0x4f` | crystal selector | [RE] |
| 164 (`+0xa4`), 32-bit flags | clear `0x200` in RX setup; clear `0x280` before a recalibration | [Ref] |
| `+0x11c` (16 bit), `+0x11e`, `+0x11f` | channel number, `cbw != 0`, `cbw` (written by `phy_chip_set_chan`) | [RE] |
| `+0x26`, `+0x28`, `+0x29` | flags for `phy_chan14_mic_cfg_new` and `phy_11p_set` | [RE] |
| `+0x14e`, `+0x16e`, `+0x1b4` | DC calibration result tables | [RE] |
| `+0x1ac`, `+0x1ae` (16 bit) | overload counter during IQ estimation; second field used by `phy_rxdc_est_min` | [RE] |

These offsets are bound to the PHY library version and must be checked per version. [Open]

### 6.2 Analog I²C

Master registers (`I2C_ANA_MST_*`) [IDF]: `I2Cn_CTRL` at `0x2010f800 + 4n` (bit 25 `BUSY`, read-only),
`ANA_CONF1` at `0x2010f81c`, `ANA_CONF2` at `0x2010f820`. Per the IDF header the slave position is mask `<< 2` in
`ANA_CONF1` and mask `<< 4` in `ANA_CONF2`.

Protocol [RE] (ROM `phy_chip_i2c_readReg`, `phy_chip_i2c_writeReg`, `phy_chip_i2c_readReg_org`,
`phy_i2c_writeReg_Mask`, `phy_i2c_readReg_Mask`; `libphy` `phy_get_i2c_hostid_new`, `phy_get_i2c_read_mask_new`):

- **The second argument (`host`) of the PHY functions is ignored**; host and mask follow from the block number.
  (The references always pass 1.)
- Write `(block, reg, data)`: take the lock (callbacks); `host = phy_get_i2c_hostid_new(block)`; wait for `BUSY`
  clear at `0x2010f800 + 4·host`; write `0x50000000 | (data << 16) | (reg << 8) | block` there; wait for `BUSY`
  again; release.
- Read `(block, reg)`: lock; `host`, `mask` from the callbacks; `0x2010f81c = ~mask`; write `0x40000000 | (reg <<
  8) | block` to `0x2010f800 + 4·host`; wait for `BUSY`; result `(value >> 16) & 0xff`; release.
- `readReg_Mask(block, host, reg, msb, lsb)` = `(reg >> lsb) & ((1 << (msb − lsb + 1)) − 1)`;
  `writeReg_Mask(…, data)` reads, replaces `[msb:lsb]`, writes `& 0xff`.
- Host per block: `0x61`, `0x62`, `0x63`, `0x67`, `0x6a`, `0x6b` → host 1; `0x64`, `0x65`, `0x66`, `0x68`, `0x69`
  and all blocks outside `0x61…0x6b` → host 0. Side effect: every call sets `0x2010f820[17:4] = 0x3fa0`.

Read mask per block (`phy_get_i2c_read_mask_new`); all other blocks 0:

| Block | Mask | Block | Mask |
|---|---:|---|---:|
| `0x0a` | `0x2000` | `0x63` | `0x0010` |
| `0x0b` | `0x4000` | `0x66` | `0x0080` |
| `0x0c` | `0x1000` | `0x67` | `0x0004` |
| `0x10` | `0x0200` | `0x69` | `0x0800` |
| `0x11` | `0x0400` | `0x6a` | `0x0040` |
| `0x61` | `0x0100` | `0x6b` | `0x0008` |
| `0x62` | `0x0020` | `0x6d` | `0x8000` |

The IDF bit names (`REGI2C_*_BIT_MASK`) do **not** match these block numbers; they belong to the digital-side
naming. [RE]

Analog registers used:

| Block | Reg | Bits | Function | Tag |
|---|---|---|---|---|
| `0x67` | 12 and 13 | `[5:0]` | the same for the TX filter, I and Q (6.5) | [HW] |
| `0x67` | 4 and 5 | `[5:0]` | RX filter capacitor DAC (analog bandwidth); write both alike, keep other bits | [Ref] |
| `0x67` | 3 | bit 2 | cleared during DC calibration (`mode != 0`), set afterwards | [RE] |
| `0x62` | 0 | bits 6, 5 | PLL calibration restart | [RE] |
| `0x62` | 1 | `[7:0]` | RF PLL capacitor, low bits | [Ref], [RE] |
| `0x62` | 2 | bit 6 | PLL capacitor bit 8 (value `(cap >> 2) & 64`); bit 7 and `[5:0]` are set by `phy_set_rfpll_freq` | [Ref], [RE] |
| `0x62` | 5, 7 bit 2 | | current capacitor code read: `reg5 | (reg7 bit 2 << 8)` | [RE] |
| `0x62` | 7 | bit 1 | PLL calibration done | [RE] |
| `0x62` | 11 | bit 6 | manual capacitor (1) / automatic (0) | [Ref], [RE] |
| `0x62` | 12 | `[3:2]` | PLL comparator: 0 = in window, 1 = needs more capacitance, 2 = less, 3 = invalid | [Ref], [RE] |
| `0x63` | 0 bit 3, 3, 4, 5, 6 `[2:0]` | | RF PLL SDM value (6.3) | [RE] |

### 6.3 Frequency setting

**`phy_set_freq(freq_MHz, offset_kHz)`** [RE] stores the offset (16 bit) at `phy_param + 0x20` and calls
`phy_set_rf_freq_offset(xtal, freq, offset)` with `xtal = phy_param[0x4f]`, which calls `phy_set_rfpll_freq`:

1. I²C `0x62`: reg 11 bit 6 := 0 (automatic capacitor); reg 2 bit 7 := 1; reg 2 `[5:0]` := `0x3f`.
2. Compute SDM (`phy_rfpll_set_freq(freq, xtal, offset, out)`, signed 64-bit integer arithmetic):
   - `F = (freq << 18) + ((offset << 18) / 1000)`
   - `freq <= 4000`: `R = ((F << 3) / 3) / xtal_MHz`; else `R = ((F << 5) / 27) / xtal_MHz`
   - `R = R + 0xff000000` (32 bit, i.e. `R − 2^24`)
   - `b4 = (R >> 27) & 1`, `b3 = (R >> 19) & 0xff`, `b2 = (R >> 11) & 0xff`, `b1 = (R >> 3) & 0xff`, `b0 = R & 7`;
     `b4` is not written.
3. Write SDM (`phy_write_rfpll_sdm`), block `0x63`: reg 0 bit 3 := 0; reg 3 := `b3`; reg 4 := `b2`; reg 5 := `b1`;
   reg 6 `[2:0]` := `b0`; reg 0 bit 3 := 1.
4. Restart calibration (`phy_restart_cal`), block `0x62` reg 0: bit 6 := 0; bit 5 := 0; bit 5 := 1; bit 6 := 1.
5. Wait (`phy_wait_rfpll_cal_end`): up to 100 × (20 µs, read `0x62` reg 7 bit 1) until 1; warning on timeout.
6. Capacitor search (`phy_rfpll_cap_init_cal`): read current code `c0`; reg 11 bit 6 := 1; up to 10 steps write
   `c0 − i` (`phy_write_pll_cap`: reg 1 := `code & 0xff`, reg 2 bit 6 := `(code >> 8) & 1`), wait 5 µs, read reg
   12 `[3:2]`; status 0 → accumulate. After valid hits, a non-zero status switches to ascending codes `c0 + 1 + i`.
   Final code = mean of hits (or `c0` if none); write, wait 5 µs. Returns `(c0 << 16) | final`. The exact loop
   control (when the direction switches, how the counter continues) is not fully traced; range, status check and
   averaging are certain.

→ capability: fine tuning by kHz offset (16-bit field) via `phy_set_freq`'s second argument. [RE], unused by the
references (they pass 0).

**`phy_set_channel_rfpll_freq(chan, xtal, offset)`** [RE]: `freq = phy_chan_to_freq(chan)`. If `freq − 2400` is in
`0…84`, switch via `phy_set_chan_freq_sw_start` (hardware channel change); otherwise via
`phy_set_rf_freq_offset`. Then `phy_nrx_freq_set(freq)`.

- `phy_chan_to_freq(x)`: `x ≤ 13` → `2407 + 5·x`; `x == 14` → 2484; `x > 14` → unchanged (MHz).
- `phy_nrx_freq_set(freq)`: `0x20107848[23:0] = (0x50 << (v >> 24)) / freq` with `v` the old register value;
  `[31:24]` kept.

**`phy_chip_set_chan(chan_or_MHz, cbw)`** (libphy) [RE]:

1. `phy_i2c_enter_critical`.
2. `freq = phy_chan_to_freq(chan)`; if `chan > 2411` it is read as MHz and converted to a channel number with
   `phy_mhz2ieee`.
3. `phy_param[0x11c]` (16 bit) := channel; `[0x11f]` := `cbw`; `[0x11e]` := `cbw != 0`.
4. `phy_disable_agc`; `phy_force_txrx_off_new(1)`; `phy_bbpll_cal(1)`; `phy_tsens_temp_read`.
5. `phy_set_channel_rfpll_freq_new(freq, phy_param[0x4f], stored offset phy_param + 0x20)`.
6. `phy_chip_set_chan_misc_new(chan)`; `phy_i2c_master_mem_txcap`; `phy_bb_cbw_chan_cfg(phy_param[0x11f])`.
7. If `phy_param[0x26]`: `phy_chan14_mic_cfg_new(chan == 14)`. If `phy_param[0x28]`: `phy_11p_set(…,
   phy_param[0x29])`.
8. Callback from `g_phyFuns`, entry at offset `0x14`.
9. `phy_bbpll_cal(0)`; `phy_force_txrx_off_new(0)`; `phy_dc_mem_clr`; `phy_enable_agc`; `phy_i2c_exit_critical`.

Sub-functions of steps 4–8 are not resolved.

**Reference tuning sequence** [Ref]: on frequency change or stale calibration, recalibrate (6.5); then
`phy_chip_set_chan(f, 0)` with `f` the Wi-Fi channel centre (2412…2472 in 5 MHz steps, or 2484) if the frequency is
one, otherwise 2412; then `phy_set_freq(MHz, 0)`; then PLL recovery (6.4).

**Frequency range** [HW], PLL status 0 in `0x62` reg 12:

| Band | Capacitor chosen by `phy_set_freq` | Capacitor set by hand (6.4) | Carrier received |
|---|---|---|---|
| 2.4 GHz | 2340–2900 MHz | from 2180, up to 2910 MHz | 2200–2900 MHz, 57 to 75 dB over the noise |
| 5 GHz | 5250–6500 MHz | from 4900 MHz | **none** at 5320, 5500 and 5900 MHz, where a C5 received it with 21 to 31 dB |

- Everything else from 100 to 6900 MHz does not lock.
- The kHz offset of `phy_set_freq` works from −300 to +500 kHz as given. [HW]
- `phy_set_freq` takes 0.4 ms, `phy_chip_set_chan` 0.1 ms. [HW]

**Quality of reception** [HW], a tone from an ESP32-C5, 2180 to 2680 MHz in 12 steps, gain index 40 to 50: 71 to 75 dB
over the noise in 1.3 kHz, mirror image −44 to −52 dBc, phase 0.4 to 0.5° rms over 0.75 ms. Below 2340 MHz the same
signal needs about 10 dB more gain.

→ capability: RX and TX range 2180–2910 MHz.

### 6.4 PLL recovery (below 2340 MHz only) [Ref+M]

Below its range `phy_set_freq` stays at capacitor 351 with status 1; codes up to 511 have to be set by hand. [HW]

Only if frequency `< 2400 MHz` and status (`0x62` reg 12 `[3:2]`) `≠ 0`: save `0x62:1`, `0x62:2`, `0x62:11`; set
`0x62:11 |= 0x40`. Binary search over capacitor codes 0…511 (status 1 → search up, 2 → down, 3 → abort), then find
the window end and choose the **centre** of the window. Each test: write code, wait 50 µs, read status. Finally a
triple check. On failure restore the saved registers. Same principle as Espressif's `phy_rfpll_cap_init_cal`
(6.3).

### 6.5 RX configuration, gain and analog bandwidth [Ref]

**RX bring-up without the Wi-Fi stack** [HW]: `esp_wifi_power_domain_on()`;
`modem_clock_module_enable(PERIPH_WIFI_MODULE)`; `esp_phy_enable(PHY_MODEM_WIFI)` (60 ms); `0x20104ddc |= 0x10`;
`phy_chip_set_chan`; prepare RX (step 5); clocks (3.8, steps 2 to 14). **Without bit 4 of `0x20104ddc` (Wi-Fi MAC) the
gain index does not reach the analog part**: the samples stay at 1.4 LSB of noise with every index, although
`0x2010702c` takes it. The bit is set by the start of Wi-Fi.

RX bring-up of the reference: `esp_wifi_power_domain_on()`; `esp_phy_rftest_config(1)`; init Wi-Fi (default config),
storage RAM, mode STA, start, power save off, **promiscuous on, channel 1**.

Per parameter change (a running capture is stopped and restarted):

1. `phy_set_txclk_en(1)`; reset the gain mirror; `phy_set_txclk_en(0)`.
2. If defaults are saved: `0x20107094 = gain_init_default`; `0x2010713c = gain_threshold_default`.
3. Tune (6.3) including recalibration and PLL recovery.
4. `phy_loopback_mode_en(0)`; `phy_bb_bss_cbw40_dig(0)`; `phy_bb_cbw_chan_cfg(0)`; `phy_wifi_fbw_sel(0)`.
5. Prepare RX: `phy_pbus_workmode()`; `phy_pbus_xpd_tx_off()`; `phy_pbus_xpd_rx_on(1)`; `phy_set_rxclk_en(1)`.
6. `phy_pbus_debugmode()`.
7. `phy_param[164..167] &= ~0x200`.
8. `phy_set_rx_gain_table(MHz, 0)`.
9. `gain_max = (0x2010702c >> 8) & 127`; save `gain_init_default = 0x20107094`, `gain_threshold_default =
   0x2010713c`.
10. `phy_set_txclk_en(1)`; gain mirror (AGC: release; manual: mirror index); `phy_set_txclk_en(0)`.
11. Prepare RX (as 5).
12. `phy_rfrx_sat_rst(AGC ? 1 : 0)`.
13. Manual gain: `0x20107094 = (v & ~0x1fc) | (gain << 2)`; `0x2010713c = (v & ~0x01fc0000) | (gain << 18)`.
14. `phy_force_rx_gain(AGC ? 0 : 1, AGC ? 0 : gain)`.
15. Analog filter: `cap = dcap(bandwidth)`; for `j = 4, 5`: `phy_i2c_writeReg(0x67, 1, j, (read & ~63) | cap)`.

AGC registers:

| Address | Field | Function | Tag |
|---|---|---|---|
| `0x2010702c` | `[31:24]` | gain index (slot) | [RE] |
| | bit 23 | force gain | [RE] |
| | `[14:8]` | highest calibrated gain index (read) | [Ref] |
| `0x20107094` | `[8:2]` | AGC start gain (`rx_init_gain`) | [RE] |
| `0x2010713c` | `[24:18]` | AGC threshold (`rx_init_gain`) | [RE] |
| `0x201070b8` | `[2:0]` | 1 = dump mode on, 0 = off (`set_dump_mode`) | [RE] |
| `0x201070dc` | bit 16 | cleared in TX preparation | [Ref] |
| `0x2010705c`, `0x20107068` | | saturation detection (`phy_rfrx_sat_rst`) | [RE] |

Gain memory (manual gain): the PHY stores 160 gain entries of 3 words each via `phy_write_gain_mem(a, b, c,
index)`. The reference wraps the call and records all entries. For a forced gain, entry `index` is mirrored into
slot `index + 80`. [Ref] **The mirror is not needed**, forced gain works without it. [HW]

**AGC** is done in hardware and made for packets: with noise and with a steady carrier it stays at index 71 and drops
only for moments. For an SDR use the forced gain. [HW]

**Forced gain: 0.99 dB per index** from 20 to 64, the highest index is 71 (as in `0x2010702c[14:8]`); above it nothing
changes. [HW]

Analog bandwidth: capacitor code → approx. bandwidth, linear interpolation; valid range 13–54 MHz; bandwidth 0
selects automatically from the rate (min. 13 MHz). Approximate reference values, no precision stated. [Ref]

| Code | 0 | 8 | 16 | 28 | 32 | 48 | 60 |
|---|---|---|---|---|---|---|---|
| MHz | 54 | 36 | 30 | 21 | 18 | 15 | 13 |

Measured with noise, −3 dB: code 28 ≈ 23 MHz, 40 ≈ 18 MHz, 60 ≈ 13 MHz. The PHY leaves 31. [HW]

Attenuation at a distance from the LO, measured with a carrier at 2700 MHz, alike on both sides [HW]:

| Code | Flat within 1 dB | Attenuation in dB at MHz |
|---|---|---|
| 60 | ±6 MHz | 7: 4, 8: 13, 9: 21, 10: 27, 12: 37, 14: 44, 16: 50, 20 and more: 60 |
| 16 | ±4 MHz | 10: 1.2, 14: 1.8, 16: 3, 18: 7, 21: 16, 24: 23, 28: 32 |
| 0 | ±8 MHz | 20: 2.3, 32: 3, 36: 4, 42: 6, 50: 14, 55: 19, 60: 25 |

- **The transmitter has its own filter**: `0x67` registers 12 (I) and 13 (Q), `[5:0]`, the same codes. The registers 4
  and 5 have no effect on it. Level against 1 MHz from the LO, at 80 MSa/s: code 60: −3 dB at 6.5 MHz, −14 at 8, −34 at
  10; code 16: −3 at 15, −14 at 20; code 0: −2 at 20, −5 at 30, −11 at 38. The PHY leaves about 30.
- The rate has no influence on it. So what folds into the band is: at 16 MSa/s −32 dB into ±5 MHz, at 20 MSa/s −42 dB
  into ±6.5 MHz, at 40 MSa/s −25 dB into ±15 MHz, at 80 MSa/s −25 dB into ±20 MHz.
- Mirror image −41 to −46 dBc, spurious line of the LO at 20 MHz −45 dBc.
- **No settling to wait for**: 1 ms after a change of frequency, gain or filter the samples are steady. The DC offset
  always wanders slowly by a few LSB, more with a high gain.

### 6.6 DC calibration

**The DC offset grows with the gain**, at 2700 MHz (I/Q in LSB): −8/−1 at index 0, −15/+39 at 60, −70/+62 at 65,
−130/+113 at
71. A recalibration for the frequency (below, 5 to 6 ms) leaves it as it is; the host has to remove the rest. [HW]

**PHY side (on retune)** [Ref]: the calibration runs inside `phy_set_rx_gain_table`. Before: `0x2010702c &=
~0x800000` (release forced gain), `phy_param[164] &= ~0x280`. `esp-sdr` replaces the measurement frequency by
wrapping `phy_set_channel_rfpll_freq` and applies PLL recovery (6.4) afterwards.

**`phy_set_rx_gain_table(mhz, 0)`** [RE]: calls `phy_set_rx_gain_cal_dc_new` twice (tables at `+0x1b4`, and
`+0x14e`/`+0x16e`), then `phy_gen_rx_gain_table`, `phy_wr_rx_gain_mem_new` (writes via `phy_write_gain_mem`) and
`phy_iq_corr_enable`.

**`phy_set_rx_gain_cal_dc_new(mode, _, table_a, table_b)`** [RE]:

1. Steps: 8 if `mode == 0`, else 11.
2. `0x20100800 |= 0x4`; `0x20100424 |= 0x60`.
3. Tune to the reference frequency **2484 MHz**: `phy_set_channel_rfpll_freq_new(2484, phy_param[0x4f], 0)`.
4. `phy_pbus_debugmode`; `phy_pbus_xpd_rx_on(0)`; `phy_set_rxclk_en(1)`; `phy_set_txclk_en(1)`.
5. `mode != 0` only: `phy_pbus_force_test(1, 1, phy_pbus_rd(1, 1) | 2)`; I²C `0x67` reg 3 bit 2 := 0.
6. Per stage `i`:
   - `phy_pbus_force_test(2, 1, 0x100)` and `(3, 1, 0x100)` (start DC codes I and Q at mid-scale, 9 bit).
   - `mode == 0` and `i != 0`: `force_test(2, 2, table_b[0])`, `(3, 2, table_b[1])`; else `(2, 2, 0x100)`,
     `(3, 2, 0x100)`.
   - `phy_pbus_set_rxgain(list[i] << 12)`.
   - `mode != 0`: `force_test(0, 2, (phy_param_rom[2] & 0xf8) | phy_bt_rx_mx_dgain(i))`.
   - `phy_pbus_rx_dco_cal_1step_new(mode, 1, 0x800, &codes, …, i)` finds the stage's DC codes.
   - Result in `table_a[i]`, 16 bit each for I and Q. `mode == 0` and `i == 0`: also `phy_rxdc_fine_cal(table_b)`.
7. Clean-up: `mode != 0`: I²C `0x67` reg 3 bit 2 := 1; `phy_set_rxclk_en(0)`; `phy_set_txclk_en(0)`;
   `phy_pbus_xpd_rx_off`; `phy_pbus_workmode`; `0x20100424 &= ~0x60`.

Gain stage lists (`phy_rx_cal.o`, each `<< 12` to `phy_pbus_set_rxgain`): `mode == 0`: `0x40, 0x41, 0x43, 0x6e,
0x78, 0x79, 0x7b, 0x7f`; `mode != 0`: `0x40, 0x41, 0x42, 0x43, 0x6e, 0x78, 0x79, 0x7b, 0x27f, 0x17f, 0x7f`.
DC codes are 9 bit (`0…511`). PBUS block 2 = I DC code (word bits `[19:10]`), block 3 = Q DC code (`[9:0]`); mode 1 from
0 to 511 moves the mean by about 700 LSB. [HW]

**Single step `phy_pbus_rx_dco_cal_1step_new(mode, sel, N, codes[2], ok, step, start_codes)`** (path `sel = 1`)
[RE]:

1. Save and clear `0x20100434[23:22]` (restored at the end).
2. Threshold `th = mode == 0 ? 3 : 25`; at most 12 passes.
3. Per pass: `force_test(2, 1, codes[0])`, `(3, 1, codes[1])`; measurement A: `force_test(1, 2, 0)`, 10 µs,
   `phy_rxdc_est_min` → A; measurement B: `force_test(1, 2, 0x20)`, 10 µs, `phy_rxdc_est_min` → B; `eI = B.I −
   A.I`, `eQ = B.Q − A.Q`, `p = max(A.power, B.power)`. Correction per axis: `|e| >= th` → `c = e >> sh` (`sh =
   mode == 0 ? 2 : 5`), else 0; `p > 44` → both 0; `mode == 0` and `step > 1` → clamp to `±5`. Done (`ok := 1`) if
   `|eI| <= th`, `|eQ| <= th` and `p <= 45`. Otherwise subtract the corrections for axes with `|e| > th`, clamp to
   `0…511`.
4. Clamp both codes; if `ok == 0`, restore `start_codes`.
5. Write the final codes with `force_test(2, 1, …)`, `(3, 1, …)`; restore `0x20100434[23:22]`.

Switching PBUS block 1 mode 2 from 0 to `0x20` separates the receiver's DC signal from the rest; which analog
function it switches is unknown. [RE], meaning [Open]

**IQ estimator** (FEDATA) [RE]:

| Address | Field | Function |
|---|---|---|
| `0x2010044c` | `[27:26]` | set to `01` (estimator source) |
| `0x20100450` | `[20:19]` | set to `10` |
| | `[16:2]` | measurement length `N` |
| | bit 0 / bit 1 | enable / start |
| `0x2010047c` | bit 16 | measurement done (read) |
| `0x20100464`, `0x20100468` | 32 bit | sum I, sum Q |
| `0x2010046c` | 32 bit | power sum |
| `0x201008d0` | `[21:20]` | while ≠ 0 during measurement, `phy_param[0x1ac]` counts up (overload) |
| `0x20100424` | `[6:5]` | set during DC calibration |
| `0x20100448` | `[1:0]` | DAC rate |

- `phy_iq_est_enable(N)`: `phy_param[0x1ac] := 0`; `0x2010044c[27:26] := 1`; `0x20100450[20:19] := 2`, `[16:2] :=
  N`; set bit 0; 1 µs; set bit 1; wait for `0x2010047c` bit 16. `phy_iq_est_disable()`: clear bit 1; 1 µs; clear
  bit 0.
- `phy_dc_iq_est(_, N, out[3], flag)`: `s = flag ? 4 : 6`; `out[0] = (sum_I >> s) / (N + 1)`; `out[1] = (sum_Q >>
  s) / (N + 1)`; `P = power_sum / (N + 1)`; `x = (P << 3) − (out[0]² + out[1]²)` (square term shifted right by 4
  when `flag != 0`), negative → 0; `out[2] = (phy_linear_to_db(x) + 8) >> 4`.
- `phy_rxdc_est_min(_, N, out[3], flag)`: up to 8 × `phy_dc_iq_est(1, N, tmp, flag)`; selection uses the constants
  100, 47, 35 and `phy_param` `+0x1ac`, `+0x1ae` (logic not fully traced); without a valid measurement `out[2] =
  0x38`.
- Helpers: `phy_abs_temp(x)` = `|x|`; `phy_get_data_sat(x, hi, lo)` = `min(max(x, lo), hi)`.

**Software DC correction (manual gain only, gain `< 79`)** [Ref]:

1. Mean of I and Q over ≥ 16 384 samples, after 50 ms settling (timeout another 50 ms).
2. `I² + Q² < 0.25` → done.
3. Two probe steps (±16 codes per axis) give the 2×2 response matrix; determinant `< 0.002` or any entry `> 4` →
   abort, restore the original codes.
4. Up to 5 Newton steps, each with up to 3 sub-attempts (step halved); change per axis ≤ ±32 codes, absolute
   deviation from the start ≤ ±96, codes clamped to `0…511`.
5. Always apply the best measured code.

Applying codes (`dc_apply`): rewrite gain memory entries `index`, `index + 80`, 79 and 159 with I code: `a[31]` =
LSB, `b[7:0]` = `I >> 1`; Q code: `a[21:13]`. Then `phy_pbus_force_test(2, 2, I)` and `(3, 2, Q)`; `0x2010702c =
(v & 0x00ffffff) | (79 << 24)`, then `| (gain << 24)`; wait 10 ms. With AGC the PHY's own calibration is relied
on. No recalibration during capture. [Ref]

### 6.7 Remaining frontend registers

| Address | Block | Use | Tag |
|---|---|---|---|
| `0x20100408` | FEDATA + 0x08 | TX power field `[23:17]` (mask `0x00fe0000`): save after vendor preparation, write back | [Ref] |
| `0x2010041c`, `0x20100420` | FEDATA | bit 18 = NCO source; clear, else tone instead of RF-SRAM IQ | [Ref+M] |
| `0x20100800` | FECTRL + 0 | set bit 2 (mask `0x4`) | [Ref], [RE]; purpose [Open] |
| `0x20100884`, `0x2010088c` | FECTRL | PBUS force/test and work/debug mode (6.1) | [RE] |
| `0x20100890` | FECTRL + 0x90 | `[17:16]` TX clock enable; `[15:14]` RX clock enable; `[13:12]` = 3 and `[11:8]` = `0xe` with TX on (`txon_set`); `[11:8]` = `0x8` TX off; bit 31 status read by `phy_pbus_force_test` | [RE] (fields), [Ref+M] (`0xe`/`0x8`) |
| `0x201008cc` | FECTRL + 0xcc | clear `0x00780000` (bits 22:19), part of `set_dump_mode(0)` | [RE] |
| `0x20100844…0x20100850` | FECTRL | gain memory write port (`phy_write_gain_mem`) | [RE] |
| `0x20107848` | NRX | `[23:0]` frequency-dependent value (`phy_nrx_freq_set`) | [RE] |
| `0x20107c04` | BB + 0x04 | clear `0x400000ff` in stream RX | [Ref]; purpose [Open] |
| `0x201020b4`, `0x201020ac`, `0x20104e3c` | modem | written by `adctrig` per capture mode; reading `0x20102000…0x20102fff` crashes after the bring-up of 6.5 | [RE], [HW] |
| `0x20104ddc` | Wi-Fi MAC | bit 4: the forced gain reaches the analog part (6.5) | [HW] |

---

## 7. USB High-Speed

| Fact | Tag |
|---|---|
| USB-OTG High-Speed, 480 Mbit/s, vendor class, own socket | [HW] |
| Theoretical bulk throughput: 13 packets × 512 B per microframe ≈ 53 MB/s | [Hyp] (USB 2.0 arithmetic) |
| Measured chip → PC, bulk IN, no error in the data: 44.8 MB/s (behind a hub, through usbip) | [HW] |
| Measured PC → chip, bulk OUT: 45.0 MB/s, with 8 as with 200 transfers in flight | [HW] |
| **The IN endpoint needs a FIFO of at least two packets**: with one packet 36.9 MB/s. TinyUSB: `tud_configure()`, `bm_double_buffered` | [HW] |
| **An open request to read slows down PC → chip**: 37.5 instead of 43.7 MB/s, with one request as with 64, because the bus asks the chip again and again. While the PC sends 20 MSa/s it may ask only now and then | [HW] |
| PC → chip: a program that is killed cuts a transfer off. The rest of the frame never comes, the next one starts a new transfer: end the frame with the transfer | [HW] |
| Through usbipd-win an empty packet from the PC never arrives: a transfer of whole packets does not end, and the next one is appended to it. One more byte ends it | [HW] |
| Through usbipd-win, cancelling many requests to read during a transfer leaves the endpoint blocked (stall) | [HW] |
| No gain from a FIFO of five packets, DMA burst length, transfers of 52 instead of 16 KiB, next transfer started in the interrupt | [HW] |
| USB-Serial/JTAG has its own PHY and socket and keeps working next to High-Speed | [HW] |
| USB-Serial/JTAG, PC → chip: the port takes the next packet only when the last one is read. With a check before every byte (`usb_serial_jtag_ll_read_rxfifo`) that takes 68 cycles per byte and 580 kB/s arrive; with the length from `OUT_EP1_ST` (write address − 2) 33 cycles, and 667 kB/s arrive without a loss | [HW] |
| The IDF driver of the USB-Serial/JTAG takes its buffers from internal RAM and drops bytes when they are full. Rings in PSRAM, filled by an interrupt of one's own, hold the PC back instead | [HW] |
| The USB event task must run at a higher priority than the Wi-Fi task, or the ring starves | [Ref] |
| Calibration and control work (up to ~100 ms) must not run in a USB callback | [Ref] |
| Over USB the reference concatenates packets; transfer boundaries need not match packet boundaries | [Ref] |
| Controller DWC2 at `0x20300000`, FIFO 1024 words, buffer DMA works from internal SRAM and PSRAM | [HW] |
| **PC → chip: let the DMA write straight into PSRAM.** 44.4 MB/s, all checksums right; invalidating a block of 16 to 20 KiB takes 1700 to 6900 cycles. Core 1 needs 0.3 % instead of 57 % for copying | [HW] |
| **Chip → PC: copy into internal SRAM.** The data from PSRAM are right too, but writing back the cache takes 43 000 to 50 000 cycles per block (20 to 30 % of core 1, the copy 10 %) and slows the packing on core 0 down: blocks lost at 20 MSa/s | [HW] |
| TinyUSB does nothing for the cache on this chip: blocks aligned to 64 bytes, no changed cache lines in them before the transfer, invalidate after it | [HW] |

**The CPU and PSRAM** [HW]. The chip is octal at 200 MHz DDR, the data cache has 64 KB and lines of 64 bytes. Waiting
for a line costs 190 cycles, so plain copying reads 105 MB/s. The preload unit of the cache
(`CACHE_L1_DCACHE_PRELOAD_CTRL_REG`, address and size, up to 16 KB) works while the CPU does something else:

| Use | Cycles per KiB, without → with |
|---|---|
| mode 0, load what will be read next | 3060 → 1650 |
| mode 1, **claim lines that will be overwritten as a whole**, without reading them | 1920 → 1070 |

There is one unit for both cores. Without it, 10 MSa/s in 16 bits with a filter on core 1 keep up only as long as the
data are still in the cache: after one pause of the PC the queue never gets shorter. For the same reason USB may copy
only 8 KB at a time between two blocks of the filter.

Budget consequences: 44.8 MB/s carries 20 MSa/s ci8 (2 B/sample) or 16 MSa/s 10-bit packed (2.5 B/sample); 16 MSa/s
4-byte words (64 MB/s) and 20 MSa/s 10-bit packed (50 MB/s) do not fit.

→ capability: transport USB HS bulk (vendor class), ~44 MB/s in each direction, one at a time.

### 7.1 Vector unit [HW]

- Instructions take general registers only from `s0`, `s1`, `a0` to `a5`.
- `esp.vsmulas.s16.qacc` multiplies a vector by one lane of another: a FIR over interleaved I, Q needs one of them per
  tap for four outputs, with `esp.src.q` for the shifted input.
- **`esp.srcmb.s16.qacc` cuts what is too large, it does not saturate.** `esp.vadd.s16` does. Leave room for the
  overshoot of the filter and double with `esp.vadd.s16` at the end.

| Cycles per output sample, both rails | Decimate by 2 | Interpolate by 2 |
|---|---|---|
| 23 taps, stop band 45 dB | 10.2 | 5.1 |
| 7 taps, stop band 47 dB | 6.1 | 3.2 |

---

## 8. Required configuration

| Setting | Purpose | Needed by |
|---|---|---|
| `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y` | PHY test API (`esp_phy_*`) | RX, TX |
| `CONFIG_HEAP_TLSF_USE_ROM_IMPL=n` | ROM heap lock pointer lies in RF-SRAM (2.2) | TX (and every use of RF-SRAM) |
| `CONFIG_ESP_PHY_DISABLE_PLL_TRACK=y` | periodic PLL tracking off (disturbs capture and DC calibration) | RX |
| `CONFIG_ESP_PHY_DEBUG=y` | PHY debug | stream RX |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_320=y` | 320 MHz CPU | RX, TX |
| `CONFIG_FREERTOS_HZ=1000` | 1 ms tick | RX, TX |
| interrupt and task watchdogs off (at least on the busy-polling core) | busy-poll with masked interrupts | bank rotation, gate-rotation TX |
| Linker `-Wl,--wrap=phy_write_gain_mem`, `--wrap=phy_set_channel_rfpll_freq`, `--wrap=phy_set_rx_gain_cal_dc_new`, `--wrap=soc_get_available_memory_regions` | mirror gain memory, replace DC measurement frequency, detect measurement, reserve memory region | RX (`esp-sdr`) |
| RF-SRAM `0x2f040000 … 0x2f07f170` excluded from heap and linker; static data below `0x2f040000` | section 2.2 | RX, TX |
| `CONFIG_ESP_MAIN_TASK_AFFINITY_CPU1`, `CONFIG_ESP_TIMER_TASK_AFFINITY_CPU1`, `CONFIG_ESP_TIMER_ISR_AFFINITY_CPU1` (with `CONFIG_ESP_TIMER_SHOW_EXPERIMENTAL`), `CONFIG_FREERTOS_TIMER_TASK_AFFINITY_CPU1` | core 0 only for the rotation (3.7) [HW] | RX, TX |
| Internal RAM left for the calibration data of the PHY | `esp_phy_enable()` aborts without it [HW] | RX, TX |
| 17 free GPIOs, not 33 and 34 | diagnostic-bus loopback (3.8) | PARLIO |
| ESP-IDF with S31 support (`--preview` on `master` in the references; `v6.1` headers) | | all |

[Ref] if not marked; the option names exist in the IDF.

---

## 9. Capability summary

| Capability | S31 value | Tag |
|---|---|---|
| RX `PF_CONTINUOUS` (bank rotation) | live to the PC: 20 MSa/s with 8 bits, 16 MSa/s with 10 (3.7) | [HW] |
| RX `PF_CONTINUOUS` (PARLIO), alternative | 8 bits, 17 pins, both cores nearly free; 80 MSa/s divided by a whole number, over USB up to 20 (3.8) | [HW] |
| RX rates below 80 MSa/s | skip samples (aliasing) | [HW] |
| RX and TX filtered | 10 MSa/s down to 20.8 kSa/s with 16 bits (3.7, 5.5) | [HW] |
| RX `PF_SNAPSHOT` | RF-SRAM, ≤ ~27 628 samples, rates 80/40/20/10/8/4 MSa/s and more (3.6) | [HW] |
| RX raw word in RF-SRAM | 2 × 10 bit signed, I high (section 4) | [HW] |
| TX `PF_LOOP` | RF-SRAM playback, ≤ 16 384 samples (5.3) | [HW] |
| TX periodic bursts (not in protocol 1.0) | timer/ETM/REGDMA bursts, period ≥ duration + 25 µs | [Ref+M] |
| TX `PF_CONTINUOUS` | gate rotation, live from the PC: 20 MSa/s with 8 bits, 16 MSa/s with 10 (5.5) | [HW] |
| TX rates | as RX (5.2) | [HW] |
| TX format | 32-bit word, I[9:0], Q[19:10], 10-bit signed | [HW] |
| Frequency range | RX and TX 2180–2910 MHz (6.3, 5.7) | [HW] |
| Fine tuning | kHz offset (`phy_set_freq` arg 2) | [HW] |
| RX gain | manual index 0…71, 0.99 dB per step, or hardware AGC (6.5) | [HW] |
| RX analog bandwidth | 13–54 MHz (capacitor code 60…0), auto from rate | [Ref] |
| DC correction | PHY calibration (AGC) or software 2×2 Newton loop (manual gain) | [Ref], [RE] |
| TX level | 34 dB with `pa`, 10 dB with `bb`, not in dBm (5.7) | [HW] |
| Spectral orientation | all paths known (section 4) | [HW] |
| Duplex | half, 17 µs (5.1) | [HW] |
| Transport | USB HS bulk, ~44 MB/s in each direction | [HW] |

---

## 10. Open questions

| Question | Matters for |
|---|---|
| Output power in dBm | level of TX |
| PLL without tracking over a change of temperature of more than 4 °C | long captures |
| Which use the ROM makes of group B between `0x2f07afb0` and `0x2f07f170` | snapshots of more than 27 628 samples |
| `phy_param` offsets per version of the PHY library | mirror image correction (5.7), DC codes (5.1) |
| Purpose of `0x20100800` bit 2 | nothing, it is set |
| PARLIO stream (3.8): meaning of source 22, exchange `0x32f2` and `0x20107c04` | nothing, the values work |
| Names of the capture points of `adctrig` (3.4) | nothing so far |

Resolvable for a reimplementation without ROM calls: everything in 6.1 with a register effect, I²C (6.2), frequency
setting including SDM and capacitor search (6.3), DC calibration including single step and IQ estimator (6.6). Only the
flow is known for `phy_chip_set_chan` and `phy_set_rx_gain_table`. [RE]
