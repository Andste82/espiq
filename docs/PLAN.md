# ESPIQ implementation plan

This plan defines how ESPIQ is built: an SDR transceiver firmware in C for many ESP32 chips,
plus a generic host side, so that the devices work with existing SDR software.

| Document | Content |
|---|---|
| `PROTOCOL.md` | the host protocol: the only contract between firmware and host, chip-independent |
| `HARDWARE-ACCESS-<CHIP>.md` | one per chip, `<CHIP>` as Espressif names it (`ESP32C5`): registers, memory, PHY calls, measured behaviour, open questions |
| `PLAN.md` (this) | architecture, project structure, build, runtime model, rules, tests, phases |

Chip numbers are not repeated here; the plan points to the chip documents (`C5 §n` = `HARDWARE-ACCESS-ESP32C5.md`
section n). Licence: GPL-3.0-or-later with a linking exception for Espressif's binary libraries (`LICENSE`,
`LICENSE-EXCEPTION.md`).

---

## 1. Goals and principles

**Goals**

1. RX and TX on every frequency each chip supports, usable from existing SDR software (through SoapySDR: SDR++,
   GQRX, GNU Radio, CubicSDR, …) with one generic host driver.
2. One firmware code base for all supported ESP32s: generic components plus a thin chip layer per chip.
3. Each chip offers the best sustainable profiles it can (rate, bandwidth, alias rejection, format) and reports them
   honestly in its capabilities (`PROTOCOL.md` 5.2).

**Priorities, in this order**

1. **Signal quality**: no lost or duplicated samples, no unreported gaps, correct spectrum orientation, defined full
   scale. The alias rejection of every profile is measured and stated in the chip document; **the first profile of
   every stream, the default, must be clean** (≥ 30 dB).
2. **Performance**: hot paths measured in cycles per sample, budgets written down, interrupts and drivers kept out of
   hot loops where measurements show it matters.
3. **Readable code**: a person must be able to follow every hot loop; a trick is allowed only with a comment that
   explains it and a host test that proves it.

**Non-goals for now**: full duplex (not tested on any chip; all studied chips are believed half duplex), calibrated
dBm/dB, Wi-Fi as transport, operation without ESP-IDF (the PHY lives in binary libraries).

---

## 2. Chips

### 2.1 Order of work

The chip documents are the specification; this table only decides the order.

| Chip | Basis | RX continuous | TX | Tier |
|---|---|---|---|---|
| **ESP32-C5** | [HW], `HARDWARE-ACCESS-ESP32C5.md` | yes: bank rotation + on-chip CIC2/FIR (C5 §3, §8) | loop playback and streamed TX, the same rates as RX (C5 §10) | A |
| ESP32-S3 | [HW], `HARDWARE-ACCESS-ESP32S3.md` | ring over two banks + FIRs on the vector unit of core 1 (S3 §3.3, §8) | loop, and stream by changing the bank [HW] (S3 §10) | A |
| ESP32-S31 | [HW], `HARDWARE-ACCESS-ESP32S31.md` | bank ring (S31 §3.7), PARLIO in the backlog (10.2) | loop (periodic bursts later, not in protocol 1.0); stream by gate rotation [HW] (S31 §5.5) | A (performance) |
| ESP32-C6 | [HW], `HARDWARE-ACCESS-ESP32C6.md` | IQ estimator as the first filter stage (C6 §8); the ring is too fast for the CPU | loop; stream through the DC register or by playback with rotation (C6 §10) | B |
| ESP32-C61 | [Ref], document to be written | ring [Ref] | [Open] | B |
| ESP32 | [HW], `HARDWARE-ACCESS-ESP32.md` | yes: bank exchange + CIC2/FIR on core 1 (ESP32 §3, §8) | streamed TX, the same rates as RX, and loop, core 1 as sample clock (ESP32 §10) | A |
| S2, C2, C3, H2 | [Ref], documents to be written | no (snapshot only) | [Open] | C |

The classic ESP32 has no USB of its own. Its default link is UART0 through the bridge of the board; an extra bridge on
UART2 is an option (ESP32 §9). The C5, C6 and S3 listen at their USB and at UART0, the S31 at both of its USB sockets.
**There is one firmware per chip**, not one per board or bridge: rate and port are found out at run time (`PROTOCOL.md`
2.4), and the rate decides which profiles are offered.

Tier A: RX and TX, full support. Tier B: continuous RX first, TX after research. Tier C: snapshot profiles only.

### 2.2 Differences the structure has to absorb

Reasons for the chip layer (details in the chip documents and the reference projects):

- **Capture engine and memory**: register block bases differ, bank addresses, sizes, owner/gate registers and
  ROM-reserved areas differ, and so do the rules (e.g. C5: never write above `0x4085f4f8`, C5 §2).
- **Rate sets and dividers**: three different native rate sets exist across the family; dividers below the clean
  rate only skip samples on every chip measured so far (C5 §5).
- **PHY**: function names, argument lists and private state offsets differ per chip and per IDF revision; tuning
  paths differ (direct MHz, channel + kHz offset, PLL capacitor recovery, VCO search).
- **Gain and AGC**: register, index range and whether a firmware AGC is needed.
- **Transport hardware**: USB-Serial/JTAG (fixed function), USB-OTG FS/HS, UART, Ethernet.
- **Compute**: single RV32 core without SIMD (C5 §8: the CIC2 alone uses most of the CPU at 20 MSa/s), dual cores
  with SIMD (S3, S31), slow single cores.
- **Sample orientation**: dump word layout is common, but mirroring and lane order differ per capture path; the
  firmware corrects it so the wire is standard (`PROTOCOL.md` 5.5).

