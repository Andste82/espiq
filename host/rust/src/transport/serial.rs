//! The transport `serial`: a serial port of the operating system, Linux on
//! `x86_64` and `aarch64` only (the `ioctl` numbers and layouts are theirs).
//! The USB Serial/JTAG controller of a chip (USB vendor id `303a`), where the
//! line rate has no meaning, or a UART behind a USB bridge
//! (`CP210x`, `CH34x`, `CH910x`, FTDI), whose rate is a [`LineRate`](crate::transport::LineRate).
//!
//! This is the one module with `unsafe` code: the calls of Linux that `std`
//! lacks (`ioctl` for the terminal settings, the modem lines and the
//! latency of a bridge, `poll`), declared here. Every call has a `SAFETY`
//! comment; the interface of the module is safe.

use crate::transport::{PortInfo, Progress, Properties, Transport};
use crate::{Error, Result};
use std::time::Duration;

/// The USB vendor id of Espressif: the chip's own USB port, where the line
/// rate has no meaning.
pub const VID_ESPRESSIF: u16 = 0x303a;

/// The USB ids of the ports that [`ports`] offers, in the order of the
/// search: Espressif (any product), `CP210x`, WCH (any product), `FT232R` and
/// `FT232H`. The chips of FTDI come last: they most likely belong to something
/// else.
#[cfg(target_os = "linux")]
const SEARCH: [(u16, Option<u16>); 5] = [
    (VID_ESPRESSIF, None),
    (0x10c4, Some(0xea60)),
    (0x1a86, None),
    (0x0403, Some(0x6001)),
    (0x0403, Some(PID_FT232H)),
];

/// The USB product id of the `FT232H`.
#[cfg(target_os = "linux")]
const PID_FT232H: u16 = 0x6014;

/// Bytes per write on the chip's own USB port.
#[cfg(all(
    target_os = "linux",
    any(target_arch = "x86_64", target_arch = "aarch64")
))]
const USB_WRITE: usize = 16384;

#[cfg(target_os = "linux")]
fn search_rank(vid: u16, pid: u16) -> Option<usize> {
    SEARCH
        .iter()
        .position(|(v, p)| *v == vid && p.is_none_or(|p| p == pid))
}

/// The serial ports with the USB id of Espressif or of a usual bridge
/// (`CP210x` `10c4:ea60`, WCH `1a86`, FTDI `0403:6001` and `6014`), Espressif first,
/// without opening them. Other ports are never probed; they work when named.
/// Empty on other platforms than Linux.
#[cfg(not(target_os = "linux"))]
pub fn ports() -> Vec<PortInfo> {
    Vec::new()
}

/// The serial ports with the USB id of Espressif or of a usual bridge
/// (`CP210x` `10c4:ea60`, WCH `1a86`, FTDI `0403:6001` and `6014`), Espressif first,
/// without opening them. Other ports are never probed; they work when named.
#[cfg(target_os = "linux")]
pub fn ports() -> Vec<PortInfo> {
    let mut found: Vec<(usize, PortInfo)> = Vec::new();
    let Ok(dir) = std::fs::read_dir("/sys/class/tty") else {
        return Vec::new();
    };
    for entry in dir.flatten() {
        let name = entry.file_name().to_string_lossy().into_owned();
        if !(name.starts_with("ttyACM") || name.starts_with("ttyUSB")) {
            continue;
        }
        let Some((vid, pid)) = usb_ids(&name) else {
            continue;
        };
        if let Some(rank) = search_rank(vid, pid) {
            found.push((
                rank,
                PortInfo {
                    path: format!("/dev/{name}"),
                    vendor_id: vid,
                    product_id: pid,
                },
            ));
        }
    }
    found.sort_by(|a, b| a.0.cmp(&b.0).then_with(|| a.1.path.cmp(&b.1.path)));
    found.into_iter().map(|(_, p)| p).collect()
}

#[cfg(target_os = "linux")]
fn read_hex(path: &str) -> Option<u16> {
    let text = std::fs::read_to_string(path).ok()?;
    u16::from_str_radix(text.trim(), 16).ok()
}

/// The USB ids of a tty: one level above the interface of a CDC port, two
/// above the port of a bridge.
#[cfg(target_os = "linux")]
fn usb_ids(tty: &str) -> Option<(u16, u16)> {
    ["..", "../.."].iter().find_map(|up| {
        let base = format!("/sys/class/tty/{tty}/device/{up}");
        Some((
            read_hex(&format!("{base}/idVendor"))?,
            read_hex(&format!("{base}/idProduct"))?,
        ))
    })
}

