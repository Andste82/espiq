//! The wire of ESPIQ protocol 1.0: CRCs, frames, the receiver with its
//! resynchronisation (3.3), items (5.1) and the 24-bit sample index (6.2).
//! No I/O. Only the keys and fields the driver uses.

/// First byte of every frame.
pub(crate) const SYNC: u8 = 0xA5;
/// Bytes of a header.
pub(crate) const HDR: usize = 8;
/// Bytes of the CRC-32 behind a payload.
pub(crate) const PCRC: usize = 4;
/// Longest payload of every frame but `DATA` (3.4).
pub(crate) const CONTROL_MAX: usize = 1024;
/// Longest payload of `DATA` to the host over USB bulk (3.4).
pub(crate) const BULK_MAX: usize = 16384;
/// Longest argument of a `PING`.
pub(crate) const PING_MAX: usize = 1020;

/// Frame kinds (3.2).
pub(crate) mod kind {
    pub(crate) const CMD: u8 = 1;
    pub(crate) const RSP: u8 = 2;
    pub(crate) const LOG: u8 = 3;
    pub(crate) const DATA: u8 = 4;
    pub(crate) const SINFO: u8 = 5;
    pub(crate) const TXSTAT: u8 = 6;
}

/// Opcodes (4.1).
pub(crate) mod op {
    pub(crate) const PING: u16 = 1;
    pub(crate) const GET_INFO: u16 = 2;
    pub(crate) const SET: u16 = 3;
    pub(crate) const START: u16 = 4;
    pub(crate) const STOP: u16 = 5;
    pub(crate) const LINK_BAUD: u16 = 6;
    pub(crate) const REBOOT: u16 = 7;
}

/// Status codes (4.3).
pub(crate) mod status {
    pub(crate) const OK: u16 = 0;
    pub(crate) const UNKNOWN: u16 = 1;
    pub(crate) const OUT_OF_RANGE: u16 = 3;
    pub(crate) const STATE: u16 = 4;
}

/// Item keys (5.2, 5.4).
pub(crate) mod key {
    pub(crate) const INFO_PROTO: u16 = 0x01;
    pub(crate) const INFO_CHIP: u16 = 0x02;
    pub(crate) const INFO_FW: u16 = 0x03;
    pub(crate) const INFO_SERIAL: u16 = 0x04;
    pub(crate) const INFO_MAX_PAYLOAD: u16 = 0x05;
    pub(crate) const CAP_FREQ_RANGE: u16 = 0x10;
    pub(crate) const CAP_PROFILE: u16 = 0x11;
    pub(crate) const CAP_GAIN: u16 = 0x12;
    pub(crate) const CAP_LEVEL: u16 = 0x13;
    pub(crate) const FREQ: u16 = 0x20;
    pub(crate) const FREQ_CORR: u16 = 0x21;
    pub(crate) const PROFILE: u16 = 0x22;
    pub(crate) const FORMAT: u16 = 0x23;
    pub(crate) const GAIN_MODE: u16 = 0x24;
    pub(crate) const GAIN: u16 = 0x25;
}

/// The scope of an item of the whole device (5.1); streams use their sid.
pub(crate) const SCOPE_DEVICE: u8 = 0xFF;

/// Stream states of the reports (6.1).
pub(crate) mod state {
    pub(crate) const PREBUF: u8 = 1;
    pub(crate) const RUNNING: u8 = 2;
    pub(crate) const ENDED: u8 = 3;
    pub(crate) const FAULT: u8 = 4;
    pub(crate) const SILENT: u8 = 5;
}

/// The protocol major this driver speaks.
pub(crate) const PROTO_MAJOR: u8 = 1;

/// CRC-8 of a header: polynomial 0x07, start 0, not reflected (3.1).
pub(crate) fn crc8(bytes: &[u8]) -> u8 {
    let mut c = 0u8;
    for b in bytes {
        c ^= b;
        for _ in 0..8 {
            c = if c & 0x80 != 0 {
                (c << 1) ^ 0x07
            } else {
                c << 1
            };
        }
    }
    c
}

