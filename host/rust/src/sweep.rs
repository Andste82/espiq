//! The sweep: the levels over a span wider than one profile, from one
//! snapshot per tuning.
//!
//! Every receiver has noise, a DC offset and leakage around its centre
//! frequency. So the tunings come in pairs half a width apart, and each one
//! sees what the centre of the other one spoils.

use crate::caps::Capabilities;
use crate::{Change, Device, Direction, Error, Format, Profile, Result, Snapshot};
use std::f64::consts::TAU;

/// Hz; no device tunes more coarsely.
const GRID: f64 = 1000.0;
/// Half the width that is left out around the centre, in Hz and in values,
/// whichever is more.
const HOLE_HZ: f64 = 100e3;
const HOLE_VALUES: f64 = 3.0;
/// The shortest FFT, and the most tunings of a sweep.
const SHORTEST: u32 = 16;
const MOST_STEPS: usize = 512;

/// What a sweep shows.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct SweepConfig {
    /// The span in Hz; `None`: all that the first band shows.
    pub span: Option<(f64, f64)>,
    /// The most Hz between two values.
    pub resolution: f64,
    /// Spectra averaged per tuning, as many as fit into a snapshot.
    pub average: u32,
    /// A snapshot profile; `None`: the widest one.
    pub profile: Option<u16>,
}

impl Default for SweepConfig {
    fn default() -> SweepConfig {
        SweepConfig {
            span: None,
            resolution: 100e3,
            average: 4,
            profile: None,
        }
    }
}

/// What one tuning sees: `half` on both sides of the centre, but not `hole`.
#[derive(Debug, Clone, Copy)]
struct Reach {
    half: f64,
    hole: f64,
    band: (f64, f64),
}

impl Reach {
    /// What one tuning sees on each side, and the hole. The grid moves a
    /// tuning by half a step at most: so much less.
    fn sides(&self) -> (f64, f64) {
        (self.half - GRID, self.hole + GRID)
    }

    /// Whether two tunings can see the holes of each other.
    fn is_wide(&self) -> bool {
        let (half, hole) = self.sides();
        half - hole > 2.0 * hole
    }

    fn on_grid(&self, hz: f64) -> f64 {
        let (lowest, highest) = self.band;
        ((hz / GRID).round() * GRID).max(lowest).min(highest)
    }

    /// The tunings, so that everything in the span is outside the hole of
    /// one; `None` if a part cannot be reached.
    fn plan(&self, (start, stop): (f64, f64)) -> Option<Vec<f64>> {
        let (half, hole) = self.sides();
        let (lowest, highest) = self.band;
        let apart = half - hole;
        if !self.is_wide() {
            return None;
        }
        let mut out = Vec::new();
        let mut seen = start;
        while seen < stop {
            let a = self.on_grid(seen + half);
            if a - self.half > seen || a + half <= seen || out.len() + 2 > MOST_STEPS {
                return None;
            }
            out.push(a);
            seen = a + half;
            if stop > a - hole {
                // Somebody has to look into the hole of `a`: from above, at
                // the upper end of the band from below.
                let b = match a + apart {
                    b if b <= highest => b,
                    _ if highest - a >= 2.0 * hole => highest,
                    _ => a - apart,
                };
                if b < lowest {
                    return None;
                }
                let b = self.on_grid(b);
                out.push(b);
                seen = seen.max(b + half);
            }
        }
        Some(out)
    }

    /// The tuning that sees `hz` closest to its centre, outside its hole.
    fn best(&self, tunings: &[f64], hz: f64) -> Option<usize> {
        let off = |c: &f64| (hz - c).abs();
        tunings
            .iter()
            .enumerate()
            .filter(|(_, c)| (self.hole..=self.half).contains(&off(c)))
            .min_by(|a, b| off(a.1).total_cmp(&off(b.1)))
            .map(|(i, _)| i)
    }
}

/// A sweep of a device: planned once, run as often as needed.
#[derive(Debug, Clone)]
pub struct Sweep {
    profile: Profile,
    format: Format,
    full_scale: f64,
    start: f64,
    width: f64,
    /// Samples per spectrum, a power of two.
    size: usize,
    /// Samples per tuning.
    samples: u32,
    tunings: Vec<f64>,
    /// The tuning of every value.
    from: Vec<usize>,
}