/// The USB ids of a port given by its path (also a link such as
/// `/dev/serial/by-id/...`); `None` if it is no USB port.
#[cfg(all(
    target_os = "linux",
    any(target_arch = "x86_64", target_arch = "aarch64")
))]
fn usb_ids_of(path: &str) -> Option<(u16, u16)> {
    let real = std::fs::canonicalize(path).ok()?;
    usb_ids(&real.file_name()?.to_string_lossy())
}

pub use os::SerialPort;

#[cfg(all(
    target_os = "linux",
    any(target_arch = "x86_64", target_arch = "aarch64")
))]
/// The rates to raise a UART to, the best first (2.4). A CH340 or CH341 is
/// good for 2 Mbaud, an `FT232H` for 12 Mbaud; a bridge that cannot do a rate
/// says so, or the line check fails.
fn candidates(usb: Option<(u16, u16)>) -> Vec<u32> {
    let skip = match usb {
        Some((0x0403, PID_FT232H)) => 0,
        Some((0x1a86, 0x7523 | 0x5523)) => 5,
        _ => 1,
    };
    let all = [
        FLOW_CONTROL_RATE,
        8_000_000,
        6_000_000,
        4_000_000,
        3_000_000,
        2_000_000,
        921_600,
    ];
    all.get(skip..).unwrap_or_default().to_vec()
}

/// The rate that needs flow control: the memory of the bridge is small.
#[cfg(all(
    target_os = "linux",
    any(target_arch = "x86_64", target_arch = "aarch64")
))]
const FLOW_CONTROL_RATE: u32 = 12_000_000;

#[cfg(all(
    target_os = "linux",
    any(target_arch = "x86_64", target_arch = "aarch64")
))]
mod os {
    use super::{Duration, Error, Progress, Properties, Result, Transport, USB_WRITE};
    use crate::transport::LineRate;
    use core::ffi::{c_int, c_ulong};
    use std::fs::File;
    use std::io::{ErrorKind, Read, Write};
    use std::os::fd::AsRawFd;
    use std::os::unix::fs::OpenOptionsExt;

    const O_NOCTTY: c_int = 0o400;
    const O_NONBLOCK: c_int = 0o4000;

    // ioctl requests of x86_64 and aarch64 (asm-generic).
    const TCGETS2: c_ulong = 0x802C_542A;
    const TCSETS2: c_ulong = 0x402C_542B;
    const TCFLSH: c_ulong = 0x540B;
    const TCIOFLUSH: c_int = 2;
    const TIOCMBIS: c_ulong = 0x5416;
    const TIOCM_DTR: c_int = 0x002;
    const TIOCM_RTS: c_int = 0x004;
    const TIOCMGET: c_ulong = 0x5415;
    const TIOCM_CTS: c_int = 0x020;
    const TIOCGSERIAL: c_ulong = 0x541E;
    const TIOCSSERIAL: c_ulong = 0x541F;
    /// `ASYNC_LOW_LATENCY` in the flags of `struct serial_struct`.
    const LOW_LATENCY: u64 = 1 << 13;
    /// The USB vendor id of FTDI.
    const VID_FTDI: u16 = 0x0403;

    // c_cflag
    const CBAUD: u32 = 0o010_017;
    const BOTHER: u32 = 0o010_000;
    const CSIZE: u32 = 0o60;
    const CS8: u32 = 0o60;
    const CSTOPB: u32 = 0o100;
    const CREAD: u32 = 0o200;
    const PARENB: u32 = 0o400;
    const HUPCL: u32 = 0o2000;
    const CLOCAL: u32 = 0o4000;
    const CIBAUD: u32 = 0o2_003_600_000;
    const CRTSCTS: u32 = 0o20_000_000_000;
    const VTIME: usize = 5;
    const VMIN: usize = 6;

    const POLLIN: i16 = 0x1;
    const POLLOUT: i16 = 0x4;
    const POLLERR: i16 = 0x8;
    const POLLHUP: i16 = 0x10;
    const POLLNVAL: i16 = 0x20;

    /// The UART rate of every device after a reset (2.1).
    const START_RATE: u32 = 921_600;

