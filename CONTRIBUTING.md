# Contributing to ESPIQ

Bug reports, measurements, fixes and new chips are all welcome. For anything bigger, please open an issue first, so we
can talk about it before you put in the work.

## Reporting a bug

Please include:

- your board, and how it is connected (native Linux, WSL, a hub …)
- the output of `espiq info` and `espiq caps`
- the exact command, what you expected and what happened
- the boot log from the UART port, if the device crashed

## Project structure

```
docs/                 protocol, plan, one hardware reference per chip
firmware/
  main/               start-up and control loop
  components/         everything that doesn't depend on a chip
    espiq_proto/      frames and items of the protocol
    espiq_core/       commands, settings, streams
    espiq_dsp/        filters and format conversion
    espiq_transport/  USB, UART
    espiq_platform/   memory placement, watchdog, cycle counter
    espiq_hal/        the interface every chip implements
    bloc/             buffer pools (third party, don't edit)
  chips/<chip>/       registers, tuning, RX, TX, capabilities
host/
  libespiq/           C library
  cli/                the espiq tool
  soapy/              SoapySDR driver
  rust/               Rust driver, on its own (no libespiq), MIT or Apache-2.0
tests/
  host/               unit tests, no hardware needed
  link/               libespiq with a simulated device, no hardware needed
  vectors/            reference data for the protocol
  hw/                 tests with a device, most of them with a HackRF
```

Code in `components/` never touches a register and never asks which chip it runs on: no code for one chip, no `#ifdef`
per chip. Everything chip-specific belongs in `chips/<chip>/`, drivers for its peripherals included. There is one
firmware per chip. What differs between boards, such as the USB bridge, is found out at run time.

## Documents

Each document has one job:

| Document | What it is for |
|---|---|
| [`README.md`](README.md) | the front page: what ESPIQ is, what it can do, how to start |
| `CONTRIBUTING.md` | how to work on the project |
| [`PROTOCOL.md`](docs/PROTOCOL.md) | defines how host and device talk to each other. Never mentions a chip |
| [`PLAN.md`](docs/PLAN.md) | how the firmware and host side are built and why: architecture, code rules, tests, roadmap |
| [`HARDWARE-ACCESS-ESP32C5.md`](docs/HARDWARE-ACCESS-ESP32C5.md) | how to use the radio of the ESP32-C5, how ESPIQ uses it and why |
| [`HARDWARE-ACCESS-ESP32.md`](docs/HARDWARE-ACCESS-ESP32.md) | the same for the classic ESP32 |
| [`HARDWARE-ACCESS-ESP32C6.md`](docs/HARDWARE-ACCESS-ESP32C6.md) | the same for the ESP32-C6 |
| [`HARDWARE-ACCESS-ESP32S31.md`](docs/HARDWARE-ACCESS-ESP32S31.md) | the same for the ESP32-S31 |

**None of them is a changelog.** They record no history at all, with or without dates. They describe how things are now.
What changed, what went wrong on the way and how a test run went belongs in the commit message. If something is
outdated, replace it; don't add a note about how it used to be.

**The one exception: approaches that turned out not to work or not to be worth it.** Write those down with the numbers
and the reason, so nobody has to find out again. They go into the hardware document of the chip (section 11.2).

**A hardware document is not a dump for test results.** Before you add a line, ask two questions:

1. Does somebody need it to write a clean implementation? That means a register, an order of steps, a limit, a rule with
   its reason, or a measured value to plan with.
2. Does it stop somebody from repeating an optimisation that failed?

If both answers are no, leave it out. That goes for mishaps while measuring, quirks of the test setup, how long or how
often a test ran, and bugs that are fixed.

Two more rules:

- Every fact lives in one place. Link to it, don't copy it.
- Every hardware fact has a tag for its source: measured, disassembled, taken from another project, or a guess. The tags
  are explained at the top of each hardware document.

## Build and test

The [README](README.md#quick-start) shows how to build. The unit tests run on your PC:

```sh
cmake -S tests/host -B build/host -G Ninja
ninja -C build/host
ctest --test-dir build/host
```

The test of the host library is part of the host build: `ctest --test-dir build/hostside`. The Rust driver, in
`host/rust`:

```bash
cargo fmt --check && cargo clippy --all-targets --all-features -- -D warnings && cargo test
```

A change of the protocol or a new feature goes into `libespiq` and the Rust driver together. Don't copy GPL code into
`host/rust`.

The scripts in `tests/hw` need a device, and most of them a HackRF. How to run each one is written at its top. Some of
them transmit: use the lowest level that works, over a short distance or into a load.

## Code

The rules are in [`PLAN.md`, section 7](docs/PLAN.md#7-rules-for-code). The short version:

- C11, 4 spaces, at most 120 columns, `snake_case`
- comments say why, not what
- registers only as named constants, with their source
- no heap after boot
- faster code comes with a cycle count from before and after

## Adding a chip

1. Write `docs/HARDWARE-ACCESS-<CHIP>.md`. Measure what you can, and mark the rest as open.
2. Copy the closest directory in `firmware/chips/` and adapt it.
3. Add a preset to `firmware/CMakePresets.json`.
4. Run the hardware tests from [`PLAN.md`, section 9](docs/PLAN.md#9-testing-and-verification).
5. Add the chip to the table in the README.

## Pull requests

- One topic per pull request.
- The unit tests pass. If you touched the firmware, say which board you tried it on.
- Commit messages look like `rx: what changed`, followed by the reason if it isn't obvious.
- New files start with the same SPDX line as the others. In `tests/vectors/` that is `CC0-1.0`.
- Don't copy code from projects with an incompatible license. Facts such as register addresses are fine; name the
  source.

By contributing you agree that your work is released under the project's [license](LICENSE), including the
[exception](LICENSE-EXCEPTION.md) for Espressif's libraries, and for `tests/vectors/` under
[CC0 1.0](tests/vectors/LICENSE).
