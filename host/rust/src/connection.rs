//! The connection to one device: one command at a time with its repeats
//! (4.2), and the I/O thread of a running stream.
//!
//! Whoever holds the transport pumps it: the caller while no stream runs,
//! the I/O thread while one does. A pump sends the command that is due and
//! the samples the TX stream may send, receives, and dispatches the frames
//! into the shared state. The caller of a command waits for its answer, so
//! there is one command slot and no queue: callers take turns, and the
//! answer is kept with the sequence number of its command, so that a command
//! of the I/O thread cannot take or drop the answer of a caller.

use crate::rx::RxRun;
use crate::transport::{Properties, Transport};
use crate::tx::{Request, TxRun};
use crate::tx_loop::LoopRun;
use crate::wire::{self, Frame, Receiver, kind, op};
use crate::{Error, Result};
use std::collections::VecDeque;
use std::sync::{Condvar, Mutex, MutexGuard, PoisonError};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

/// A command is repeated after this long without an answer (4.2).
pub(crate) const COMMAND_TIMEOUT: Duration = Duration::from_millis(500);
/// The same for a transmission, its `START` included: a lost command must not end in the
/// dead-man rule (7.4).
const TX_REPEAT: Duration = Duration::from_millis(150);
/// The same for `START` of a reception.
pub(crate) const START_TIMEOUT: Duration = Duration::from_secs(3);
/// Sends of one command before it fails.
const TRIES: u8 = 4;
/// The line was silent this long: a frame without CRC that waits for the
/// next header counts (3.3 step 4).
const SILENCE: Duration = Duration::from_millis(10);
/// A pause this long inside a frame: its rest was lost (3.3 step 3).
const CUT: Duration = Duration::from_millis(100);
/// A running stream without a report for this long is asked with a `PING`
/// (6.2).
const REPORT_TIMEOUT: Duration = Duration::from_secs(1);
/// The error of a stream without reports whose device still answers (6.2).
pub(crate) const LOST: &str = "the stream was lost: no report for 1 s";
/// A port that takes no byte for this long has failed.
const WRITE_TIMEOUT: Duration = Duration::from_secs(1);
/// How long one pump of the I/O thread waits for the line.
const THREAD_WAIT: Duration = Duration::from_millis(5);

/// Texts of the device that are kept until somebody takes them.
const LOG_LINES: usize = 100;

/// A text the device has sent, for display.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LogLine {
    /// 0 error, 1 warning, 2 info, 3 debug.
    pub level: u8,
    /// The text.
    pub text: String,
}

/// The longest payload of `DATA` to the host (3.4).
pub(crate) fn longest_payload(p: &Properties) -> usize {
    p.packet.map_or(wire::CONTROL_MAX, |_| wire::BULK_MAX)
}

/// The transport and what belongs to it: the receiver and the bytes on their
/// way out.
pub(crate) struct Io {
    pub transport: Box<dyn Transport>,
    pub receiver: Receiver,
    /// `INFO_MAX_PAYLOAD` (5.2), once it is known.
    pub max_payload: usize,
    input: Vec<u8>,
    out: Vec<u8>,
    out_pos: usize,
    last_input: Instant,
    last_write: Instant,
}

impl Io {
    pub(crate) fn new(transport: Box<dyn Transport>) -> Io {
        let now = Instant::now();
        let longest = longest_payload(&transport.properties());
        Io {
            transport,
            receiver: Receiver::new(longest),
            max_payload: 0,
            input: vec![0; 65536],
            out: Vec::new(),
            out_pos: 0,
            last_input: now,
            last_write: now,
        }
    }

    /// Ends the transfer of the frame in `out` with a packet of `packet`
    /// bytes that is not full, by one byte 0, unless the frame has the full
    /// length (2.1).
    fn end_transfer(&mut self, packet: usize) {
        let n = self.out.len();
        if n > 0 && n.is_multiple_of(packet) && n != wire::HDR + self.max_payload {
            self.out.push(0);
        }
    }

    /// Whether every byte given to the transport is sent.
    pub(crate) fn drained(&self) -> bool {
        self.out_pos >= self.out.len()
    }
}