    /// `struct termios2` of Linux.
    #[repr(C)]
    #[derive(Debug, Clone, Copy, Default)]
    struct Termios2 {
        iflag: u32,
        oflag: u32,
        cflag: u32,
        lflag: u32,
        line: u8,
        cc: [u8; 19],
        ispeed: u32,
        ospeed: u32,
    }

    #[repr(C)]
    struct PollFd {
        fd: c_int,
        events: i16,
        revents: i16,
    }

    unsafe extern "C" {
        fn ioctl(fd: c_int, request: c_ulong, ...) -> c_int;
        fn poll(fds: *mut PollFd, nfds: c_ulong, timeout: c_int) -> c_int;
    }

    fn os_error(what: &str, e: &std::io::Error) -> Error {
        match e.raw_os_error() {
            // EIO, ENXIO, ENODEV: the port went away.
            Some(5 | 6 | 19) => Error::Disconnected(format!("{what}: {e}")),
            Some(16) => Error::Busy(format!("{what}: {e}")),
            _ if e.kind() == ErrorKind::NotFound => Error::NotFound(format!("{what}: {e}")),
            _ => Error::Io(format!("{what}: {e}")),
        }
    }

    /// An open serial port in raw mode, locked against other programs.
    #[derive(Debug)]
    pub struct SerialPort {
        file: File,
        path: String,
        usb: Option<(u16, u16)>,
        /// The rate of a UART.
        rate: u32,
        /// The rate the user fixed.
        fixed: Option<u32>,
    }

    impl SerialPort {
        /// Opens and locks the port at `path`, raw 8N1, `HUPCL` off (closing
        /// does not reset a board). A UART starts at 921 600 baud, with DTR
        /// and RTS equal (the board is not held in reset), and an FTDI
        /// bridge at low latency.
        ///
        /// # Errors
        /// `NotFound`, `Busy` (another program holds it), `Io`.
        pub fn open(path: &str) -> Result<SerialPort> {
            SerialPort::open_at(path, None)
        }

        /// The same with a rate the user fixed for a UART: the line is
        /// raised to it or the device is not opened.
        ///
        /// # Errors
        /// As [`SerialPort::open`].
        pub fn open_at(path: &str, baud: Option<u32>) -> Result<SerialPort> {
            let file = std::fs::OpenOptions::new()
                .read(true)
                .write(true)
                .custom_flags(O_NOCTTY | O_NONBLOCK)
                .open(path)
                .map_err(|e| os_error(path, &e))?;
            file.try_lock().map_err(|e| match e {
                std::fs::TryLockError::WouldBlock => {
                    Error::Busy(format!("{path} is in use by another program"))
                }
                std::fs::TryLockError::Error(e) => os_error(path, &e),
            })?;
            let port = SerialPort {
                file,
                path: path.to_owned(),
                usb: super::usb_ids_of(path),
                rate: START_RATE,
                fixed: baud,
            };
            let mut t = port.termios()?;
            t.iflag = 0;
            t.oflag = 0;
            t.lflag = 0;
            t.cflag &= !(CSIZE | PARENB | CSTOPB | CRTSCTS | HUPCL);
            t.cflag |= CS8 | CREAD | CLOCAL;
            t.cc[VMIN] = 0;
            t.cc[VTIME] = 0;
            if !port.native_usb() {
                t.cflag = (t.cflag & !(CBAUD | CIBAUD)) | BOTHER;
                t.ispeed = START_RATE;
                t.ospeed = START_RATE;
            }
            port.set_termios(&t)?;
            if !port.native_usb() {
                port.uart_lines();
            }
            port.discard();
            Ok(port)
        }

        /// DTR and RTS both on, in one call: the reset circuit of a board
        /// sees them equal. An FTDI bridge passes bytes on at once instead
        /// of collecting them for 16 ms.
        fn uart_lines(&self) {
            let fd = self.file.as_raw_fd();
            let both: c_int = TIOCM_DTR | TIOCM_RTS;
            // SAFETY: TIOCMBIS reads one int from the pointer, which points
            // to a live int.
            unsafe { ioctl(fd, TIOCMBIS, &raw const both) };
            if self.usb.is_none_or(|(v, _)| v != VID_FTDI) {
                return;
            }
            // `struct serial_struct` is 72 bytes on x86_64 and aarch64; its
            // `flags` is the int at byte 16, the low half of word 2.
            let mut s = [0u64; 9];
            // SAFETY: TIOCGSERIAL writes one `struct serial_struct` (72
            // bytes) to the pointer, which points to 72 live, aligned bytes;
            // TIOCSSERIAL reads them back.
            unsafe {
                if ioctl(fd, TIOCGSERIAL, s.as_mut_ptr()) == 0 {
                    s[2] |= LOW_LATENCY;
                    ioctl(fd, TIOCSSERIAL, s.as_ptr());
                }
            }
        }