impl Sweep {
    /// Plans a sweep with what the receiver of the device can do.
    ///
    /// # Errors
    /// `Unsupported` if there is no snapshot profile, `InvalidArgument` for
    /// a span or a resolution the profile cannot do.
    pub fn new(device: &Device, config: &SweepConfig) -> Result<Sweep> {
        Sweep::plan(device.capabilities(Direction::Rx), config)
    }

    fn plan(caps: &Capabilities, config: &SweepConfig) -> Result<Sweep> {
        let invalid = |text: String| Err(Error::InvalidArgument(text));
        let usable =
            |p: &&Profile| !p.is_continuous() && config.profile.is_none_or(|id| id == p.id);
        // Of equally wide ones the fastest: less folds into its band.
        let widest = |a: &&Profile, b: &&Profile| {
            let rates = a.rate.hz().total_cmp(&b.rate.hz());
            a.bandwidth.cmp(&b.bandwidth).then(rates)
        };
        let found = caps.profiles.iter().filter(usable).max_by(widest).copied();
        let Some((profile, format)) = found.and_then(|p| Some((p, p.formats().next()?))) else {
            return Err(Error::Unsupported("no such snapshot profile".to_owned()));
        };
        let most = profile.max_samples.unwrap_or(0);
        let rate = profile.rate.hz();
        // The band with the middle of the span, or the nearest one.
        let middle = config.span.map_or(0.0, |(a, b)| f64::midpoint(a, b));
        let bands = caps.bands.iter().map(|(lo, hi)| (*lo as f64, *hi as f64));
        let off = |b: &(f64, f64)| (b.0 - middle).max(middle - b.1).max(0.0);
        let Some(band) = bands.min_by(|a, b| off(a).total_cmp(&off(b))) else {
            return Err(Error::Unsupported("the device has no band".to_owned()));
        };
        let reach = |size: u32| Reach {
            half: f64::from(profile.bandwidth) / 2.0,
            hole: HOLE_HZ.max(HOLE_VALUES * rate / f64::from(size)),
            band,
        };
        let mut size = SHORTEST;
        while size <= most && rate / f64::from(size) > config.resolution * 1.0001 {
            size *= 2;
        }
        if size > most || config.resolution.is_nan() || config.resolution <= 0.0 {
            return invalid(format!(
                "profile {} cannot resolve {} Hz with {most} samples",
                profile.id, config.resolution
            ));
        }
        // Wide values make a wide hole.
        while !reach(size).is_wide() && size * 2 <= most {
            size *= 2;
        }
        let width = rate / f64::from(size);
        let reach = reach(size);
        let edge = reach.half - 2.0 * GRID;
        let all = (band.0 - edge, band.1 + edge);
        let (start, stop) = config.span.unwrap_or(all);
        let values = ((stop - start) / width + 1e-6).floor();
        let tunings = (values >= 1.0).then(|| reach.plan((start, stop))).flatten();
        let Some(tunings) = tunings else {
            return invalid(format!(
                "cannot sweep {start} to {stop} Hz in steps of {width} Hz; this band shows {} to {} Hz",
                all.0, all.1
            ));
        };
        let from: Option<Vec<usize>> = (0..values as usize)
            .map(|k| reach.best(&tunings, start + (k as f64 + 0.5) * width))
            .collect();
        let Some(from) = from else {
            return invalid(format!("cannot see all of {start} to {stop} Hz"));
        };
        Ok(Sweep {
            samples: size * config.average.clamp(1, most / size),
            size: size as usize,
            full_scale: f64::from(caps.full_scale(format)),
            profile,
            format,
            start,
            width,
            tunings,
            from,
        })
    }

    /// The lower edge of the first value in Hz.
    pub fn start(&self) -> f64 {
        self.start
    }

    /// Hz per value.
    pub fn resolution(&self) -> f64 {
        self.width
    }

    /// The number of values.
    pub fn values(&self) -> usize {
        self.from.len()
    }

    /// The number of tunings of a pass.
    pub fn steps(&self) -> usize {
        self.tunings.len()
    }

    /// The profile it uses.
    pub fn profile(&self) -> Profile {
        self.profile
    }

    /// One pass: the levels in dB, where 0 dB is a carrier at the full scale
    /// of the converter. The device keeps the profile and the last frequency
    /// of the sweep; the gain is the one that is set.
    ///
    /// # Errors
    /// As [`Device::set`] and [`Device::snapshot`].
    pub fn run(&self, device: &mut Device) -> Result<Vec<f32>> {
        let mut levels = vec![f32::NAN; self.values()];
        for step in 0..self.steps() {
            self.step(device, step, &mut levels)?;
        }
        Ok(levels)
    }

