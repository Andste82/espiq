//! The TX stream: the credit of the device (7.2), the queue between the
//! writer and the I/O thread, the start and end of each transmission, and
//! [`TxStream`].
//!
//! A transmission starts with the first samples in the queue (`START`,
//! `count` 0, an explicit `prebuf`). It ends with end mark, or when the
//! writer has been silent and the samples have played out: then the driver
//! sends `STOP`. The next write starts a new transmission.

use crate::connection::Connection;
use crate::wire::{self, Report, kind, state};
use crate::{Error, Format, Rate, Result};
use std::collections::VecDeque;
use std::sync::Arc;
use std::time::{Duration, Instant};

/// The most time of samples the device ever holds.
const DEVICE_TIME: Duration = Duration::from_millis(250);
/// The writer is silent this long: the transmission ends once it has
/// played out.
const IDLE_END: Duration = Duration::from_millis(50);
/// Payloads are multiples of this (7.2), over USB bulk whole frames. Fewer
/// samples wait for more, unless the transmission ends or nothing was sent
/// for [`STALE`].
const UNIT: usize = 512;
const STALE: Duration = Duration::from_millis(50);
/// Over USB bulk a frame has at most this share of the samples the device
/// holds, so that a slow stream does not wait for room for the longest one.
const BULK_SHARE: usize = 8;
/// The output does not begin and nothing more is sent: the last frame
/// goes again after this long, within the dead-man time (7.1, 7.4).
const RESEND: Duration = Duration::from_millis(200);
/// The queue between the writer and the I/O thread holds this much time.
const QUEUE_TIME: Duration = Duration::from_millis(50);
/// A write waits this long for room before it fails with `Timeout`.
const WRITE_TIMEOUT: Duration = Duration::from_secs(2);

/// The window of indices the host may send in: the credit of the device
/// (7.2) and the time limit.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct Window {
    /// The index of the next sample to send.
    pub sent: u64,
    pub play: u64,
    pub credit: u64,
    pub state: u8,
    missing: u64,
    /// The most samples in the device.
    limit: u64,
    /// The reserve to build after the host fell behind.
    ahead: u64,
    /// The first index sent after the last jump.
    resume: u64,
    late: bool,
    /// Frames begin at a multiple of this (5.5).
    step: u64,
    /// A report arrived.
    known: bool,
}

impl Window {
    pub(crate) fn new(limit: u64, ahead: u64, step: u64) -> Window {
        Window {
            sent: 0,
            play: 0,
            credit: 0,
            state: state::PREBUF,
            missing: 0,
            limit,
            ahead,
            resume: 0,
            late: false,
            step: step.max(1),
            known: false,
        }
    }

    /// A `TXSTAT`; returns whether `underrun` or `lost` grew.
    pub(crate) fn report(&mut self, r: &Report) -> bool {
        let missing = r.underrun.saturating_add(r.lost);
        let grew = missing > self.missing;
        let before = self.play;
        self.state = r.state;
        self.play = r.index;
        self.credit = r.second;
        self.missing = missing;
        self.known = true;
        // 7.3: the device passed the host, or it played zeros: everything on
        // its way is late too. Jump ahead of `play`.
        if self.state == state::RUNNING
            && (self.play > self.sent || (grew && before >= self.resume))
        {
            self.late = true;
        }
        grew
    }

    /// Samples that may be sent now: below `credit`, and at most `limit`
    /// in the device.
    pub(crate) fn room(&self) -> u64 {
        if !self.known || !matches!(self.state, state::PREBUF | state::RUNNING) {
            return 0;
        }
        let end = self.credit.min(self.play.saturating_add(self.limit));
        end.saturating_sub(self.sent)
    }

    /// After the host fell behind: continue ahead of `play`.
    pub(crate) fn catch_up(&mut self) {
        if std::mem::take(&mut self.late) {
            let ahead = self.play + self.ahead;
            self.resume = self.sent.max(ahead.next_multiple_of(self.step));
            self.sent = self.resume;
        }
    }
}

/// What [`TxStream::event`] reports.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TxEvent {
    /// The device sent silence, because samples were missing. `index`: the
    /// sample that went out when it was reported, since the start of the
    /// transmission.
    Underrun {
        /// The index.
        index: u64,
    },
    /// The transmission has played and the transmitter is off. `index`: the
    /// end of its samples.
    Ended {
        /// The index.
        index: u64,
    },
}