        /// Hardware flow control, if the bridge is one of FTDI and the
        /// device holds its CTS# active, which only a wired one does: then
        /// the bridge stops the device by RTS# instead of losing bytes.
        fn flow_control(&self) -> bool {
            let mut lines: c_int = 0;
            // SAFETY: TIOCMGET writes one int to the pointer, which points
            // to a live int.
            let r = unsafe { ioctl(self.file.as_raw_fd(), TIOCMGET, &raw mut lines) };
            if self.usb.is_none_or(|(v, _)| v != VID_FTDI) || r != 0 || lines & TIOCM_CTS == 0 {
                return false;
            }
            self.termios().is_ok_and(|mut t| {
                t.cflag |= CRTSCTS;
                self.set_termios(&t).is_ok()
            })
        }

        /// The path the port was opened with.
        pub fn path(&self) -> &str {
            &self.path
        }

        /// The USB vendor and product id, if it is a USB port.
        pub fn usb_id(&self) -> Option<(u16, u16)> {
            self.usb
        }

        /// Whether it is the chip's own USB port (vendor id `303a`).
        pub fn native_usb(&self) -> bool {
            self.usb.is_some_and(|(v, _)| v == super::VID_ESPRESSIF)
        }

        fn termios(&self) -> Result<Termios2> {
            let mut t = Termios2::default();
            // SAFETY: TCGETS2 writes one `struct termios2` to the pointer,
            // which points to a live value of exactly that layout.
            let r = unsafe { ioctl(self.file.as_raw_fd(), TCGETS2, &raw mut t) };
            if r != 0 {
                return Err(os_error(&self.path, &std::io::Error::last_os_error()));
            }
            Ok(t)
        }

        fn set_termios(&self, t: &Termios2) -> Result<()> {
            // SAFETY: TCSETS2 reads one `struct termios2` from the pointer,
            // which points to a live value of exactly that layout.
            let r = unsafe { ioctl(self.file.as_raw_fd(), TCSETS2, &raw const *t) };
            if r != 0 {
                return Err(os_error(&self.path, &std::io::Error::last_os_error()));
            }
            Ok(())
        }

        /// Discards what is in the buffers of the port, both ways.
        fn discard(&self) {
            // SAFETY: TCFLSH takes an integer argument and no pointer.
            unsafe { ioctl(self.file.as_raw_fd(), TCFLSH, TCIOFLUSH) };
        }
    }

    impl Transport for SerialPort {
        fn properties(&self) -> Properties {
            if self.native_usb() {
                return Properties {
                    max_write: USB_WRITE,
                    checked: true,
                    packet: None,
                };
            }
            // At most 20 ms of the line per write: commands do not wait
            // behind samples.
            Properties {
                max_write: (self.rate / 10 / 50).max(64) as usize,
                checked: false,
                packet: None,
            }
        }

        fn line(&mut self) -> Option<&mut dyn LineRate> {
            if self.native_usb() { None } else { Some(self) }
        }

