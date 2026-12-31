//! Rates, sample formats and what else describes samples.

use crate::{Error, Result};
use std::time::Duration;

/// The direction of a stream, as the host sees it.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Direction {
    /// Samples from the device.
    Rx,
    /// Samples to the device.
    Tx,
}

impl Direction {
    /// The stream id of the protocol.
    pub(crate) fn sid(self) -> u8 {
        match self {
            Direction::Rx => 0,
            Direction::Tx => 1,
        }
    }
}

impl core::fmt::Display for Direction {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.write_str(match self {
            Direction::Rx => "RX",
            Direction::Tx => "TX",
        })
    }
}

/// A sample rate, exact: some are no whole number of hertz.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct Rate {
    num: u32,
    den: u32,
}

impl Rate {
    /// `num / den` samples per second; `None` if one of them is 0.
    pub fn new(num: u32, den: u32) -> Option<Rate> {
        let (mut a, mut b) = (num, den);
        while b != 0 {
            (a, b) = (b, a % b);
        }
        (num > 0 && den > 0).then(|| Rate {
            num: num / a,
            den: den / a,
        })
    }

    /// The numerator of the reduced fraction.
    pub fn num(self) -> u32 {
        self.num
    }

    /// The denominator of the reduced fraction.
    pub fn den(self) -> u32 {
        self.den
    }

    /// Samples per second.
    pub fn hz(self) -> f64 {
        f64::from(self.num) / f64::from(self.den)
    }

    /// The whole samples in a time.
    pub fn samples_in(self, time: Duration) -> u64 {
        let n = time.as_nanos() * u128::from(self.num) / (u128::from(self.den) * 1_000_000_000);
        u64::try_from(n).unwrap_or(u64::MAX)
    }
}

impl core::fmt::Display for Rate {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        write!(f, "{} S/s", self.hz())
    }
}

/// The layout of the samples. I comes first, integers are little-endian.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Format {
    /// `i16` I, `i16` Q.
    Ci16,
    /// `i8` I, `i8` Q.
    Ci8,
    /// Two samples in 5 bytes, 10 bits per number: I0, Q0, I1, Q1, the first
    /// one in the lowest bits. [`ci10_to_ci16`] unpacks them.
    Ci10,
}

impl Format {
    /// Every format, the one with the most bits first.
    pub const ALL: [Format; 3] = [Format::Ci16, Format::Ci10, Format::Ci8];

    pub(crate) fn id(self) -> u8 {
        match self {
            Format::Ci16 => 0,
            Format::Ci8 => 1,
            Format::Ci10 => 2,
        }
    }

    pub(crate) fn from_id(id: u8) -> Option<Format> {
        Format::ALL.into_iter().find(|f| f.id() == id)
    }

    /// The bytes that are whole samples in every format: a buffer holds a
    /// multiple of this.
    pub fn group_bytes(self) -> usize {
        match self {
            Format::Ci16 => 4,
            Format::Ci8 => 2,
            Format::Ci10 => 5,
        }
    }

    /// The samples in [`group_bytes`](Format::group_bytes): 2 with
    /// [`Format::Ci10`], else 1.
    pub fn group_samples(self) -> usize {
        if self == Format::Ci10 { 2 } else { 1 }
    }

    /// The samples of the whole groups in `bytes`.
    pub fn samples_in(self, bytes: usize) -> u64 {
        (bytes / self.group_bytes() * self.group_samples()) as u64
    }

    /// The bytes of the whole groups in `samples`.
    pub fn bytes_for(self, samples: u64) -> usize {
        usize::try_from(samples / self.group_samples() as u64)
            .unwrap_or(usize::MAX)
            .saturating_mul(self.group_bytes())
    }
}

/// Unpacks [`Format::Ci10`] into I, Q, I, Q, … times 32, the scale that
/// [`Format::Ci16`] of the same device has. Bytes behind the last whole group
/// of 5 are ignored.
pub fn ci10_to_ci16(packed: &[u8], out: &mut Vec<i16>) {
    out.reserve(packed.len() / 5 * 4);
    for g in packed.as_chunks::<5>().0 {
        let v = g.iter().rev().fold(0u64, |v, b| v << 8 | u64::from(*b));
        // The ten bits go to the top of an `i16`, one bit too high for the
        // factor 32; the arithmetic shift keeps the sign.
        out.extend([0, 10, 20, 30].map(|at| ((v >> at << 6) as u16 as i16) >> 1));
    }
}

/// Packs I, Q, I, Q, … of [`Format::Ci16`] into [`Format::Ci10`], rounded.
/// The reverse of [`ci10_to_ci16`].
///
/// # Errors
/// `InvalidArgument` for an odd number of samples.
pub fn ci16_to_ci10(iq: &[i16], out: &mut Vec<u8>) -> Result<()> {
    let (groups, rest) = iq.as_chunks::<4>();
    if !rest.is_empty() {
        return Err(Error::InvalidArgument(
            "CI10 holds an even number of samples".to_owned(),
        ));
    }
    out.reserve(groups.len() * 5);
    for g in groups {
        let v = g.iter().rev().fold(0u64, |v, x| {
            let ten = ((i32::from(*x) + 16) >> 5).clamp(-512, 511);
            v << 10 | (ten & 0x3FF) as u64
        });
        out.extend(v.to_le_bytes().iter().take(5));
    }
    Ok(())
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    #[test]
    fn rates_are_exact_fractions() {
        let r = Rate::new(2_000_000, 6).unwrap();
        assert_eq!((r.num(), r.den()), (1_000_000, 3));
        assert_eq!(r.samples_in(Duration::from_secs(3)), 1_000_000);
        assert_eq!(r.samples_in(Duration::from_millis(1)), 333);
        assert!(Rate::new(0, 1).is_none() && Rate::new(1, 0).is_none());
    }

    #[test]
    fn a_group_is_the_least_that_is_whole() {
        assert_eq!(Format::Ci10.samples_in(16_376), 6550);
        assert_eq!(Format::Ci10.bytes_for(6551), 16_375);
        assert_eq!(Format::Ci16.bytes_for(3), 12);
        assert_eq!(Format::Ci8.samples_in(5), 2);
    }

    #[test]
    fn ci10_goes_both_ways() {
        // I0 = 1, Q0 = -1, I1 = 511, Q1 = -512, the first in the lowest bits.
        let packed = [0x01, 0xFC, 0xFF, 0x1F, 0x80];
        let mut iq = Vec::new();
        ci10_to_ci16(&packed, &mut iq);
        assert_eq!(iq, [32, -32, 511 * 32, -512 * 32]);
        let mut back = Vec::new();
        ci16_to_ci10(&iq, &mut back).unwrap();
        assert_eq!(back, packed);
        // Rounded, and it stays inside the ten bits.
        back.clear();
        ci16_to_ci10(&[15, 16, i16::MAX, i16::MIN], &mut back).unwrap();
        iq.clear();
        ci10_to_ci16(&back, &mut iq);
        assert_eq!(iq, [0, 32, 511 * 32, -512 * 32]);
        assert!(ci16_to_ci10(&[1, 2], &mut back).is_err());
    }
}
