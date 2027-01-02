//! The transport `usb`: a vendor-specific interface with one bulk endpoint
//! per direction (2.1, 2.2), over `nusb` (pure Rust; no libusb).
//!
//! Many transfers are on their way at any time, so that the port never waits
//! for this program. Without an RX stream at most one request to read is
//! open, and only while the caller has nothing to send, or from time to
//! time: an open one costs the other direction speed, because the bus asks
//! the device again and again. None is cancelled before the port closes:
//! through usbipd-win that can leave the endpoint blocked.

use crate::transport::serial::VID_ESPRESSIF;
use crate::transport::{PortInfo, Progress, Properties, Transport, USB_PREFIX};
use crate::{Error, Result};
use nusb::MaybeFuture;
use nusb::descriptors::TransferType;
use nusb::transfer::{Buffer, Bulk, Direction, In, Out, TransferError};
use std::sync::Arc;
use std::task::{Context, Poll, Wake, Waker};
use std::thread::Thread;
use std::time::{Duration, Instant};

/// Class, subclass and protocol of the interface (2.2). Product ids can
/// change.
const INTERFACE: (u8, u8, u8) = (0xFF, 0x45, 0x01);
/// Bytes of a transfer to the device: the longest frame with its header.
const TRANSFER: usize = 16384;
/// Bytes of a request to read. The device sends frame after frame without an
/// end in between, and ends the transfer when it has nothing left: a long
/// request saves work at high rates and does not wait to be filled at low ones.
const REQUEST: usize = 65536;
/// Room for the byte that ends a transfer.
const END: usize = 1;
const TX_TRANSFERS: usize = 32;
const RX_TRANSFERS: usize = 16;
/// The longest time between two requests to read while the caller sends.
const SELDOM: Duration = Duration::from_millis(20);

fn interface_of(d: &nusb::DeviceInfo) -> Option<u8> {
    d.interfaces()
        .find(|i| (i.class(), i.subclass(), i.protocol()) == INTERFACE)
        .map(nusb::InterfaceInfo::interface_number)
}

/// `usb:<serial>`, or `usb:<bus>-<address>` for a device whose serial number
/// this user may not read.
fn name_of(d: &nusb::DeviceInfo) -> String {
    match d.serial_number().filter(|s| !s.is_empty()) {
        Some(s) => format!("{USB_PREFIX}{s}"),
        None => format!("{USB_PREFIX}{}-{}", d.bus_id(), d.device_address()),
    }
}

/// The ESPIQ devices on the bus with the numbers of their interfaces.
fn devices() -> Result<Vec<(nusb::DeviceInfo, u8)>> {
    Ok(nusb::list_devices()
        .wait()
        .map_err(|e| usb_error("the USB bus", &e))?
        .filter(|d| d.vendor_id() == VID_ESPRESSIF)
        .filter_map(|d| interface_of(&d).map(|i| (d, i)))
        .collect())
}

/// The devices with the interface of ESPIQ, without opening them.
pub fn ports() -> Vec<PortInfo> {
    devices()
        .unwrap_or_default()
        .iter()
        .map(|(d, _)| PortInfo {
            path: name_of(d),
            vendor_id: d.vendor_id(),
            product_id: d.product_id(),
        })
        .collect()
}

fn usb_error(what: &str, e: &nusb::Error) -> Error {
    match e.kind() {
        nusb::ErrorKind::Disconnected => Error::Disconnected(format!("{what}: {e}")),
        nusb::ErrorKind::Busy => Error::Busy(format!("{what}: {e}")),
        nusb::ErrorKind::NotFound => Error::NotFound(format!("{what}: {e}")),
        nusb::ErrorKind::PermissionDenied => Error::Io(format!(
            "{what}: {e} (on Linux a udev rule gives the user access to the USB vendor id 303a)"
        )),
        _ => Error::Io(format!("{what}: {e}")),
    }
}

fn transfer_error(what: &str, e: TransferError) -> Error {
    match e {
        TransferError::Disconnected => Error::Disconnected(format!("{what}: {e}")),
        _ => Error::Io(format!("{what}: {e}")),
    }
}

/// Wakes the thread that waits for a transfer.
struct Unpark(Thread);

impl Wake for Unpark {
    fn wake(self: Arc<Self>) {
        self.0.unpark();
    }
}

/// How many requests to read should be open.
fn requests(receiving: bool, waits: bool, since_heard: Duration) -> usize {
    if receiving {
        RX_TRANSFERS
    } else {
        usize::from(waits || since_heard >= SELDOM)
    }
}

/// An open device on USB bulk.
pub struct UsbPort {
    name: String,
    output: nusb::Endpoint<Bulk, Out>,
    input: nusb::Endpoint<Bulk, In>,
    /// Buffers that are not on their way.
    free_out: Vec<Buffer>,
    free_in: Vec<Buffer>,
    /// Received bytes the caller had no room for, from the position on.
    rest: Option<(Buffer, usize)>,
    receiving: bool,
    heard: Instant,
}

impl core::fmt::Debug for UsbPort {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("UsbPort")
            .field("name", &self.name)
            .finish_non_exhaustive()
    }
}

