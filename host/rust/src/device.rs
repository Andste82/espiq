//! [`Device`]: one open device.

use crate::caps::{Capabilities, Change, Info, Profile, Settings, take_settings};
use crate::connection::{COMMAND_TIMEOUT, Connection, LogLine, longest_payload};
use crate::rx::{RxRun, RxStream};
use crate::transport::serial::SerialPort;
use crate::transport::{self, Transport, USB_PREFIX};
use crate::tx::{TxRun, TxStream};
use crate::tx_loop::{LoopRun, TxLoop};
use crate::wire::{self, Start, key, op, put_item, state};
use crate::{Direction, Error, Format, Rate, Result};
use std::hash::{BuildHasher, Hasher};
use std::sync::Arc;
use std::time::{Duration, Instant};

/// `PING`s that use up the requests to read of an RX stream, at most.
const DRAIN_PINGS: usize = 128;
/// A line can lose a frame: then a snapshot is taken, or a loop loaded, again.
const TRIES: usize = 5;
/// A snapshot or a loop that makes no progress has failed.
const STALLED: Duration = Duration::from_secs(3);

/// What the device says about itself, for display.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DeviceInfo {
    /// The version of the protocol, major and minor.
    pub protocol: (u8, u8),
    /// `esp_chip_model_t` of ESP-IDF and the revision (major × 100 + minor).
    pub chip: Option<(u16, u16)>,
    /// The version of the firmware.
    pub firmware: String,
    /// Unique for every device.
    pub serial: String,
    /// The port, as it was opened.
    pub port: String,
    /// The rate of a UART, in baud; `None` on USB.
    pub line_rate: Option<u32>,
}

impl DeviceInfo {
    /// The name of the chip, if the driver knows it.
    pub fn chip_name(&self) -> Option<&'static str> {
        Some(match self.chip?.0 {
            1 => "ESP32",
            2 => "ESP32-S2",
            5 => "ESP32-C3",
            9 => "ESP32-S3",
            12 => "ESP32-C2",
            13 => "ESP32-C6",
            16 => "ESP32-H2",
            18 => "ESP32-P4",
            20 => "ESP32-C61",
            23 => "ESP32-C5",
            32 => "ESP32-S31",
            _ => return None,
        })
    }
}

/// Samples taken at once with a snapshot profile.
#[derive(Debug, Clone, PartialEq)]
pub struct Snapshot {
    /// The samples.
    pub data: Vec<u8>,
    /// Their format.
    pub format: Format,
    /// Their rate.
    pub rate: Rate,
    /// The centre frequency in Hz.
    pub frequency: u64,
}

fn random() -> u64 {
    let mut h = std::collections::hash_map::RandomState::new().build_hasher();
    h.write_u64(
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map_or(0, |d| d.as_nanos() as u64),
    );
    h.finish()
}

/// Ends the stream of `generation`: `STOP`, then the I/O thread gives the
/// transport back.
pub(crate) fn end_stream(conn: &Arc<Connection>, generation: u64) {
    {
        let mut st = conn.state();
        if st.generation != generation || !st.has_stream() {
            return;
        }
        if let Some(tx) = &mut st.tx {
            tx.closed = true;
        }
    }
    if let Err(Error::Timeout(e)) = conn.ok(op::STOP, &[], "STOP") {
        conn.state().fail(Error::Disconnected(e));
    }
    conn.join();
    let mut st = conn.state();
    if st.generation == generation {
        st.clear();
    }
    drop(st);
    conn.cond.notify_all();
}

/// One ESPIQ device. One stream runs at a time, RX or TX.
///
/// Rates, bandwidths, formats, gains and frequency ranges come from what the
/// device offers ([`Device::capabilities`]).
pub struct Device {
    conn: Arc<Connection>,
    streams: [Capabilities; 2],
    max_payload: usize,
    info: DeviceInfo,
    settings: [Settings; 2],
    correction: i32,
}

impl core::fmt::Debug for Device {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("Device")
            .field("info", &self.info)
            .field("settings", &self.settings)
            .finish_non_exhaustive()
    }
}