/// The command in the slot.
struct Pending {
    frame: Vec<u8>,
    seq: u16,
    opcode: u16,
    timeout: Duration,
    sent: Option<Instant>,
    tries: u8,
    /// Sends before it fails.
    limit: u8,
    origin: Origin,
}

/// Who sent a command.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Origin {
    Caller,
    /// The `PING` of a stream without reports (6.2).
    Ping,
    /// `START` and `STOP` of a transmission.
    TxStart,
    TxStop,
}

/// The answer to a command.
#[derive(Debug)]
pub(crate) struct Reply {
    pub status: u16,
    pub data: Vec<u8>,
}

/// What the caller and the I/O thread share.
#[derive(Default)]
pub(crate) struct State {
    seq: u16,
    /// The last tag of a `START`; every `START` takes a new one (6.1).
    tag: u32,
    cmd: Option<Pending>,
    /// The answer to the command of a caller, with its sequence number.
    reply: Option<(u16, Result<Reply>)>,
    /// The connection failed; every later call returns this.
    pub failed: Option<Error>,
    /// Asks the I/O thread to end once no command is in the slot.
    stop: bool,
    /// Counts the streams, so that a stream handle acts only on its own.
    pub generation: u64,
    pub rx: Option<RxRun>,
    pub tx: Option<TxRun>,
    pub tx_loop: Option<LoopRun>,
    pub log: VecDeque<LogLine>,
    last_report: Option<Instant>,
}

impl State {
    fn give_up(&mut self, origin: Origin, seq: u16) {
        match origin {
            Origin::Caller => {
                self.reply = Some((
                    seq,
                    Err(Error::Timeout(
                        "the device did not answer the command".to_owned(),
                    )),
                ));
            }
            Origin::Ping => self.fail(Error::Disconnected(
                "the stream sent no report for 1 s and the device does not answer".to_owned(),
            )),
            Origin::TxStart | Origin::TxStop => self.fail(Error::Disconnected(
                "the device does not answer during the transmission".to_owned(),
            )),
        }
    }

    pub(crate) fn fail(&mut self, e: Error) {
        if self.failed.is_none() {
            self.failed = Some(e);
        }
    }

    /// Whether a stream runs and should send reports.
    fn reporting(&self) -> bool {
        self.rx.as_ref().is_some_and(RxRun::reporting) || self.transmitting()
    }

    /// Whether a transmission runs, on which the dead-man rule acts (7.4).
    fn transmitting(&self) -> bool {
        self.tx.as_ref().is_some_and(TxRun::reporting)
            || self.tx_loop.as_ref().is_some_and(LoopRun::reporting)
    }

    pub(crate) fn has_stream(&self) -> bool {
        self.rx.is_some() || self.tx.is_some() || self.tx_loop.is_some()
    }

    /// Forgets the stream.
    pub(crate) fn clear(&mut self) {
        self.rx = None;
        self.tx = None;
        self.tx_loop = None;
    }

    /// Puts the next frames to send behind `out`, which holds `pending`
    /// unsent bytes: a due command or its repeat, then the samples the TX
    /// stream may send, up to `budget` bytes in all.
    fn outgoing(&mut self, out: &mut Vec<u8>, pending: usize, budget: usize, now: Instant) {
        if self.cmd.is_none() {
            if self.reporting()
                && self
                    .last_report
                    .is_some_and(|t| now.duration_since(t) >= REPORT_TIMEOUT)
            {
                self.submit(op::PING, &[], COMMAND_TIMEOUT, Origin::Ping);
            } else if let Some(run) = self.tx_loop.as_mut().filter(|r| r.silent(now)) {
                run.spoke(now);
                self.submit(op::PING, &[], COMMAND_TIMEOUT, Origin::Ping);
            } else if let Some(r) = {
                let tag = &mut self.tag;
                self.tx.as_mut().and_then(|tx| tx.request(now, tag))
            } {
                match r {
                    Request::Start(args) => {
                        self.last_report = Some(now);
                        self.submit(op::START, &args, START_TIMEOUT, Origin::TxStart);
                    }
                    Request::Stop => self.submit(op::STOP, &[], COMMAND_TIMEOUT, Origin::TxStop),
                }
            }
        }
        let before = out.len();
        if let Some(c) = &mut self.cmd
            && c.sent.is_none_or(|t| now.duration_since(t) >= c.timeout)
        {
            if c.tries >= c.limit {
                let (origin, seq) = (c.origin, c.seq);
                self.cmd = None;
                self.give_up(origin, seq);
            } else {
                out.extend_from_slice(&c.frame);
                c.sent = Some(now);
                c.tries += 1;
            }
        }
        let used = pending + out.len() - before;
        if let Some(tx) = &mut self.tx
            && used < budget
        {
            tx.fill(out, budget - used, now);
        }
        if let Some(run) = &mut self.tx_loop
            && used < budget
        {
            run.fill(out, budget - used, now);
        }
    }