#[allow(
    clippy::indexing_slicing,
    reason = "a constant: an index out of bounds fails the build"
)]
const CRC32_TABLE: [u32; 256] = {
    let mut t = [0u32; 256];
    let mut i = 0;
    while i < 256 {
        let mut c = i as u32;
        let mut k = 0;
        while k < 8 {
            c = if c & 1 != 0 {
                (c >> 1) ^ 0xEDB8_8320
            } else {
                c >> 1
            };
            k += 1;
        }
        t[i] = c;
        i += 1;
    }
    t
};

/// CRC-32 of zlib and Ethernet (3.1).
pub(crate) fn crc32(bytes: &[u8]) -> u32 {
    let mut c = !0u32;
    for b in bytes {
        let i = ((c ^ u32::from(*b)) & 0xFF) as usize;
        c = (c >> 8) ^ CRC32_TABLE.get(i).copied().unwrap_or(0);
    }
    !c
}

/// Appends one frame to `out`. The payload of `DATA` is limited by the
/// caller; every other payload is at most [`CONTROL_MAX`].
pub(crate) fn encode(out: &mut Vec<u8>, kind: u8, sid: u8, aux: u32, payload: &[u8], pcrc: bool) {
    let len = payload.len() as u16;
    let start = out.len();
    out.extend_from_slice(&[
        SYNC,
        (kind << 4) | ((sid & 7) << 1) | u8::from(pcrc),
        len as u8,
        (len >> 8) as u8,
        aux as u8,
        (aux >> 8) as u8,
        (aux >> 16) as u8,
    ]);
    let hcrc = crc8(out.get(start..).unwrap_or_default());
    out.push(hcrc);
    out.extend_from_slice(payload);
    if pcrc {
        out.extend_from_slice(&crc32(payload).to_le_bytes());
    }
}

/// One accepted frame; the slices point into the receiver.
#[derive(Debug, Clone, Copy)]
pub(crate) struct Frame<'a> {
    pub kind: u8,
    pub sid: u8,
    pub aux: u32,
    pub payload: &'a [u8],
    /// The whole frame, header to CRC.
    #[cfg_attr(not(test), allow(dead_code))]
    pub bytes: &'a [u8],
}

struct Header {
    kind: u8,
    sid: u8,
    pcrc: bool,
    len: usize,
    aux: u32,
}

/// Finds frames in a stream of bytes (3.3).
#[derive(Debug)]
pub(crate) struct Receiver {
    buf: Vec<u8>,
    /// Longest payload of `DATA`.
    max_data: usize,
    /// `DATA` must hold a multiple of this many bytes (whole samples, 5.5).
    data_multiple: usize,
    /// Bytes were discarded since the last accepted frame.
    resync: bool,
    /// Bytes discarded in total.
    pub discarded: u64,
    /// Frames with a wrong CRC-32.
    pub crc_errors: u64,
}

impl Receiver {
    /// A receiver that takes `DATA` payloads of up to `max_data` bytes. It
    /// starts as after a discarded byte: what comes before the first frame
    /// (boot output) is not trusted.
    pub(crate) fn new(max_data: usize) -> Receiver {
        Receiver {
            buf: Vec::new(),
            max_data: max_data.max(CONTROL_MAX),
            data_multiple: 1,
            resync: true,
            discarded: 0,
            crc_errors: 0,
        }
    }

    /// `DATA` must hold whole groups of `bytes` bytes (5.5).
    pub(crate) fn set_group_bytes(&mut self, bytes: usize) {
        self.data_multiple = bytes.max(1);
    }

