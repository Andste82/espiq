//! A device in memory behind [`Transport`], for the tests of the whole
//! driver: it answers the commands of the protocol, streams a pattern and
//! checks what the driver sends.

use crate::transport::{LineRate, Progress, Properties, Transport};
use crate::wire::{self, Receiver, key, kind, op, put_item, state, status, u16_at, u32_at};
use crate::{Device, Direction, Error, Format, Marks, Result, TxEvent};
use std::collections::VecDeque;
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant};

/// Samples the device holds of a transmission.
const CREDIT: u64 = 100_000;

/// Id, rate, formats and `max_samples` of a profile.
type Profile = (u16, u32, u8, u32);

/// The lowest frequency, and the one after a restart.
const LOWEST: u64 = 2_180_000_000;

const CI8: u8 = 1;
const CI10: u8 = 2;

/// What the test looks at afterwards.
#[derive(Default)]
struct Seen {
    /// The rate the device is at.
    device_baud: u32,
    /// The highest rate of the device.
    most_baud: u32,
    commands: Vec<u16>,
    /// The payloads of the received `DATA`.
    payloads: Vec<usize>,
    samples: Vec<u8>,
    /// The requests to read that were open at `START` of a transmission.
    open_at_tx: usize,
}

struct Fake {
    seen: Arc<Mutex<Seen>>,
    /// `Some`: USB bulk.
    packet: Option<usize>,
    max_payload: u16,
    profiles: Vec<Profile>,
    /// The other port is the link: the first command gets no answer (2.4).
    elsewhere: bool,
    /// The rate of the host's side of a UART.
    baud: Option<u32>,
    receiver: Receiver,
    out: VecDeque<u8>,
    profile: Profile,
    format: u8,
    tag: u32,
    /// The direction that runs, since when.
    running: Option<(u8, Instant)>,
    /// Samples sent (RX) or received (TX).
    index: u64,
    reported: Instant,
    open: usize,
    /// `count` of `START`.
    count: u64,
    /// Damages the first stream: a lost frame.
    lossy: bool,
    /// Restarts before the first `START`: the settings are lost.
    restarts: bool,
    /// The centre frequency of RX.
    freq: u64,
}

fn lock(m: &Mutex<Seen>) -> MutexGuard<'_, Seen> {
    m.lock().unwrap()
}

/// Byte `n` of the stream.
fn pattern(n: u64) -> u8 {
    (n ^ (n >> 8) ^ (n >> 16)) as u8
}

impl Fake {
    fn new(profiles: &[Profile], packet: Option<usize>, max_payload: u16) -> Fake {
        Fake {
            seen: Arc::default(),
            packet,
            max_payload,
            profiles: profiles.to_vec(),
            elsewhere: false,
            baud: None,
            receiver: Receiver::new(usize::from(max_payload)),
            out: VecDeque::new(),
            profile: profiles[0],
            format: CI8,
            tag: 0,
            running: None,
            index: 0,
            reported: Instant::now(),
            open: 0,
            count: 0,
            lossy: false,
            restarts: false,
            freq: LOWEST,
        }
    }

    /// Behind a bridge: the device at `now`, `most` its highest rate.
    fn uart(profiles: &[Profile], now: u32, most: u32) -> Fake {
        let mut f = Fake::new(profiles, None, 1024);
        f.baud = Some(921_600);
        {
            let mut seen = lock(&f.seen);
            (seen.device_baud, seen.most_baud) = (now, most);
        }
        f
    }

    fn group(&self) -> Format {
        Format::from_id(self.format).unwrap()
    }

    fn send(&mut self, k: u8, sid: u8, aux: u32, payload: &[u8]) {
        let mut b = Vec::new();
        wire::encode(&mut b, k, sid, aux, payload, k != kind::DATA);
        self.out.extend(b);
    }