impl Device {
    /// Opens the first device on the ports of [`ports`](crate::ports).
    ///
    /// # Errors
    /// `NotFound` if no device answers, `Busy` if the only ones are in use.
    pub fn find() -> Result<Device> {
        let mut busy = None;
        for port in transport::ports() {
            match Device::open(&port.path) {
                Ok(d) => return Ok(d),
                Err(e @ Error::Busy(_)) => busy = Some(e),
                Err(_) => {}
            }
        }
        Err(busy.unwrap_or_else(|| Error::NotFound("no ESPIQ device answered".to_owned())))
    }

    /// Opens the device at a port: `usb:` and the serial number of a device
    /// on USB bulk, or the path of a serial port (Linux), also of one that
    /// [`ports`](crate::ports) does not name.
    ///
    /// # Errors
    /// `Unsupported` for a serial port on other platforms and for USB bulk
    /// without the feature `usb`; the errors of the port and of
    /// [`Device::with_transport`].
    pub fn open(path: &str) -> Result<Device> {
        Device::open_at(path, None)
    }

    /// The same with a line rate the user fixed for a UART (ignored on USB).
    ///
    /// # Errors
    /// As [`Device::open`]; `InvalidArgument` if the line, the port or the
    /// device cannot do the rate.
    pub fn open_at(path: &str, baud: Option<u32>) -> Result<Device> {
        if path.starts_with(USB_PREFIX) {
            return Device::with_transport(open_usb(path)?, path);
        }
        let port = SerialPort::open_at(path, baud)?;
        Device::with_transport(Box::new(port), path)
    }

    /// Connects to the device behind `transport` (2.3). On a line with a rate
    /// (a UART), first the device is found and the rate raised (2.4). Then
    /// every setting gets its start value: the first continuous profile in
    /// its format with the most bits, the middle of the first band, manual
    /// gain at its default, no frequency correction. `port` names the device
    /// for display.
    ///
    /// # Errors
    /// `Timeout` if the device does not answer, `Unsupported` for another
    /// major version of the protocol, the errors of the transport.
    pub fn with_transport(transport: Box<dyn Transport>, port: &str) -> Result<Device> {
        let r = random();
        let conn = Arc::new(Connection::new(transport, r as u16, (r >> 32) as u32));
        conn.link(r)?;
        let info = handshake(&conn, port, r)?;
        let max_payload = usize::from(info.max_payload);
        conn.with_io(|io| io.max_payload = max_payload)?;
        let mut d = Device {
            max_payload,
            info: DeviceInfo {
                protocol: (info.major, info.minor),
                chip: info.chip,
                firmware: info.firmware,
                serial: info.serial,
                port: port.to_owned(),
                line_rate: conn.line_rate(),
            },
            conn,
            streams: info.streams,
            settings: [Settings::default(); 2],
            correction: 0,
        };
        let items = d.start_values();
        d.send(&items)?;
        Ok(d)
    }

    fn start_values(&self) -> Vec<u8> {
        let mut items = Vec::new();
        put_item(
            &mut items,
            key::FREQ_CORR,
            wire::SCOPE_DEVICE,
            &0i32.to_le_bytes(),
        );
        for dir in [Direction::Rx, Direction::Tx] {
            let c = self.capabilities(dir);
            let first = c.profiles.iter().find(|p| p.is_continuous());
            let Some(p) = first.or(c.profiles.first()) else {
                continue;
            };
            Change {
                frequency: c.bands.first().map(|(lo, hi)| lo + (hi - lo) / 2),
                profile: Some(p.id),
                format: p.formats().next(),
                gain: c.gain.map(|g| g.default),
                agc: c.gain.map(|_| false),
            }
            .items(dir, &mut items);
        }
        items
    }

    /// One `SET`; takes the settings of the answer.
    fn send(&mut self, items: &[u8]) -> Result<()> {
        let reply = self.conn.ok(op::SET, items, "SET")?;
        take_settings(&reply, &mut self.settings, &mut self.correction);
        Ok(())
    }