    fn header(&self, h: &[u8]) -> Option<Header> {
        let &[sync, b1, l0, l1, a0, a1, a2, hcrc] = h.get(..HDR)? else {
            return None;
        };
        if sync != SYNC || crc8(h.get(..7)?) != hcrc {
            return None;
        }
        let f = Header {
            kind: b1 >> 4,
            sid: (b1 >> 1) & 7,
            pcrc: b1 & 1 != 0,
            len: usize::from(u16::from_le_bytes([l0, l1])),
            aux: u32::from_le_bytes([a0, a1, a2, 0]),
        };
        let data = f.kind == kind::DATA;
        let sid_ok = if data {
            f.sid < 2
        } else {
            f.sid == u8::from(f.kind == kind::TXSTAT)
        };
        let ok = (kind::CMD..=kind::TXSTAT).contains(&f.kind)
            && (data || f.pcrc)
            && sid_ok
            && f.len <= if data { self.max_data } else { CONTROL_MAX }
            && (!data || f.len.is_multiple_of(self.data_multiple));
        ok.then_some(f)
    }

    /// Forgets what was received: after a change of the line rate.
    pub(crate) fn reset(&mut self) {
        self.buf.clear();
        self.resync = true;
    }

    /// Nothing arrives any more, so the rest of the frame in the buffer was
    /// lost: searches the bytes behind its start for frames (3.3 step 3).
    pub(crate) fn cut(&mut self, on_frame: &mut dyn FnMut(Frame<'_>)) {
        while !self.buf.is_empty() {
            self.feed(&[], true, on_frame);
            let mut pos = 0;
            self.discard(&mut pos, self.buf.len().min(1));
            self.buf.drain(..pos);
        }
    }

    /// Takes `input`; calls `on_frame` for every frame it completes. `idle`
    /// says that the line was silent before this call (3.3 step 4).
    pub(crate) fn feed(&mut self, input: &[u8], idle: bool, on_frame: &mut dyn FnMut(Frame<'_>)) {
        self.buf.extend_from_slice(input);
        let mut pos = 0;
        loop {
            let rest = self.buf.get(pos..).unwrap_or_default();
            if let Some(skip) = rest.iter().position(|b| *b == SYNC) {
                self.discard(&mut pos, skip);
            } else {
                let n = rest.len();
                self.discard(&mut pos, n);
                break;
            }
            let rest = self.buf.get(pos..).unwrap_or_default();
            if rest.len() < HDR {
                break;
            }
            let Some(h) = self.header(rest) else {
                self.discard(&mut pos, 1);
                continue;
            };
            let flen = HDR + h.len + if h.pcrc { PCRC } else { 0 };
            if rest.len() < flen {
                break;
            }
            let payload = rest.get(HDR..HDR + h.len).unwrap_or_default();
            if h.pcrc {
                let mut crc = [0u8; 4];
                crc.copy_from_slice(rest.get(HDR + h.len..flen).unwrap_or(&[0; 4]));
                if crc32(payload) != u32::from_le_bytes(crc) {
                    self.crc_errors += 1;
                    self.discard(&mut pos, 1);
                    continue;
                }
            } else if self.resync {
                match rest.get(flen..) {
                    Some(next) if next.len() >= HDR => {
                        if self.header(next).is_none() {
                            self.discard(&mut pos, 1);
                            continue;
                        }
                    }
                    _ if !idle => break,
                    _ => {}
                }
            }
            let bytes = rest.get(..flen).unwrap_or_default();
            on_frame(Frame {
                kind: h.kind,
                sid: h.sid,
                aux: h.aux,
                payload,
                bytes,
            });
            self.resync = false;
            pos += flen;
        }
        self.buf.drain(..pos.min(self.buf.len()));
    }

    fn discard(&mut self, pos: &mut usize, n: usize) {
        if n > 0 {
            *pos += n;
            self.discarded += n as u64;
            self.resync = true;
        }
    }
}

/// The full index of a sample whose low 24 bits are `aux`: the one nearest
/// to `expected` (6.2). `None` below zero.
pub(crate) fn index_near(expected: u64, aux: u32) -> Option<u64> {
    let delta = (((aux.wrapping_sub(expected as u32)) << 8) as i32) >> 8;
    expected.checked_add_signed(i64::from(delta))
}

/// One item (5.1).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct Item<'a> {
    pub key: u16,
    pub scope: u8,
    pub value: &'a [u8],
}

/// The items of a list; a truncated last item ends it.
pub(crate) fn items(mut bytes: &[u8]) -> impl Iterator<Item = Item<'_>> {
    core::iter::from_fn(move || {
        let &[k0, k1, scope, len] = bytes.get(..4)? else {
            return None;
        };
        let value = bytes.get(4..4 + usize::from(len))?;
        bytes = bytes.get(4 + usize::from(len)..).unwrap_or_default();
        Some(Item {
            key: u16::from_le_bytes([k0, k1]),
            scope,
            value,
        })
    })
}

