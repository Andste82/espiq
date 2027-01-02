# ESPIQ

ESPIQ (pronounced /ɛsˈpiːk/, "ess-PEEK") turns an ESP32 board into a small SDR transceiver. It receives and transmits raw
IQ samples with the radio that is already in the chip. The only extra hardware you need is a USB cable.

Espressif doesn't document this part of the chip. How it works is written down in [`docs/`](docs).

## What's in the box

- **Firmware** for the ESP32, with filtering and decimation on the chip
- **`espiq`**, a command line tool to receive into and transmit from files
- **`libespiq`**, a small C library
- **[Rust driver](host/rust)** with everything the protocol offers
- **SoapySDR driver** for existing SDR software
- **One protocol for all chips.** The device tells the host what it can do, so host software doesn't need to know the
  chip. See [`PROTOCOL.md`](docs/PROTOCOL.md).

## Supported chips

| | ESP32-C5 | ESP32-C6 | ESP32-S3 | ESP32-S31 | ESP32 |
|---|---|---|---|---|---|
| **Bands** | 2.12–2.68 GHz, 4.76–6.28 GHz | 1.84–2.88 GHz | 1.84–2.78 GHz | 2.18–2.91 GHz | 2.18–2.88 GHz |
| **Streams** | to 417 kSa/s | to 400 kSa/s | to 400 kSa/s | to 20 MSa/s | to 333 kSa/s |
| **Bandwidth** | to 250 kHz | to 240 kHz | to 320 kHz | to 13 MHz | to 293 kHz |
| **Snapshots, loops** | to 80 MSa/s | to 80 MSa/s | to 80 MSa/s | to 80 MSa/s | to 80 MSa/s, loops to 4 MSa/s |
| **Connection** | USB or UART | USB or UART | USB or UART | USB High-Speed or Full-Speed | UART |
| **Board needs** | 4 MB flash, PSRAM | 4 MB flash | 4 MB flash | 4 MB flash, PSRAM | 4 MB flash |
| **Details** | [C5](docs/HARDWARE-ACCESS-ESP32C5.md) | [C6](docs/HARDWARE-ACCESS-ESP32C6.md) | [S3](docs/HARDWARE-ACCESS-ESP32S3.md) | [S31](docs/HARDWARE-ACCESS-ESP32S31.md) | [ESP32](docs/HARDWARE-ACCESS-ESP32.md) |

Every chip receives and transmits, one at a time, and tunes in steps of 1 kHz. A stream runs without gaps for as long as
you like, a snapshot is a short recording, and a loop repeats a short signal. Samples have 8 or 16 bits, from a 10-bit
converter. `espiq caps` lists exactly what your device can do.

### Stream rates

All chips share these rates. How far up they go depends on the connection:

| Connection | kSa/s |
|---|---|
| UART, 921,600 baud | 21, 42 |
| 2 Mbaud | also 63, 83 |
| 3 Mbaud | also 125 |
| 4 Mbaud | also 167 |
| 6 Mbaud | also 250 |
| 8 Mbaud, USB Full-Speed | also 333 |

The fastest rates of a connection have 8 bits only. Over USB the C5 and C6 also have 208 kSa/s and 417 or 400 kSa/s, and
the ESP32-S3 also receives 400 kSa/s.

**The ESP32-S31 on USB High-Speed** has all of them with 16 bits, and 1.25, 2.5, 5 and 10 MSa/s as well. Beyond that
there are 16 MSa/s with 8 or 10 bits and 20 MSa/s with 8 bits. At 16 MSa/s a signal 4 MHz
from the centre leaves images 18 dB below it in the received spectrum; 10 and 20 MSa/s are free of them.

### UART

The host tools pick the highest rate that works. It depends on the USB bridge of the board, and the
ESP32-C5 goes up to 6 Mbaud, the ESP32-C6 up to 4:

| Bridge | Highest rate |
|---|---|
| CP2102 | 921,600 baud |
| CH340 | 2 Mbaud |
| FT232R | 3 Mbaud |
| CH9102 | 4 Mbaud |
| FT232H | 8 Mbaud, 12 with flow control |