        fn exchange(
            &mut self,
            out: &[u8],
            input: &mut [u8],
            timeout: Duration,
        ) -> Result<Progress> {
            let mut fd = PollFd {
                fd: self.file.as_raw_fd(),
                events: POLLIN | if out.is_empty() { 0 } else { POLLOUT },
                revents: 0,
            };
            let ms = timeout.as_micros().div_ceil(1000).min(i32::MAX as u128) as c_int;
            // SAFETY: the pointer is to one live `struct pollfd`, and nfds is 1.
            let r = unsafe { poll(&raw mut fd, 1, ms) };
            if r < 0 {
                let e = std::io::Error::last_os_error();
                if e.kind() == ErrorKind::Interrupted {
                    return Ok(Progress::default());
                }
                return Err(os_error(&self.path, &e));
            }
            let mut p = Progress::default();
            if fd.revents & POLLNVAL != 0 {
                return Err(Error::Io(format!("{}: not open", self.path)));
            }
            let gone = fd.revents & (POLLHUP | POLLERR) != 0;
            if fd.revents & POLLOUT != 0 && !gone {
                let n = out.len().min(self.properties().max_write);
                match self.file.write(out.get(..n).unwrap_or_default()) {
                    Ok(w) => p.written = w,
                    Err(e)
                        if matches!(e.kind(), ErrorKind::WouldBlock | ErrorKind::Interrupted) => {}
                    Err(e) => return Err(os_error(&self.path, &e)),
                }
            }
            if fd.revents & POLLIN != 0 || gone {
                match self.file.read(input) {
                    Ok(0) => {
                        return Err(Error::Disconnected(format!("{} hung up", self.path)));
                    }
                    Ok(n) => p.read = n,
                    Err(e)
                        if !gone
                            && matches!(
                                e.kind(),
                                ErrorKind::WouldBlock | ErrorKind::Interrupted
                            ) => {}
                    Err(e) if gone && e.kind() == ErrorKind::WouldBlock => {
                        return Err(Error::Disconnected(format!("{} hung up", self.path)));
                    }
                    Err(e) => return Err(os_error(&self.path, &e)),
                }
            }
            Ok(p)
        }
    }

    impl LineRate for SerialPort {
        fn rate(&self) -> u32 {
            self.rate
        }

        fn set_rate(&mut self, baud: u32) -> Result<()> {
            let before = self.termios()?;
            let mut t = before;
            t.cflag = (t.cflag & !(CBAUD | CIBAUD)) | BOTHER;
            t.ispeed = baud;
            t.ospeed = baud;
            let unsupported =
                || Error::Unsupported(format!("{}: {baud} baud is not possible", self.path));
            if let Err(e) = self.set_termios(&t) {
                return Err(match e {
                    Error::Io(_) => unsupported(),
                    e => e,
                });
            }
            // A driver that cannot do the rate takes the nearest one and
            // reports it (a CP2102 does 921 600 baud at most).
            let real = self.termios()?.ospeed;
            if real.abs_diff(baud) > baud / 50 {
                drop(self.set_termios(&before));
                return Err(unsupported());
            }
            self.rate = baud;
            Ok(())
        }

        fn candidates(&self) -> Vec<u32> {
            super::candidates(self.usb)
        }

        fn tune(&mut self) -> Vec<u32> {
            let wired = self.flow_control();
            let mut rates = self.candidates();
            rates.retain(|r| wired || *r != super::FLOW_CONTROL_RATE);
            rates
        }

        fn fixed(&self) -> Option<u32> {
            self.fixed
        }

        fn flush(&mut self) {
            self.discard();
        }
    }

    #[cfg(test)]
    #[allow(clippy::unwrap_used, clippy::indexing_slicing)]
    mod tests {
        use super::*;

        const TIOCGPTN: c_ulong = 0x8004_5430;
        const TIOCSPTLCK: c_ulong = 0x4004_5431;

        /// A pseudo-terminal: the master side and the path of the slave.
        fn pty() -> Option<(File, String)> {
            let master = std::fs::OpenOptions::new()
                .read(true)
                .write(true)
                .custom_flags(O_NOCTTY | O_NONBLOCK)
                .open("/dev/ptmx")
                .ok()?;
            let unlock: c_int = 0;
            let mut n: u32 = 0;
            // SAFETY: TIOCSPTLCK reads one int, TIOCGPTN writes one unsigned
            // int; both pointers are to live values of these types.
            let ok = unsafe {
                ioctl(master.as_raw_fd(), TIOCSPTLCK, &raw const unlock) == 0
                    && ioctl(master.as_raw_fd(), TIOCGPTN, &raw mut n) == 0
            };
            ok.then(|| (master, format!("/dev/pts/{n}")))
        }

        fn exchange_until(port: &mut SerialPort, out: &[u8], want: usize) -> (usize, Vec<u8>) {
            let mut written = 0;
            let mut got = Vec::new();
            let mut buf = [0u8; 256];
            for _ in 0..200 {
                if written >= out.len() && got.len() >= want {
                    break;
                }
                let p = port
                    .exchange(&out[written..], &mut buf, Duration::from_millis(10))
                    .unwrap();
                written += p.written;
                got.extend_from_slice(&buf[..p.read]);
            }
            (written, got)
        }