/// Appends an item.
pub(crate) fn put_item(out: &mut Vec<u8>, key: u16, scope: u8, value: &[u8]) {
    out.extend_from_slice(&key.to_le_bytes());
    out.push(scope);
    out.push(value.len() as u8);
    out.extend_from_slice(value);
}

/// Little-endian fields of a value; missing bytes read as `None`.
pub(crate) fn u16_at(v: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_le_bytes(v.get(at..at + 2)?.try_into().ok()?))
}

pub(crate) fn u32_at(v: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_le_bytes(v.get(at..at + 4)?.try_into().ok()?))
}

pub(crate) fn i32_at(v: &[u8], at: usize) -> Option<i32> {
    u32_at(v, at).map(|x| x as i32)
}

pub(crate) fn u64_at(v: &[u8], at: usize) -> Option<u64> {
    Some(u64::from_le_bytes(v.get(at..at + 8)?.try_into().ok()?))
}

/// A stream report: `SINFO` (6.3) or `TXSTAT` (7.2).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub(crate) struct Report {
    pub tag: u32,
    pub state: u8,
    /// `SINFO`: index of the next sample. `TXSTAT`: `play`.
    pub index: u64,
    /// `SINFO`: frequency. `TXSTAT`: `credit`.
    pub second: u64,
    /// `TXSTAT`: `underrun`.
    pub underrun: u64,
    /// `TXSTAT`: `lost`.
    pub lost: u64,
}

impl Report {
    /// The report of a `SINFO` or `TXSTAT` payload.
    pub(crate) fn parse(kind: u8, p: &[u8]) -> Option<Report> {
        let tx = kind == kind::TXSTAT;
        Some(Report {
            tag: u32_at(p, 0)?,
            state: *p.get(4)?,
            index: u64_at(p, 8)?,
            second: u64_at(p, 16)?,
            underrun: if tx { u64_at(p, 24)? } else { 0 },
            lost: if tx { u64_at(p, 32)? } else { 0 },
        })
    }
}

/// The arguments of `START` (6.1).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub(crate) struct Start {
    pub sid: u8,
    pub tag: u32,
    /// Samples until the stream ends by itself; 0: until `STOP`.
    pub count: u64,
    pub prebuf: u32,
    pub repeat: u32,
}

impl Start {
    pub(crate) fn args(&self) -> Vec<u8> {
        let mut a = Vec::with_capacity(21);
        a.push(self.sid);
        a.extend_from_slice(&self.tag.to_le_bytes());
        a.extend_from_slice(&self.count.to_le_bytes());
        a.extend_from_slice(&self.prebuf.to_le_bytes());
        a.extend_from_slice(&self.repeat.to_le_bytes());
        a
    }
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::indexing_slicing)]
pub(crate) mod tests {
    use super::*;

    pub(crate) fn hex(s: &str) -> Vec<u8> {
        if s == "-" {
            return Vec::new();
        }
        (0..s.len())
            .step_by(2)
            .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
            .collect()
    }

    fn lines(text: &str) -> impl Iterator<Item = Vec<&str>> {
        text.lines()
            .filter(|l| !l.trim().is_empty())
            .map(|l| l.split_whitespace().collect())
    }

