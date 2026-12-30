# ESPIQ

ESPIQ (pronounced /ɛsˈpiːk/, "ess-PEEK") turns an ESP32 board into a small SDR transceiver. It receives and transmits raw
IQ samples with the radio that is already in the chip. The only extra hardware you need is a USB cable.

Espressif doesn't document this part of the chip. How it works is written down in [`docs/`](docs).

## What's in the box

- **Firmware** for the ESP32, with filtering and decimation on the chip
- **`espiq`**, a command line tool to receive into and transmit from files
- **`libespiq`**, a small C library
- **SoapySDR driver** for existing SDR software
- **One protocol for all chips.** The device tells the host what it can do, so host software doesn't need to know the
  chip. See [`PROTOCOL.md`](docs/PROTOCOL.md).

## Supported chips

| | ESP32-C5 | ESP32-C6 | ESP32 |
|---|---|---|---|
| **Bands** | 2.4 GHz (2.12–2.68 GHz), 5 GHz (4.76–6.28 GHz) | 2.4 GHz (1.84–2.88 GHz) | 2.4 GHz |
| **Receive** | stream, snapshot | stream, snapshot | stream, snapshot |
| **Transmit** | stream, loop | stream, loop | stream, loop |
| **Stream rate** | 21 / 42 / 63 / 83 / 125 / 167 / 208 / 250 / 333 / 417 kSa/s | 21 / 42 / 63 / 83 / 125 / 167 / 208 / 250 / 333 / 400 kSa/s; TX also 417 kSa/s | 21 / 42 kSa/s; at 2 Mbaud¹ also 63 / 83 kSa/s, at 3 Mbaud¹ 125 kSa/s, at 4 Mbaud¹ 167 kSa/s, at 6 Mbaud¹ 250 kSa/s, at 8 Mbaud¹ 333 kSa/s |
| **Stream bandwidth** | RX 17–250 kHz, TX 17–333 kHz | RX 17–240 kHz, TX 17–333 kHz | RX 18–38 kHz, TX 20–40 kHz; at 2 Mbaud¹ up to 78 and 79 kHz, at 3 Mbaud¹ 116 and 119 kHz, at 8 Mbaud¹ 293 and 307 kHz |
| **Snapshot, loop** | 20 / 40 / 80 MSa/s, snapshot 16–40 MHz bandwidth | snapshot 16 / 40 / 80 MSa/s, 8–40 MHz bandwidth; loop 40 / 80 MSa/s | snapshot 16 / 40 / 80 MSa/s, 10–32 MHz bandwidth; loop 1 / 4 MSa/s |
| **Snapshot length** | 16,380 samples | 16,380 samples | 16,380 samples |
| **Loop length** | 7,680 samples at 20 MSa/s, 15,360 at 40 and 80 MSa/s | 16,383 samples | 8,192 samples |
| **Format** | 8 or 16 bit IQ (10 bit ADC), from 250 kSa/s 8 bit only | 8 or 16 bit IQ (10 bit ADC), from 250 kSa/s 8 bit only | 8 or 16 bit IQ (10 bit ADC), the fastest rates 8 bit only |
| **Tuning step** | 1 kHz | 1 kHz | 1 kHz |
| **Duplex** | half | half | half |
| **Board needs** | 4 MB flash, PSRAM | 4 MB flash | 4 MB flash |
| **Interface** | USB (Full Speed, built into the chip), or UART¹ to 6 Mbaud | USB (Full Speed, built into the chip), or UART¹ to 4 Mbaud | UART through the USB bridge of the board |
| **Throughput** | about 0.8 MB/s each way | about 0.8 MB/s each way | 0.09 MB/s each way, 0.2 MB/s at 2 Mbaud¹, 0.3 MB/s at 3 Mbaud¹, 0.6 MB/s at 8 Mbaud¹, 1 MB/s at 12 Mbaud¹ |
| **Details** | [`HARDWARE-ACCESS-ESP32C5.md`](docs/HARDWARE-ACCESS-ESP32C5.md) | [`HARDWARE-ACCESS-ESP32C6.md`](docs/HARDWARE-ACCESS-ESP32C6.md) | [`HARDWARE-ACCESS-ESP32.md`](docs/HARDWARE-ACCESS-ESP32.md) |

¹ Depends on the USB bridge of the board: a CP2102 does 921,600 baud, a CH340 2 Mbaud (TX then up to 62.5 kSa/s), a
CH9102 4 Mbaud, an FT232R 3 Mbaud, an FT232H 8 Mbaud, with flow control 12. The host tools pick the highest rate that
works. On a board with a slow bridge you can connect a faster one, at 3.3 V: its RX to GPIO17, its TX to GPIO16, and
GND. For the flow control of an FT232H also connect its RTS (AD2) to GPIO4 and its CTS (AD3) to GND. The same firmware
uses whichever one you open.

## Quick start

**1. Firmware.** Download the file for your chip from the [releases](https://github.com/Andste82/espiq/releases) and
write it to the board. It replaces everything on the board. The port is often `/dev/ttyACM0` for the ESP32-C5 and
the ESP32-C6, and `/dev/ttyUSB0` for the ESP32.

```sh
pip install esptool
esptool --chip esp32c5 -p /dev/ttyACM0 write-flash 0x0 espiq-0.2.0-esp32c5.bin
esptool --chip esp32c6 -p /dev/ttyACM0 write-flash 0x0 espiq-0.2.0-esp32c6.bin
esptool --chip esp32 -p /dev/ttyUSB0 write-flash 0x0 espiq-0.2.0-esp32.bin
```

**2. Host tools**, on Linux. You need a C and C++ compiler, CMake and Ninja, `libsoapysdr-dev` if you want the
SoapySDR driver, and `libusb-1.0-0-dev` for devices on USB High-Speed (ESP32-S31).

```sh
git clone https://github.com/Andste82/espiq.git
cd espiq
cmake -S host -B build/hostside -G Ninja
ninja -C build/hostside

# one second at 2440 MHz
build/hostside/espiq info
build/hostside/espiq rx -f 2440e6 -n 83333 -o capture.iq

# spectrum of 2400 to 2483.5 MHz, one line per sweep in the format of hackrf_sweep
build/hostside/espiq sweep -f 2400:2483.5 -N 100 -o sweep.csv
```

To use the SoapySDR driver without installing it:

```sh
SOAPY_SDR_PLUGIN_PATH=$PWD/build/hostside/soapy SoapySDRUtil --find="driver=espiq"
```

## Building the firmware

You need ESP-IDF 6.1. For the other chips use the preset `esp32c6` or `esp32`.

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
test vectors in [`tests/vectors`](tests/vectors) are free of any conditions (CC0-1.0).

## Thanks

ESPIQ builds on what these projects found out first. Thank you!

| Project | What we learned from it |
|---|---|
| [ESPARGOS/esp-sdr](https://github.com/ESPARGOS/esp-sdr) | receiving IQ on many ESP32 chips |
| [cyber-murmel/zsdr](https://github.com/cyber-murmel/zsdr) | receive and transmit registers of the ESP32-C5 |
| [whstudio123/esp32-iq-tx](https://github.com/whstudio123/esp32-iq-tx) | transmitting IQ on the ESP32-S3 and S31 |
| [lozaning/ESP32SDR](https://github.com/lozaning/ESP32SDR) | a two-way radio link between two ESP32-S3 boards |
