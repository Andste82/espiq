//! The RX stream: the index of the samples (6.2), the queue between the I/O
//! thread and the reader, and [`RxStream`].

use crate::connection::{Connection, LOST};
use crate::wire::{self, Report, state};
use crate::{Error, Format, Rate, Result};
use std::collections::VecDeque;
use std::sync::Arc;
use std::time::{Duration, SystemTime};

/// The queue holds this much time of samples before it drops new ones.
const QUEUE_TIME: Duration = Duration::from_millis(500);
/// A read waits this long for samples before it fails with `Timeout`.
const READ_TIMEOUT: Duration = Duration::from_secs(3);

/// What happened before the first sample of a block.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Marks {
    /// Samples are missing before this block.
    pub gap: bool,
    /// They are missing because the program did not read them in time.
    pub overflow: bool,
    /// The centre frequency changed.
    pub retuned: bool,
}

/// What [`RxStream::read`] put into the buffer.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Block {
    /// The bytes, whole groups of the format.
    pub bytes: usize,
    /// The index of the first sample since the start of the stream.
    pub index: u64,
    /// What happened before it.
    pub marks: Marks,
    /// With the first block: when the host received a sample, and the index
    /// of that sample.
    pub clock: Option<(SystemTime, u64)>,
}

/// The index of the received samples, from the reports and the `aux` of the
/// frames.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct RxIndex {
    tag: u32,
    /// A report with the own tag arrived: `DATA` counts.
    open: bool,
    /// The index after the last sample.
    expected: u64,
    /// Samples are missing before the next frame.
    gap: bool,
    /// Centre frequency in Hz of the last report.
    pub freq: Option<u64>,
    /// The frequency changed: the next frame has the new one.
    retuned: bool,
    /// The state of the final report.
    pub end: Option<u8>,
}

impl RxIndex {
    pub(crate) fn new(tag: u32) -> RxIndex {
        RxIndex {
            tag,
            open: false,
            expected: 0,
            gap: false,
            freq: None,
            retuned: false,
            end: None,
        }
    }

    /// A `SINFO`; `false` if it belongs to another stream.
    pub(crate) fn report(&mut self, r: &Report) -> bool {
        if r.tag != self.tag || self.end.is_some() {
            return false;
        }
        if r.index > self.expected {
            self.expected = r.index;
            self.gap = true;
        }
        if self.freq.is_some_and(|f| f != r.second) {
            self.retuned = true;
        }
        self.freq = Some(r.second);
        self.open = matches!(r.state, state::RUNNING | state::PREBUF);
        if !self.open {
            self.end = Some(r.state);
        }
        true
    }

    /// A `DATA` frame of `samples` samples: its full index and the flags of
    /// its first sample, or `None` if it is discarded (before the first
    /// report, after the last one, below the expected index).
    pub(crate) fn data(&mut self, aux: u32, samples: u64) -> Option<(u64, Marks)> {
        if !self.open {
            return None;
        }
        let index = wire::index_near(self.expected, aux)?;
        if index < self.expected {
            return None;
        }
        let marks = Marks {
            gap: index > self.expected || self.gap,
            overflow: false,
            retuned: self.retuned,
        };
        self.gap = false;
        self.retuned = false;
        self.expected = index + samples;
        Some((index, marks))
    }
}

struct Chunk {
    start: u64,
    marks: Marks,
    data: Vec<u8>,
}

/// A running RX stream in the shared state.
pub(crate) struct RxRun {
    pub index: RxIndex,
    format: Format,
    chunks: VecDeque<Chunk>,
    /// Read position in the first chunk.
    offset: usize,
    queued: usize,
    capacity: usize,
    /// The queue dropped samples: the next chunk carries `OVERFLOW`.
    dropped: bool,
    /// When the first frame arrived, with the index after its last sample.
    first: Option<(SystemTime, u64)>,
    anchored: bool,
    /// No report for 1 s, and the device answers: the stream is gone (6.2).
    lost: bool,
}

impl RxRun {
    /// `longest` is the longest payload of a frame, `count` the length of a
    /// snapshot: the queue holds all of it.
    pub(crate) fn new(tag: u32, rate: Rate, format: Format, longest: usize, count: u64) -> RxRun {
        let samples = rate.samples_in(QUEUE_TIME).max(count);
        RxRun {
            index: RxIndex::new(tag),
            format,
            chunks: VecDeque::new(),
            offset: 0,
            queued: 0,
            capacity: format.bytes_for(samples).max(4 * longest),
            dropped: false,
            first: None,
            anchored: false,
            lost: false,
        }
    }

    /// Whether the device still streams.
    pub(crate) fn reporting(&self) -> bool {
        self.index.end.is_none() && !self.lost
    }

    /// The device answers but sent no report for 1 s: the stream is lost.
    pub(crate) fn lose(&mut self) {
        self.lost = true;
    }

    pub(crate) fn report(&mut self, r: &Report) -> bool {
        self.index.report(r)
    }