/// One transmission on the device.
#[derive(Debug)]
struct Transmission {
    tag: u32,
    phase: Phase,
    credit: Window,
    /// The index after the last sample of the writer.
    real_end: u64,
    /// The writer's samples are all sent: zeros start the output if it has
    /// not begun, and `STOP` follows once they have played.
    ending: bool,
    /// It ends with a end mark of the writer.
    burst: bool,
    /// The last `DATA` frame.
    last: Vec<u8>,
}

/// Where a transmission is.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Phase {
    /// `START` is not answered yet.
    Starting,
    Running,
    /// `STOP` is sent.
    Stopping,
}

/// What the TX stream asks of the I/O thread.
pub(crate) enum Request {
    Start(Vec<u8>),
    Stop,
}

/// A TX stream in the shared state.
pub(crate) struct TxRun {
    format: Format,
    /// The longest payload.
    frame_bytes: usize,
    /// Payloads are multiples of this many bytes.
    unit: usize,
    /// DATA goes without a CRC-32: the interface checks its bytes itself.
    checked: bool,
    limit: u64,
    prebuf: u32,
    queue: VecDeque<u8>,
    capacity: usize,
    /// Bytes put into and taken from the queue, since the stream began.
    pushed: u64,
    taken: u64,
    /// The positions of end mark in the queue, in bytes since the begin.
    ends: VecDeque<u64>,
    last_write: Instant,
    last_frame: Instant,
    events: VecDeque<TxEvent>,
    pub error: Option<Error>,
    /// The stream is being stopped: no new transmission.
    pub closed: bool,
    active: Option<Transmission>,
}

impl TxRun {
    /// `bulk`: over USB bulk, where frames should be as long as possible
    /// (7.2).
    pub(crate) fn new(
        rate: Rate,
        format: Format,
        max_payload: usize,
        checked: bool,
        bulk: bool,
    ) -> TxRun {
        let samples = |d: Duration| rate.samples_in(d);
        let limit = samples(DEVICE_TIME).max(1);
        let most = max_payload.max(wire::CONTROL_MAX);
        let unit = UNIT.next_multiple_of(format.group_bytes());
        let (frame, unit) = if bulk {
            let share = format.bytes_for(limit) / BULK_SHARE;
            let frame = share.clamp(wire::CONTROL_MAX, most);
            let frame = frame - frame % format.group_bytes();
            (frame, frame)
        } else {
            (most - most % unit, unit)
        };
        let now = Instant::now();
        TxRun {
            format,
            frame_bytes: frame,
            unit,
            checked,
            limit,
            prebuf: (limit / 2).min(u64::from(u32::MAX)) as u32,
            queue: VecDeque::new(),
            capacity: format.bytes_for(samples(QUEUE_TIME)).max(4 * frame),
            pushed: 0,
            taken: 0,
            ends: VecDeque::new(),
            last_write: now,
            last_frame: now,
            events: VecDeque::new(),
            error: None,
            closed: false,
            active: None,
        }
    }

    /// Whether a transmission runs that should send reports.
    pub(crate) fn reporting(&self) -> bool {
        self.active
            .as_ref()
            .is_some_and(|t| t.phase != Phase::Starting)
    }

    /// The end of the queue that may be sent in the current transmission.
    fn sendable(&self) -> u64 {
        self.ends.front().copied().unwrap_or(self.pushed)
    }

    /// A command the stream needs now, if the slot is free; a `START` takes
    /// the next of the connection's tags.
    pub(crate) fn request(&mut self, now: Instant, tags: &mut u32) -> Option<Request> {
        if self.error.is_some() {
            return None;
        }
        let Some(t) = &mut self.active else {
            if self.closed || self.taken == self.pushed {
                return None;
            }
            *tags = tags.wrapping_add(1);
            let tag = *tags;
            self.active = Some(Transmission {
                tag,
                phase: Phase::Starting,
                credit: Window::new(
                    self.limit,
                    u64::from(self.prebuf) / 2,
                    self.format.group_samples() as u64,
                ),
                real_end: 0,
                ending: false,
                burst: false,
                last: Vec::new(),
            });
            return Some(Request::Start(
                wire::Start {
                    sid: 1,
                    tag,
                    prebuf: self.prebuf,
                    ..wire::Start::default()
                }
                .args(),
            ));
        };
        if t.phase != Phase::Running {
            return None;
        }
        let burst = self.ends.front() == Some(&self.taken);
        let idle = self.taken == self.pushed && now.duration_since(self.last_write) >= IDLE_END;
        t.ending = burst || idle;
        t.burst = burst;
        let played = t.credit.state == state::RUNNING && t.credit.play >= t.real_end;
        if t.ending && played {
            t.phase = Phase::Stopping;
            return Some(Request::Stop);
        }
        None
    }