        #[test]
        fn the_rates_to_try_depend_on_the_bridge() {
            let first = |usb| crate::transport::serial::candidates(usb)[0];
            assert_eq!(first(Some((0x0403, 0x6014))), 12_000_000); // FT232H
            assert_eq!(first(Some((0x0403, 0x6001))), 8_000_000); // FT232R
            assert_eq!(first(Some((0x1a86, 0x7523))), 2_000_000); // CH340
            assert_eq!(first(None), 8_000_000);
        }

        #[test]
        fn a_pseudo_terminal_is_raw_locked_and_carries_bytes_both_ways() {
            let Some((mut master, slave)) = pty() else {
                return;
            };
            let mut port = SerialPort::open(&slave).unwrap();
            assert!(!port.native_usb());
            // A second open is refused while the first holds the lock.
            assert!(matches!(SerialPort::open(&slave), Err(Error::Busy(_))));
            // Every byte value goes through unchanged, both ways.
            let all: Vec<u8> = (0..=255u8).collect();
            master.write_all(&all).unwrap();
            let (_, got) = exchange_until(&mut port, &[], all.len());
            assert_eq!(got, all);
            let (written, _) = exchange_until(&mut port, &all, 0);
            assert_eq!(written, all.len());
            let mut back = Vec::new();
            let mut buf = [0u8; 512];
            for _ in 0..200 {
                match master.read(&mut buf) {
                    Ok(n) => back.extend_from_slice(&buf[..n]),
                    Err(_) => std::thread::sleep(Duration::from_millis(1)),
                }
                if back.len() >= all.len() {
                    break;
                }
            }
            assert_eq!(back, all);
            let t = port.termios().unwrap();
            assert_eq!(t.cflag & HUPCL, 0);
            assert_eq!(t.lflag, 0);
            // A pseudo-terminal is a line with a rate; a write carries at
            // most 20 ms of it.
            let line = port.line().unwrap();
            assert_eq!(line.rate(), START_RATE);
            line.set_rate(3_000_000).unwrap();
            assert_eq!(line.rate(), 3_000_000);
            assert_eq!(
                line.candidates(),
                [
                    8_000_000, 6_000_000, 4_000_000, 3_000_000, 2_000_000, 921_600
                ]
            );
            assert_eq!(line.tune(), line.candidates());
            assert_eq!(port.properties().max_write, 6000);
            // Nothing to send and nothing received: the timeout ends it.
            let p = port
                .exchange(&[], &mut buf, Duration::from_millis(5))
                .unwrap();
            assert_eq!(p, Progress::default());
            // The other side closes: the port is gone.
            drop(master);
            assert!(matches!(
                port.exchange(&[], &mut buf, Duration::from_millis(50)),
                Err(Error::Disconnected(_))
            ));
        }
    }
}

#[cfg(not(all(
    target_os = "linux",
    any(target_arch = "x86_64", target_arch = "aarch64")
)))]
mod os {
    use super::{Duration, Error, Progress, Properties, Result, Transport};

    /// A serial port; on this platform it cannot be opened.
    #[derive(Debug)]
    pub struct SerialPort {
        path: String,
    }

    impl SerialPort {
        /// Serial ports are supported on Linux on `x86_64` and `aarch64` only.
        ///
        /// # Errors
        /// Always `Unsupported`.
        pub fn open_at(path: &str, _baud: Option<u32>) -> Result<SerialPort> {
            SerialPort::open(path)
        }

        /// Serial ports are supported on Linux on `x86_64` and `aarch64` only.
        ///
        /// # Errors
        /// Always `Unsupported`.
        pub fn open(path: &str) -> Result<SerialPort> {
            Err(Error::Unsupported(format!(
                "{path}: serial ports are supported on Linux on x86_64 and aarch64 only"
            )))
        }

        /// The path the port was opened with.
        pub fn path(&self) -> &str {
            &self.path
        }

        /// The USB vendor and product id, if it is a USB port.
        pub fn usb_id(&self) -> Option<(u16, u16)> {
            None
        }

        /// Whether it is the chip's own USB port.
        pub fn native_usb(&self) -> bool {
            false
        }
    }

    impl Transport for SerialPort {
        fn properties(&self) -> Properties {
            Properties {
                max_write: 1,
                checked: false,
                packet: None,
            }
        }

        fn exchange(&mut self, _: &[u8], _: &mut [u8], _: Duration) -> Result<Progress> {
            Err(Error::Unsupported(
                "serial ports are supported on Linux on x86_64 and aarch64 only".to_owned(),
            ))
        }
    }
}