    pub(crate) fn data(&mut self, aux: u32, payload: &[u8]) {
        let samples = self.format.samples_in(payload.len());
        let Some((start, mut marks)) = self.index.data(aux, samples) else {
            return;
        };
        if self.first.is_none() {
            self.first = Some((SystemTime::now(), start + samples));
        }
        if self.queued + payload.len() > self.capacity {
            self.dropped = true;
            return;
        }
        if std::mem::take(&mut self.dropped) {
            (marks.gap, marks.overflow) = (true, true);
        }
        self.queued += payload.len();
        self.chunks.push_back(Chunk {
            start,
            marks,
            data: payload.to_vec(),
        });
    }

    /// Takes contiguous samples into `buf`; `None` if the queue is empty.
    fn take(&mut self, buf: &mut [u8]) -> Option<Block> {
        let want = buf.len() - buf.len() % self.format.group_bytes();
        let first = self.chunks.front()?;
        let skip = self.format.samples_in(self.offset);
        let start = first.start + skip;
        let marks = if self.offset == 0 {
            first.marks
        } else {
            Marks::default()
        };
        let mut copied = 0;
        let mut next = start;
        while copied < want {
            let Some(c) = self.chunks.front() else {
                break;
            };
            let at = c.start + self.format.samples_in(self.offset);
            if copied > 0 && (at != next || (self.offset == 0 && c.marks != Marks::default())) {
                break;
            }
            let src = c.data.get(self.offset..).unwrap_or_default();
            let n = src.len().min(want - copied);
            if let (Some(d), Some(s)) = (buf.get_mut(copied..copied + n), src.get(..n)) {
                d.copy_from_slice(s);
            }
            copied += n;
            next = at + self.format.samples_in(n);
            self.queued -= n;
            if n == src.len() {
                self.chunks.pop_front();
                self.offset = 0;
            } else {
                self.offset += n;
            }
        }
        let clock = self.first.filter(|_| !self.anchored);
        self.anchored = true;
        Some(Block {
            bytes: copied,
            index: start,
            marks,
            clock,
        })
    }

    /// All samples of a stream that has ended, if none is missing.
    pub(crate) fn whole(&mut self, count: u64) -> Option<Vec<u8>> {
        let mut out = Vec::with_capacity(self.format.bytes_for(count));
        for c in self.chunks.drain(..) {
            if c.start != self.format.samples_in(out.len()) {
                return None;
            }
            out.extend_from_slice(&c.data);
        }
        (self.index.end == Some(state::ENDED) && self.format.samples_in(out.len()) == count)
            .then_some(out)
    }
}

/// The RX stream of an ESPIQ device. Dropping it stops the stream.
pub struct RxStream {
    pub(crate) conn: Arc<Connection>,
    pub(crate) generation: u64,
    pub(crate) format: Format,
    pub(crate) rate: Rate,
}

impl core::fmt::Debug for RxStream {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("RxStream")
            .field("format", &self.format)
            .field("rate", &self.rate)
            .finish_non_exhaustive()
    }
}

impl RxStream {
    /// The format of the samples.
    pub fn format(&self) -> Format {
        self.format
    }

    /// The sample rate.
    pub fn rate(&self) -> Rate {
        self.rate
    }

    /// Takes the samples that are there, whole groups without a gap between
    /// them; waits if there are none. `None`: the stream has ended.
    ///
    /// # Errors
    /// `InvalidArgument` for a buffer below one group, `Timeout` after 3 s
    /// without samples, `Device` and `Disconnected` for a lost stream.
    pub fn read(&mut self, buf: &mut [u8]) -> Result<Option<Block>> {
        let least = self.format.group_bytes();
        if buf.len() < least {
            return Err(Error::InvalidArgument(format!(
                "the buffer is smaller than {least} bytes"
            )));
        }
        let started = std::time::Instant::now();
        let mut st = self.conn.state();
        loop {
            if let Some(e) = &st.failed {
                return Err(e.clone());
            }
            let generation = st.generation;
            let Some(rx) = st.rx.as_mut().filter(|_| generation == self.generation) else {
                return Ok(None);
            };
            if let Some(block) = rx.take(buf) {
                return Ok(Some(block));
            }
            if rx.lost {
                return Err(Error::Device(LOST.to_owned()));
            }
            match rx.index.end {
                Some(state::FAULT) => {
                    return Err(Error::Device("the receiver failed".to_owned()));
                }
                Some(_) => return Ok(None),
                None => {}
            }
            if started.elapsed() >= READ_TIMEOUT {
                return Err(Error::Timeout(format!(
                    "no samples for {} s",
                    READ_TIMEOUT.as_secs()
                )));
            }
            st = self.conn.wait(st, Duration::from_millis(50));
        }
    }
}

impl Drop for RxStream {
    fn drop(&mut self) {
        crate::device::end_stream(&self.conn, self.generation);
    }
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::indexing_slicing)]
mod tests {
    use super::*;

    const GAP: Marks = Marks {
        gap: true,
        overflow: false,
        retuned: false,
    };
    const RETUNED: Marks = Marks {
        gap: false,
        overflow: false,
        retuned: true,
    };

    fn sinfo(tag: u32, st: u8, index: u64, freq: u64) -> Report {
        Report {
            tag,
            state: st,
            index,
            second: freq,
            ..Report::default()
        }
    }