    fn info(&self) -> Vec<u8> {
        let mut b = Vec::new();
        put_item(&mut b, key::INFO_PROTO, 0xFF, &[1, 0]);
        put_item(&mut b, key::INFO_SERIAL, 0xFF, b"fake");
        let max = self.max_payload.to_le_bytes();
        put_item(&mut b, key::INFO_MAX_PAYLOAD, 0xFF, &max);
        for sid in 0..2 {
            let mut band = LOWEST.to_le_bytes().to_vec();
            band.extend(2_910_000_000u64.to_le_bytes());
            put_item(&mut b, key::CAP_FREQ_RANGE, sid, &band);
            for (id, rate, formats, max) in &self.profiles {
                let mut p = id.to_le_bytes().to_vec();
                for v in [*rate, 1, rate / 2] {
                    p.extend(v.to_le_bytes());
                }
                p.push(*formats);
                p.extend(max.to_le_bytes());
                put_item(&mut b, key::CAP_PROFILE, sid, &p);
            }
            let mut gain = Vec::new();
            for v in [-4000i32, 2550, 1, 0] {
                gain.extend(v.to_le_bytes());
            }
            gain.push(0);
            put_item(&mut b, key::CAP_GAIN, sid, &gain);
            put_item(&mut b, key::CAP_LEVEL, sid, &[CI10, 0, 2, 0, 0]);
        }
        b
    }

    fn report(&mut self, st: u8, now: Instant) {
        self.reported = now;
        let Some((sid, since)) = self.running else {
            return;
        };
        let mut p = self.tag.to_le_bytes().to_vec();
        p.extend([st, 0, 0, 0]);
        if sid == 0 {
            p.extend(self.index.to_le_bytes());
            p.extend(self.freq.to_le_bytes());
            p.extend([0; 4]);
            self.send(kind::SINFO, 0, 0, &p);
        } else {
            let play = self.played(since, now);
            for v in [play, play + CREDIT, 0, 0] {
                p.extend(v.to_le_bytes());
            }
            self.send(kind::TXSTAT, 1, 0, &p);
        }
    }

    fn played(&self, since: Instant, now: Instant) -> u64 {
        let n = now.duration_since(since).as_secs_f64() * f64::from(self.profile.1);
        (n as u64).min(self.index)
    }

    fn command(&mut self, seq: u32, p: &[u8], now: Instant) {
        if std::mem::take(&mut self.elsewhere) {
            return;
        }
        let opcode = u16_at(p, 0).unwrap();
        lock(&self.seen).commands.push(opcode);
        let args = &p[2..];
        let mut st = status::OK;
        let mut result = Vec::new();
        let mut baud = None;
        match opcode {
            op::PING => result = args.to_vec(),
            op::GET_INFO => result = self.info(),
            op::SET => {
                for i in wire::items(args) {
                    match i.key {
                        key::PROFILE => {
                            let id = u16_at(i.value, 0);
                            self.profile = *self.profiles.iter().find(|p| Some(p.0) == id).unwrap();
                        }
                        key::FORMAT => self.format = i.value[0],
                        key::FREQ if i.scope == 0 => {
                            self.freq = u64::from_le_bytes(i.value.try_into().unwrap());
                        }
                        _ => {}
                    }
                }
                for i in wire::items(args) {
                    if i.key == key::FREQ && i.scope == 0 {
                        // It rounds, each time a little.
                        self.freq -= 2;
                        put_item(&mut result, i.key, 0, &self.freq.to_le_bytes());
                    } else if matches!(i.key, key::GAIN | key::FREQ | key::FREQ_CORR) {
                        put_item(&mut result, i.key, i.scope, i.value);
                    }
                }
                for sid in 0..2 {
                    put_item(
                        &mut result,
                        key::PROFILE,
                        sid,
                        &self.profile.0.to_le_bytes(),
                    );
                    put_item(&mut result, key::FORMAT, sid, &[self.format]);
                }
            }
            op::START => {
                if std::mem::take(&mut self.restarts) {
                    (self.profile, self.format) = (self.profiles[0], CI8);
                    self.freq = LOWEST;
                }
                self.running = Some((args[0], now));
                self.tag = u32_at(args, 1).unwrap();
                self.index = 0;
                self.count = u64::from_le_bytes(args[5..13].try_into().unwrap());
                if args[0] == 1 {
                    lock(&self.seen).open_at_tx = self.open;
                }
            }
            op::LINK_BAUD => {
                let to = u32_at(args, 0).unwrap();
                if to > lock(&self.seen).most_baud {
                    st = status::OUT_OF_RANGE;
                } else {
                    baud = Some(to);
                }
            }
            _ => {}
        }
        let mut b = opcode.to_le_bytes().to_vec();
        b.extend(st.to_le_bytes());
        b.extend(result);
        self.send(kind::RSP, 0, seq, &b);
        match opcode {
            op::START if self.count > 0 => self.report(state::PREBUF, now),
            op::START => self.report(state::RUNNING, now),
            op::STOP => {
                self.report(0, now);
                self.running = None;
            }
            _ => {}
        }
        if let Some(b) = baud {
            lock(&self.seen).device_baud = b;
        }
    }

