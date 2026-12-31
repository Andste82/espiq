//! Every profile and format of a real device, both directions, at the lowest
//! level: `ESPIQ_PORT=… cargo test --release --features hw-tests`.
#![cfg(feature = "hw-tests")]
#![allow(clippy::unwrap_used, clippy::indexing_slicing)]

use espiq::{Device, Direction, Format, Profile, Sweep, SweepConfig, TxEvent, ci16_to_ci10};
use std::time::{Duration, Instant};

const TIME: Duration = Duration::from_millis(400);
/// For the rates near the limit of the link: a sender that is a little too
/// slow lives on the reserve of the device for a while.
const LONG: Duration = Duration::from_secs(3);

/// The profiles of a direction with each of their formats.
fn modes(d: &Device, dir: Direction, continuous: bool) -> Vec<(Profile, Format)> {
    let all = d.capabilities(dir).profiles.iter();
    all.filter(|p| p.is_continuous() == continuous)
        .flat_map(|p| p.formats().map(|f| (*p, f)))
        .collect()
}

/// A tone at an eighth of the rate, a quarter of the full scale.
fn tone(format: Format, samples: u64) -> Vec<u8> {
    let iq = (0..samples).flat_map(|n| {
        let (q, i) = (n as f64 * std::f64::consts::FRAC_PI_4).sin_cos();
        [i, q]
    });
    match format {
        Format::Ci8 => iq.map(|v| (v * 32.0) as i8 as u8).collect(),
        Format::Ci16 => iq
            .flat_map(|v| ((v * 8192.0) as i16).to_le_bytes())
            .collect(),
        Format::Ci10 => {
            let iq: Vec<i16> = iq.map(|v| (v * 4096.0) as i16).collect();
            let mut out = Vec::new();
            ci16_to_ci10(&iq, &mut out).unwrap();
            out
        }
    }
}

/// Different sample bytes: a receiver that delivers something.
fn alive(data: &[u8]) -> bool {
    data.iter().any(|b| *b != data[0])
}

fn receive(d: &mut Device, bad: &mut Vec<String>) {
    for (p, f) in modes(d, Direction::Rx, true) {
        d.set_profile(Direction::Rx, p.id, Some(f)).unwrap();
        let mut rx = d.start_rx().unwrap();
        let mut buf = vec![0; 1 << 18];
        // The rate counts from the end of the first block.
        let (mut gaps, mut got, mut first) = (0, 0, None);
        let end = Instant::now() + TIME;
        while Instant::now() < end {
            let b = rx.read(&mut buf).unwrap().unwrap();
            assert!(alive(&buf[..b.bytes]));
            gaps += u32::from(b.marks.gap);
            if first.is_some() {
                got += f.samples_in(b.bytes);
            }
            first.get_or_insert_with(Instant::now);
        }
        let rate = got as f64 / first.unwrap().elapsed().as_secs_f64();
        println!(
            "RX {:>4} {f:?} {}: {rate:.0} S/s, {gaps} gaps",
            p.id, p.rate
        );
        if gaps > 0 || (rate / p.rate.hz() - 1.0).abs() > 0.15 {
            bad.push(format!("RX {} {f:?}", p.id));
        }
    }
    for (p, f) in modes(d, Direction::Rx, false) {
        d.set_profile(Direction::Rx, p.id, Some(f)).unwrap();
        let most = p.max_samples.unwrap() / 2 * 2;
        let s = d.snapshot(most).unwrap();
        println!("snapshot {:>4} {f:?} {}: {most} samples", p.id, p.rate);
        assert!(alive(&s.data) && f.samples_in(s.data.len()) == u64::from(most));
    }
}