    fn submit(&mut self, opcode: u16, args: &[u8], timeout: Duration, origin: Origin) {
        self.submit_with(opcode, args, timeout, origin, TRIES);
    }

    /// Takes the answer to the command with `seq`, if it came.
    fn take_reply(&mut self, seq: u16) -> Option<Result<Reply>> {
        match self.reply.take() {
            Some((s, r)) if s == seq => Some(r),
            // The answer of an earlier caller that is gone: dropped.
            _ => None,
        }
    }

    fn submit_with(
        &mut self,
        opcode: u16,
        args: &[u8],
        timeout: Duration,
        origin: Origin,
        mut limit: u8,
    ) -> u16 {
        // The same time in all, in shorter steps.
        let mut timeout = timeout;
        if origin == Origin::TxStart || self.transmitting() {
            limit = (timeout * u32::from(limit)).div_duration_f32(TX_REPEAT) as u8;
            timeout = TX_REPEAT;
        }
        self.seq = self.seq.wrapping_add(1);
        let mut payload = Vec::with_capacity(2 + args.len());
        payload.extend_from_slice(&opcode.to_le_bytes());
        payload.extend_from_slice(args);
        let mut frame = Vec::new();
        wire::encode(
            &mut frame,
            kind::CMD,
            0,
            u32::from(self.seq),
            &payload,
            true,
        );
        self.cmd = Some(Pending {
            frame,
            seq: self.seq,
            opcode,
            timeout,
            sent: None,
            tries: 0,
            limit,
            origin,
        });
        self.seq
    }

    fn on_frame(&mut self, f: &Frame<'_>, now: Instant) {
        match f.kind {
            kind::RSP => self.on_reply(f, now),
            kind::SINFO => {
                if let (Some(rx), Some(r)) = (&mut self.rx, wire::Report::parse(f.kind, f.payload))
                    && rx.report(&r)
                {
                    self.last_report = Some(now);
                }
            }
            kind::TXSTAT => {
                if let Some(r) = wire::Report::parse(f.kind, f.payload)
                    && (self.tx.as_mut().is_some_and(|tx| tx.report(&r))
                        || self.tx_loop.as_mut().is_some_and(|run| run.report(&r)))
                {
                    self.last_report = Some(now);
                }
            }
            kind::LOG => {
                if let Some((level, text)) = f.payload.split_first() {
                    if self.log.len() >= LOG_LINES {
                        self.log.pop_front();
                    }
                    self.log.push_back(LogLine {
                        level: *level,
                        text: String::from_utf8_lossy(text).into_owned(),
                    });
                }
            }
            kind::DATA if f.sid == 0 => {
                if let Some(rx) = &mut self.rx {
                    rx.data(f.aux, f.payload);
                }
            }
            _ => {}
        }
    }