    /// One tuning of a pass: fills in the values it sees.
    ///
    /// # Errors
    /// As [`Sweep::run`]; `InvalidArgument` for a step that does not exist or
    /// if `levels` does not have [`Sweep::values`] values.
    pub fn step(&self, device: &mut Device, step: usize, levels: &mut [f32]) -> Result<()> {
        let tuning = self.tunings.get(step);
        let Some(hz) = tuning.filter(|_| levels.len() == self.values()) else {
            return Err(Error::InvalidArgument(format!(
                "no step {step} with {} values in this sweep",
                levels.len()
            )));
        };
        let now = device.settings(Direction::Rx);
        let same = (now.profile, now.format) == (self.profile.id, self.format);
        let change = Change {
            frequency: Some(*hz as u64),
            profile: (!same).then_some(self.profile.id),
            format: (!same).then_some(self.format),
            ..Change::default()
        };
        device.set(Direction::Rx, &change)?;
        let snapshot = device.snapshot(self.samples)?;
        let power = self.spectrum(&snapshot);
        let middle = self.size as f64 / 2.0;
        for (k, level) in levels.iter_mut().enumerate() {
            if self.from.get(k) != Some(&step) {
                continue;
            }
            let value = self.start + (k as f64 + 0.5) * self.width;
            // A cast to an integer ends at 0.
            let at = ((value - snapshot.frequency as f64) / self.width + middle).round() as usize;
            let p = power.get(at.min(self.size - 1)).copied().unwrap_or(0.0);
            *level = (10.0 * (p + 1e-20).log10()) as f32;
        }
        Ok(())
    }

    /// The mean power spectrum of a snapshot, the lowest frequency first.
    fn spectrum(&self, snapshot: &Snapshot) -> Vec<f64> {
        let mut iq = decode(snapshot);
        let n = iq.len().max(1) as f64;
        let sum = iq.iter().fold((0.0, 0.0), |s, x| (s.0 + x.0, s.1 + x.1));
        for x in &mut iq {
            *x = (x.0 - sum.0 / n, x.1 - sum.1 / n);
        }
        let turn: Vec<Complex> = (0..self.size)
            .map(|k| {
                let (sin, cos) = (TAU * k as f64 / self.size as f64).sin_cos();
                (cos, -sin)
            })
            .collect();
        let blocks = iq.chunks_exact_mut(self.size);
        // The sum of the Hann window is half its length.
        let scale = 1.0 / (self.full_scale * self.size as f64 / 2.0).powi(2);
        let scale = scale / blocks.len().max(1) as f64;
        let mut power = vec![0.0; self.size];
        for x in blocks {
            for (x, t) in x.iter_mut().zip(&turn) {
                let window = (1.0 - t.0) / 2.0;
                *x = (x.0 * window, x.1 * window);
            }
            fft(x, &turn);
            for (p, x) in power.iter_mut().zip(x.iter()) {
                *p += (x.0 * x.0 + x.1 * x.1) * scale;
            }
        }
        power.rotate_left(self.size / 2);
        power
    }
}

type Complex = (f64, f64);

fn decode(s: &Snapshot) -> Vec<Complex> {
    let pairs = |iq: &[i16]| -> Vec<Complex> {
        let pairs = iq.as_chunks::<2>().0.iter();
        pairs.map(|[i, q]| (f64::from(*i), f64::from(*q))).collect()
    };
    match s.format {
        Format::Ci8 => {
            let iq: Vec<i16> = s.data.iter().map(|b| i16::from(*b as i8)).collect();
            pairs(&iq)
        }
        Format::Ci16 => {
            let words = s.data.as_chunks::<2>().0.iter();
            let iq: Vec<i16> = words.map(|b| i16::from_le_bytes(*b)).collect();
            pairs(&iq)
        }
        Format::Ci10 => {
            let mut iq = Vec::new();
            crate::ci10_to_ci16(&s.data, &mut iq);
            let ten: Vec<i16> = iq.iter().map(|v| v / 32).collect();
            pairs(&ten)
        }
    }
}