    fn frame(&mut self, f: &(u8, u32, Vec<u8>), now: Instant) {
        let (k, aux, payload) = f;
        if *k == kind::CMD {
            self.command(*aux, payload, now);
            return;
        }
        let group = self.group();
        assert_eq!(payload.len() % group.group_bytes(), 0, "whole groups");
        assert_eq!(u64::from(*aux), self.index & 0xFF_FFFF, "no gap");
        self.index += group.samples_in(payload.len());
        let (_, since) = self.running.unwrap();
        assert!(self.index <= self.played(since, now) + CREDIT + self.lag());
        let mut seen = lock(&self.seen);
        seen.payloads.push(payload.len());
        seen.samples.extend(payload);
    }

    /// `played` is bounded by what has arrived, so it can lie below what the
    /// last report said by one frame.
    fn lag(&self) -> u64 {
        self.group().samples_in(usize::from(self.max_payload))
    }

    /// Received samples and reports that are due.
    fn stream(&mut self, now: Instant) {
        let Some((sid, since)) = self.running else {
            return;
        };
        if sid == 0 {
            let group = self.group();
            let longest = if self.packet.is_some() { 16_384 } else { 1024 };
            let most = group.samples_in(longest);
            let due = now.duration_since(since).as_secs_f64() * f64::from(self.profile.1);
            loop {
                // A snapshot is there at once.
                let n = match self.count {
                    0 if self.index as f64 + most as f64 <= due => most,
                    0 => break,
                    count => most.min(count - self.index),
                };
                let at = group.bytes_for(self.index) as u64;
                let data: Vec<u8> = (at..at + group.bytes_for(n) as u64).map(pattern).collect();
                if !std::mem::take(&mut self.lossy) {
                    self.send(kind::DATA, 0, (self.index & 0xFF_FFFF) as u32, &data);
                }
                self.index += n;
                if self.index == self.count {
                    self.end(state::ENDED, now);
                    return;
                }
            }
        } else if self.count > 0 && self.index == self.count {
            // The loop is loaded and has played.
            self.end(state::ENDED, now);
            return;
        }
        if now.duration_since(self.reported) >= Duration::from_millis(2) {
            let st = if self.count > 0 {
                state::PREBUF
            } else {
                state::RUNNING
            };
            self.report(st, now);
        }
    }

    fn end(&mut self, st: u8, now: Instant) {
        self.report(st, now);
        self.running = None;
    }

    /// The end of a transfer (2.1).
    fn check_transfer(&self, out: &[u8]) {
        let Some(packet) = self.packet else {
            return;
        };
        let len = usize::from(u16_at(out, 2).unwrap());
        let frame = wire::HDR + len + if out[1] & 1 != 0 { wire::PCRC } else { 0 };
        let full = frame == wire::HDR + usize::from(self.max_payload);
        let end = usize::from(frame.is_multiple_of(packet) && !full);
        assert_eq!(out.len(), frame + end, "one frame, one transfer");
        assert!(out[frame..].iter().all(|b| *b == 0));
    }
}