    #[test]
    fn data_counts_only_after_the_first_own_report() {
        let mut x = RxIndex::new(7);
        assert_eq!(x.data(0, 256), None);
        assert!(!x.report(&sinfo(6, state::RUNNING, 0, 1)));
        assert_eq!(x.data(0, 256), None);
        assert!(x.report(&sinfo(7, state::RUNNING, 0, 1)));
        assert_eq!(x.data(0, 256), Some((0, Marks::default())));
        assert_eq!(x.data(256, 256), Some((256, Marks::default())));
        // A frame below the expected index is discarded.
        assert_eq!(x.data(0, 256), None);
        // The final report ends the stream; later frames are discarded.
        assert!(x.report(&sinfo(7, 0, 512, 1)));
        assert_eq!(x.end, Some(0));
        assert_eq!(x.data(512, 256), None);
    }

    #[test]
    fn gaps_and_retunes_are_flagged_across_the_wrap() {
        let mut x = RxIndex::new(1);
        let wrap = 1u64 << 24;
        x.report(&sinfo(1, state::RUNNING, wrap - 512, 100));
        // The report jumped ahead: the first frame has a gap before it.
        let aux = |i: u64| (i & 0xFF_FFFF) as u32;
        assert_eq!(x.data(aux(wrap - 512), 256), Some((wrap - 512, GAP)));
        assert_eq!(
            x.data(aux(wrap - 256), 256),
            Some((wrap - 256, Marks::default()))
        );
        // Over the wrap, with 256 samples dropped by the device.
        assert_eq!(x.data(aux(wrap + 256), 256), Some((wrap + 256, GAP)));
        // A retune that cost 1000 samples.
        x.report(&sinfo(1, state::RUNNING, wrap + 1512, 200));
        let both = Marks {
            gap: true,
            retuned: true,
            ..Marks::default()
        };
        assert_eq!(x.data(aux(wrap + 1512), 256), Some((wrap + 1512, both)));
        // A retune without a lost sample.
        x.report(&sinfo(1, state::RUNNING, wrap + 1768, 300));
        assert_eq!(x.data(aux(wrap + 1768), 256), Some((wrap + 1768, RETUNED)));
        // A periodic report changes nothing.
        x.report(&sinfo(1, state::RUNNING, wrap + 2024, 300));
        assert_eq!(
            x.data(aux(wrap + 2024), 256),
            Some((wrap + 2024, Marks::default()))
        );
    }

    #[test]
    fn the_queue_is_sized_in_time_and_marks_what_it_dropped() {
        // 10 kS/s of CI16: 500 ms are 5000 samples, 20000 bytes.
        let group = Format::Ci16;
        let mut run = RxRun::new(1, Rate::new(10_000, 1).unwrap(), group, 1024, 0);
        run.report(&sinfo(1, state::RUNNING, 0, 1));
        let frame = vec![0u8; 1024];
        for i in 0..25u32 {
            run.data(i * 256, &frame);
        }
        // 19 frames fit, the 20th to 25th are dropped.
        assert_eq!(run.chunks.len(), 19);
        let mut buf = vec![0u8; 19 * 1024];
        let b = run.take(&mut buf).unwrap();
        assert_eq!((b.bytes, b.index), (19 * 1024, 0));
        assert!(b.clock.is_some());
        run.data(25 * 256, &frame);
        let b = run.take(&mut buf).unwrap();
        assert_eq!((b.bytes, b.index), (1024, 25 * 256));
        assert!(b.marks.overflow);
        assert!(b.marks.gap);
        assert!(b.clock.is_none());
        // A block ends before a gap, and continues across partial reads.
        run.data(26 * 256, &frame);
        run.data(28 * 256, &frame);
        let mut small = vec![0u8; 1000];
        let b = run.take(&mut small).unwrap();
        assert_eq!((b.bytes, b.index), (1000, 26 * 256));
        let b = run.take(&mut buf).unwrap();
        assert_eq!((b.bytes, b.index), (24, 26 * 256 + 250));
        let b = run.take(&mut buf).unwrap();
        assert_eq!(b.index, 28 * 256);
        assert!(b.marks.gap);
        assert!(run.take(&mut buf).is_none());
    }

    #[test]
    fn long_frames_of_a_slow_stream_fit_and_ci10_is_read_in_whole_groups() {
        // 500 ms at 1 kS/s are less than one frame.
        let group = Format::Ci10;
        let mut run = RxRun::new(1, Rate::new(1000, 1).unwrap(), group, 16_384, 0);
        run.report(&sinfo(1, state::RUNNING, 0, 1));
        let frame = vec![0u8; 16_380];
        for i in 0..4 {
            run.data(i * 6552, &frame);
        }
        assert_eq!(run.chunks.len(), 4);
        let mut buf = [0u8; 1024];
        let b = run.take(&mut buf).unwrap();
        assert_eq!((b.bytes, b.index), (1020, 0));
        let b = run.take(&mut buf).unwrap();
        assert_eq!((b.bytes, b.index), (1020, 408));
        assert_eq!(b.marks, Marks::default());
    }
}