/// In place; the length is a power of two, `turn` one turn in as many steps.
fn fft(x: &mut [Complex], turn: &[Complex]) {
    let n = x.len();
    let bits = n.trailing_zeros();
    for i in 0..n {
        let j = i.reverse_bits() >> (usize::BITS - bits);
        if i < j {
            x.swap(i, j);
        }
    }
    let mut half = 1;
    while half < n {
        for part in x.chunks_exact_mut(2 * half) {
            let (low, high) = part.split_at_mut(half);
            let turns = turn.iter().step_by(n / (2 * half));
            for ((a, b), t) in low.iter_mut().zip(high).zip(turns) {
                let v = (b.0 * t.0 - b.1 * t.1, b.0 * t.1 + b.1 * t.0);
                (*a, *b) = ((a.0 + v.0, a.1 + v.1), (a.0 - v.0, a.1 - v.1));
            }
        }
        half *= 2;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::Rate;

    fn reach(hole: f64, lowest: f64, highest: f64) -> Reach {
        Reach {
            half: 8e6,
            hole,
            band: (lowest, highest),
        }
    }

    fn covers(r: &Reach, start: f64, stop: f64, most: usize) {
        let tunings = r.plan((start, stop)).unwrap();
        assert!(tunings.len() <= most, "{} tunings", tunings.len());
        assert!(tunings.iter().all(|t| (r.band.0..=r.band.1).contains(t)));
        for k in 0..=5000 {
            let hz = start + (stop - start) * f64::from(k) / 5000.0;
            assert!(r.best(&tunings, hz).is_some(), "{hz} Hz is not seen");
        }
    }

    #[test]
    fn everything_is_seen_beside_the_centre_of_a_tuning() {
        let r = reach(234e3, 2400e6, 2500e6);
        covers(&r, 2392.01e6, 2507.99e6, 12);
        covers(&r, 2400e6, 2483.5e6, 9);
        covers(&r, 2440e6, 2441e6, 1);
        covers(&r, 2499e6, 2507.9e6, 2);
        covers(&r, 2392.01e6, 2401e6, 2);
        let mut noise = crate::wire::tests::Noise(7);
        for _ in 0..200 {
            let start = 2392.01e6 + (noise.next() % 11_000) as f64 * 1e4;
            let wide = (1 + noise.next() % 3000) as f64 * 1e4;
            covers(&r, start, (start + wide).min(2507.99e6), MOST_STEPS);
        }
    }

    #[test]
    fn a_span_out_of_reach_is_refused() {
        let r = reach(234e3, 2400e6, 2500e6);
        for span in [(2380e6, 2420e6), (2480e6, 2520e6), (5180e6, 5200e6)] {
            assert!(r.plan(span).is_none());
        }
        assert!(reach(3e6, 2400e6, 2500e6).plan((2400e6, 2500e6)).is_none());
    }

    /// A carrier of half the full scale 40 values above the centre, one 40 dB
    /// weaker 70 below, and a DC offset; in every format.
    #[test]
    fn levels_and_places_are_right() {
        for (format, full, weak) in [
            (Format::Ci16, 16384.0, 0.3),
            (Format::Ci10, 512.0, 2.0),
            (Format::Ci8, 128.0, 6.0),
        ] {
            let sweep = Sweep {
                profile: Profile::for_test(1, Rate::new(1, 1).unwrap()),
                format,
                full_scale: full,
                start: 0.0,
                width: 1.0,
                size: 256,
                samples: 768,
                tunings: Vec::new(),
                from: Vec::new(),
            };
            let iq = (0..768).flat_map(|k| {
                let turn = TAU * f64::from(k) / 256.0;
                let (a, b) = (turn * 40.0, -turn * 70.0);
                let i = a.cos() / 2.0 + b.cos() / 200.0 + 0.05;
                let q = a.sin() / 2.0 + b.sin() / 200.0 - 0.03;
                [i, q].map(|v| (v * full).round() as i16)
            });
            let data = match format {
                Format::Ci16 => iq.flat_map(i16::to_le_bytes).collect(),
                Format::Ci8 => iq.map(|v| v as i8 as u8).collect(),
                Format::Ci10 => {
                    let mut out = Vec::new();
                    let iq: Vec<i16> = iq.map(|v| v * 32).collect();
                    crate::ci16_to_ci10(&iq, &mut out).unwrap();
                    out
                }
            };
            let p = sweep.spectrum(&Snapshot {
                data,
                format,
                rate: Rate::new(1, 1).unwrap(),
                frequency: 0,
            });
            let db = |k: usize| 10.0 * p[k].log10();
            assert!((db(128 + 40) + 6.02).abs() < 0.1, "{}", db(128 + 40));
            assert!((db(128 - 70) + 46.02).abs() < weak, "{}", db(128 - 70));
            assert!(db(128) < -50.0);
        }
    }
}