    fn on_reply(&mut self, f: &Frame<'_>, now: Instant) {
        let Some(c) = &self.cmd else {
            return;
        };
        let (Some(opcode), Some(status)) = (wire::u16_at(f.payload, 0), wire::u16_at(f.payload, 2))
        else {
            return;
        };
        if (f.aux & 0xFFFF) as u16 != c.seq {
            return;
        }
        let (origin, seq) = (c.origin, c.seq);
        let result = if opcode == c.opcode {
            Ok(Reply {
                status,
                data: f.payload.get(4..).unwrap_or_default().to_vec(),
            })
        } else {
            Err(Error::Device(format!(
                "the answer to opcode {} is one of opcode {opcode}",
                c.opcode
            )))
        };
        self.cmd = None;
        match origin {
            Origin::Caller => self.reply = Some((seq, result)),
            // The device lives, but a report that came meanwhile is all
            // that keeps the stream (6.2).
            Origin::Ping => {
                if self
                    .last_report
                    .is_none_or(|t| now.duration_since(t) >= REPORT_TIMEOUT)
                {
                    if let Some(rx) = &mut self.rx {
                        rx.lose();
                    }
                    if let Some(tx) = &mut self.tx {
                        tx.lose();
                    }
                    if let Some(run) = &mut self.tx_loop {
                        run.lose();
                    }
                }
            }
            Origin::TxStart => {
                let started = result.and_then(|r| match r.status {
                    wire::status::OK => Ok(()),
                    s => Err(crate::error::status_error("START", s)),
                });
                if let Some(tx) = &mut self.tx {
                    tx.started(started);
                }
            }
            Origin::TxStop => {
                if let Some(tx) = &mut self.tx {
                    tx.stopped();
                }
            }
        }
    }

    /// A new tag for a `START`.
    pub(crate) fn next_tag(&mut self) -> u32 {
        self.tag = self.tag.wrapping_add(1);
        self.tag
    }

    /// A stream begins: its reports are awaited from now.
    pub(crate) fn begin(&mut self) {
        self.generation += 1;
        self.last_report = Some(Instant::now());
    }
}

/// Who has the transport.
enum Slot {
    Idle(Io),
    Thread(JoinHandle<Io>),
    Gone,
}

/// One device: the transport and the shared state.
pub(crate) struct Connection {
    /// Held by a caller from its command until it has the answer.
    caller: Mutex<()>,
    io: Mutex<Slot>,
    state: Mutex<State>,
    pub cond: Condvar,
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(PoisonError::into_inner)
}

/// One pump: sends what is due, receives for up to `wait`, dispatches.
fn pump(io: &mut Io, conn: &Connection, wait: Duration) -> Result<()> {
    let now = Instant::now();
    let properties = io.transport.properties();
    let max = properties.max_write.max(1);
    let receiving = {
        let mut st = conn.state();
        if let Some(e) = &st.failed {
            return Err(e.clone());
        }
        if io.drained() {
            io.out.clear();
            io.out_pos = 0;
        }
        let pending = io.out.len() - io.out_pos;
        match properties.packet {
            None => st.outgoing(&mut io.out, pending, max, now),
            // One frame at a time: with a budget of one byte the first frame
            // is the last.
            Some(packet) if pending == 0 => {
                st.outgoing(&mut io.out, 0, 1, now);
                io.end_transfer(packet);
            }
            Some(_) => {}
        }
        st.rx.as_ref().is_some_and(RxRun::reporting)
    };
    io.transport.receiving(receiving);
    let end = match properties.packet {
        None => io.out.len().min(io.out_pos + max),
        Some(_) => io.out.len(),
    };
    let out = io.out.get(io.out_pos..end).unwrap_or_default();
    // Before the exchange: a pause of this thread is not one of the line.
    let silent = Instant::now().duration_since(io.last_input);
    let progress = match io.transport.exchange(out, &mut io.input, wait) {
        Ok(p) => p,
        Err(e) => {
            conn.state().fail(e.clone());
            conn.cond.notify_all();
            return Err(e);
        }
    };
    let now = Instant::now();
    io.out_pos += progress.written;
    if progress.written > 0 || io.drained() {
        io.last_write = now;
    } else if now.duration_since(io.last_write) >= WRITE_TIMEOUT {
        let e = Error::Timeout("the device takes no bytes".to_owned());
        conn.state().fail(e.clone());
        conn.cond.notify_all();
        return Err(e);
    }
    let idle = progress.read == 0 && now.duration_since(io.last_input) >= SILENCE;
    if progress.read > 0 {
        io.last_input = now;
    }
    if progress.read > 0 || idle {
        let mut st = conn.state();
        let input = io.input.get(..progress.read).unwrap_or_default();
        io.receiver.feed(input, idle, &mut |f| st.on_frame(&f, now));
        if idle && silent >= CUT {
            io.receiver.cut(&mut |f| st.on_frame(&f, now));
        }
    }
    conn.cond.notify_all();
    Ok(())
}