### 2.3 ESP-IDF version per chip

Private PHY symbols change between IDF revisions, and not every IDF release ships every chip's PHY library (the S31
needs the revisions listed in S31 §0). Each chip pins its IDF revision in `chips/<chip>/chip_pre.cmake`;
`chip_post.cmake` checks it and the build refuses any other. Presets set `IDF_PATH` per chip, so different chips may
build against different IDF checkouts. The C5 uses IDF v6.1. All private declarations of a chip live in its
`phy_private.h`, with the pinned revision in a comment.

---

## 3. Architecture

```
 SDR software (SDR++, GQRX, GNU Radio …)
        │ SoapySDR API
 SoapyESPIQ module ── libespiq (C) ── espiq_proto (the firmware's protocol component, built for the host)
        │ USB / UART / UDP
 ─────────────────────────────────────────────── device
 espiq_transport   usj (driver + polled), usb (TinyUSB, driver in the chip), uart, udp (lwIP)
 espiq_proto       frames, CRCs, items, encode/decode                         ┐
 espiq_core        commands, settings, caps encoder, stream control, TX ring │ generic, chip-independent
 espiq_dsp         CIC2 kernel, halfbands, shifts, converters, TX interp     │ (host-buildable where marked)
 espiq_platform    cycle counter, IRQ masking, hot-code macros, RTC watchdog ┘
 espiq_hal         interface headers only: what a chip must provide
 ───────────────────────────────────────────────
 chip layer        family primitives (shared register families) + chip code
 ESP-IDF, PHY binary libraries, ROM
```

### 3.1 The chip interface (`espiq_hal`)

Every chip provides one `espiq_chip_t`, a const table; nothing else of the chip is visible to generic code. Errors
use `espiq_err_t` (not `esp_err_t`), so `espiq_core` builds on the host against a fake chip.

```c
typedef struct espiq_chip {
    const char *name;
    const espiq_caps_t *(*caps)(uint32_t baud);    /* static const record per link; 0: USB */
    espiq_err_t (*init)(void);                     /* radio bring-up, reservations checked, RX prepared */
    void (*alive)(void);                           /* the control loop runs; NULL if not needed */
    espiq_err_t (*tune)(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
    espiq_err_t (*set_gain)(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
    const espiq_rx_engine_t *rx;
    const espiq_tx_engine_t *tx;                   /* NULL if no TX */
} espiq_chip_t;
```

The engines own the chip's timing loop and call **inline** generic hooks:

- `espiq_rx_engine_t`: `snapshot(profile, n, &words)`, which captures the whole burst and leaves the raw words in place
  for the core to convert and send, `stream_prepare(profile)` and `stream_run(profile, &sink)`. `stream_prepare`
  holds what needs interrupts (vendor code); `stream_run` contains the
  chip's capture loop (bank rotation, DMA ring, …) and calls the core's sink: `block()` for every ≤ 2048 raw words
  (filter, framing), `gap()` for raw words that were lost, `service()` while it waits (one USB packet), and `control()`
  between two harvests (host commands, reports, stop request). A live retune is executed inside `control()`; the chip's
  `tune()` pauses the capture by itself, `control()` then returns `DISCARD`, and the engine reports the time that passed
  as a gap (`PROTOCOL.md` 6.3).
- `espiq_rx_frames_t` (`rx->frames`) replaces `stream_prepare` and `stream_run` on a chip that filters on another core.
  The engine writes finished samples into the payload of the transport's blocks. The core (`rx_frames.c`) gives it empty
  blocks (`give()`), sends the full ones (`take()`) and serves the host meanwhile. Each block carries the index of its
  first sample, so losses show by themselves. `hold()` brackets a retune: its number in the block tells which frequency
  the samples have.
- `espiq_tx_engine_t`: `on()` … `off()` bracket everything that radiates, under a hardware watchdog that the core feeds.
  `loop_buffer()`/`loop_play()` play one buffer of raw words. `stream_start(profile, source)` plays until `off()`; the
  engine works in its own interrupt and takes filtered samples from the core with `source->pull()`. An engine with a
  filter of its own reads the samples in their blocks with `source->span()` from `feed()`; `prebuf_min` says how many it
  needs at its start.

**The transport interface** (`espiq_transport_t`): each build contains one const object `espiq_transport` with
`prepare()` (before the radio starts), `start()` (after the core is initialised), the frame output, the hooks for the
core, `wait()` for the control loop and `report()` for the statistics. `main.c` knows no particular link.

Generic code never touches a register; chip code never parses a frame.

### 3.2 Families

Chips that share a register family get a family component with `static inline` primitives that take the block base
and per-chip constants from the chip's `chip_regs.h`. Differences in behaviour are implemented in the chip, not
hidden behind `#if` in the family.

| Family component | Chips | Shared |
|---|---|---|
| `fam_modem` | C5, C6, C61, S31 | dump engine block (same registers at different bases; on the C6 lane select, source and rate fields are elsewhere, C6 §3.1), ring start/stop, write index, playback register; owner/gate handling stays per chip |
| `fam_dump33` | ESP32, S2, S3, C3 | dump engine `0x60033dxx`, lane select, divider bits |
| (none) | C2, H2 | own engines |

---

## 4. Repository layout

