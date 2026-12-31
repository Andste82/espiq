//! What the device offers (`GET_INFO`, 5.2) and its settings (`SET`, 5.4).
//! Everything comes from the capabilities read while opening: there is no
//! table of boards, and no chip id or profile id has a meaning here.

use crate::types::{Direction, Format, Rate};
use crate::wire::{self, i32_at, items, key, u16_at, u32_at, u64_at};

/// A sample rate the device can do, with the filters that belong to it (5.3).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Profile {
    /// The number that selects it. It has no meaning.
    pub id: u16,
    /// The sample rate.
    pub rate: Rate,
    /// Two-sided width of the flat part of the filters, in Hz.
    pub bandwidth: u32,
    /// `None`: a continuous stream. Else the profile is for a rate the link
    /// cannot carry, and this is the most samples of a snapshot (RX) or a
    /// loop (TX).
    pub max_samples: Option<u32>,
    /// Bit n: format n (5.5).
    formats: u8,
}

impl Profile {
    /// Whether the profile has a format.
    pub fn has(&self, format: Format) -> bool {
        self.formats & (1 << format.id()) != 0
    }

    /// The formats, the one with the most bits first.
    pub fn formats(&self) -> impl Iterator<Item = Format> + use<> {
        let p = *self;
        Format::ALL.into_iter().filter(move |f| p.has(*f))
    }

    #[cfg(test)]
    pub(crate) fn for_test(id: u16, rate: Rate) -> Profile {
        Profile {
            id,
            rate,
            bandwidth: 0,
            max_samples: Some(1),
            formats: 1,
        }
    }

    /// `true`: the samples flow without an end.
    pub fn is_continuous(&self) -> bool {
        self.max_samples.is_none()
    }
}

/// The gain of a stream, in dB. TX: the level; 0 dB is the full scale at the
/// lowest setting of the output stage.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Gain {
    /// The least.
    pub min: f64,
    /// The most.
    pub max: f64,
    /// The distance of two settings; the device rounds to them.
    pub step: f64,
    /// The gain after the device was opened.
    pub default: f64,
    /// Whether the device can set the gain itself.
    pub agc: bool,
}

/// What one direction of the device can do.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct Capabilities {
    /// The bands that can be tuned, lowest and highest centre frequency in Hz.
    pub bands: Vec<(u64, u64)>,
    /// The profiles, in the order of the device.
    pub profiles: Vec<Profile>,
    /// The gain, if it can be set.
    pub gain: Option<Gain>,
    levels: Vec<(u8, i32)>,
}

impl Capabilities {
    /// The profile with an id.
    pub fn profile(&self, id: u16) -> Option<&Profile> {
        self.profiles.iter().find(|p| p.id == id)
    }

    /// Whether a centre frequency lies in a band.
    pub fn tunable(&self, hz: u64) -> bool {
        self.bands.iter().any(|(lo, hi)| (*lo..=*hi).contains(&hz))
    }

    /// The sample value of a full converter (RX) or of the end of the linear
    /// range of the transmitter (TX).
    pub fn full_scale(&self, format: Format) -> i32 {
        self.levels
            .iter()
            .find(|(f, fs)| *f == format.id() && *fs > 0)
            .map_or(
                match format {
                    Format::Ci16 => 32768,
                    Format::Ci8 => 128,
                    Format::Ci10 => 512,
                },
                |(_, fs)| *fs,
            )
    }
}

/// The device and its capabilities.
#[derive(Debug, Clone, Default, PartialEq)]
pub(crate) struct Info {
    pub major: u8,
    pub minor: u8,
    pub chip: Option<(u16, u16)>,
    pub firmware: String,
    pub serial: String,
    pub max_payload: u16,
    /// RX (sid 0) and TX (sid 1).
    pub streams: [Capabilities; 2],
}

fn text(v: &[u8]) -> String {
    String::from_utf8_lossy(v).into_owned()
}

fn parse_profile(v: &[u8]) -> Option<Profile> {
    let p = Profile {
        id: u16_at(v, 0)?,
        rate: Rate::new(u32_at(v, 2)?, u32_at(v, 6)?)?,
        bandwidth: u32_at(v, 10)?,
        formats: *v.get(14)?,
        max_samples: Some(u32_at(v, 15)?).filter(|n| *n > 0),
    };
    p.formats().next().is_some().then_some(p)
}

fn parse_gain(v: &[u8]) -> Option<Gain> {
    let db = |at| i32_at(v, at).map(|c| f64::from(c) / 100.0);
    Some(Gain {
        min: db(0)?,
        max: db(4)?,
        step: db(8)?.max(0.0),
        default: db(12)?,
        agc: *v.get(16)? == 1,
    })
}

