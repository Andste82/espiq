//! The TX loop: samples that are loaded into the device first and then
//! repeated without a gap (5.3, 7.1), and [`TxLoop`].

use crate::connection::Connection;
use crate::wire::{self, Report, kind, state};
use crate::{Error, Format, Result};
use std::sync::Arc;
use std::time::{Duration, Instant};

/// The output does not begin although everything is sent: the last frame goes
/// again after this long (7.1).
const RESEND: Duration = Duration::from_millis(200);
/// A host without samples to send says this often that it is there (7.4).
const ALIVE: Duration = Duration::from_millis(200);

/// A loop in the shared state.
pub(crate) struct LoopRun {
    tag: u32,
    format: Format,
    data: Vec<u8>,
    /// The longest payload, whole groups.
    frame_bytes: usize,
    checked: bool,
    /// Bytes sent.
    sent: usize,
    credit: u64,
    pub state: u8,
    /// Samples the device misses.
    pub lost: u64,
    failed: bool,
    last: Vec<u8>,
    last_frame: Instant,
}

impl LoopRun {
    pub(crate) fn new(
        tag: u32,
        format: Format,
        data: Vec<u8>,
        frame_bytes: usize,
        checked: bool,
    ) -> LoopRun {
        LoopRun {
            tag,
            format,
            data,
            frame_bytes: frame_bytes - frame_bytes % format.group_bytes(),
            checked,
            sent: 0,
            credit: 0,
            state: state::PREBUF,
            lost: 0,
            failed: false,
            last: Vec::new(),
            last_frame: Instant::now(),
        }
    }

    /// Whether the device should send reports.
    pub(crate) fn reporting(&self) -> bool {
        !self.failed && matches!(self.state, state::PREBUF | state::RUNNING)
    }

    /// No report for 1 s, and the device answers: the loop is gone (6.2).
    pub(crate) fn lose(&mut self) {
        self.failed = true;
    }

    pub(crate) fn report(&mut self, r: &Report) -> bool {
        if r.tag != self.tag || !self.reporting() {
            return false;
        }
        self.state = r.state;
        self.credit = r.second;
        self.lost = r.lost;
        true
    }

    /// Whether a `PING` is due.
    pub(crate) fn silent(&self, now: Instant) -> bool {
        self.state == state::RUNNING && !self.failed && now.duration_since(self.last_frame) >= ALIVE
    }

    /// The `PING` went out.
    pub(crate) fn spoke(&mut self, now: Instant) {
        self.last_frame = now;
    }

    /// Puts `DATA` frames of about `budget` bytes behind `out`.
    pub(crate) fn fill(&mut self, out: &mut Vec<u8>, budget: usize, now: Instant) {
        if self.state != state::PREBUF || self.failed {
            return;
        }
        let start = out.len();
        while out.len() - start < budget {
            let rest = self.data.get(self.sent..).unwrap_or_default();
            let payload = rest.get(..self.frame_bytes).unwrap_or(rest);
            let index = self.format.samples_in(self.sent);
            if payload.is_empty() || index + self.format.samples_in(payload.len()) > self.credit {
                break;
            }
            let aux = (index & 0xFF_FFFF) as u32;
            self.last.clear();
            wire::encode(&mut self.last, kind::DATA, 1, aux, payload, !self.checked);
            self.sent += payload.len();
            out.extend_from_slice(&self.last);
            self.last_frame = now;
        }
        if self.sent == self.data.len() && now.duration_since(self.last_frame) >= RESEND {
            out.extend_from_slice(&self.last);
            self.last_frame = now;
        }
    }

    /// Bytes sent.
    pub(crate) fn sent(&self) -> usize {
        self.sent
    }

    /// The error of a loop that failed.
    pub(crate) fn check(&self) -> Result<()> {
        self.end().unwrap_or(Ok(()))
    }

    /// `Some`: the loop has ended, well or not.
    fn end(&self) -> Option<Result<()>> {
        if self.failed {
            return Some(Err(Error::Device(crate::connection::LOST.to_owned())));
        }
        match self.state {
            state::PREBUF | state::RUNNING => None,
            state::FAULT | state::SILENT => Some(Err(Error::Device(format!(
                "the transmission ended with state {}",
                self.state
            )))),
            _ => Some(Ok(())),
        }
    }
}

/// A loop that is being transmitted. Dropping it switches the transmitter off.
pub struct TxLoop {
    pub(crate) conn: Arc<Connection>,
    pub(crate) generation: u64,
}

impl core::fmt::Debug for TxLoop {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("TxLoop").finish_non_exhaustive()
    }
}

impl TxLoop {
    /// Waits until all repeats are done, for up to `time`; returns whether
    /// they are.
    ///
    /// # Errors
    /// The error of a failed transmission or connection.
    pub fn wait(&self, time: Duration) -> Result<bool> {
        let started = Instant::now();
        let mut st = self.conn.state();
        loop {
            if let Some(e) = &st.failed {
                return Err(e.clone());
            }
            let generation = st.generation;
            let Some(run) = st
                .tx_loop
                .as_ref()
                .filter(|_| generation == self.generation)
            else {
                return Ok(true);
            };
            if let Some(end) = run.end() {
                return end.map(|()| true);
            }
            let Some(rest) = time.checked_sub(started.elapsed()).filter(|d| !d.is_zero()) else {
                return Ok(false);
            };
            st = self.conn.wait(st, rest.min(Duration::from_millis(50)));
        }
    }
}

impl Drop for TxLoop {
    fn drop(&mut self) {
        crate::device::end_stream(&self.conn, self.generation);
    }
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    fn stat(st: u8, credit: u64) -> Report {
        Report {
            tag: 1,
            state: st,
            second: credit,
            ..Report::default()
        }
    }

    #[test]
    fn a_loop_is_loaded_below_the_credit_and_its_last_frame_goes_again() {
        let mut run = LoopRun::new(1, Format::Ci16, vec![7; 4000], 1024, true);
        let (now, mut out) = (Instant::now(), Vec::new());
        run.fill(&mut out, usize::MAX, now);
        assert!(out.is_empty(), "no credit yet");
        assert!(run.report(&stat(state::PREBUF, 600)));
        run.fill(&mut out, usize::MAX, now);
        assert_eq!(run.sent, 2048);
        run.report(&stat(state::PREBUF, 1000));
        run.fill(&mut out, usize::MAX, now);
        assert_eq!(run.sent, 4000);
        out.clear();
        run.fill(&mut out, usize::MAX, now + RESEND / 2);
        assert!(out.is_empty());
        run.fill(&mut out, usize::MAX, now + RESEND);
        assert_eq!(out.len(), wire::HDR + 4000 - 3 * 1024);
        // It plays: silence is broken with a PING, nothing is sent again.
        out.clear();
        run.report(&stat(state::RUNNING, 1000));
        run.fill(&mut out, usize::MAX, now + RESEND * 4);
        assert!(out.is_empty() && run.silent(now + RESEND * 4));
        assert!(run.end().is_none());
        run.report(&stat(state::ENDED, 1000));
        assert!(run.end().unwrap().is_ok() && !run.silent(now + RESEND * 4));
    }
}
