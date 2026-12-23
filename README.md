# ESPIQ

ESPIQ turns an ESP32 board into a small SDR transceiver. It receives and transmits raw IQ samples with the radio that is
already in the chip. The only extra hardware you need is a USB cable.

Espressif doesn't document this part of the chip. How it works is written down in [`docs/`](docs).

## What's in the box

- **Firmware** for the ESP32, with filtering and decimation on the chip
- **`espiq`**, a command line tool to receive into and transmit from files
- **`libespiq`**, a small C library
- **SoapySDR driver** for existing SDR software
- **One protocol for all chips.** The device tells the host what it can do, so host software doesn't need to know the
  chip. See [`PROTOCOL.md`](docs/PROTOCOL.md).

## Supported chips

| | ESP32-C5 |
|---|---|
| **Bands** | 2.4 GHz, 5 GHz |
| **Receive** | stream, snapshot |
| **Transmit** | stream, loop |
| **Stream rate** | 78 / 156 / 312 / 417 kSa/s |
| **Stream bandwidth** | RX 62–250 kHz, TX 62–333 kHz |
| **Snapshot, loop** | 20 / 80 MSa/s, 16 MHz bandwidth |
| **Snapshot length** | 16,380 samples |
| **Loop length** | 7,680 samples at 20 MSa/s, 15,360 at 80 MSa/s |
| **Format** | 8 or 16 bit IQ (10 bit ADC) |
| **Tuning step** | 1 kHz |
| **Duplex** | half |
| **Interface** | USB (Full Speed, built into the chip) |
| **Throughput** | about 0.8 MB/s each way |
| **Details** | [`HARDWARE-ACCESS-C5.md`](docs/HARDWARE-ACCESS-C5.md) |

The 417 kSa/s stream nearly fills the USB link, so a busy PC can cause gaps. The device reports them.

Next up are the ESP32-S3 and the [ESP32-S31](docs/HARDWARE-ACCESS-S31.md). The full list is in the
[plan](docs/PLAN.md).

## Quick start

You need ESP-IDF 6.1, CMake and Ninja, and `libsoapysdr-dev` if you want the SoapySDR driver.

```sh
# firmware
. $IDF_PATH/export.sh
cd firmware
cmake --preset esp32c5
ESPPORT=/dev/ttyACM0 cmake --build --preset esp32c5 --target flash
cd ..

# host tools
cmake -S host -B build/hostside -G Ninja
ninja -C build/hostside

# one second at 2440 MHz
build/hostside/espiq info
build/hostside/espiq rx -P 0 -f 2440e6 -n 78125 -o capture.iq
```

To use the SoapySDR driver without installing it:

```sh
SOAPY_SDR_PLUGIN_PATH=$PWD/build/hostside/soapy SoapySDRUtil --find="driver=espiq"
```

## Status

Early, but working. Receive and transmit are tested on real hardware on both bands, against a HackRF. Levels are
relative, not calibrated in dBm.

## Before you transmit

You are responsible for what you send. Use a dummy load or a very short distance, keep the level low, and check the
rules in your country.

## Contributing

See [`CONTRIBUTING.md`](CONTRIBUTING.md).

## License

GPL-3.0-or-later, with an [exception](LICENSE-EXCEPTION.md) for Espressif's binary radio libraries.

## Thanks

ESPIQ builds on what these projects found out first. Thank you!

| Project | What we learned from it |
|---|---|
| [ESPARGOS/esp-sdr](https://github.com/ESPARGOS/esp-sdr) | receiving IQ on many ESP32 chips |
| [cyber-murmel/zsdr](https://github.com/cyber-murmel/zsdr) | receive and transmit registers of the ESP32-C5 |
| [whstudio123/esp32-iq-tx](https://github.com/whstudio123/esp32-iq-tx) | transmitting IQ on the ESP32-S3 and S31 |
| [lozaning/ESP32SDR](https://github.com/lozaning/ESP32SDR) | a two-way radio link between two ESP32-S3 boards |