    /// The answer to the own `START`.
    pub(crate) fn started(&mut self, result: Result<()>) {
        match result {
            Ok(()) => {
                if let Some(t) = &mut self.active {
                    t.phase = Phase::Running;
                }
            }
            Err(e) => {
                self.active = None;
                self.error = Some(e);
            }
        }
    }

    /// The device answers but sent no report for 1 s: the transmission is
    /// lost (6.2).
    pub(crate) fn lose(&mut self) {
        if self.active.take().is_some() {
            self.error = Some(Error::Device(crate::connection::LOST.to_owned()));
        }
    }

    /// The answer to the own `STOP`: the transmission is over, unless its
    /// final report ended it already.
    pub(crate) fn stopped(&mut self) {
        if let Some(t) = self.active.take() {
            self.ended(&t);
        }
    }

    /// The end of a transmission the driver stopped.
    fn ended(&mut self, t: &Transmission) {
        // A end mark written while the transmission was ending counts too.
        if t.burst || self.ends.front() == Some(&self.taken) {
            self.ends.pop_front();
            self.events.push_back(TxEvent::Ended { index: t.real_end });
        }
    }

    /// A `TXSTAT`; `false` if it belongs to another transmission.
    pub(crate) fn report(&mut self, r: &Report) -> bool {
        let Some(t) = &mut self.active else {
            return false;
        };
        if r.tag != t.tag {
            return false;
        }
        let grew = t.credit.report(r);
        let after_end = t.ending && t.credit.play >= t.real_end;
        if grew && !after_end {
            self.events.push_back(TxEvent::Underrun {
                index: t.credit.play,
            });
        }
        if !matches!(r.state, state::PREBUF | state::RUNNING)
            && let Some(t) = self.active.take()
        {
            if matches!(r.state, state::FAULT | state::SILENT) {
                self.error = Some(Error::Device(format!(
                    "the transmission ended with state {}",
                    r.state
                )));
            } else if t.phase == Phase::Stopping {
                // The final report of the own `STOP` came before its answer.
                self.ended(&t);
            }
        }
        true
    }

    /// Puts `DATA` frames of up to `budget` bytes behind `out`.
    pub(crate) fn fill(&mut self, out: &mut Vec<u8>, budget: usize, now: Instant) {
        let sendable = self.sendable();
        // The end of a burst is in the queue: its rest waits for nothing.
        let whole = !self.ends.is_empty();
        let Some(t) = self.active.as_mut().filter(|_| !self.closed) else {
            return;
        };
        if t.phase != Phase::Running {
            return;
        }
        let format = self.format;
        let frame = format.samples_in(self.frame_bytes);
        let unit = format.samples_in(self.unit);
        let start = out.len();
        let mut payload = Vec::new();
        while out.len() - start < budget {
            let available = format.samples_in(sendable.saturating_sub(self.taken) as usize);
            if available > 0 {
                t.credit.catch_up();
            }
            let room = t.credit.room();
            let mut n = room.min(frame).min(available);
            let zeros = n == 0 && t.ending && t.credit.state == state::PREBUF;
            if zeros {
                n = room.min(frame);
            }
            n -= n % format.group_samples() as u64;
            if n == 0 {
                break;
            }
            let stale = now.duration_since(self.last_frame) >= STALE;
            if n >= unit {
                n -= n % unit;
            } else if zeros || n < available || !(whole || t.ending || stale) {
                break;
            }
            let bytes = format.bytes_for(n);
            payload.clear();
            if zeros {
                payload.resize(bytes, 0);
            } else {
                payload.extend(self.queue.drain(..bytes.min(self.queue.len())));
                self.taken += bytes as u64;
            }
            let aux = (t.credit.sent & 0xFF_FFFF) as u32;
            t.last.clear();
            wire::encode(&mut t.last, kind::DATA, 1, aux, &payload, !self.checked);
            out.extend_from_slice(&t.last);
            t.credit.sent += n;
            if !zeros {
                t.real_end = t.credit.sent;
            }
            self.last_frame = now;
        }
        if t.credit.state == state::PREBUF && now.duration_since(self.last_frame) >= RESEND {
            out.extend_from_slice(&t.last);
            self.last_frame = now;
        }
    }
}