On an ESP32 board with a slow bridge you can connect a faster one, at 3.3 V: its RX to GPIO17, its TX to GPIO16, and
GND. For the flow control of an FT232H also connect its RTS (AD2) to GPIO4 and its CTS (AD3) to GND. The same firmware
uses whichever one you open.

## Quick start

**1. Firmware.** The easiest way is **[andste82.github.io/espiq](https://andste82.github.io/espiq/)**: it flashes the
board from the browser, without any tools. It needs a browser with Web Serial, for example Chrome or Edge on a computer.

Or download the file for your chip from the [releases](https://github.com/Andste82/espiq/releases) and write it with
esptool. The port is often `/dev/ttyUSB0` for the ESP32 and `/dev/ttyACM0` for the others; the ESP32-S31 is flashed
through its socket for USB-Serial/JTAG. Both ways replace everything on the board.

```sh
pip install esptool
esptool --chip esp32c5 -p /dev/ttyACM0 write-flash 0x0 espiq-0.3.2-esp32c5.bin
esptool --chip esp32c6 -p /dev/ttyACM0 write-flash 0x0 espiq-0.3.2-esp32c6.bin
esptool --chip esp32s3 -p /dev/ttyACM0 write-flash 0x0 espiq-0.3.2-esp32s3.bin
esptool --chip esp32s31 -p /dev/ttyACM0 write-flash 0x0 espiq-0.3.2-esp32s31.bin
esptool --chip esp32 -p /dev/ttyUSB0 write-flash 0x0 espiq-0.3.2-esp32.bin
```

**2. Host tools**, on Linux. You need a C and C++ compiler, CMake and Ninja, `libsoapysdr-dev` if you want the
SoapySDR driver, and `libusb-1.0-0-dev` for devices on USB High-Speed (ESP32-S31).

```sh
git clone https://github.com/Andste82/espiq.git
cd espiq
cmake -S host -B build/hostside -G Ninja
ninja -C build/hostside

# what the device can do, then one recording at 2440 MHz
build/hostside/espiq caps
build/hostside/espiq rx -f 2440e6 -n 83333 -o capture.iq

# spectrum of 2400 to 2483.5 MHz, one line per sweep in the format of hackrf_sweep
build/hostside/espiq sweep -f 2400:2483.5 -N 100 -o sweep.csv
```

To use the SoapySDR driver without installing it:

```sh
SOAPY_SDR_PLUGIN_PATH=$PWD/build/hostside/soapy SoapySDRUtil --find="driver=espiq"
```

## Building the firmware

You need ESP-IDF 6.1. For the other chips use the preset `esp32c6`, `esp32s3`, `esp32s31` or `esp32`. The ESP32-S31
board has two USB sockets: flash it through the one for USB-Serial/JTAG, use the High-Speed one for the fast streams.

```sh
. $IDF_PATH/export.sh
cd firmware
cmake --preset esp32c5
ESPPORT=/dev/ttyACM0 cmake --build --preset esp32c5 --target flash
```

## Status

Early, but working. Receive and transmit are tested on real hardware against a HackRF, above 6 GHz with a second C5.
Levels are relative, not calibrated in dBm.

## Before you transmit

You are responsible for what you send. Use a dummy load or a very short distance, keep the level low, and check the
rules in your country.

## Contributing

See [`CONTRIBUTING.md`](CONTRIBUTING.md).

## License

GPL-3.0-or-later, with an [exception](LICENSE-EXCEPTION.md) for Espressif's binary radio libraries. The protocol
test vectors in [`tests/vectors`](tests/vectors) are free of any conditions (CC0-1.0), and the Rust driver in
[`host/rust`](host/rust) is MIT or Apache-2.0, at your choice.

## Thanks

ESPIQ builds on what these projects found out first. Thank you!

| Project | What we learned from it |
|---|---|
| [ESPARGOS/esp-sdr](https://github.com/ESPARGOS/esp-sdr) | receiving IQ on many ESP32 chips |
| [cyber-murmel/zsdr](https://github.com/cyber-murmel/zsdr) | receive and transmit registers of the ESP32-C5 |
| [whstudio123/esp32-iq-tx](https://github.com/whstudio123/esp32-iq-tx) | transmitting IQ on the ESP32-S3 and S31 |
| [lozaning/ESP32SDR](https://github.com/lozaning/ESP32SDR) | a two-way radio link between two ESP32-S3 boards |