impl UsbPort {
    /// Opens the device with this name, as [`ports`] gives it.
    ///
    /// # Errors
    /// `NotFound`, `Busy` (another program holds it), `Io`.
    #[allow(
        clippy::large_stack_frames,
        reason = "the futures of nusb are waited on in place; opening runs once per device, on a thread with the default stack"
    )]
    pub fn open(name: &str) -> Result<UsbPort> {
        let (info, number) = devices()?
            .into_iter()
            .find(|(d, _)| name_of(d) == name)
            .ok_or_else(|| Error::NotFound(format!("{name}: no such device")))?;
        let failed = |e: nusb::Error| usb_error(name, &e);
        let device = info.open().wait().map_err(failed)?;
        let interface = device.claim_interface(number).wait().map_err(failed)?;
        let endpoint = |dir: Direction| {
            interface
                .descriptor()
                .into_iter()
                .flat_map(|d| d.endpoints().collect::<Vec<_>>())
                .find(|e| e.transfer_type() == TransferType::Bulk && e.direction() == dir)
                .map(|e| e.address())
                .ok_or_else(|| Error::Device(format!("{name}: a bulk endpoint is missing")))
        };
        let output = interface
            .endpoint::<Bulk, Out>(endpoint(Direction::Out)?)
            .map_err(failed)?;
        let input = interface
            .endpoint::<Bulk, In>(endpoint(Direction::In)?)
            .map_err(failed)?;
        Ok(UsbPort {
            name: name.to_owned(),
            free_out: (0..TX_TRANSFERS)
                .map(|_| output.allocate(TRANSFER + END))
                .collect(),
            free_in: (0..RX_TRANSFERS).map(|_| input.allocate(REQUEST)).collect(),
            output,
            input,
            rest: None,
            receiving: false,
            heard: Instant::now(),
        })
    }

    /// Takes back the buffers that are sent.
    fn reclaim(&mut self, cx: &mut Context<'_>) -> Result<()> {
        while self.output.pending() > 0 {
            let Poll::Ready(c) = self.output.poll_next_complete(cx) else {
                break;
            };
            c.status.map_err(|e| transfer_error(&self.name, e))?;
            self.free_out.push(c.buffer);
        }
        Ok(())
    }

    /// Submits requests to read until `count` are open.
    fn ask(&mut self, count: usize) {
        while self.input.pending() < count {
            let Some(mut b) = self.free_in.pop() else {
                return;
            };
            b.clear();
            b.set_requested_len(REQUEST);
            self.input.submit(b);
        }
    }

    /// Received bytes, as far as some are there; 0: none.
    fn take(&mut self, input: &mut [u8], cx: &mut Context<'_>) -> Result<usize> {
        while self.rest.is_none() && self.input.pending() > 0 {
            let Poll::Ready(c) = self.input.poll_next_complete(cx) else {
                return Ok(0);
            };
            c.status.map_err(|e| transfer_error(&self.name, e))?;
            if c.buffer.is_empty() {
                // The end of a transfer of whole packets.
                self.free_in.push(c.buffer);
                let open = requests(self.receiving, true, Duration::ZERO);
                self.ask(open);
            } else {
                self.heard = Instant::now();
                self.rest = Some((c.buffer, 0));
            }
        }
        let Some((buffer, at)) = self.rest.take() else {
            return Ok(0);
        };
        let left = buffer.get(at..).unwrap_or_default();
        let n = left.len().min(input.len());
        if let (Some(to), Some(from)) = (input.get_mut(..n), left.get(..n)) {
            to.copy_from_slice(from);
        }
        if n < left.len() {
            self.rest = Some((buffer, at + n));
        } else {
            self.free_in.push(buffer);
        }
        Ok(n)
    }
}

impl Transport for UsbPort {
    fn properties(&self) -> Properties {
        Properties {
            max_write: TRANSFER,
            checked: true,
            packet: Some(self.output.max_packet_size()),
        }
    }

    fn receiving(&mut self, on: bool) {
        self.receiving = on;
    }

    fn open_requests(&self) -> usize {
        self.input.pending()
    }

    fn exchange(&mut self, out: &[u8], input: &mut [u8], timeout: Duration) -> Result<Progress> {
        if out.len() > TRANSFER + END {
            return Err(Error::Io(format!(
                "{}: a frame of {} bytes does not fit a transfer",
                self.name,
                out.len()
            )));
        }
        let end = Instant::now() + timeout;
        let waker = Waker::from(Arc::new(Unpark(std::thread::current())));
        let mut cx = Context::from_waker(&waker);
        let mut p = Progress::default();
        let mut woken = false;
        loop {
            self.reclaim(&mut cx)?;
            if !out.is_empty()
                && let Some(mut b) = self.free_out.pop()
            {
                b.clear();
                b.extend_from_slice(out);
                self.output.submit(b);
                p.written = out.len();
            }
            // Not while the caller waits for a free buffer to send: an open
            // request would keep it waiting longer.
            let waits = out.is_empty() && !timeout.is_zero();
            self.ask(requests(self.receiving, waits, self.heard.elapsed()));
            p.read = self.take(input, &mut cx)?;
            let left = end.saturating_duration_since(Instant::now());
            if p != Progress::default() || left.is_zero() || woken {
                return Ok(p);
            }
            // A transfer that ends from here on unparks this thread, and so
            // does a caller with a command, which goes out with the next call.
            std::thread::park_timeout(left);
            woken = true;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn requests_to_read_are_few_unless_samples_are_received() {
        let now = Duration::ZERO;
        assert_eq!(requests(true, false, now), RX_TRANSFERS);
        // A frame was just sent: the next one follows at once.
        assert_eq!(requests(false, false, now), 0);
        assert_eq!(requests(false, false, SELDOM), 1);
        assert_eq!(requests(false, true, now), 1);
    }
}