    #[test]
    fn the_crc_vectors_pass() {
        for v in lines(include_str!("../../../tests/vectors/crc.txt")) {
            let bytes = hex(v[1]);
            assert_eq!(
                crc8(&bytes),
                u8::from_str_radix(v[2], 16).unwrap(),
                "{}",
                v[0]
            );
            assert_eq!(
                crc32(&bytes),
                u32::from_str_radix(v[3], 16).unwrap(),
                "{}",
                v[0]
            );
        }
    }

    #[test]
    fn the_index_vectors_pass() {
        for v in lines(include_str!("../../../tests/vectors/index.txt")) {
            let expected: u64 = v[0].parse().unwrap();
            let aux: u32 = v[1].parse().unwrap();
            let index: u64 = v[2].parse().unwrap();
            assert_eq!(index_near(expected, aux), Some(index), "{v:?}");
        }
    }

    #[test]
    fn the_index_wraps_at_two_to_the_24_and_shows_gaps() {
        let wrap = 1u64 << 24;
        // Frames of 256 samples across the wrap.
        let mut expected = wrap - 512;
        for _ in 0..4 {
            let aux = (expected & 0xFF_FFFF) as u32;
            assert_eq!(index_near(expected, aux), Some(expected));
            expected += 256;
        }
        // A gap of 1000 samples over the wrap.
        let aux = ((wrap + 100) & 0xFF_FFFF) as u32;
        assert_eq!(index_near(wrap - 900, aux), Some(wrap + 100));
        // An index below zero does not exist.
        assert_eq!(index_near(0, 0xFF_FFFF), None);
        // Far into the stream, the nearest one in both directions.
        let far = 5 * wrap + 7;
        assert_eq!(index_near(far, 3), Some(5 * wrap + 3));
        assert_eq!(
            index_near(far, 0x7F_FFFF + 7),
            Some(5 * wrap + 0x7F_FFFF + 7)
        );
        assert_eq!(
            index_near(far, 0x80_0000 + 8),
            Some(4 * wrap + 0x80_0000 + 8)
        );
    }

    #[test]
    fn every_frame_vector_is_found_alone_and_encodes_back() {
        for v in lines(include_str!("../../../tests/vectors/frames.txt")) {
            let bytes = hex(v[1]);
            let mut rx = Receiver::new(4096);
            let mut got = Vec::new();
            rx.feed(&bytes, false, &mut |f| got.push(f.bytes.to_vec()));
            rx.feed(&[], true, &mut |f| got.push(f.bytes.to_vec()));
            assert_eq!(got, vec![bytes.clone()], "{}", v[0]);
            let mut rx = Receiver::new(4096);
            rx.feed(&bytes, true, &mut |f| {
                let mut again = Vec::new();
                encode(
                    &mut again,
                    f.kind,
                    f.sid,
                    f.aux,
                    f.payload,
                    bytes[1] & 1 != 0,
                );
                assert_eq!(again, bytes, "{}", v[0]);
            });
        }
    }

    /// `CI10` (5.5) is the packing of `formats::PACKED10`: the 40 bits read
    /// from the lowest one on, four values of 10 bits, I before Q.
    #[test]
    fn the_ci10_vector_holds_the_values_of_the_packed_format() {
        let line = lines(include_str!("../../../tests/vectors/frames.txt"))
            .find(|v| v[0] == "data_ci10")
            .map(|v| hex(v[1]))
            .unwrap();
        let mut values = Vec::new();
        let mut rx = Receiver::new(4096);
        rx.set_group_bytes(5);
        rx.feed(&line, true, &mut |f| {
            for g in f.payload.as_chunks::<5>().0 {
                let bits = g.iter().rev().fold(0i64, |w, b| w << 8 | i64::from(*b));
                values.extend((0..4).map(|k| bits << (54 - 10 * k) >> 54));
            }
        });
        assert_eq!(values, [1, -1, 511, -512, 0, 64, -64, 2]);
    }

