//! The 525-line colour systems on the 4.43 MHz carrier, NTSC 4.43 and PAL-60: the colours of NTSC-M's bars, and the automatic choice between the three.

use marvindecode::bench::{composite_of, Synth};
use marvindecode::decoder::{Config, Decoder, Input, Standard};

const FROM: usize = 8;

fn synth(std: Standard, tape: bool, frames: usize) -> Vec<u8> {
    let mut s = Synth::new();
    s.ntsc = true;
    s.noise = 1.0;
    s.sc443 = std != Standard::Ntsc;
    s.vswitch = std == Standard::Pal60;
    if tape {
        s.jitter = 1.5;
        s.fsc_scale = 1.0004;
        s.cjit = 15.0;
    }
    let mut v = Vec::new();
    for _ in 0..frames {
        s.frame(&mut v);
    }
    v
}

fn decode(cfg: Config, data: &[u8]) -> (Vec<Vec<u8>>, Option<Standard>) {
    let mut dec = Decoder::new(Config {
        y_phase: Some(0),
        ..cfg
    });
    assert_eq!(dec.frame_size(), (720, 480));
    let mut out = Vec::new();
    for c in data.chunks(65_432) {
        dec.push(c);
        while let Some(f) = dec.next_frame() {
            out.push(f.yuyv.to_vec());
            dec.recycle(f);
        }
    }
    dec.flush();
    while let Some(f) = dec.next_frame() {
        out.push(f.yuyv.to_vec());
    }
    let s = dec.status().standard;
    (out, s)
}

fn prep(input: Input, d: &[u8]) -> Vec<u8> {
    if input == Input::Composite {
        composite_of(d)
    } else {
        d.to_vec()
    }
}

/// Mean Y, U - 128, V - 128 of a bar.
fn bar(f: &[u8], x0: usize, x1: usize) -> (f64, f64, f64) {
    let (mut y, mut u, mut v, mut n) = (0.0, 0.0, 0.0, 0.0);
    for r in 80..400 {
        for p in x0 / 2..x1 / 2 {
            let o = (r * 360 + p) * 4;
            y += f[o] as f64 + f[o + 2] as f64;
            u += f[o + 1] as f64 - 128.0;
            v += f[o + 3] as f64 - 128.0;
            n += 1.0;
        }
    }
    (y / n / 2.0, u / n, v / n)
}

fn same_colours(what: &str, want: &[u8], got: &[u8], hue_max: f64, sat_max: f64) {
    for (x0, x1) in [(20, 100), (140, 210), (260, 330)] {
        let (y0, u0, v0) = bar(want, x0, x1);
        let (y1, u1, v1) = bar(got, x0, x1);
        assert!((y0 - y1).abs() < 2.5, "{what} bar {x0}: luma {y0:.1} / {y1:.1}");
        if u0.hypot(v0) > 10.0 {
            let hue = ((v1.atan2(u1) - v0.atan2(u0)).to_degrees() + 540.0) % 360.0 - 180.0;
            let sat = u1.hypot(v1) / u0.hypot(v0);
            assert!(
                hue.abs() < hue_max && (sat - 1.0).abs() < sat_max,
                "{what} bar {x0}: hue {hue:.1} sat {sat:.3}"
            );
        }
    }
}

const SOURCES: [Standard; 3] = [Standard::Ntsc, Standard::Ntsc443, Standard::Pal60];

/// Every source decoded as what it is, and found from every start: same colours, right standard.
fn check(input: Input, tape: bool) {
    let cfg = |standard, auto_colour| Config {
        standard,
        auto_colour,
        input,
        threads: 2,
        ..Config::default()
    };
    let clean = prep(input, &synth(Standard::Ntsc, false, FROM));
    let (reference, _) = decode(cfg(Standard::Ntsc, false), &clean);
    let want = reference.last().unwrap();
    let (hue, sat) = if tape { (6.0, 0.15) } else { (3.0, 0.04) };
    for std in SOURCES {
        let data = prep(input, &synth(std, tape, FROM + 5));
        for (start, auto) in [
            (std, false),
            (Standard::Ntsc, true),
            (Standard::Ntsc443, true),
            (Standard::Pal60, true),
        ] {
            let what = format!("{input:?} tape {tape} {std:?}, {start:?} auto {auto}");
            let (f, found) = decode(cfg(start, auto), &data);
            assert_eq!(found, Some(std), "{what}");
            assert!(f.len() > FROM, "{what}: {} frames", f.len());
            for g in &f[FROM..] {
                same_colours(&what, want, g, hue, sat);
            }
        }
    }
}

#[test]
fn svideo() {
    check(Input::SVideo, false);
}

#[test]
fn composite() {
    check(Input::Composite, false);
}

#[test]
fn svideo_tape() {
    check(Input::SVideo, true);
}

#[test]
fn composite_tape() {
    check(Input::Composite, true);
}

/// The source changes while the decoder runs.
#[test]
fn follows_a_change() {
    let mut data = synth(Standard::Ntsc443, false, 10);
    data.extend(synth(Standard::Pal60, false, 10));
    data.extend(synth(Standard::Ntsc, false, 10));
    let one = |threads, n: usize| {
        decode(
            Config {
                standard: Standard::Ntsc,
                auto_colour: true,
                input: Input::Composite,
                threads,
                ..Config::default()
            },
            &composite_of(&data[..n * 525 * 858 * 2]),
        )
    };
    assert_eq!(one(2, 10).1, Some(Standard::Ntsc443));
    assert_eq!(one(2, 20).1, Some(Standard::Pal60));
    let (many, found) = one(5, 30);
    assert_eq!(found, Some(Standard::Ntsc));
    let (single, _) = one(1, 30);
    assert!(many == single, "the frames depend on the thread count");
}

/// Black and white (no burst): stays what it was.
#[test]
fn no_burst_no_change() {
    let mut data = synth(Standard::Ntsc, false, 8);
    for p in data.chunks_exact_mut(2) {
        p[1] = 128;
    }
    let cfg = Config {
        standard: Standard::Ntsc,
        auto_colour: true,
        threads: 1,
        ..Config::default()
    };
    assert_eq!(decode(cfg, &data).1, Some(Standard::Ntsc));
}