impl Connection {
    pub(crate) fn new(transport: Box<dyn Transport>, seq: u16, tag: u32) -> Connection {
        Connection {
            caller: Mutex::new(()),
            io: Mutex::new(Slot::Idle(Io::new(transport))),
            state: Mutex::new(State {
                seq,
                tag,
                ..State::default()
            }),
            cond: Condvar::new(),
        }
    }

    pub(crate) fn state(&self) -> MutexGuard<'_, State> {
        lock(&self.state)
    }

    /// Runs `f` on the transport while no stream runs.
    pub(crate) fn with_io<T>(&self, f: impl FnOnce(&mut Io) -> T) -> Result<T> {
        match &mut *lock(&self.io) {
            Slot::Idle(io) => Ok(f(io)),
            _ => Err(Error::InvalidState("a stream runs".to_owned())),
        }
    }

    /// Receives without a thread while `running` says so.
    pub(crate) fn pump_while(&self, running: impl Fn(&State) -> bool) -> Result<()> {
        let mut slot = lock(&self.io);
        let Slot::Idle(io) = &mut *slot else {
            return Err(Error::InvalidState("a stream runs".to_owned()));
        };
        while running(&self.state()) {
            pump(io, self, Duration::from_millis(20))?;
        }
        Ok(())
    }

    /// Sends a command and waits for its answer, repeating it as 4.2 says.
    pub(crate) fn command(&self, opcode: u16, args: &[u8], timeout: Duration) -> Result<Reply> {
        self.command_with(opcode, args, timeout, TRIES)
    }

    /// The same with `tries` sends at most.
    pub(crate) fn command_with(
        &self,
        opcode: u16,
        args: &[u8],
        timeout: Duration,
        tries: u8,
    ) -> Result<Reply> {
        // One caller at a time: the slot is free for it once the command of
        // the I/O thread in it is done.
        let _turn = lock(&self.caller);
        loop {
            let mut slot = lock(&self.io);
            match &mut *slot {
                Slot::Idle(io) => {
                    let seq =
                        self.state()
                            .submit_with(opcode, args, timeout, Origin::Caller, tries);
                    loop {
                        if let Some(r) = self.state().take_reply(seq) {
                            return r;
                        }
                        pump(io, self, Duration::from_millis(20))?;
                    }
                }
                Slot::Gone => {
                    return Err(self.state().failed.clone().unwrap_or_else(|| {
                        Error::Disconnected("the connection is closed".to_owned())
                    }));
                }
                Slot::Thread(_) => {}
            }
            // The I/O lock is held while the command goes into the slot, so
            // that `join` cannot end the thread in between: the thread then
            // runs until the command is answered or has failed.
            let mut st = self.state();
            if let Some(e) = &st.failed {
                return Err(e.clone());
            }
            if st.stop || st.cmd.is_some() {
                drop(slot);
                drop(self.wait(st, Duration::from_millis(20)));
                continue;
            }
            let seq = st.submit_with(opcode, args, timeout, Origin::Caller, tries);
            // Otherwise the command would wait for the next samples.
            if let Slot::Thread(h) = &*slot {
                h.thread().unpark();
            }
            drop(slot);
            loop {
                if let Some(r) = st.take_reply(seq) {
                    return r;
                }
                if let Some(e) = &st.failed {
                    return Err(e.clone());
                }
                st = self.wait(st, Duration::from_millis(50));
            }
        }
    }

    /// A command whose status must be `OK`; returns its results.
    pub(crate) fn ok(&self, opcode: u16, args: &[u8], what: &str) -> Result<Vec<u8>> {
        let timeout = if opcode == op::START {
            START_TIMEOUT
        } else {
            COMMAND_TIMEOUT
        };
        let r = self.command(opcode, args, timeout)?;
        if r.status == wire::status::OK {
            Ok(r.data)
        } else {
            Err(crate::error::status_error(what, r.status))
        }
    }

    pub(crate) fn wait<'a>(&self, st: MutexGuard<'a, State>, d: Duration) -> MutexGuard<'a, State> {
        self.cond
            .wait_timeout(st, d)
            .map_or_else(|e| e.into_inner().0, |(g, _)| g)
    }

    /// Hands the transport to an I/O thread.
    pub(crate) fn spawn(self: &std::sync::Arc<Self>, name: &str) -> Result<()> {
        let mut slot = lock(&self.io);
        let Slot::Idle(mut io) = std::mem::replace(&mut *slot, Slot::Gone) else {
            return Err(Error::InvalidState("a stream runs".to_owned()));
        };
        let conn = std::sync::Arc::clone(self);
        let spawned = std::thread::Builder::new()
            .name(name.to_owned())
            .spawn(move || {
                while pump(&mut io, &conn, THREAD_WAIT).is_ok() {
                    let st = conn.state();
                    if st.stop && st.cmd.is_none() {
                        break;
                    }
                }
                io
            });
        match spawned {
            Ok(h) => {
                *slot = Slot::Thread(h);
                Ok(())
            }
            Err(e) => {
                let e = Error::Device(format!("cannot start the I/O thread: {e}"));
                self.state().fail(e.clone());
                Err(e)
            }
        }
    }

    /// Ends the I/O thread, once its command is answered, and takes the
    /// transport back.
    pub(crate) fn join(&self) {
        let mut slot = lock(&self.io);
        if !matches!(&*slot, Slot::Thread(_)) {
            return;
        }
        self.state().stop = true;
        self.cond.notify_all();
        if let Slot::Thread(h) = std::mem::replace(&mut *slot, Slot::Gone) {
            match h.join() {
                Ok(io) => *slot = Slot::Idle(io),
                Err(_) => self
                    .state()
                    .fail(Error::Device("the I/O thread panicked".to_owned())),
            }
        }
        self.state().stop = false;
        self.cond.notify_all();
    }
}