fn transmit(d: &mut Device, bad: &mut Vec<String>) {
    let low = d.capabilities(Direction::Tx).gain.unwrap().min;
    d.set_gain(Direction::Tx, low).unwrap();
    for (p, f) in modes(d, Direction::Tx, true) {
        d.set_profile(Direction::Tx, p.id, Some(f)).unwrap();
        let time = if p.rate.hz() >= 5e6 { LONG } else { TIME };
        let samples = p.rate.samples_in(time) / 8 * 8;
        let data = tone(f, samples);
        let mut tx = d.start_tx().unwrap();
        let (mut at, mut underruns) = (0, 0);
        let mut done = false;
        let started = Instant::now();
        while !done {
            if at < data.len() {
                at += tx.write(&data[at..data.len().min(at + 65_536)]).unwrap();
                if at == data.len() {
                    tx.finish().unwrap();
                }
            } else {
                std::thread::sleep(Duration::from_millis(1));
            }
            while let Some(e) = tx.event().unwrap() {
                match e {
                    TxEvent::Underrun { .. } => underruns += 1,
                    TxEvent::Ended { index } => {
                        assert!(underruns > 0 || index == samples);
                        done = true;
                    }
                }
            }
            assert!(started.elapsed() < Duration::from_secs(9));
        }
        println!("TX {:>4} {f:?} {}: {underruns} underruns", p.id, p.rate);
        if underruns > 0 {
            bad.push(format!("TX {} {f:?}", p.id));
        }
    }
    for (p, f) in modes(d, Direction::Tx, false) {
        d.set_profile(Direction::Tx, p.id, Some(f)).unwrap();
        let samples = u64::from(p.max_samples.unwrap() / 8 * 8);
        let data = tone(f, samples);
        let run = d.start_loop(&data, 0).unwrap();
        // Longer than the dead-man time: the driver keeps the loop alive.
        assert!(!run.wait(Duration::from_millis(800)).unwrap());
        drop(run);
        let run = d.start_loop(&data, 10).unwrap();
        assert!(run.wait(Duration::from_secs(3)).unwrap());
        println!("loop {:>4} {f:?} {}: {samples} samples", p.id, p.rate);
    }
}

/// Every band as a whole.
fn sweep(d: &mut Device) {
    for (lo, hi) in d.capabilities(Direction::Rx).bands.clone() {
        let config = SweepConfig {
            span: Some((lo as f64, hi as f64)),
            ..SweepConfig::default()
        };
        let sweep = Sweep::new(d, &config).unwrap();
        let started = Instant::now();
        let mut levels = sweep.run(d).unwrap();
        assert!(levels.iter().all(|l| l.is_finite()));
        let time = started.elapsed();
        levels.sort_by(f32::total_cmp);
        let middle = levels[levels.len() / 2];
        println!(
            "sweep of {lo} to {hi} Hz: {} steps in {time:?}, median {middle:.1} dB",
            sweep.steps()
        );
    }
}

/// Receives and transmits at both ends of every band.
fn every_band(d: &mut Device) {
    for dir in [Direction::Rx, Direction::Tx] {
        let (p, f) = modes(d, dir, true)[0];
        d.set_profile(dir, p.id, Some(f)).unwrap();
        for hz in d
            .capabilities(dir)
            .bands
            .clone()
            .iter()
            .flat_map(|b| [b.0, b.1])
        {
            assert_eq!(d.set_frequency(dir, hz).unwrap(), hz);
            if dir == Direction::Rx {
                let mut rx = d.start_rx().unwrap();
                let mut buf = [0; 4000];
                let n = rx.read(&mut buf).unwrap().unwrap().bytes;
                assert!(alive(&buf[..n]));
            } else {
                let mut tx = d.start_tx().unwrap();
                let data = tone(f, p.rate.samples_in(TIME / 8) / 8 * 8);
                let mut at = 0;
                while at < data.len() {
                    at += tx.write(&data[at..]).unwrap();
                }
                tx.finish().unwrap();
                while tx.event().unwrap().is_none() {
                    std::thread::sleep(Duration::from_millis(1));
                }
            }
            println!("{dir} at {hz} Hz");
        }
    }
}

#[test]
fn every_profile_and_format_works_both_ways() {
    let mut d = match std::env::var("ESPIQ_PORT") {
        Ok(port) => Device::open(&port).unwrap(),
        Err(_) => Device::find().unwrap(),
    };
    println!("{:?}: {:?}", d.info().chip_name(), d.info());
    let mut bad = Vec::new();
    receive(&mut d, &mut bad);
    transmit(&mut d, &mut bad);
    every_band(&mut d);
    sweep(&mut d);
    // Back to receiving after a transmission.
    let (p, f) = modes(&d, Direction::Rx, true)[0];
    d.set_profile(Direction::Rx, p.id, Some(f)).unwrap();
    let mut rx = d.start_rx().unwrap();
    assert!(rx.read(&mut [0; 4000]).unwrap().is_some());
    drop(rx);
    assert_eq!(d.set_correction(20_000).unwrap(), 20_000);
    assert_eq!(d.set_correction(0).unwrap(), 0);
    println!("PING {:?}", d.ping().unwrap());
    assert!(
        d.take_log().iter().all(|l| l.level > 0),
        "an error in the log"
    );
    assert!(bad.is_empty(), "{bad:?}");
}