/// The TX stream of an ESPIQ device. Dropping it stops the transmission.
pub struct TxStream {
    pub(crate) conn: Arc<Connection>,
    pub(crate) generation: u64,
    pub(crate) format: Format,
    pub(crate) rate: Rate,
}

impl core::fmt::Debug for TxStream {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("TxStream")
            .field("format", &self.format)
            .field("rate", &self.rate)
            .finish_non_exhaustive()
    }
}

impl TxStream {
    fn with_run<T>(&self, f: impl FnOnce(&mut TxRun) -> Result<T>) -> Result<T> {
        let mut st = self.conn.state();
        if let Some(e) = &st.failed {
            return Err(e.clone());
        }
        let generation = st.generation;
        match st.tx.as_mut().filter(|_| generation == self.generation) {
            Some(tx) => f(tx),
            None => Err(Error::InvalidState("the TX stream was stopped".to_owned())),
        }
    }
}

impl TxStream {
    /// The format of the samples.
    pub fn format(&self) -> Format {
        self.format
    }

    /// The sample rate.
    pub fn rate(&self) -> Rate {
        self.rate
    }

    /// Queues samples and returns the bytes it took, whole groups; waits
    /// while the queue has no room. The transmitter goes on with the first
    /// samples.
    ///
    /// # Errors
    /// `Timeout` if the device takes nothing for 2 s, `InvalidState` after
    /// the stream was stopped, the error of a failed transmission.
    pub fn write(&mut self, buf: &[u8]) -> Result<usize> {
        self.queue(buf, false)
    }

    /// The transmission ends once everything written has played: then
    /// [`TxEvent::Ended`] comes and the transmitter is off. The next write
    /// starts a new one. Without this it ends by itself after a pause of
    /// 50 ms, without the event.
    ///
    /// # Errors
    /// As [`TxStream::write`].
    pub fn finish(&mut self) -> Result<()> {
        self.queue(&[], true).map(drop)
    }

    fn queue(&mut self, buf: &[u8], end: bool) -> Result<usize> {
        let group = self.format.group_bytes();
        let whole = buf.len() - buf.len() % group;
        let started = Instant::now();
        let mut st = self.conn.state();
        loop {
            if let Some(e) = &st.failed {
                return Err(e.clone());
            }
            let generation = st.generation;
            let Some(tx) = st.tx.as_mut().filter(|_| generation == self.generation) else {
                return Err(Error::InvalidState("the TX stream was stopped".to_owned()));
            };
            if let Some(e) = &tx.error {
                return Err(e.clone());
            }
            let free = tx.capacity.saturating_sub(tx.queue.len());
            let n = whole.min(free - free % group);
            if n > 0 || whole == 0 {
                tx.queue.extend(buf.get(..n).unwrap_or_default());
                tx.pushed += n as u64;
                tx.last_write = Instant::now();
                if end && n == whole {
                    if tx.active.is_none() && tx.taken == tx.pushed {
                        tx.events.push_back(TxEvent::Ended { index: 0 });
                    } else if tx.ends.back() != Some(&tx.pushed) {
                        tx.ends.push_back(tx.pushed);
                    }
                }
                drop(st);
                self.conn.cond.notify_all();
                return Ok(n);
            }
            if started.elapsed() >= WRITE_TIMEOUT {
                return Err(Error::Timeout(
                    "the device took no samples for 2 s".to_owned(),
                ));
            }
            st = self.conn.wait(st, Duration::from_millis(20));
        }
    }

    /// The next event, if there is one.
    ///
    /// # Errors
    /// The error of a failed transmission or connection.
    pub fn event(&mut self) -> Result<Option<TxEvent>> {
        self.with_run(|tx| match tx.events.pop_front() {
            Some(m) => Ok(Some(m)),
            None => tx.error.clone().map_or(Ok(None), Err),
        })
    }
}