```
espiq/
├── README.md, CONTRIBUTING.md
├── docs/                         PROTOCOL.md, PLAN.md, HARDWARE-ACCESS-<CHIP>.md
├── firmware/
│   ├── CMakeLists.txt            the ESP-IDF project (section 5)
│   ├── CMakePresets.json         one configure/build preset per chip
│   ├── main/                     app_main: platform init → chip init → control loop (≈ 100 lines)
│   ├── components/               generic
│   │   ├── espiq_proto/          frames, CRC-8/CRC-32, items, codecs                         (host-buildable)
│   │   ├── espiq_core/           dispatcher, settings, caps encoder, stream control, TX credit ring, stats  (host-buildable with a fake chip)
│   │   ├── espiq_dsp/            CIC2 kernel, halfbands, fs/4 shift, NCO, converters, TX interpolation      (host-buildable)
│   │   ├── espiq_transport/      frame_in, frame_out, uart_link, usj_driver; later udp
│   │   ├── espiq_platform/       cycles, IRQ masking, ESPIQ_HOT placement, RTC watchdog, region checks
│   │   ├── espiq_hal/            chip interface headers only
│   │   └── bloc/                 BLOC, pinned unmodified copy (MIT) + bloc_config.h
│   └── chips/
│       ├── fam_modem/            family primitives
│       ├── fam_dump33/
│       ├── esp32c5/
│       │   ├── chip_pre.cmake    pinned IDF revision, EXTRA_COMPONENT_DIRS, transports (before project())
│       │   ├── chip_post.cmake   IDF version check, link wraps, linker guards (after project())
│       │   ├── chip_regs.h       registers with source tags and chip-doc sections
│       │   ├── phy_private.h     private PHY/ROM declarations for the pinned IDF
│       │   ├── memory.c          SOC_RESERVE_MEMORY_REGION for the banks
│       │   ├── memory_guard.ld   linker ASSERTs: static data below the banks
│       │   ├── linker.lf         placement (vendor .bss to PSRAM, hot code to IRAM)
│       │   ├── radio.c           bring-up, tune (incl. kHz offset), gain, bandwidth, corrections, temperature
│       │   ├── rx.c              snapshot and bank-rotation engine
│       │   ├── tx.c              chain on/off, loop playback, paced stream engine
│       │   ├── caps.c            capability records and profile tables (static const, per transport and rate)
│       │   └── sdkconfig.defaults
│       ├── esp32/                the same, uart_driver.c, and per loop of core 1 a file with its kernels, their C models and filters
│       ├── esp32s3/ esp32s31/ esp32c6/ esp32c61/ …   same file set
│       └── sdkconfig.common      options shared by all chips
├── host/
│   ├── libespiq/                 C library: discovery, sessions, streams, index extension, TX pacing
│   ├── soapy/                    SoapySDR module (C++), thin layer over libespiq
│   ├── rust/                     Rust driver `espiq`, independent of libespiq
│   └── cli/                      espiq: info / caps / rx / tx / bench / sweep
├── tests/
│   ├── host/                     CMake project: unit tests of espiq_proto, espiq_dsp, espiq_core (fake chip)
│   ├── link/                     libespiq against a simulated device on a pseudo terminal (built by host/)
│   ├── vectors/                  golden frames, items, receiver cases and sequences (PROTOCOL.md 9)
│   └── hw/                       hardware acceptance scripts (HackRF as reference), usage at the top of each
├── web/                          page that flashes a board from the browser, and the script that builds it
├── .github/workflows/            CI, releases, publishing the page
└── tools/                        local only, not in the repository (.gitignore)
    └── c5-probe/                 proof-of-concept firmware and measurement scripts used for the analysis
```

Rules:

- Generic components must not include chip headers or use `CONFIG_IDF_TARGET_*`. Chip differences reach them only
  through `espiq_chip_t`, the caps records and the profile tables.
- No code for one chip and no `#ifdef` per chip in generic components. Drivers of a chip's peripherals belong in its
  directory: `uart_link` has the queues and rules of a UART link, `chips/<chip>/uart_driver.c` its registers. A driver
  that uses only the IDF's HAL and fits several chips lies in `espiq_transport` (`usj_driver.c`, `uhci_driver.c`).
- Host-buildable components compile with a plain host compiler; the few device hooks they need (placement macros)
  come from `espiq_port.h` with a host and a device variant.
- Every chip directory has the same file set; a new chip starts as a copy of its closest family member.
- A chip builds only the transports its hardware has (`chip_pre.cmake` selects the `espiq_transport` sources).

---

## 5. Build: plain CMake and Ninja

ESP-IDF's build system (v1) is driven by CMake directly; `idf.py` is not used. IDF resolves relative `SDKCONFIG`
paths against the project directory, so the presets pass absolute paths:

```
. $IDF_PATH/export.sh                                     # toolchain and Python env of the chip's pinned IDF
cmake -S firmware -B "$PWD/build/esp32c5" -G Ninja -DIDF_TARGET=esp32c5 \
      -DSDKCONFIG="$PWD/build/esp32c5/sdkconfig" \
      -DSDKCONFIG_DEFAULTS="$PWD/firmware/chips/sdkconfig.common;$PWD/firmware/chips/esp32c5/sdkconfig.defaults"
ninja -C build/esp32c5                                    # firmware
ninja -C build/esp32c5 flash                              # ESPPORT / ESPBAUD from the environment
```

`CMakePresets.json` holds this per chip with `${sourceDir}`-based absolute paths (`cmake --preset esp32c5`,
`cmake --build --preset esp32c5`). `firmware/CMakeLists.txt` includes `chips/${IDF_TARGET}/chip_pre.cmake` before
`include($ENV{IDF_PATH}/tools/cmake/project.cmake)` and `chip_post.cmake` after `project()`. Components use
`idf_component_register`, which also works with build system v2 (a technical preview in IDF v6.1, not used yet).