    /// Sends the settings of a direction again: a device that has restarted
    /// lost them.
    fn restore(&mut self, dir: Direction) -> Result<()> {
        let now = self.settings(dir);
        let gain = self.capabilities(dir).gain;
        let mut items = Vec::new();
        Change {
            frequency: Some(now.frequency),
            profile: Some(now.profile),
            format: Some(now.format),
            gain: gain.filter(|_| !now.agc).map(|_| now.gain),
            agc: gain.map(|_| now.agc),
        }
        .items(dir, &mut items);
        let ppb = self.correction.to_le_bytes();
        put_item(&mut items, key::FREQ_CORR, wire::SCOPE_DEVICE, &ppb);
        self.send(&items)
    }

    /// What the device says about itself.
    pub fn info(&self) -> &DeviceInfo {
        &self.info
    }

    /// What a direction can do. Without profiles the device does not have it.
    pub fn capabilities(&self, dir: Direction) -> &Capabilities {
        let [rx, tx] = &self.streams;
        match dir {
            Direction::Rx => rx,
            Direction::Tx => tx,
        }
    }

    /// The settings of a direction, as the device has them.
    pub fn settings(&self, dir: Direction) -> Settings {
        let [rx, tx] = self.settings;
        match dir {
            Direction::Rx => rx,
            Direction::Tx => tx,
        }
    }

    /// The profile in use.
    ///
    /// # Errors
    /// `Unsupported` if the device does not have the direction.
    pub fn profile(&self, dir: Direction) -> Result<Profile> {
        let id = self.settings(dir).profile;
        let c = self.capabilities(dir);
        c.profile(id)
            .copied()
            .ok_or_else(|| Error::Unsupported(format!("the device has no {dir} profile {id}")))
    }

    /// Changes settings, all of them or none, and returns what the device
    /// made of them: it rounds to what it can do. During the own stream only
    /// the frequency of RX, the gain and the AGC can change, those of the
    /// other direction always.
    ///
    /// # Errors
    /// `InvalidArgument` for a value the device cannot do, `InvalidState` for
    /// one that cannot change now.
    pub fn set(&mut self, dir: Direction, change: &Change) -> Result<Settings> {
        if change.gain.is_some_and(|g| !g.is_finite()) {
            return Err(Error::InvalidArgument("the gain is no number".to_owned()));
        }
        let mut items = Vec::new();
        change.items(dir, &mut items);
        self.send(&items)?;
        Ok(self.settings(dir))
    }

    /// Sets the centre frequency in Hz; returns the one in effect.
    ///
    /// # Errors
    /// As [`Device::set`].
    pub fn set_frequency(&mut self, dir: Direction, hz: u64) -> Result<u64> {
        let change = Change {
            frequency: Some(hz),
            ..Change::default()
        };
        Ok(self.set(dir, &change)?.frequency)
    }

    /// Selects a profile, and a format of it (`None`: the one with the most
    /// bits).
    ///
    /// # Errors
    /// As [`Device::set`].
    pub fn set_profile(&mut self, dir: Direction, id: u16, format: Option<Format>) -> Result<()> {
        let p = self.capabilities(dir).profile(id).copied();
        let change = Change {
            profile: Some(id),
            format: format.or(p.and_then(|p| p.formats().next())),
            ..Change::default()
        };
        self.set(dir, &change).map(drop)
    }

    /// Sets the gain in dB; returns the one in effect.
    ///
    /// # Errors
    /// As [`Device::set`].
    pub fn set_gain(&mut self, dir: Direction, db: f64) -> Result<f64> {
        let change = Change {
            gain: Some(db),
            ..Change::default()
        };
        Ok(self.set(dir, &change)?.gain)
    }

    /// Corrects the error of the crystal: every tuning is multiplied by
    /// `1 + ppb / 10^9`. Returns the correction in effect.
    ///
    /// # Errors
    /// As [`Device::set`].
    pub fn set_correction(&mut self, ppb: i32) -> Result<i32> {
        let mut items = Vec::new();
        let scope = wire::SCOPE_DEVICE;
        put_item(&mut items, key::FREQ_CORR, scope, &ppb.to_le_bytes());
        self.send(&items)?;
        Ok(self.correction)
    }

    /// The correction in effect, in ppb.
    pub fn correction(&self) -> i32 {
        self.correction
    }

