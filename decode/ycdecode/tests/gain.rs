//! The front-end gain the decoder asks for, in a closed loop: a weak source is raised once or
//! twice and then left alone, a normal one is not touched, a clipping one goes down until it fits.

use marvindecode::bench::{composite_of, Synth};
use marvindecode::decoder::{Config, Decoder, Input};

/// Runs `secs` of a source `level` times the nominal amplitude; the gain (dB x 10) follows the
/// decoder's requests. Returns the steps it asked for and the last status' peaks.
fn run(level: f64, secs: usize) -> (Vec<i32>, i32, i32) {
    let mut s = Synth::new();
    let tip = s.tip;
    let mut frames = Vec::new();
    for _ in 0..4 {
        let mut v = Vec::new();
        s.frame(&mut v);
        frames.push(composite_of(&v)); // four frames: the PAL colour sequence
    }
    let mut dec = Decoder::new(Config {
        threads: 2,
        input: Input::Composite,
        ..Config::default()
    });
    let (mut gain, mut steps, mut peaks) = (0, Vec::new(), (0, 0));
    for i in 0..secs * 25 {
        let k = level * 10f64.powf(gain as f64 / 200.0);
        let d: Vec<u8> = frames[i % 4]
            .iter()
            .map(|&v| (tip + (v as f64 - tip) * k).round().clamp(0.0, 255.0) as u8)
            .collect();
        dec.push(&d);
        while let Some(f) = dec.next_frame() {
            dec.recycle(f);
        }
        let st = dec.status();
        peaks = (st.peak_now, st.peak_recent);
        if st.gain_step_db10 != 0 {
            gain += st.gain_step_db10;
            steps.push(st.gain_step_db10);
            dec.gain_changed();
        }
    }
    (steps, peaks.0, peaks.1)
}

#[test]
fn normal_source_is_left_alone() {
    let (steps, now, recent) = run(1.0, 9);
    assert!(steps.is_empty(), "{steps:?} (peak {now} / {recent})");
    assert!(now > 0 && (recent - now).abs() < 12, "peak {now} / {recent}");
}

#[test]
fn weak_source_is_raised_and_then_left_alone() {
    let (steps, now, recent) = run(0.5, 16);
    assert!((1..=3).contains(&steps.len()), "{steps:?}");
    assert!(steps.iter().all(|&s| s > 0), "{steps:?}");
    assert!(now > 140 && recent < 254, "peak {now} / {recent}");
}

#[test]
fn clipping_source_goes_down() {
    let (steps, now, recent) = run(2.0, 9);
    assert!(!steps.is_empty(), "peak {now} / {recent}");
    assert!(steps.iter().all(|&s| s == -5), "{steps:?}");
}