Compiler flags for **ESPIQ components only** (not for IDF's): `-Wall -Wextra -Werror`, IDF's default C standard,
`-O2` through `CONFIG_COMPILER_OPTIMIZATION_PERF`; hot DSP files may use `-O3` per file when a measurement shows a
gain.

Host side: `cmake -S tests/host -B build/host -G Ninja && ninja -C build/host && ctest --test-dir build/host`;
`host/` builds the same way.

---

## 6. Firmware runtime

### 6.1 Boot

1. `espiq_platform_init`: verify the chip's memory reservations; set up the RTC watchdog (unarmed).
2. `chip->init()`: PHY bring-up (without the Wi-Fi stack where the chip allows it, C5 §2), prepare RX at the default
   frequency.
3. Allocate ESPIQ's memory: BLOC pools, rings, DSP state (6.3). Pre-size the IDF stacks that are used (USB driver,
   TinyUSB, lwIP) so they allocate at start-up only.
4. Start the transport; report what failed in step 1 or 2 as `LOG`; enter the control loop.

### 6.2 Execution model

- **Idle**: a FreeRTOS task runs the control loop on the transport driver (blocking reads, normal interrupts).
- **Streaming on a single core**: the stream engine takes over the CPU with interrupts masked for the whole stream.
  The transport switches to its polled mode (on USB-Serial/JTAG: FIFOs accessed directly; never while the driver ISR
  is active, C5 §9). While it waits and after every raw block the engine calls `service()`, which moves at most one FIFO
  packet to the host; between harvests it calls `control()`, which reads at most one packet, parses complete `CMD`
  frames and answers them (live settings, `STOP`, `PING`). For a retune interrupts are on. C5 §8 shows why: the driver path missed deadlines at 20 MSa/s, the polled path did not.
- **Streaming on dual cores (ESP32, S3, S31)**: core 1 runs the stream engine bare-metal with interrupts masked; core 0
  keeps FreeRTOS, the USB/Ethernet stack and the control loop. On the S3 each core has a vector unit, so core 1 also
  does all the filtering (S3 §8). On the S31 the cores are swapped: only its core 1 has the vector unit, which filters
  and demodulation need (S31 §3.7). Buffers cross between the cores through lock-free single-producer/single-consumer
  rings of BLOC handles; each pool is used by one core at a time (6.3).
- **UART**: one interrupt moves all bytes, in every state of the program. Received frames wait for the control task in a
  queue (samples) and a mailbox (commands). Only where a receive stream masks the interrupts, on a single core, the
  engine's `service()` does the work of the interrupt instead (`uart_link.h`, `uhci_driver.c`).
- **Watchdogs**: interrupt and task watchdogs are off (masked loops would trip them). The RTC watchdog guards every
  transmitting path and is fed by the TX engine. A chip with `alive()` keeps it running in all other states too, fed by
  the control loop: on the ESP32 after 3 s, because its PHY library waits for the hardware without a limit.

### 6.3 Memory

- **No heap in ESPIQ code after boot, and no allocation of any kind while a stream runs.** IDF components may only
  allocate during start-up (6.1 step 3). On the C5 a `malloc` while the dump engine ran crashed (C5 §2).
- **BLOC pools for frames**: RX and TX `DATA` frames are BLOC buffers with 16 bytes of headroom and 4 bytes of
  tailroom for `pcrc`. The headroom takes the head of the block (`espiq_block_t`, or the link of the send queue), later
  the frame header. The RX pipeline writes samples straight into the payload. On USB-Serial/JTAG the CPU
  writes the buffer into the 64-byte FIFO, which has no DMA. On the S31 it copies it from PSRAM into internal RAM for
  the DMA, which is cheaper than writing back the cache (S31 §7). An empty pool is a counted drop, never a wait.
- **BLOC locking**: `BLOC_PROTECT` masks interrupts on the owning core. A pool is owned by one core; cross-core
  traffic goes through the SPSC rings, so no pool is touched by two cores at once.
- **Placement**: hot code in IRAM (`ESPIQ_HOT`), hot data and DSP state in internal SRAM; PSRAM only for cold or large
  buffers (TX loop data, jitter buffers), because CPU stores to PSRAM are slow (C5 §8). Capture banks are reserved
  per chip (`memory.c`, `memory_guard.ld`); large vendor `.bss` that is never a DMA target moves to PSRAM with
  `linker.lf` (C5 §2).
- **Transmit buffering in polled mode**: frames wait for the USB FIFO in the BLOC buffers they were written into; the
  queue only links them, nothing is copied. At the start of a stream the memory is cut into buffers for its frame size.
  16 KiB lie in internal RAM; while they are taken (the host pauses for longer than ≈ 25…50 ms), the filter writes into
  256 KiB of buffers in PSRAM, which costs time only after a pause (C5 §8.6). `RSP` frames overtake at a frame boundary
  (`PROTOCOL.md` 3.5); `SINFO` and `LOG` have buffers of their own, so waiting `DATA` cannot take them.
- **Transmit buffering on a UART**: the same queue; on the C5 and C6 it takes over the memory of the USB link. If all
  buffers for `SINFO` and `LOG` wait in the queue, the next report waits for the line, at most as long as the queue
  takes to drain.

### 6.4 RX pipeline

```
raw words (chip engine) ─▶ pairs added ─▶ CIC2 R = 16 | 12 pairs ─▶
  [CIC2 R2] ─▶ [halfband chain] ─▶ orientation fix + format conversion (round, saturate)
  ─▶ BLOC frame payload ─▶ transport
```