    /// The direction whose stream runs.
    pub fn running(&self) -> Option<Direction> {
        let st = self.conn.state();
        if st.rx.as_ref().is_some_and(RxRun::reporting) {
            Some(Direction::Rx)
        } else if st.tx.as_ref().is_some_and(|t| t.error.is_none())
            || st.tx_loop.as_ref().is_some_and(LoopRun::reporting)
        {
            Some(Direction::Tx)
        } else {
            None
        }
    }

    /// The profile of a new stream, and whether it is a continuous one.
    fn mode(&self, dir: Direction, continuous: bool) -> Result<(Profile, Format)> {
        let p = self.profile(dir)?;
        if p.is_continuous() != continuous {
            return Err(Error::InvalidArgument(format!(
                "{dir} profile {} is {}for continuous streams",
                p.id,
                if continuous { "not " } else { "" }
            )));
        }
        Ok((p, self.settings(dir).format))
    }

    fn prepare(&mut self) -> Result<u32> {
        if let Some(r) = self.running() {
            return Err(Error::InvalidState(format!(
                "{r} runs; an ESPIQ device has one stream at a time"
            )));
        }
        // A stream that the device ended (or that failed) is cleaned up.
        let generation = self.conn.state().generation;
        end_stream(&self.conn, generation);
        Ok(self.conn.state().next_tag())
    }

    /// `START` of a reception; returns the generation.
    fn begin_rx(&mut self, p: &Profile, format: Format, count: u64) -> Result<u64> {
        let tag = self.prepare()?;
        let longest = self.conn.with_io(|io| {
            io.receiver.set_group_bytes(format.group_bytes());
            longest_payload(&io.transport.properties())
        })?;
        let generation = {
            let mut st = self.conn.state();
            st.begin();
            st.rx = Some(RxRun::new(tag, p.rate, format, longest, count));
            st.generation
        };
        let start = Start {
            tag,
            count,
            ..Start::default()
        };
        if let Err(e) = self.conn.ok(op::START, &start.args(), "START") {
            self.conn.state().clear();
            return Err(e);
        }
        Ok(generation)
    }

    /// Starts to receive with a continuous profile.
    ///
    /// # Errors
    /// `InvalidState` if a stream runs, `InvalidArgument` for a profile of
    /// snapshots, the error of the device.
    pub fn start_rx(&mut self) -> Result<RxStream> {
        let (p, format) = self.mode(Direction::Rx, true)?;
        let generation = self.begin_rx(&p, format, 0)?;
        if let Err(e) = self.conn.spawn(&format!("espiq-rx-{}", self.info.serial)) {
            self.conn.state().clear();
            return Err(e);
        }
        Ok(RxStream {
            conn: Arc::clone(&self.conn),
            generation,
            format,
            rate: p.rate,
        })
    }

    /// Takes `samples` samples at once with a snapshot profile and waits for
    /// them. If the line loses some, or the device restarts, it takes new
    /// ones, a few times.
    ///
    /// # Errors
    /// `InvalidState` if a stream runs, `InvalidArgument` for a continuous
    /// profile or a number the profile cannot take, `Io` if the line always
    /// loses samples, the error of the device.
    pub fn snapshot(&mut self, samples: u32) -> Result<Snapshot> {
        let (p, format) = self.mode(Direction::Rx, false)?;
        self.check_length(&p, format, samples)?;
        let count = u64::from(samples);
        for again in 0..TRIES {
            if again > 0 {
                self.restore(Direction::Rx)?;
            }
            let frequency = self.settings(Direction::Rx).frequency;
            let generation = self.begin_rx(&p, format, count)?;
            let started = Instant::now();
            let ended = self.conn.pump_while(|st| {
                st.rx.as_ref().is_some_and(RxRun::reporting) && started.elapsed() < STALLED
            });
            let data = {
                let mut st = self.conn.state();
                let fault = st
                    .rx
                    .as_ref()
                    .is_some_and(|r| r.index.end == Some(state::FAULT));
                if fault {
                    st.clear();
                    return Err(Error::Device("the receiver failed".to_owned()));
                }
                // Another frequency: the device restarted before `START`.
                let own = |r: &&mut RxRun| r.index.freq == Some(frequency);
                let data = st.rx.as_mut().filter(own).and_then(|r| r.whole(count));
                if data.is_some() {
                    st.clear();
                }
                data
            };
            if let Some(data) = data {
                return Ok(Snapshot {
                    data,
                    format,
                    rate: p.rate,
                    frequency,
                });
            }
            ended?;
            end_stream(&self.conn, generation);
        }
        Err(Error::Io(format!(
            "no complete snapshot in {TRIES} tries: the line loses too much, or the device restarts"
        )))
    }

