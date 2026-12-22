# ESPIQ documentation

ESPIQ turns ESP32 chips into SDR transceivers: IQ receive and transmit through the undocumented capture and
playback paths of the radio, with on-chip filtering, over USB, UART or Ethernet, usable from existing SDR software.

| Document | Content | Read it when |
|---|---|---|
| [`PROTOCOL.md`](PROTOCOL.md) | the host protocol: frames, commands, settings, capability record, RX/TX streams. Chip-independent | writing or changing the host driver or the firmware's protocol layer |
| [`PLAN.md`](PLAN.md) | how the project is built: architecture, repository layout, build (CMake + Ninja), runtime model, code rules, tests, phases | starting any implementation work |
| [`HARDWARE-ACCESS-C5.md`](HARDWARE-ACCESS-C5.md) | ESP32-C5: registers, memory, PHY calls, measured behaviour (mostly verified on hardware) | working on the C5 chip layer |
| [`HARDWARE-ACCESS-S31.md`](HARDWARE-ACCESS-S31.md) | ESP32-S31: registers, RX/TX paths, USB HS (from references and disassembly, not yet verified) | working on the S31 chip layer |

Each further chip gets its own `HARDWARE-ACCESS-<CHIP>.md` before its chip layer is written (`PLAN.md` 10).

Rules for these documents:

- Every fact appears in exactly one place. The protocol never mentions a chip; a chip document never defines protocol
  behaviour (it may say which capability a fact maps to); the plan refers to both instead of repeating them.
- Every hardware fact carries a source tag: [HW] verified on hardware by this project, [HW-derived] computed from such
  measurements, [RE] own disassembly, [IDF] ESP-IDF headers, [IDF-Block] block known to ESP-IDF but not the single
  register, [Ref] reference projects, [Ref+M] reference with a measurement, [Hyp] inference, [Open] unknown. Each chip
  document repeats the legend it uses.
- Superseded findings are removed; a one-line note remains only where an implementer could fall into the same trap.

Licence: GPL-3.0-or-later with a linking exception for Espressif's binary libraries (`../LICENSE`,
`../LICENSE-EXCEPTION.md`).