- The first decimator (C5 §8.3) is generic for every chip with the common dump word and bit-exact with its model. On the
  C5 the BitScrambler adds most of the pairs.
- The ESP32 has a chain of its own: pairs, CIC2 with R = 8 and two FIRs in the loop of core 1 (ESP32 §8). A C model of
  each assembly kernel serves the host test and the self test on the chip (`-DESPIQ_SELFTEST=ON`).
- Profiles are static tables per chip and transport (`caps.c`): input rate, kernel chain, output rate, usable
  bandwidth, formats. A profile enters the table only after its hardware tests (section 9) passed; its measured alias
  rejection and load are in the chip document.
- **One raster of stream rates for all chips:** 1 MSa/s divided by 48, 24, 16, 12, 8, 6, 4 and 3. The id of a profile is
  its rate: kSa/s of a stream, MSa/s of a snapshot or loop, the same on every chip. The link decides how far up the
  raster goes (ESP32 §8.3): USB-Serial/JTAG to 333 kSa/s in `ci8` and 167 kSa/s in `ci16`. What a chip can do beyond
  that stays as an extra profile: 417 and 208 kSa/s on the C5 and C6, 400 kSa/s on the C6 and from the S3, 1.25 to 20
  MSa/s on the S31.
- **UART0 is a link on every chip but the S31**, with the profiles of its baud rate: the same on all chips
  (`espiq/lines.h`), on the C6 and S3 up to 5 Mbaud (C6 §9.1, S3 §9.2). The second link of the S31 is its
  USB-Serial/JTAG, with the profiles that link carries. `two_links.c` switches between the two links of a chip while no
  stream runs.
- **Input rate rule**: continuous profiles use the lowest native rate that the analog filter protects against folding.
  Each chip's rates are fold-tested, also with its narrowest analog filter setting, before profiles are defined; a
  lower clean input rate frees CPU time for better filters (C5 §5, §7).
- Channel selection uses the PLL (on the C5 in kHz steps, C5 §6).

### 6.5 TX pipeline

```
port FIFO ─▶ BLOC blocks of 512 bytes, listed by index ─▶ 2 × halfband ×2 ─▶ level ─▶ ramps ─▶ chip TX engine
```

An engine with a filter of its own (`source->span()`) replaces everything behind the blocks.