    fn check_length(&self, p: &Profile, format: Format, samples: u32) -> Result<()> {
        let most = p.max_samples.unwrap_or(0);
        if samples == 0
            || samples > most
            || !(samples as usize).is_multiple_of(format.group_samples())
        {
            return Err(Error::InvalidArgument(format!(
                "profile {} takes 1 to {most} samples, in CI10 an even number, not {samples}",
                p.id
            )));
        }
        Ok(())
    }

    /// What a transmission needs to know of the transport: the longest
    /// payload, whether it checks its bytes itself, whether it is USB bulk.
    fn tx_link(&mut self) -> Result<(usize, bool, bool)> {
        let properties = self.conn.with_io(|io| io.transport.properties())?;
        let bulk = properties.packet.is_some();
        let mut max_payload = self.max_payload;
        if bulk {
            max_payload = max_payload.min(properties.max_write.saturating_sub(wire::HDR));
        }
        // An RX stream has left many requests to read; every answer uses one
        // up.
        for _ in 0..DRAIN_PINGS {
            if self.conn.with_io(|io| io.transport.open_requests())? <= 1 {
                break;
            }
            self.conn.ok(op::PING, &[], "PING")?;
        }
        Ok((max_payload, properties.checked, bulk))
    }

    /// Starts a TX stream with a continuous profile. The transmitter switches
    /// on with the first samples written, not before.
    ///
    /// # Errors
    /// `InvalidState` if a stream runs, `InvalidArgument` for a profile of
    /// loops, `Unsupported` if the device cannot transmit.
    pub fn start_tx(&mut self) -> Result<TxStream> {
        let (p, format) = self.mode(Direction::Tx, true)?;
        self.prepare()?;
        let (longest, checked, bulk) = self.tx_link()?;
        let generation = {
            let mut st = self.conn.state();
            st.begin();
            st.tx = Some(TxRun::new(p.rate, format, longest, checked, bulk));
            st.generation
        };
        if let Err(e) = self.conn.spawn(&format!("espiq-tx-{}", self.info.serial)) {
            self.conn.state().clear();
            return Err(e);
        }
        Ok(TxStream {
            conn: Arc::clone(&self.conn),
            generation,
            format,
            rate: p.rate,
        })
    }

    /// Loads samples into the device and repeats them without a gap, `repeat`
    /// times or with 0 until the loop is dropped. Returns when the output has
    /// begun.
    ///
    /// # Errors
    /// `InvalidState` if a stream runs, `InvalidArgument` for a continuous
    /// profile, for a number of samples the profile cannot take or that is no
    /// multiple of 4, `Io` if the line always loses samples, the error of the
    /// device.
    pub fn start_loop(&mut self, samples: &[u8], repeat: u32) -> Result<TxLoop> {
        let (p, format) = self.mode(Direction::Tx, false)?;
        let count = format.samples_in(samples.len());
        let whole = format.bytes_for(count) == samples.len() && count.is_multiple_of(4);
        self.check_length(&p, format, u32::try_from(count).unwrap_or(u32::MAX))?;
        if !whole {
            return Err(Error::InvalidArgument(
                "the length of a loop is a multiple of 4 samples".to_owned(),
            ));
        }
        for again in 0..TRIES {
            if again > 0 {
                self.restore(Direction::Tx)?;
            }
            let tag = self.prepare()?;
            let (longest, checked, _) = self.tx_link()?;
            let generation = {
                let mut st = self.conn.state();
                st.begin();
                let data = samples.to_vec();
                st.tx_loop = Some(LoopRun::new(tag, format, data, longest, checked));
                st.generation
            };
            let start = Start {
                sid: Direction::Tx.sid(),
                tag,
                count,
                repeat,
                ..Start::default()
            };
            if let Err(e) = self.conn.ok(op::START, &start.args(), "START") {
                self.conn.state().clear();
                return Err(e);
            }
            let run = TxLoop {
                conn: Arc::clone(&self.conn),
                generation,
            };
            self.conn.spawn(&format!("espiq-tx-{}", self.info.serial))?;
            if self.loop_begins()? {
                return Ok(run);
            }
        }
        Err(Error::Io(format!(
            "the loop did not arrive whole in {TRIES} tries: the line loses too much"
        )))
    }