impl Drop for TxStream {
    fn drop(&mut self) {
        crate::device::end_stream(&self.conn, self.generation);
    }
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::indexing_slicing)]
pub(crate) mod tests {
    use super::*;
    use crate::wire::tests::Noise;

    fn txstat(st: u8, play: u64, credit: u64, underrun: u64) -> Report {
        Report {
            tag: 1,
            state: st,
            index: play,
            second: credit,
            underrun,
            lost: 0,
        }
    }

    #[test]
    fn nothing_is_sent_before_the_first_report() {
        let c = Window::new(1000, 100, 1);
        assert_eq!(c.room(), 0);
    }

    #[test]
    fn the_credit_and_the_time_limit_are_never_exceeded() {
        let limit = 10_000;
        let mut noise = Noise(0xdead_beef_1234_5678);
        let mut c = Window::new(limit, 2_500, 1);
        let (mut play, mut credit, mut underrun) = (0u64, 4096u64, 0u64);
        c.report(&txstat(state::PREBUF, 0, credit, 0));
        for _ in 0..20_000 {
            // The device moves on by a random step; its buffer is 4096 or
            // 30000 samples, so that both limits bind.
            let buffer = if noise.next().is_multiple_of(2) {
                4096
            } else {
                30_000
            };
            play = (play + noise.next() % 700).min(c.sent.max(play));
            credit = credit.max(play + buffer);
            underrun += u64::from(noise.next().is_multiple_of(50));
            c.report(&txstat(state::RUNNING, play, credit, underrun));
            let room = c.room();
            let send = if room == 0 {
                0
            } else {
                noise.next() % room + 1
            };
            c.catch_up();
            let send = send.min(c.room());
            c.sent += send;
            assert!(c.sent <= credit, "sent {} at credit {credit}", c.sent);
            assert!(c.sent <= play + limit, "sent {} at play {play}", c.sent);
        }
    }

    #[test]
    fn a_host_that_fell_behind_continues_ahead_of_play() {
        let mut c = Window::new(10_000, 500, 1);
        c.report(&txstat(state::PREBUF, 0, 4096, 0));
        c.sent = 2000;
        c.report(&txstat(state::RUNNING, 3000, 8000, 1000));
        c.catch_up();
        assert_eq!(c.sent, 3500);
        // Zeros in front of the target of the jump do not count again.
        c.report(&txstat(state::RUNNING, 3200, 8000, 1200));
        c.catch_up();
        assert_eq!(c.sent, 3500);
        // Zeros after it: the samples on their way are late too.
        c.sent = 4000;
        c.report(&txstat(state::RUNNING, 3600, 8000, 1200));
        c.catch_up();
        assert_eq!(c.sent, 4000);
        c.report(&txstat(state::RUNNING, 3800, 8000, 1300));
        c.catch_up();
        assert_eq!(c.sent, 4300);
    }

    /// A stream whose transmission runs.
    pub(crate) fn transmitting() -> TxRun {
        let mut tx = run();
        push(&mut tx, 20_000, false);
        request(&mut tx, Instant::now());
        tx.started(Ok(()));
        tx
    }

    fn run() -> TxRun {
        // 40 kS/s of CI16: 250 ms are 10000 samples.
        let group = Format::Ci16;
        TxRun::new(Rate::new(40_000, 1).unwrap(), group, 2048, true, false)
    }

    /// The payloads of the frames in `out`.
    fn payloads(out: &[u8]) -> Vec<usize> {
        let mut rx = wire::Receiver::new(wire::BULK_MAX);
        let mut all = Vec::new();
        rx.feed(out, true, &mut |f| all.push(f.payload.len()));
        all
    }