- **No copy on the way**: the transport reads the payload of a `DATA` frame straight from the FIFO into BLOC blocks
  (`frame_in.c`). The core only links them (the link lies in the block's headroom); the engine's interrupt reads the
  samples there, and the control task releases a block when the interrupt has moved on to the next one. Gaps need no
  memory: they are missing indices, played as zeros.
- Credit, gap and dead-man rules are generic (`PROTOCOL.md` 7, `espiq_core/src/tx.c`). Two contexts share the list
  without a lock: the task appends at one end, the interrupt advances at the other.
- On USB-Serial/JTAG only the port's own interrupts are off during a TX stream and the task polls it; the engine's timer
  interrupt does the output. So a long command or a slow block in PSRAM cannot disturb it.
- Every continuous RX profile has a TX profile with the same id, rate and formats. RX snapshots correspond to TX loops
  where the hardware can play at their rate; the ESP32 cannot (ESP32 §10.5).
- Generic interpolation (`espiq_dsp/src/tx_interp.c`) bridges the profile rate and the engine's rate.
- Underrun plays zeros; the transmitter is switched off on stop, dead-man, fault or watchdog.

### 6.6 Settings and capabilities

- `espiq_core` keeps one settings record per stream, validates `SET` atomically against the caps and applies it
  through `espiq_chip_t`. What can change during a stream is the same for every chip (`PROTOCOL.md` 5.4).
- The caps record is static const data per chip and transport (`caps.c`), encoded to items by `espiq_core`.
- **Bands**: dual-band chips (C5: 2.4 and 5 GHz) list one frequency range per band; every profile is measured in each
  of them.

---

## 7. Rules for code

**Performance**

- Every hot loop states its budget next to it (cycles per sample at the profile's rate) and has a counter that the
  stream reports in debug builds.
- No division, floating point, indirect calls, `volatile` locals or PSRAM access inside per-sample loops; fixed-size
  blocks (unrolled by 8 or 32); ring wraps split outside the inner loop.
- Check the disassembly of every new hot loop once and record cycles/word in the chip document.
- An optimisation goes in with a before/after cycle count measured on hardware.

**Signal quality**

- DSP kernels have a bit-exact host model and a test; fixed-point scaling and headroom are documented per stage.
- A new profile passes the fold test, the boundary test and a 10-minute gap test (section 9) before it is listed.
- Corrections (orientation, DC, gain normalisation) happen once, in one place, documented in the chip document.

**Readability**

- C11 (IDF default dialect), 4-space indent, ≤ 120 columns, `snake_case`; prefixes `espiq_` (generic),
  `fam_<name>_` (family), `c5_`, `s3_`, … (chip).
- Registers only through named constants in `chip_regs.h`, each with its source tag and chip-doc section; no magic
  numbers in `.c` files.
- Comments say why; every trick (packed integrators, owner ping-pong, polled FIFO) has a short explanation and a
  pointer to its measurement.
- One concern per file; public headers document ownership, units and the context (task, ISR, masked loop) of every
  function.

---

## 8. Host side

- **libespiq** (C11): discovery (`PROTOCOL.md` 2.2), session, settings, RX/TX streams with index extension, gap
  accounting, TX credit pacing. Uses the firmware's `espiq_proto` unchanged.
- **Serial ports** are named `path` or `path:baud`. libespiq looks for the device at 921 600 baud and then raises the
  rate (`PROTOCOL.md` 2.4): the best of 8, 6, 3 and 2 Mbaud that the bridge and the line can do; a CH340 starts with 2
  Mbaud. A named rate is the one to use. Closing the port takes the device back to 921 600 baud. On the chip's own USB
  the rate has no meaning. The search takes the chip's own USB (`303a`) first, then CP210x (`10c4:ea60`), WCH (`1a86`)
  and FTDI (`0403:6001`, `6014`). A port that stays silent for 0.6 s is given back with its old settings; one that
  prints anything may be booting and gets 2.5 s.
- **USB bulk** (through libusb, optional) is named `usb:<serial>` and searched first. Received samples have 64 requests
  open; otherwise there is at most one, because open requests slow down sending (S31 §7).
- **DTR and RTS** drive the reset circuit of many boards. libespiq never uses them and keeps the system from dropping
  them when the port closes (`HUPCL` off). The host resets a chip with `REBOOT`.
- **Slow lines**: a write on a UART carries at most 20 ms of data (at least one frame), so a command never waits long
  behind samples. The end of a stream can come 0.9 s after the stop, behind what the device still holds.
- **SoapyESPIQ** (C++): maps SoapySDR calls to libespiq; sample rates = the stream's profiles; gains in dB from cdB;
  a gap in the samples is one `SOAPY_SDR_OVERFLOW` from `readStream()`, except
  the expected gap of a retune, which only shows in the time stamp.
  Only continuous profiles are offered. If the application does not read, the newest second is kept. This makes SDR++,
  GQRX and GNU Radio work. It is built when SoapySDR is installed (`libsoapysdr-dev`); without installing it,
  `SOAPY_SDR_PLUGIN_PATH=<build>/soapy` makes applications find it.
- An open port is locked (`flock`), so two ESPIQ programs cannot take each other's frames.
- **espiq CLI**: info, caps, rx to file, tx from file, bench, sweep.
- **`espiq sweep`** (frequency sweep, stepped FFT) shows a span wider than one profile, such as the whole 2.4 GHz band:
  - Per step: tune, one short snapshot, FFT on the host. Step width and usable range come from the snapshot profile's
    `usable_bw_hz` in the caps, so it works on every chip with snapshots.
  - Steps overlap: the band edges and the bins around DC are taken from the neighbouring step.
  - Of the snapshot profiles it takes the widest, then the one with the best alias rejection.
  - Speed, 2400 to 2483.5 MHz in bins of 78 kHz with one FFT per step: 17 sweeps/s on the C5, 10 on the ESP32 at
    2 Mbaud. [HW]
  - Output: one line per sweep with time stamp, start and stop frequency, bin width and levels in dBFS, as CSV that
    waterfall tools can read (like `hackrf_sweep`).
  - The steps are taken one after another: short signals can be missed, and the result cannot be demodulated.
  - Possible later step for slow UART links: the FFT on the chip, which sends levels instead of samples.
- **USB vendor devices on Windows** use WinUSB without a manual driver install: the firmware provides Microsoft OS 2.0
  descriptors (WinUSB compatible ID). CDC devices need no driver on any OS.
- **Rust driver** (`host/rust`, crate `espiq`): implements `PROTOCOL.md` itself and is checked with the vectors and a
  simulated device. It offers everything the protocol has: all profiles and formats, streams, snapshots, loops,
  frequency correction, log. It depends on no SDR framework; drivers for one are thin layers over it, such as
  `sdrk-io-espiq` for **SDRk** (the owner's Rust SDR library).
- Licence: libespiq links `espiq_proto` (GPL-3.0-or-later + exception). The Rust driver is MIT or Apache-2.0, so no GPL
  code goes into it.

---

## 9. Testing and verification

| Level | What | Where |
|---|---|---|
| Unit | `espiq_proto` (frames, CRC check values, resync, items), `espiq_dsp` (bit-exact against models), `espiq_core` with a fake chip (settings atomicity, stream states, TX credit rules, retries) | `tests/host`, CTest |
| Vectors | golden byte sequences for frames, items, check values, the receiver, sample indices and the sequences of `PROTOCOL.md` 8; `espiq_proto` and `espiq_core` are tested against them | `tests/vectors` |
| Link | libespiq and the SoapySDR driver against a simulated device on a pseudo terminal at UART speed: search, rates, boot, streams, faults | `tests/link`, CTest of `host/` |
| Build | every chip configures and builds from clean; memory guards pass | presets |
| Hardware, per chip | HackRF as reference source and receiver; scripts take profiles, formats and gains from the capabilities | `tests/hw` |

Hardware acceptance tests (each profile, each band):

| Test | Pass |
|---|---|
| T1 discovery | `GET_INFO` valid and matches the chip document |
| T2 orientation and level | CW at LO + offset appears at + offset on the wire; level stable within 1 dB |
| T3 tuning | the line follows `FREQ` within the stated step and drift |
| T4 boundaries | no raw sample lost or doubled at engine hand-offs (carrier far off-centre, raw windows) |
| T5 folding | carriers at k × native rate ± offset and at 1.3–2 × band edge are attenuated by at least the alias rejection in the chip document |
| T6 endurance | 10 minutes per output format: no lost frame, no missed deadline, load reported |
| T7 gain | level follows `GAIN` monotonically; AGC behaves as reported |
| T8 TX | line at the expected frequency, level follows `GAIN`, spectrum within limits; carrier gone after stop, dead-man and forced watchdog reset |
| T9 protocol | atomic `SET`, `STATE` for what cannot change during a stream, repeats with the same `seq`, resync after garbage |

Transmitting tests run at minimum level, at short range or into a load, with a HackRF as receiver.

---

## 10. Phases

| Phase | Content | Done when |
|---|---|---|
| 0 | skeleton: layout, presets, `espiq_platform`, `espiq_proto` with tests and vectors, `espiq_core` with fake chip, BLOC integrated (size and timing on the C5), USB-Serial/JTAG transport (driver mode), C5 `init`, minimal CLI (`info`, `caps`) on libespiq | `espiq info` and `espiq caps` answer from a C5; host tests green |
| 1 | C5 RX: snapshot and continuous profiles (C5 §8), polled transport mode, settings incl. kHz tuning | T1–T7, T9 pass on 2.4 and 5 GHz |
| 2 | host: libespiq complete, SoapyESPIQ, full CLI including `sweep` | SDR++ and GQRX receive from the C5 for 10 minutes without gaps |
| 3 | C5 TX: loop playback, paced/streamed TX with credit | T8 passes on 2.4 and 5 GHz; GNU Radio transmits through SoapySDR |
| 4 | ESP32: engines on core 1, UART transport, search for serial ports on the host | T1–T9 pass on UART0 and UART2 |
| 5 | S3: hardware document, RX ring + FIRs on the vector unit of core 1, TX by changing the bank, USB-Serial/JTAG and UART0 | S3 passes T1–T9 |
| 6 | S31: USB High-Speed on chip and host, bank rotation for RX and TX, filtered profiles, packed 10-bit format (10.1) | S31 passes T1–T9 in all its profiles |
| 7 | C6: RX stream through the IQ estimator, TX loop, TX stream; C61 on `fam_modem`: RX ring, TX research | T1–T7 per chip |
| 8 | tier C chips: snapshot profiles | T1–T3 per chip |

Each new chip starts with its `HARDWARE-ACCESS-<CHIP>.md` (facts with tags, open questions), then its chip directory,
then profiles one by one as their tests pass.

### 10.1 Phase 6: ESP32-S31

**Who does what** (S31 §3.7, §5.5):

| Core | Task |
|---|---|
| 0 | bank rotation, RX and TX: harvest, pack, unpack; interrupts masked, open for a moment once per half |
| 1 | everything else: `app_main` and control loop, USB, radio settings, filters with the vector unit, later applications |

`app_main` moves with `CONFIG_ESP_MAIN_TASK_AFFINITY_CPU1`; `main.c` stays as it is.

**The way of a sample.** The reserve for the pauses of the host lies in PSRAM. USB writes there directly; for reading a
copy into internal RAM is cheaper (S31 §7):

```
RX, native rate   RF-SRAM ─ core 0 packs ─▶ block in PSRAM ─ core 1 copies ─▶ USB
RX, 1.25 to 10    RF-SRAM ─ core 0 unpacks ─▶ internal RAM ─ core 1 filters ─▶ block in PSRAM ─ core 1 copies ─▶ USB
RX, 333 kSa/s     RF-SRAM ─ core 0 filters (espiq_dsp) ─▶ block in PSRAM ─ core 1 copies ─▶ USB
and less
TX, native rate   USB ─▶ block in PSRAM ─ core 1 copies ─▶ internal RAM ─ core 0 unpacks ─▶ RF-SRAM
TX, filtered      USB ─▶ block ─ core 1 interpolates ─▶ internal RAM ─ core 0 unpacks ─▶ RF-SRAM
or ci10                          (ci10: unpacks, level)
```

**Fits the interfaces that exist.** RX is an `espiq_rx_frames_t` (3.1): `give()` and `take()` pass the blocks between
the cores, a filter runs in `take()`. TX reads the blocks with `span()` from `feed()`. Loops and snapshots use the
functions for them.

**A TX frame is one USB transfer** (`PROTOCOL.md` 2.1), so every frame starts in a new slot. A long one stays
there until it is played; a short one would waste most of a slot and is copied into blocks of 1 KiB.

**Changes in shared code**, each neutral for the other chips and covered by the host tests:

| Where | Change | Reason |
|---|---|---|
| `espiq_transport` | transport `usb+usj`: only the queue (`frame_out`) and `two_links.c`; the drivers are `usb_driver.c`, which handles the cache of the chip, and `jtag_driver.c` in `chips/esp32s31` | new links |
| `espiq_core`, `PROTOCOL.md` 3.4 | payload of `DATA` to the host as a property of the transport: 1024 bytes, on this link 16 384 | 39 000 frames per second otherwise, one USB transfer each |
| `PROTOCOL.md` 2.1, 2.2 | USB bulk as third transport, how a host finds it | new link |
| `libespiq` | the port behind an interface: serial as before, USB bulk through libusb; `espiq` and SoapySDR do not notice | not a serial port |

**Profiles.** Each one for RX and TX. The table lists targets; a profile counts after its tests.

| Rate | Formats | Way |
|---|---|---|
| 20 and 16 MSa/s | `ci8` | native, unfiltered |
| 16 MSa/s | `ci10` | native, unfiltered |
| 10, 5, 2.5 and 1.25 MSa/s, and the raster of section 6 from 333 kSa/s down | `ci16`, `ci8` | filtered |
| up to 80 MSa/s | `ci16`, `ci8` | snapshot, loop |

**Steps.** Each ends with a firmware that works and its tests; the later ones build on the earlier ones.

| Step | Content | Done when |
|---|---|---|
| 1 | `chips/esp32s31`: build, pinned IDF 6.1, memory reservations and guards, radio bring-up, caps without profiles | it builds from clean, boots, and the C5, C6 and ESP32 builds are unchanged |
| 2 | USB link on chip and host, pinned TinyUSB, long frames | `espiq info` and `caps` answer; `PING` under load; plugging in and out; 40 MB/s in both directions |
| 3 | tuning, gain, orientation, packet watchdog off after each tuning; snapshots | T1–T3, T5, T7 over 2180–2910 MHz; `espiq sweep` runs |
| 4 | RX at 20 and 16 MSa/s in `ci8`, retuning during the stream | T4, T6, T9; SDR++ receives |
| 5 | TX loop, TX at 20 and 16 MSa/s in `ci8`, dead-man rule, RTC watchdog | T8; carrier gone after stop, dead-man and reset |
| 6 | filtered profiles for RX, then for TX | T5 with the alias rejection of the filter; T6, T8 |
| 7 | `ci10`: format 2 in `PROTOCOL.md` 5.5, 5 bytes for 2 samples, on chip, libespiq and SoapySDR | host tests and vectors; T4, T6, T8 at 16 MSa/s |

**Not in this phase**: demodulation and modulation on the chip, a network, PARLIO, the periodic bursts of the hardware.
The split of the cores keeps room for them.

**Open, the owner's decision**: the USB product ID. Espressif gives IDs under its vendor ID `303a` to projects on
request; until then a test ID.

### 10.2 Backlog

Ideas without a phase. None of them is needed for the phases above.

- **Packed 12-bit format** (a new number in `PROTOCOL.md` 5.5). 3 bytes per IQ sample instead of 4 in `ci16`: a
  third more samples on the same link, with about 74 dB between full scale and quantisation noise instead of 50 dB in
  `ci8`. It widens no profile, `ci8` stays the narrowest format. Useful where `ci16` does not fit, such as 250 kSa/s on
  the C5 (750 kB/s) or 83.3 kSa/s on the ESP32 at 3 Mbaud (250 kB/s). Costs: packing time on the chip, unpacking in
  libespiq and SoapySDR.
- **Automatic detection of the baud rate**, for chips on a UART. A host that dies leaves the device at the fast rate,
  and the next one asks at 921 600 baud (PROTOCOL 2.4): until then a reset helps. During a receive stream the other
  port does not help either: the stream goes on without a host, and meanwhile nobody listens there. The UART of the
  ESP32 can measure the lengths of the pulses it receives. To be shown: that this finds the rate from a `HELLO`, up to
  the fastest rates.
- **S31: Ethernet/UDP transport**, on boards that have the socket (the chip has the MAC).
- **S31: reception over PARLIO** (S31 §3.8) as an additional RX profile. It frees core 0 as well, for computing on the
  chip beyond what core 1 can do. Costs: only 8 bits, 17 unconnected pins (a setting per board, checked at the start),
  a search for the clock edge at every start, a second receive path; it cannot transmit.
- **`espiq calibrate`: LO leakage of the transmitter.** The leakage is a constant offset at the converter (ESP32 §10.4,
  C5 §10.5, C6 §10.2). A second receiver (another ESPIQ device or a HackRF) measures it at a few offsets, the host
  computes the best one and adds it to the TX samples. The firmware does not change, and the correction is off by
  default.
  - On the C5 and C6 the offset changes with every start of the chip, so a value stored per board does not work: it has
    to be measured after each start. Only worth it if an application needs the carrier gone.
  - To be shown: how long an offset holds while the chip runs, over retuning and temperature; whether the ESP32 keeps
    its offset over a restart.
  - Without a calibration, a signal placed a few kHz beside the centre avoids the leakage.

---

## 11. Risks

| Risk | Effect | Mitigation |
|---|---|---|
| CPU budget on single cores (C5 §8.9: 68 % load in profile 0, 92 % in the fastest profile) | missed deadlines with the default filter | polled USB during streams; per-phase counters; ring headroom; CIC2-only fallback profile |
| Private PHY ABI changes with IDF; missing PHY libraries in some IDF releases | wrong calibration, crashes, no build | IDF pinned per chip; private declarations in one file per chip; version check at configure |
| Undocumented hardware differs between chips | wrong assumptions | chip document first, tags per fact, hardware tests before profiles |
| Memory traps (ROM-reserved areas, allocation during capture) | silent corruption, later crashes | reservations and linker guards per chip; no allocation during streams; fill limits in the chip layer |
| Interrupt-masked loops | missed USB events, watchdog trips | polled transport with bounded service per block; RTC watchdog only; TX dead-man |
| The S31 skips samples at rates below 80 MSa/s, its analog filter passes at least 13 MHz (S31 §3.6, §6.5) | aliasing in unfiltered profiles | fold test per native rate; filtered profiles for all lower rates |
| The S31 streams at 90 % of what USB carries | gaps after pauses of the host | 8 MB of buffer; slower profiles |
| Host pauses while a fast TX profile runs (C5 §10.9: profile 6 needs ≈ 90 % of the USB port) | gaps in the signal | reserve on the device; several frames per write; after an underrun the library leaves a gap and builds the reserve again; slower profiles have more room |
| Little internal RAM left on the C5 (≈ 1.2 KB, C5 §10.9) | no room for further tasks or drivers | static memory only; cold data in PSRAM; the ready line reports what is free |
| Crystal drift (C5 §6) | narrow-band signals wander | `FREQ_CORR`, host-side tracking |
| Host licence, SDRk priority | release planning | owner's decisions (section 8) |
| Radio regulations | legal | TX only at minimum level, short range or into a load, during tests |