    #[test]
    fn the_item_vectors_parse_and_encode_back() {
        for v in lines(include_str!("../../../tests/vectors/items.txt")) {
            let bytes = hex(v[1]);
            let all: Vec<Item<'_>> = items(&bytes).collect();
            assert_eq!(all.len(), 1, "{}", v[0]);
            let key = u16::from_str_radix(v[2].trim_start_matches("key:u16=0x"), 16).unwrap();
            assert_eq!(all[0].key, key, "{}", v[0]);
            let mut again = Vec::new();
            put_item(&mut again, all[0].key, all[0].scope, all[0].value);
            assert_eq!(again, bytes);
        }
        // A truncated item ends the list.
        assert_eq!(items(&[0x20, 0, 0, 8, 1, 2]).count(), 0);
    }

    #[test]
    fn a_cut_frame_does_not_hide_the_answer_behind_it() {
        let (mut data, mut answer) = (Vec::new(), Vec::new());
        encode(&mut data, kind::DATA, 0, 0, &[0x11; 1024], true);
        encode(&mut answer, kind::RSP, 0, 7, &[1, 0, 0, 0], true);
        for lost in [1, 20, 300, data.len() - HDR] {
            let mut rx = Receiver::new(4096);
            let mut kinds = Vec::new();
            rx.feed(&data, false, &mut |f| kinds.push(f.kind));
            rx.feed(&data[..data.len() - lost], false, &mut |f| {
                kinds.push(f.kind);
            });
            rx.feed(&answer, false, &mut |f| kinds.push(f.kind));
            rx.cut(&mut |f| kinds.push(f.kind));
            assert_eq!(kinds, [kind::DATA, kind::RSP], "{lost} bytes lost");
            // Nothing is left; the next frame counts.
            rx.feed(&answer, false, &mut |f| kinds.push(f.kind));
            assert_eq!(kinds.len(), 3);
        }
    }

    struct Outcome {
        frames: Vec<Vec<u8>>,
        discarded: u64,
        crc_errors: u64,
    }

    fn receive(chunks: &[&[u8]]) -> Outcome {
        let mut rx = Receiver::new(4096);
        let mut frames = Vec::new();
        for c in chunks {
            rx.feed(c, false, &mut |f| frames.push(f.bytes.to_vec()));
        }
        rx.feed(&[], true, &mut |f| frames.push(f.bytes.to_vec()));
        Outcome {
            frames,
            discarded: rx.discarded,
            crc_errors: rx.crc_errors,
        }
    }

    /// Name, input, accepted frames, discarded bytes, CRC errors.
    type ReceiverVector = (String, Vec<u8>, Vec<Vec<u8>>, u64, u64);

    fn receiver_vectors() -> Vec<ReceiverVector> {
        lines(include_str!("../../../tests/vectors/receiver.txt"))
            .map(|v| {
                let frames = if v[2] == "-" {
                    Vec::new()
                } else {
                    v[2].split(',').map(hex).collect()
                };
                (
                    v[0].to_owned(),
                    hex(v[1]),
                    frames,
                    v[3].parse().unwrap(),
                    v[4].parse().unwrap(),
                )
            })
            .collect()
    }

    #[test]
    fn the_receiver_vectors_pass_in_one_piece_and_in_any_split() {
        for (name, input, frames, discarded, crc_errors) in receiver_vectors() {
            let whole = receive(&[&input]);
            assert_eq!(whole.frames, frames, "{name}");
            assert_eq!(whole.discarded, discarded, "{name}");
            assert_eq!(whole.crc_errors, crc_errors, "{name}");
            // Byte by byte, and every split in two.
            let bytes: Vec<&[u8]> = input.chunks(1).collect();
            assert_eq!(receive(&bytes).frames, frames, "{name} byte by byte");
            for cut in 0..input.len() {
                let (a, b) = input.split_at(cut);
                let split = receive(&[a, b]);
                assert_eq!(split.frames, frames, "{name} cut at {cut}");
                assert_eq!(split.discarded, discarded, "{name} cut at {cut}");
            }
        }
    }