impl Info {
    /// The answer to `GET_INFO`. Unknown keys and bytes behind the known
    /// fields are ignored, and so are profiles without a known format.
    pub(crate) fn parse(bytes: &[u8]) -> Info {
        let mut info = Info::default();
        for it in items(bytes) {
            let v = it.value;
            if it.scope == wire::SCOPE_DEVICE {
                match it.key {
                    key::INFO_PROTO => {
                        if let [major, minor, ..] = *v {
                            (info.major, info.minor) = (major, minor);
                        }
                    }
                    key::INFO_CHIP => info.chip = u16_at(v, 0).zip(u16_at(v, 2)),
                    key::INFO_FW => info.firmware = text(v),
                    key::INFO_SERIAL => info.serial = text(v),
                    key::INFO_MAX_PAYLOAD => info.max_payload = u16_at(v, 0).unwrap_or(0),
                    _ => {}
                }
                continue;
            }
            let Some(s) = info.streams.get_mut(usize::from(it.scope)) else {
                continue;
            };
            match it.key {
                key::CAP_FREQ_RANGE => s.bands.extend(u64_at(v, 0).zip(u64_at(v, 8))),
                key::CAP_PROFILE => s.profiles.extend(parse_profile(v)),
                key::CAP_GAIN => s.gain = parse_gain(v).or(s.gain),
                key::CAP_LEVEL => {
                    s.levels.extend(v.first().copied().zip(i32_at(v, 1)));
                }
                _ => {}
            }
        }
        info
    }
}

/// The settings of one direction, as the device has them.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Settings {
    /// Centre frequency in Hz.
    pub frequency: u64,
    /// The id of the profile.
    pub profile: u16,
    /// The sample format.
    pub format: Format,
    /// The gain in dB.
    pub gain: f64,
    /// The device sets the gain itself.
    pub agc: bool,
}

impl Default for Settings {
    fn default() -> Settings {
        Settings {
            frequency: 0,
            profile: 0,
            format: Format::Ci16,
            gain: 0.0,
            agc: false,
        }
    }
}

/// Settings to change with one command; what is `None` stays. The device
/// changes all of them or nothing.
#[derive(Debug, Clone, Copy, PartialEq, Default)]
pub struct Change {
    /// Centre frequency in Hz.
    pub frequency: Option<u64>,
    /// The id of a profile.
    pub profile: Option<u16>,
    /// The sample format. A new profile without a format takes CI16 if it has
    /// it, else CI8.
    pub format: Option<Format>,
    /// The gain in dB.
    pub gain: Option<f64>,
    /// The device sets the gain itself.
    pub agc: Option<bool>,
}

impl Change {
    /// The items of `SET`.
    pub(crate) fn items(&self, dir: Direction, out: &mut Vec<u8>) {
        let sid = dir.sid();
        if let Some(id) = self.profile {
            wire::put_item(out, key::PROFILE, sid, &id.to_le_bytes());
        }
        if let Some(f) = self.format {
            wire::put_item(out, key::FORMAT, sid, &[f.id()]);
        }
        if let Some(hz) = self.frequency {
            wire::put_item(out, key::FREQ, sid, &hz.to_le_bytes());
        }
        if let Some(on) = self.agc {
            wire::put_item(out, key::GAIN_MODE, sid, &[u8::from(on)]);
        }
        if let Some(db) = self.gain {
            let cdb = (db * 100.0).round() as i32;
            wire::put_item(out, key::GAIN, sid, &cdb.to_le_bytes());
        }
    }
}

/// Takes the settings of a `SET` answer: those of the streams and the
/// frequency correction in ppb.
pub(crate) fn take_settings(bytes: &[u8], streams: &mut [Settings; 2], correction: &mut i32) {
    for it in items(bytes) {
        let v = it.value;
        if it.scope == wire::SCOPE_DEVICE && it.key == key::FREQ_CORR {
            *correction = i32_at(v, 0).unwrap_or(*correction);
        }
        let Some(s) = streams.get_mut(usize::from(it.scope)) else {
            continue;
        };
        match it.key {
            key::FREQ => s.frequency = u64_at(v, 0).unwrap_or(s.frequency),
            key::PROFILE => s.profile = u16_at(v, 0).unwrap_or(s.profile),
            key::FORMAT => {
                s.format = v
                    .first()
                    .and_then(|f| Format::from_id(*f))
                    .unwrap_or(s.format);
            }
            key::GAIN_MODE => s.agc = v.first().is_some_and(|m| *m == 1),
            key::GAIN => s.gain = i32_at(v, 0).map_or(s.gain, |c| f64::from(c) / 100.0),
            _ => {}
        }
    }
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::indexing_slicing)]
mod tests {
    use super::*;
    use crate::wire::put_item;
    use crate::wire::tests::hex;