impl Transport for Fake {
    fn properties(&self) -> Properties {
        Properties {
            max_write: 16_384,
            checked: self.baud.is_none(),
            packet: self.packet,
        }
    }

    fn receiving(&mut self, on: bool) {
        self.open = if on { 64 } else { self.open.max(1) };
    }

    fn open_requests(&self) -> usize {
        self.open
    }

    fn line(&mut self) -> Option<&mut dyn LineRate> {
        if self.baud.is_some() {
            Some(self)
        } else {
            None
        }
    }

    fn exchange(&mut self, out: &[u8], input: &mut [u8], timeout: Duration) -> Result<Progress> {
        let now = Instant::now();
        let heard = self.baud.is_none_or(|b| b == lock(&self.seen).device_baud);
        if !out.is_empty() && heard {
            self.check_transfer(out);
            let mut frames = Vec::new();
            self.receiver.feed(out, true, &mut |f| {
                frames.push((f.kind, f.aux, f.payload.to_vec()));
            });
            for f in &frames {
                self.frame(f, now);
            }
        }
        self.stream(now);
        let n = self.out.len().min(input.len());
        for (to, from) in input.iter_mut().zip(self.out.drain(..n)) {
            *to = from;
        }
        if n > 0 {
            self.open -= usize::from(self.open > 1);
        } else if out.is_empty() {
            std::thread::sleep(timeout.min(Duration::from_millis(1)));
        }
        Ok(Progress {
            written: out.len(),
            read: n,
        })
    }
}

impl LineRate for Fake {
    fn rate(&self) -> u32 {
        self.baud.unwrap()
    }

    fn set_rate(&mut self, baud: u32) -> Result<()> {
        if baud > 6_000_000 {
            return Err(Error::Unsupported("the bridge".to_owned()));
        }
        self.baud = Some(baud);
        Ok(())
    }

    fn candidates(&self) -> Vec<u32> {
        vec![8_000_000, 6_000_000, 4_000_000, 921_600]
    }

    fn fixed(&self) -> Option<u32> {
        None
    }

    fn flush(&mut self) {
        self.out.clear();
    }
}

/// Two continuous profiles of a chip with High-Speed USB, slowed down, and
/// one of snapshots.
const FAST: [Profile; 3] = [
    (500, 500_000, 1 << CI8, 0),
    (400, 400_000, 1 << CI8 | 1 << CI10, 0),
    (900, 40_000_000, 1 << CI8 | 1 << CI10, 27_300),
];
const HIGH_SPEED: usize = 512;
/// With its header a frame fills a transfer.
const LONGEST: u16 = 16_376;

fn open(f: Fake) -> (Device, Arc<Mutex<Seen>>) {
    let seen = Arc::clone(&f.seen);
    (Device::with_transport(Box::new(f), "fake").unwrap(), seen)
}

fn read_pattern(rx: &mut crate::RxStream, bytes: usize) {
    let mut buf = vec![0u8; 8192];
    let mut at = 0u64;
    while at < bytes as u64 {
        let b = rx.read(&mut buf).unwrap().unwrap();
        assert_eq!(b.marks, Marks::default());
        assert_eq!(rx.format().bytes_for(b.index) as u64, at);
        let got = &buf[..b.bytes];
        assert!(got.iter().zip(at..).all(|(b, i)| *b == pattern(i)));
        at += b.bytes as u64;
    }
}