/// The rate of a UART after a reset (2.1).
const START_RATE: u32 = 921_600;
/// Opening a UART can reset the board: it answers once it has booted.
const BOOT_TIME: Duration = Duration::from_millis(2500);
/// The first wait for the answer of a `PING` at one rate; it grows by half
/// of it with every round.
const SEARCH_WAIT: Duration = Duration::from_millis(100);
/// The device changes its rate this long after its answer to `LINK_BAUD`.
const SWITCH_TIME: Duration = Duration::from_millis(30);
/// A device that hears nothing valid at a new rate is back at the old one
/// after this long (2.4).
const BACK_TIME: Duration = Duration::from_millis(700);
/// Long `PING`s without a fault that make a new rate good.
const LINE_CHECKS: usize = 24;

/// A generator of the bytes of the line check (xorshift).
struct Noise(u64);

impl Noise {
    fn bytes(&mut self, n: usize) -> Vec<u8> {
        (0..n)
            .map(|_| {
                self.0 ^= self.0 << 13;
                self.0 ^= self.0 >> 7;
                self.0 ^= self.0 << 17;
                self.0 as u8
            })
            .collect()
    }
}

impl Connection {
    /// Runs `f` on the line rate of the transport, if it has one.
    fn on_line<T>(&self, f: impl FnOnce(&mut dyn crate::transport::LineRate) -> T) -> Option<T> {
        self.with_io(|io| io.transport.line().map(f)).ok().flatten()
    }

    /// The rate of the line, if the transport has one.
    pub(crate) fn line_rate(&self) -> Option<u32> {
        self.on_line(|l| l.rate())
    }

    /// Sets the rate of the host's side and forgets what came or waited at
    /// the old one; `false` if the port cannot do it. A bridge can get stuck
    /// at a rate it cannot do: that is no fault of the port at the next one.
    fn host_rate(&self, baud: u32) -> Result<bool> {
        self.with_io(|io| {
            let Some(line) = io.transport.line() else {
                return Ok(false);
            };
            match line.set_rate(baud) {
                Ok(()) => {
                    line.flush();
                    io.receiver.reset();
                    io.out.clear();
                    io.out_pos = 0;
                    io.last_write = Instant::now();
                    let mut st = self.state();
                    if matches!(st.failed, Some(Error::Timeout(_))) {
                        st.failed = None;
                    }
                    Ok(true)
                }
                Err(Error::Unsupported(_)) => Ok(false),
                Err(e) => Err(e),
            }
        })?
    }

