# espiq

A Rust driver for [ESPIQ](https://github.com/Andste82/espiq): ESP32 boards that receive and transmit IQ samples. It
does everything the protocol offers and needs no other library.

```rust,no_run
use espiq::{Device, Direction};

# fn main() -> espiq::Result<()> {
let mut device = Device::find()?;
for profile in &device.capabilities(Direction::Rx).profiles {
    println!("{}: {}", profile.id, profile.rate);
}
device.set_frequency(Direction::Rx, 2_441_000_000)?;

let mut rx = device.start_rx()?;
let mut buffer = vec![0; 1 << 16];
while let Some(block) = rx.read(&mut buffer)? {
    println!("{} bytes from sample {}", block.bytes, block.index);
    # break;
}
# Ok(())
# }
```

| To do this | use |
|---|---|
| list the ports, open a device | `ports`, `Device::find`, `Device::open` |
| see what the device can do | `Device::capabilities`: bands, profiles, gain, full scale |
| change one or several settings | `Device::set_frequency`, `set_profile`, `set_gain`, `set_correction`, `set` |
| receive or transmit without an end | `Device::start_rx`, `Device::start_tx` with a continuous profile |
| receive a short time at a rate above that of the link | `Device::snapshot` with a snapshot profile |
| see the levels over a wide span | `Sweep`: tunes step by step and leaves out the noise around each centre |
| repeat a signal at a rate above that of the link | `Device::start_loop` with a loop profile |
| convert the packed 10-bit format | `ci10_to_ci16`, `ci16_to_ci10` |

A device runs one stream at a time. Dropping a stream stops it, and the transmitter is off.

## Ports

- USB bulk (High-Speed): `usb:` and the serial number. It needs the feature `usb`, which is on by default.
- Serial ports, that is USB-Serial/JTAG and UART bridges: the path of the port. Linux on x86-64 and ARM64 only.
- Anything else: implement `transport::Transport` and use `Device::with_transport`.

On a UART the driver looks for the highest rate that the bridge, the line and the device can do.

## Tests

`cargo test` needs no device. With one, and an antenna or a dummy load, since it transmits at the lowest level:

```sh
ESPIQ_PORT=/dev/ttyUSB0 cargo test --release --features hw-tests --test hardware -- --nocapture
```

## License

MIT or Apache-2.0, at your choice, unlike the rest of the repository. Parts are ported from `libespiq` by its author,
who releases them here under these terms. The test vectors are CC0.