    /// Waits until the output begins; `false` if samples are missing.
    fn loop_begins(&self) -> Result<bool> {
        let mut st = self.conn.state();
        let (mut sent, mut moved) = (0, Instant::now());
        loop {
            if let Some(e) = &st.failed {
                return Err(e.clone());
            }
            let Some(run) = &st.tx_loop else {
                return Ok(false);
            };
            if run.state != state::PREBUF {
                run.check()?;
                return Ok(run.lost == 0);
            }
            if run.sent() != sent {
                (sent, moved) = (run.sent(), Instant::now());
            }
            run.check()?;
            if moved.elapsed() >= STALLED {
                return Ok(false);
            }
            st = self.conn.wait(st, Duration::from_millis(50));
        }
    }

    /// Stops the stream that runs.
    ///
    /// # Errors
    /// The error of a failed connection.
    pub fn stop(&mut self) -> Result<()> {
        let generation = self.conn.state().generation;
        end_stream(&self.conn, generation);
        match &self.conn.state().failed {
            Some(e) => Err(e.clone()),
            None => Ok(()),
        }
    }

    /// Asks for an answer and returns how long it took.
    ///
    /// # Errors
    /// `Timeout` if there is none.
    pub fn ping(&mut self) -> Result<Duration> {
        let started = Instant::now();
        self.conn.ok(op::PING, &[], "PING")?;
        Ok(started.elapsed())
    }

    /// Resets the chip. The device has to be opened again.
    ///
    /// # Errors
    /// `InvalidState` if a stream runs.
    pub fn reboot(self) -> Result<()> {
        // Never repeated: the device could have come up again (4.1).
        let r = self
            .conn
            .command_with(op::REBOOT, &[], COMMAND_TIMEOUT, 1)?;
        if r.status != wire::status::OK {
            return Err(crate::error::status_error("REBOOT", r.status));
        }
        self.conn
            .state()
            .fail(Error::Disconnected("the device was reset".to_owned()));
        Ok(())
    }

    /// Takes the texts the device has sent since the last call, at most the
    /// newest 100.
    pub fn take_log(&mut self) -> Vec<LogLine> {
        self.conn.state().log.drain(..).collect()
    }
}

impl Drop for Device {
    fn drop(&mut self) {
        let generation = self.conn.state().generation;
        end_stream(&self.conn, generation);
    }
}

#[cfg(feature = "usb")]
fn open_usb(name: &str) -> Result<Box<dyn Transport>> {
    Ok(Box::new(transport::usb::UsbPort::open(name)?))
}

#[cfg(not(feature = "usb"))]
fn open_usb(name: &str) -> Result<Box<dyn Transport>> {
    Err(Error::Unsupported(format!(
        "{name}: this build is without the feature usb"
    )))
}

/// `PING` with a random token, `GET_INFO`, `STOP` (2.3).
fn handshake(conn: &Connection, port: &str, r: u64) -> Result<Info> {
    let token = r.to_le_bytes();
    if conn.ok(op::PING, &token, "PING")? != token {
        return Err(Error::Device(format!("{port}: the PING came back changed")));
    }
    let info = Info::parse(&conn.ok(op::GET_INFO, &[], "GET_INFO")?);
    if info.major != wire::PROTO_MAJOR {
        return Err(Error::Unsupported(format!(
            "{port}: the device speaks protocol {}.{}, the driver {}.x",
            info.major,
            info.minor,
            wire::PROTO_MAJOR
        )));
    }
    conn.ok(op::STOP, &[], "STOP")?;
    Ok(info)
}