/// Receives and transmits at a rate over USB bulk; every frame of the
/// transmission but the last has `longest` bytes.
fn both_ways_over_usb_bulk(id: u16, format: Format, longest: usize) {
    let (mut sdr, seen) = open(Fake::new(&FAST, Some(HIGH_SPEED), LONGEST));
    for dir in [Direction::Rx, Direction::Tx] {
        sdr.set_profile(dir, id, None).unwrap();
        assert_eq!(sdr.settings(dir).format, format);
    }
    let mut rx = sdr.start_rx().unwrap();
    assert_eq!(sdr.running(), Some(Direction::Rx));
    assert!(matches!(sdr.start_tx(), Err(Error::InvalidState(_))));
    read_pattern(&mut rx, 150_000);
    drop(rx);
    assert_eq!(sdr.running(), None);

    let mut tx = sdr.start_tx().unwrap();
    let data: Vec<u8> = (0..400_000).map(pattern).collect();
    let mut at = 0;
    while at < data.len() {
        // An offer that is no whole number of groups is taken in part.
        let end = data.len().min(at + 9999);
        let n = tx.write(&data[at..end]).unwrap();
        assert_eq!(n % format.group_bytes(), 0);
        at += n;
    }
    tx.finish().unwrap();
    let started = Instant::now();
    let index = format.samples_in(data.len());
    loop {
        match tx.event().unwrap() {
            Some(e) => break assert_eq!(e, TxEvent::Ended { index }),
            None => std::thread::sleep(Duration::from_millis(2)),
        }
        assert!(started.elapsed() < Duration::from_secs(5));
    }
    drop(tx);
    let seen = lock(&seen);
    assert!(seen.open_at_tx <= 1, "{} open requests", seen.open_at_tx);
    assert_eq!(seen.samples, data);
    let (last, whole) = seen.payloads.split_last().unwrap();
    assert!(whole.iter().all(|n| *n == longest) && *last <= longest);
}

#[test]
fn usb_bulk_carries_ci10_both_ways() {
    both_ways_over_usb_bulk(400, Format::Ci10, 16_375);
}

#[test]
fn usb_bulk_carries_ci8_both_ways_in_frames_that_fill_a_transfer() {
    both_ways_over_usb_bulk(500, Format::Ci8, 16_376);
}

#[test]
fn a_snapshot_is_whole_or_taken_again() {
    for packet in [None, Some(HIGH_SPEED)] {
        for (lossy, restarts) in [(false, false), (true, false), (false, true)] {
            let mut f = Fake::new(&FAST, packet, LONGEST);
            (f.lossy, f.restarts) = (lossy, restarts);
            let (mut sdr, seen) = open(f);
            assert!(sdr.snapshot(1000).is_err(), "a continuous profile");
            sdr.set_profile(Direction::Rx, 900, None).unwrap();
            assert!(sdr.start_rx().is_err());
            for wrong in [0, 999, 27_302] {
                assert!(sdr.snapshot(wrong).is_err());
            }
            let s = sdr.snapshot(27_300).unwrap();
            assert_eq!((s.format, s.data.len()), (Format::Ci10, 68_250));
            assert!(s.data.iter().zip(0..).all(|(b, i)| *b == pattern(i)));
            assert_eq!(sdr.running(), None);
            let starts = lock(&seen)
                .commands
                .iter()
                .filter(|c| **c == op::START)
                .count();
            assert_eq!(starts, 1 + usize::from(lossy || restarts));
        }
    }
}

#[test]
fn a_sweep_has_a_level_everywhere() {
    let (mut sdr, _) = open(Fake::new(&FAST, Some(HIGH_SPEED), LONGEST));
    let config = crate::SweepConfig {
        span: Some((2_400e6, 2_500e6)),
        ..crate::SweepConfig::default()
    };
    let sweep = crate::Sweep::new(&sdr, &config).unwrap();
    assert_eq!((sweep.profile().id, sweep.start()), (900, 2_400e6));
    assert_eq!(sweep.resolution(), 78_125.0);
    assert_eq!(sweep.values(), 1280);
    let levels = sweep.run(&mut sdr).unwrap();
    assert!(levels.iter().all(|l| l.is_finite()));
    assert!(
        sweep
            .step(&mut sdr, sweep.steps(), &mut vec![0.0; 1280])
            .is_err()
    );
    let coarse = crate::SweepConfig {
        resolution: 20e6,
        ..config
    };
    let coarse = crate::Sweep::new(&sdr, &coarse).unwrap();
    assert!(coarse.resolution() < 20e6 && coarse.values() > 5);
    let too_fine = crate::SweepConfig {
        resolution: 100.0,
        ..config
    };
    assert!(crate::Sweep::new(&sdr, &too_fine).is_err());
}

