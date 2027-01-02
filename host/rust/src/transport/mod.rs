//! How bytes reach the device. A transport moves bytes and knows nothing of
//! frames; nothing above it learns which interface it uses. What belongs to
//! one interface (raw mode, reset lines, bridge chips) stays in its module.

use crate::Result;
use std::time::Duration;

#[allow(unsafe_code)]
pub mod serial;
#[cfg(feature = "usb")]
pub mod usb;

/// The names of devices on USB bulk begin with this.
pub(crate) const USB_PREFIX: &str = "usb:";

/// A port that may have an ESPIQ device.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PortInfo {
    /// What [`Device::open`](crate::Device::open) takes: the path of a device
    /// file, for example `/dev/ttyACM0`, or `usb:` and the serial number of
    /// a device on USB bulk.
    pub path: String,
    /// USB vendor id.
    pub vendor_id: u16,
    /// USB product id.
    pub product_id: u16,
}

/// The ports that may have an ESPIQ device, without opening them, in the
/// order of the search: USB bulk (feature `usb`), then the serial ports of
/// [`serial::ports`]. A device with two ports appears twice.
pub fn ports() -> Vec<PortInfo> {
    #[cfg(feature = "usb")]
    let mut all = usb::ports();
    #[cfg(not(feature = "usb"))]
    let mut all = Vec::new();
    all.extend(serial::ports());
    all
}

/// What a transport can take.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Properties {
    /// Bytes per write.
    pub max_write: usize,
    /// The interface checks its bytes itself (USB): samples to the device
    /// go without a CRC-32 (3.2).
    pub checked: bool,
    /// USB bulk, with the bytes of a packet: every write is one frame, a
    /// transfer of its own that ends with a packet that is not full, or has
    /// the full length (2.1). [`Transport::exchange`] takes all of it or
    /// nothing. `None`: a stream of bytes.
    pub packet: Option<usize>,
}

/// What one [`Transport::exchange`] did.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Progress {
    /// Bytes of `out` that were sent.
    pub written: usize,
    /// Bytes received into `input`.
    pub read: usize,
}

/// A connection to one device.
pub trait Transport: Send {
    /// What the transport can take now.
    fn properties(&self) -> Properties;

    /// Sends from `out` and receives into `input`. Returns as soon as either
    /// makes progress, or after `timeout`. May return earlier without
    /// progress; a transport that waits for long should, when the thread is
    /// unparked: then a command is due.
    ///
    /// # Errors
    /// `Disconnected` when the device went away, `Io` for other failures.
    fn exchange(&mut self, out: &[u8], input: &mut [u8], timeout: Duration) -> Result<Progress>;

    /// Samples come from the device now, or no more: how many requests to
    /// read an interface keeps open.
    fn receiving(&mut self, on: bool) {
        let _ = on;
    }

    /// The requests to read that are open. On USB they slow down the other
    /// direction, and every answer of the device uses one up.
    fn open_requests(&self) -> usize {
        0
    }

    /// The line rate, where the interface has one.
    fn line(&mut self) -> Option<&mut dyn LineRate> {
        None
    }
}

/// The rate of a line that has one (a UART), as host and device agree on it
/// (2.4).
pub trait LineRate {
    /// The rate now, in baud.
    fn rate(&self) -> u32;

    /// Sets the rate of the host's side. `Unsupported` if the port or its
    /// bridge cannot do it; then the rate is unchanged.
    ///
    /// # Errors
    /// `Unsupported`, or the error of the port.
    fn set_rate(&mut self, baud: u32) -> Result<()>;

    /// The rates a host raises a line with this bridge to, the best first;
    /// also with a fixed rate, since an earlier host may have left the
    /// device at one of them.
    fn candidates(&self) -> Vec<u32>;

    /// Called once the device has answered: sets up what needs a running
    /// device (flow control, where it is wired) and returns those of the
    /// candidates to raise the line to now.
    fn tune(&mut self) -> Vec<u32> {
        self.candidates()
    }

    /// The rate the user fixed, if any: then the only rate to raise to.
    fn fixed(&self) -> Option<u32>;

    /// Discards the bytes in the buffers of the port.
    fn flush(&mut self);
}