    #[test]
    fn bulk_frames_have_the_longest_payload_and_a_slow_stream_takes_shorter_ones() {
        let ten = Format::Ci10;
        let mut tx = TxRun::new(Rate::new(16_000_000, 1).unwrap(), ten, 16_376, true, true);
        push(&mut tx, 40_000, false);
        let now = Instant::now();
        request(&mut tx, now);
        tx.started(Ok(()));
        report(&mut tx, state::RUNNING, 0, 13_099);
        let mut out = Vec::new();
        // One frame per call: every frame is a transfer of its own.
        tx.fill(&mut out, 1, now);
        assert_eq!(payloads(&out), [16_375]);
        // Room for 6549 samples only: it waits for a whole frame.
        out.clear();
        tx.fill(&mut out, 1, now);
        assert_eq!(out, [0u8; 0]);
        report(&mut tx, state::RUNNING, 1, 13_100);
        tx.fill(&mut out, 1, now);
        assert_eq!(payloads(&out), [16_375]);
        // 62.5 kSa/s / 3 in CI8: the device holds 5208 samples at most.
        let eight = Format::Ci8;
        let mut tx = TxRun::new(Rate::new(62_500, 3).unwrap(), eight, 16_376, true, true);
        push(&mut tx, 40_000, false);
        request(&mut tx, now);
        tx.started(Ok(()));
        report(&mut tx, state::PREBUF, 0, 500_000);
        out.clear();
        tx.fill(&mut out, 1 << 20, now);
        assert_eq!(payloads(&out), [1302; 8]);
        assert!(tx.active.as_ref().unwrap().credit.sent > u64::from(tx.prebuf));
    }

    #[test]
    fn a_host_that_fell_behind_goes_on_at_an_even_index_in_ci10() {
        let mut c = Window::new(10_000, 500, 2);
        c.report(&txstat(state::PREBUF, 0, 4096, 0));
        c.report(&txstat(state::RUNNING, 3001, 8000, 1000));
        c.catch_up();
        assert_eq!(c.sent, 3502);
    }

    fn push(tx: &mut TxRun, bytes: usize, end: bool) {
        tx.queue.extend(std::iter::repeat_n(1u8, bytes));
        tx.pushed += bytes as u64;
        if end {
            tx.ends.push_back(tx.pushed);
        }
    }

    fn tag(tx: &TxRun) -> u32 {
        tx.active.as_ref().map_or(0, |t| t.tag)
    }

    fn request(tx: &mut TxRun, now: Instant) -> Option<Request> {
        let mut tags = tag(tx);
        tx.request(now, &mut tags)
    }

    fn report(tx: &mut TxRun, st: u8, play: u64, credit: u64) {
        let tag = tag(tx);
        tx.report(&Report {
            tag,
            state: st,
            index: play,
            second: credit,
            ..Report::default()
        });
    }

    #[test]
    fn a_burst_shorter_than_the_prebuffer_is_padded_and_stopped_after_playing() {
        let mut tx = run();
        let now = Instant::now();
        push(&mut tx, 4000, true);
        let Some(Request::Start(args)) = request(&mut tx, now) else {
            panic!("no START");
        };
        // count 0 and a prebuf below the limit of 250 ms.
        assert_eq!(args[5..13], [0; 8]);
        let prebuf = u32::from_le_bytes(args[13..17].try_into().unwrap());
        assert!(prebuf > 0 && u64::from(prebuf) < 10_000);
        tx.started(Ok(()));
        report(&mut tx, state::PREBUF, 0, 8000);
        let mut out = Vec::new();
        tx.fill(&mut out, 1 << 20, now);
        // The 1000 samples, then zeros up to the room.
        assert_eq!(tx.active.as_ref().unwrap().real_end, 1000);
        assert!(request(&mut tx, now).is_none());
        tx.fill(&mut out, 1 << 20, now);
        // All of the room but less than a frame of 512 bytes.
        assert_eq!(tx.active.as_ref().unwrap().credit.sent, 1000 + 54 * 128);
        // The output begins; STOP only once play passed the burst.
        report(&mut tx, state::RUNNING, 500, 9000);
        assert!(request(&mut tx, now).is_none());
        report(&mut tx, state::RUNNING, 1000, 9000);
        assert!(matches!(request(&mut tx, now), Some(Request::Stop)));
        tx.stopped();
        let end = tx.events.pop_front().unwrap();
        assert_eq!(end, TxEvent::Ended { index: 1000 });
        // Nothing more to send: no new transmission.
        assert!(request(&mut tx, now).is_none());
    }