#[test]
fn a_loop_is_loaded_whole_and_ends_after_its_repeats() {
    for packet in [None, Some(HIGH_SPEED)] {
        let (mut sdr, seen) = open(Fake::new(&FAST, packet, LONGEST));
        sdr.set_profile(Direction::Tx, 900, Some(Format::Ci8))
            .unwrap();
        let data: Vec<u8> = (0..40_000).map(pattern).collect();
        assert!(
            sdr.start_loop(&data[..39_996], 3).is_err(),
            "no multiple of 4"
        );
        let run = sdr.start_loop(&data, 3).unwrap();
        assert!(run.wait(Duration::from_secs(1)).unwrap());
        drop(run);
        assert_eq!(lock(&seen).samples, data);
        sdr.ping().unwrap();
    }
}

#[test]
fn settings_change_together_and_come_back_as_the_device_has_them() {
    let (mut sdr, _) = open(Fake::new(&FAST, Some(HIGH_SPEED), LONGEST));
    let change = crate::Change {
        frequency: Some(2_300_000_000),
        profile: Some(400),
        format: Some(Format::Ci8),
        gain: Some(25.5),
        agc: None,
    };
    let s = sdr.set(Direction::Tx, &change).unwrap();
    assert_eq!((s.frequency, s.profile), (2_300_000_000, 400));
    assert_eq!((s.format, s.gain), (Format::Ci8, 25.5));
    assert_eq!(sdr.set_correction(-21_000).unwrap(), -21_000);
    assert_eq!(
        sdr.capabilities(Direction::Tx).full_scale(Format::Ci10),
        512
    );
}

#[test]
fn a_transfer_never_ends_with_a_full_packet_but_that_of_the_longest_frame() {
    // PING with 8 bytes: 22 bytes in all, whole packets of 11.
    let (sdr, _) = open(Fake::new(&FAST, Some(11), LONGEST));
    drop(sdr);
}

#[test]
fn a_device_whose_link_is_its_other_port_is_opened_with_the_second_command() {
    let mut usb = Fake::new(&FAST, None, 2048);
    usb.elsewhere = true;
    drop(open(usb));
    let mut uart = Fake::uart(&FAST, 921_600, 4_000_000);
    uart.elsewhere = true;
    let started = Instant::now();
    drop(open(uart));
    assert!(started.elapsed() < Duration::from_secs(2));
}

#[test]
fn a_uart_takes_the_best_rate_of_bridge_and_device_and_goes_back() {
    // The bridge does 6 Mbaud, the device 4 Mbaud; an earlier host left it
    // at 921 600 baud or where it was.
    for left_at in [921_600, 4_000_000] {
        let (mut sdr, seen) = open(Fake::uart(&FAST, left_at, 4_000_000));
        assert_eq!(sdr.info().line_rate, Some(4_000_000));
        let mut rx = sdr.start_rx().unwrap();
        read_pattern(&mut rx, 10_000);
        drop(rx);
        assert_eq!(lock(&seen).device_baud, 4_000_000);
        drop(sdr);
        let seen = lock(&seen);
        assert_eq!(seen.device_baud, 921_600);
        assert_eq!(seen.commands.last(), Some(&op::LINK_BAUD));
    }
}

#[test]
fn a_reset_device_is_asked_once_and_sent_nothing_more() {
    let (sdr, seen) = open(Fake::uart(&FAST, 921_600, 4_000_000));
    sdr.reboot().unwrap();
    assert_eq!(lock(&seen).commands.last(), Some(&op::REBOOT));
}