    /// Whether the device answers a `PING` with `token` within `wait`, once.
    fn answers(&self, token: &[u8], wait: Duration) -> Result<bool> {
        match self.command_with(op::PING, token, wait, 1) {
            Ok(r) => Ok(r.status == wire::status::OK && r.data == token),
            Err(Error::Timeout(_)) => Ok(false),
            Err(e) => Err(e),
        }
    }

    /// Looks for the device until it answers, for the time a board needs to
    /// boot: at 921 600 baud, and between two tries there at one of the
    /// `others`. A device whose link was its other port does not answer the
    /// first `PING` (2.4).
    fn find(&self, others: &[u32], token: &[u8]) -> Result<u32> {
        let start = Instant::now();
        let mut wait = SEARCH_WAIT;
        loop {
            for &other in others {
                for rate in [START_RATE, other] {
                    if self.host_rate(rate)? && self.answers(token, wait)? {
                        return Ok(rate);
                    }
                }
            }
            if start.elapsed() >= BOOT_TIME {
                // Nothing to take back to this rate when the port closes.
                self.host_rate(START_RATE)?;
                return Err(Error::Timeout(format!(
                    "no ESPIQ device answered at {START_RATE} or {others:?} baud"
                )));
            }
            wait += SEARCH_WAIT / 2;
        }
    }

    /// The line at its new rate: the longest `PING`s, none repeated. Some
    /// drivers and USB tunnels lose bytes only of long frames.
    fn line_is_good(&self, noise: &mut Noise) -> Result<bool> {
        for _ in 0..LINE_CHECKS {
            if !self.answers(&noise.bytes(wire::PING_MAX), SEARCH_WAIT)? {
                return Ok(false);
            }
        }
        Ok(true)
    }

    /// Asks the device for a rate; `Ok(Some(status))` with its answer.
    fn link_baud(&self, baud: u32) -> Result<Option<u16>> {
        match self.command(op::LINK_BAUD, &baud.to_le_bytes(), COMMAND_TIMEOUT) {
            Ok(r) => Ok(Some(r.status)),
            Err(Error::Timeout(_)) => Ok(None),
            Err(e) => Err(e),
        }
    }

    /// 2.4 on a UART: finds the device at 921 600 baud or at a rate an
    /// earlier host may have left, stops what runs, and raises the rate to
    /// the best one that bridge, line and device can do. Nothing on a
    /// transport without a line rate. Before `GET_INFO`: a change of the
    /// rate resets the settings, and the capabilities can be others.
    pub(crate) fn link(&self, seed: u64) -> Result<()> {
        let Some((candidates, fixed)) = self.on_line(|l| (l.candidates(), l.fixed())) else {
            return Ok(());
        };
        let mut noise = Noise(seed | 1);
        let token = noise.bytes(8);
        // The device is at 921 600 baud (2.2), or where a host that did not
        // close the port left it: at a rate this host would choose or at the
        // fixed one.
        let mut search = Vec::new();
        for c in candidates.iter().chain(&fixed) {
            if *c != START_RATE && !search.contains(c) {
                search.push(*c);
            }
        }
        if search.is_empty() {
            search.push(START_RATE);
        }
        let mut now = self.find(&search, &token)?;
        let stopped = self.command(op::STOP, &[], COMMAND_TIMEOUT)?;
        if stopped.status != wire::status::OK {
            return Err(crate::error::status_error("STOP", stopped.status));
        }
        // The fixed rate is the only target.
        let tuned = self.on_line(|l| l.tune()).unwrap_or_default();
        let targets = fixed.map_or(tuned, |b| vec![b]);
        for &to in &targets {
            if to == now {
                return Ok(());
            }
            // Asks the bridge first; nothing is on the line.
            let can = self.host_rate(to)?;
            self.host_rate(now)?;
            if !can {
                continue;
            }
            match self.link_baud(to)? {
                Some(wire::status::OUT_OF_RANGE) => continue,
                Some(wire::status::OK) => {
                    self.host_rate(to)?;
                    std::thread::sleep(SWITCH_TIME);
                    self.host_rate(to)?;
                    if self.line_is_good(&mut noise)? {
                        return Ok(());
                    }
                    // If the device heard anything it stays at this rate:
                    // send it back.
                    self.link_baud(now)?;
                }
                // A device with a fixed rate.
                Some(_) => break,
                None => {}
            }
            std::thread::sleep(BACK_TIME);
            now = self.find(&search, &token)?;
        }
        if fixed.is_some() {
            return Err(Error::InvalidArgument(format!(
                "the line, the port or the device cannot do {targets:?} baud"
            )));
        }
        Ok(())
    }
}