    /// A small generator of pseudo-random bytes (xorshift).
    pub(crate) struct Noise(pub u64);

    impl Noise {
        pub(crate) fn next(&mut self) -> u64 {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            self.0
        }
    }

    #[test]
    fn frames_survive_garbage_false_sync_bytes_and_wrong_crcs_and_nothing_panics() {
        let mut noise = Noise(0x1234_5678_9abc_def1);
        let mut good = Vec::new();
        encode(&mut good, kind::RSP, 0, 7, &[1, 0, 0, 0, 9, 9], true);
        let mut bad = good.clone();
        let last = bad.len() - 1;
        bad[last] ^= 1;
        for round in 0..300 {
            let mut input = Vec::new();
            let mut want = 0;
            for _ in 0..8 {
                // Garbage with false sync bytes and false headers.
                for _ in 0..(noise.next() % 40) {
                    let b = if noise.next().is_multiple_of(4) {
                        SYNC
                    } else {
                        noise.next() as u8
                    };
                    input.push(b);
                }
                if noise.next().is_multiple_of(3) {
                    input.extend_from_slice(&bad);
                } else {
                    input.extend_from_slice(&good);
                    want += 1;
                }
            }
            let mut found = 0;
            let mut rx = Receiver::new(1024);
            let mut pos = 0;
            while pos < input.len() {
                let n = (noise.next() % 50) as usize + 1;
                let end = (pos + n).min(input.len());
                rx.feed(&input[pos..end], false, &mut |f| {
                    if f.bytes == good.as_slice() {
                        found += 1;
                    }
                });
                pos = end;
            }
            rx.feed(&[], true, &mut |f| {
                if f.bytes == good.as_slice() {
                    found += 1;
                }
            });
            // Garbage can swallow a frame only if it forms a valid header whose
            // payload covers it; with a CRC-8 that is rare but possible.
            assert!(found <= want, "round {round}");
            assert!(found + 1 >= want, "round {round}: {found} of {want}");
        }
        // Pure noise: no panic, whatever is found.
        let mut rx = Receiver::new(4096);
        for _ in 0..2000 {
            let chunk: Vec<u8> = (0..(noise.next() % 300))
                .map(|_| noise.next() as u8)
                .collect();
            rx.feed(&chunk, noise.next().is_multiple_of(5), &mut |_| {});
        }
    }

    #[test]
    fn data_must_hold_whole_samples_when_the_format_is_known() {
        let mut f = Vec::new();
        encode(&mut f, kind::DATA, 0, 0, &[1, 2, 3, 4, 5, 6], true);
        let mut rx = Receiver::new(1024);
        rx.set_group_bytes(4);
        let mut n = 0;
        rx.feed(&f, true, &mut |_| n += 1);
        assert_eq!(n, 0);
        let mut rx = Receiver::new(1024);
        rx.set_group_bytes(2);
        rx.feed(&f, true, &mut |_| n += 1);
        assert_eq!(n, 1);
        // CI10: two samples in 5 bytes.
        for (len, taken) in [(10, 1), (12, 0)] {
            let mut f = Vec::new();
            encode(&mut f, kind::DATA, 0, 0, &vec![0; len], true);
            let mut rx = Receiver::new(1024);
            rx.set_group_bytes(5);
            let mut n = 0;
            rx.feed(&f, true, &mut |_| n += 1);
            assert_eq!(n, taken, "{len} bytes");
        }
    }

    /// The fields of a `payloads.txt` line in their wire form.
    fn fields(v: &[&str]) -> Vec<u8> {
        let mut out = Vec::new();
        for f in &v[1..] {
            let (_, typed) = f.split_once(':').unwrap();
            let (ty, val) = typed.split_once('=').unwrap();
            match ty {
                "u8" => out.push(val.parse::<u8>().unwrap()),
                "u16" => out.extend_from_slice(&val.parse::<u16>().unwrap().to_le_bytes()),
                "u32" => out.extend_from_slice(&val.parse::<u32>().unwrap().to_le_bytes()),
                "i32" => out.extend_from_slice(&val.parse::<i32>().unwrap().to_le_bytes()),
                "u64" => out.extend_from_slice(&val.parse::<u64>().unwrap().to_le_bytes()),
                _ => out.extend_from_slice(val.as_bytes()),
            }
        }
        out
    }