    /// A `CAP_PROFILE` of RX: id, rate as a fraction, bandwidth, formats,
    /// `max_samples`.
    fn profile(out: &mut Vec<u8>, id: u16, (num, den): (u32, u32), bw: u32, fmts: u8, max: u32) {
        let mut v = Vec::new();
        v.extend_from_slice(&id.to_le_bytes());
        v.extend_from_slice(&num.to_le_bytes());
        v.extend_from_slice(&den.to_le_bytes());
        v.extend_from_slice(&bw.to_le_bytes());
        v.push(fmts);
        v.extend_from_slice(&max.to_le_bytes());
        // Bytes behind the known fields, as a later minor version may add.
        v.extend_from_slice(&[0xEE, 0xEE, 0xEE]);
        put_item(out, key::CAP_PROFILE, 0, &v);
    }

    /// A device unlike any real board: other rates, ids and order, full
    /// scales, unknown items and formats.
    #[test]
    fn invented_capabilities_parse() {
        let mut b = Vec::new();
        put_item(&mut b, key::INFO_PROTO, 0xFF, &[1, 7, 99]);
        put_item(&mut b, 0x7777, 0xFF, &[1, 2, 3]);
        put_item(&mut b, key::INFO_SERIAL, 0xFF, b"invented-1");
        let mut band = 433_000_000u64.to_le_bytes().to_vec();
        band.extend_from_slice(&435_000_000u64.to_le_bytes());
        put_item(&mut b, key::CAP_FREQ_RANGE, 0, &band);
        profile(&mut b, 901, (3_000_000, 1), 2_000_000, 0b011, 4096);
        // No known format, then a rate of 0.
        profile(&mut b, 902, (50_000, 1), 40_000, 0b1000_1000, 0);
        profile(&mut b, 903, (0, 1), 40_000, 1, 0);
        profile(&mut b, 77, (100_000, 3), 25_000, 0b0100_0110, 0);
        put_item(&mut b, key::CAP_LEVEL, 0, &[0, 0x39, 0x30, 0, 0]);
        put_item(&mut b, key::CAP_LEVEL, 0, &[6, 1, 0, 0, 0]);
        // A truncated profile of TX: no TX at all.
        put_item(&mut b, key::CAP_PROFILE, 1, &[1, 0, 0x10]);
        let info = Info::parse(&b);
        assert_eq!((info.major, info.minor), (1, 7));
        assert_eq!(info.serial, "invented-1");
        let rx = &info.streams[0];
        let ids: Vec<u16> = rx.profiles.iter().map(|p| p.id).collect();
        assert_eq!(ids, [901, 77]);
        assert_eq!(rx.profiles[0].max_samples, Some(4096));
        assert!(rx.profiles[1].is_continuous());
        assert_eq!(rx.profiles[1].rate, Rate::new(100_000, 3).unwrap());
        let formats: Vec<Format> = rx.profiles[1].formats().collect();
        assert_eq!(formats, [Format::Ci10, Format::Ci8]);
        assert!(info.streams[1].profiles.is_empty());
        assert_eq!(rx.full_scale(Format::Ci16), 12345);
        assert_eq!(rx.full_scale(Format::Ci8), 128);
        assert!(rx.tunable(434_000_000) && !rx.tunable(436_000_000));
    }

    #[test]
    fn the_sequence_vectors_give_capabilities_and_settings() {
        let seq = include_str!("../../../tests/vectors/sequence_rx.txt");
        let frame = |name: &str| {
            let line = seq
                .lines()
                .find(|l| l.split_whitespace().nth(1) == Some(name));
            hex(line.unwrap().split_whitespace().nth(2).unwrap())
        };
        // Header, opcode, status; the CRC behind.
        let info = frame("rsp_get_info");
        let info = Info::parse(&info[12..info.len() - 4]);
        assert_eq!(info.major, wire::PROTO_MAJOR);
        assert!(!info.streams[0].profiles.is_empty());
        let set = frame("rsp_set");
        let mut s = [Settings::default(); 2];
        take_settings(&set[12..set.len() - 4], &mut s, &mut 0);
        assert_eq!(s[0].frequency, 2_441_000_000);
        assert_eq!(s[0].gain, 60.0);
    }
}