    #[test]
    fn a_final_report_before_the_answer_to_stop_still_ends_the_burst() {
        let mut tx = run();
        let now = Instant::now();
        push(&mut tx, 4000, true);
        request(&mut tx, now);
        tx.started(Ok(()));
        report(&mut tx, state::PREBUF, 0, 8000);
        let mut out = Vec::new();
        tx.fill(&mut out, 1 << 20, now);
        report(&mut tx, state::RUNNING, 1000, 9000);
        assert!(matches!(request(&mut tx, now), Some(Request::Stop)));
        // The first answer to STOP is lost; the final report comes first.
        report(&mut tx, 0, 1000, 9000); // IDLE
        tx.stopped();
        let end = tx.events.pop_front().unwrap();
        assert_eq!(end, TxEvent::Ended { index: 1000 });
        assert!(tx.ends.is_empty());
        assert!(tx.events.is_empty());
    }

    #[test]
    fn frames_carry_multiples_of_512_bytes_and_stay_below_the_credit() {
        let mut tx = run();
        let now = Instant::now();
        push(&mut tx, 100, false);
        assert!(matches!(request(&mut tx, now), Some(Request::Start(_))));
        tx.started(Ok(()));
        report(&mut tx, state::PREBUF, 0, 3000);
        let mut out = Vec::new();
        tx.fill(&mut out, 1 << 20, now);
        assert!(out.is_empty(), "a short frame waits");
        push(&mut tx, 20_000, false);
        tx.fill(&mut out, 1 << 20, now);
        let t = tx.active.as_ref().unwrap();
        assert_eq!(t.credit.sent, 23 * 128);
        let mut rx = wire::Receiver::new(4096);
        let mut frames = 0;
        rx.feed(&out, true, &mut |f| {
            assert!(f.payload.len().is_multiple_of(UNIT));
            assert!(f.payload.len() <= 2048);
            frames += 1;
        });
        assert!(frames > 1);
    }

    #[test]
    fn a_writer_that_stops_leaves_no_samples_behind() {
        let mut tx = transmitting();
        report(&mut tx, state::RUNNING, 0, 9000);
        let mut out = Vec::new();
        let now = Instant::now();
        tx.fill(&mut out, 1 << 20, now);
        // 20000 bytes: 39 times 512 and 32.
        assert_eq!(tx.taken, 39 * 512);
        tx.fill(&mut out, 1 << 20, now + STALE);
        assert_eq!(tx.taken, tx.pushed);
        assert_eq!(tx.active.as_ref().unwrap().real_end, 5000);
    }

    #[test]
    fn the_last_frame_goes_again_while_the_output_does_not_begin() {
        let mut tx = transmitting();
        report(&mut tx, state::PREBUF, 0, 3000);
        let now = Instant::now();
        let mut out = Vec::new();
        tx.fill(&mut out, 1 << 20, now);
        let last = tx.active.as_ref().unwrap().last.clone();
        assert!(out.ends_with(&last) && !last.is_empty());
        out.clear();
        tx.fill(&mut out, 1 << 20, now + RESEND / 2);
        assert_eq!(out, [0u8; 0]);
        for n in 1..=2 {
            out.clear();
            tx.fill(&mut out, 1 << 20, now + RESEND * n);
            assert_eq!(out, last);
        }
        assert_eq!(tx.active.as_ref().unwrap().credit.sent, 23 * 128);
        // Not once the output runs.
        report(&mut tx, state::RUNNING, 0, 3000);
        out.clear();
        tx.fill(&mut out, 1 << 20, now + RESEND * 4);
        assert_eq!(out, [0u8; 0]);
    }

    #[test]
    fn a_failed_transmission_fails_the_stream_and_underruns_are_events() {
        let mut tx = run();
        let now = Instant::now();
        push(&mut tx, 8000, false);
        request(&mut tx, now);
        tx.started(Ok(()));
        let tag = tag(&tx);
        tx.report(&Report {
            tag,
            state: state::RUNNING,
            index: 10,
            second: 100,
            underrun: 3,
            lost: 1,
        });
        assert_eq!(tx.events.pop_front(), Some(TxEvent::Underrun { index: 10 }));
        // A report of another transmission is ignored.
        assert!(!tx.report(&Report {
            tag: tag.wrapping_add(9),
            ..Report::default()
        }));
        report(&mut tx, state::SILENT, 10, 100);
        assert!(tx.error.is_some());
        assert!(request(&mut tx, now).is_none());
    }
}