    fn field(v: &[&str], name: &str) -> u64 {
        let f = v[1..]
            .iter()
            .find(|f| f.starts_with(&format!("{name}:")))
            .unwrap();
        f.split_once('=').unwrap().1.parse().unwrap()
    }

    #[test]
    fn the_payload_vectors_have_the_layouts_of_start_and_the_reports() {
        let mut seen = 0;
        for v in lines(include_str!("../../../tests/vectors/payloads.txt")) {
            let bytes = fields(&v);
            match v[0] {
                "cmd_start_rx" | "cmd_start_rx_count" | "cmd_start_tx" | "cmd_start_loop" => {
                    let mut want = op::START.to_le_bytes().to_vec();
                    let start = Start {
                        sid: field(&v, "sid") as u8,
                        tag: field(&v, "tag") as u32,
                        count: field(&v, "count"),
                        prebuf: field(&v, "prebuf") as u32,
                        repeat: field(&v, "repeat") as u32,
                    };
                    want.extend(start.args());
                    assert_eq!(want, bytes, "{}", v[0]);
                }
                "sinfo" | "sinfo_ended" => {
                    let r = Report::parse(kind::SINFO, &bytes).unwrap();
                    assert_eq!(u64::from(r.tag), field(&v, "tag"));
                    assert_eq!(u64::from(r.state), field(&v, "state"));
                    assert_eq!(r.index, field(&v, "index"));
                    assert_eq!(r.second, field(&v, "freq"));
                }
                "txstat" | "txstat_silent" => {
                    let r = Report::parse(kind::TXSTAT, &bytes).unwrap();
                    assert_eq!(u64::from(r.tag), field(&v, "tag"));
                    assert_eq!(u64::from(r.state), field(&v, "state"));
                    assert_eq!(r.index, field(&v, "play"));
                    assert_eq!(r.second, field(&v, "credit"));
                    assert_eq!(r.underrun, field(&v, "underrun"));
                    assert_eq!(r.lost, field(&v, "lost"));
                }
                _ => continue,
            }
            seen += 1;
        }
        assert_eq!(seen, 8);
    }

    #[test]
    fn the_tx_sequence_has_the_start_and_reports_of_the_driver() {
        let mut frames = Vec::new();
        for v in lines(include_str!("../../../tests/vectors/sequence_tx.txt")) {
            let mut rx = Receiver::new(4096);
            rx.feed(&hex(v[2]), true, &mut |f| {
                frames.push((v[1].to_owned(), f.kind, f.payload.to_vec()));
            });
        }
        let (_, k, start) = frames.iter().find(|f| f.0 == "cmd_start").unwrap();
        assert_eq!(*k, kind::CMD);
        let mut want = op::START.to_le_bytes().to_vec();
        let args = Start {
            sid: 1,
            tag: u32_at(start, 3).unwrap(),
            prebuf: u32_at(start, 15).unwrap(),
            ..Start::default()
        };
        want.extend(args.args());
        assert_eq!(&want, start);
        let tag = u32_at(start, 3).unwrap();
        let reports: Vec<Report> = frames
            .iter()
            .filter(|f| f.1 == kind::TXSTAT)
            .map(|f| Report::parse(kind::TXSTAT, &f.2).unwrap())
            .collect();
        assert_eq!(reports.len(), 5);
        assert!(reports.iter().all(|r| r.tag == tag));
        assert_eq!(reports[0].state, state::PREBUF);
        assert_eq!(reports.last().unwrap().state, 0, "idle");
        // The credit only grows.
        assert!(reports.windows(2).all(|w| w[0].second <= w[1].second));
    }
}