impl Drop for Connection {
    /// Before the port closes, also after a failed opening, a device on a
    /// UART goes back to 921 600 baud: the next host looks for it only
    /// there (2.4). A failed connection sends nothing.
    fn drop(&mut self) {
        if self.line_rate().is_some_and(|r| r != START_RATE) {
            drop(self.link_baud(START_RATE));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn answer(st: &mut State, seq: u16, opcode: u16) {
        let mut payload = opcode.to_le_bytes().to_vec();
        payload.extend_from_slice(&wire::status::OK.to_le_bytes());
        let f = Frame {
            kind: kind::RSP,
            sid: 0,
            aux: u32::from(seq),
            payload: &payload,
            bytes: &[],
        };
        st.on_frame(&f, Instant::now());
    }

    #[test]
    fn a_command_of_the_thread_keeps_the_answer_of_the_caller() {
        let mut st = State::default();
        let seq = st.submit_with(op::SET, &[], COMMAND_TIMEOUT, Origin::Caller, TRIES);
        answer(&mut st, seq, op::SET);
        // The I/O thread takes the free slot before the caller wakes.
        st.submit(op::PING, &[], COMMAND_TIMEOUT, Origin::Ping);
        assert!(st.take_reply(seq).is_some_and(|r| r.is_ok()));
    }

    #[test]
    fn a_command_during_a_transmission_is_repeated_before_the_dead_man_time() {
        let times = |st: &mut State, opcode, timeout, origin| {
            let t0 = Instant::now();
            st.submit(opcode, &[], timeout, origin);
            let mut at = Vec::new();
            for ms in 0..13_000 {
                let mut out = Vec::new();
                st.outgoing(&mut out, 0, 0, t0 + Duration::from_millis(ms));
                if !out.is_empty() {
                    at.push(ms);
                }
            }
            at
        };
        let mut st = State::default();
        let stop = |st: &mut State| times(st, op::STOP, COMMAND_TIMEOUT, Origin::Caller);
        assert_eq!(stop(&mut st), [0, 500, 1000, 1500]);
        // The device counts from the START whose answer may be lost.
        let at = times(&mut st, op::START, START_TIMEOUT, Origin::TxStart);
        assert_eq!(at[..4], [0, 150, 300, 450]);
        assert_eq!(at.len(), 80);
        let mut st = State {
            tx: Some(crate::tx::tests::transmitting()),
            ..State::default()
        };
        let at = stop(&mut st);
        assert_eq!(at[..4], [0, 150, 300, 450]);
        assert_eq!(at.len(), 13);
    }

    #[test]
    fn an_answered_ping_without_a_report_loses_the_stream() {
        let rate = crate::Rate::new(1_000_000, 1).unwrap();
        let group = crate::Format::Ci16;
        let mut st = State {
            rx: Some(crate::rx::RxRun::new(1, rate, group, 1024, 0)),
            last_report: Instant::now().checked_sub(REPORT_TIMEOUT),
            ..State::default()
        };
        let mut out = Vec::new();
        st.outgoing(&mut out, 0, 0, Instant::now());
        let seq = st.cmd.as_ref().map(|c| c.seq).unwrap();
        answer(&mut st, seq, op::PING);
        assert!(st.failed.is_none());
        assert!(!st.reporting());
    }

    #[test]
    fn an_answer_goes_only_to_its_own_command() {
        let mut st = State::default();
        let first = st.submit_with(op::STOP, &[], COMMAND_TIMEOUT, Origin::Caller, TRIES);
        answer(&mut st, first, op::STOP);
        let second = st.submit_with(op::SET, &[], COMMAND_TIMEOUT, Origin::Caller, TRIES);
        assert!(st.take_reply(second).is_none());
        answer(&mut st, second, op::SET);
        assert!(st.take_reply(second).is_some());
    }
}
