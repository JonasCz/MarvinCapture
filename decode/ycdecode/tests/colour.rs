//! Composite input, and colour from a tape-like source: the same frames on any thread count for
//! composite too, and the right hue when the colour carrier is off frequency in the sample clock
//! (a tape whose lines run slow, its colour crystal-stable) and jitters line by line, for
//! S-Video and composite alike, also while the carrier's frequency swings (a VCR's colour loop).

use marvindecode::bench::{composite_of, Synth};
use marvindecode::decoder::{Config, Decoder, Input, Sep};

fn decode(input: Input, threads: usize, data: &[u8]) -> Vec<Vec<u8>> {
    decode_sep(input, threads, data, Sep::Transform)
}

fn decode_sep(input: Input, threads: usize, data: &[u8], sep: Sep) -> Vec<Vec<u8>> {
    let mut dec = Decoder::new(Config {
        threads,
        input,
        y_phase: Some(0),
        sep,
        ..Config::default()
    });
    let mut out = Vec::new();
    for c in data.chunks(98_765) {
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
    out
}

fn synth(frames: usize, f: impl Fn(&mut Synth)) -> Vec<u8> {
    let mut s = Synth::new();
    f(&mut s);
    let mut v = Vec::new();
    for _ in 0..frames {
        s.frame(&mut v);
    }
    v
}

#[test]
fn composite_same_frames_on_any_thread_count() {
    let data = composite_of(&synth(6, |s| {
        s.jitter = 2.0;
        s.noise = 3.0;
    }));
    let one = decode(Input::Composite, 1, &data);
    assert!(one.len() >= 4, "{} frames", one.len());
    for t in [2, 5] {
        let many = decode(Input::Composite, t, &data);
        assert_eq!(one.len(), many.len(), "{t} threads");
        for (i, (a, b)) in one.iter().zip(&many).enumerate() {
            assert!(a == b, "{t} threads: frame {i} differs");
        }
    }
}

/// Mean (U, V) - 128 of a bar (a 720-wide frame's x0..x1) over rows r0..r1.
fn uv(frame: &[u8], x0: usize, x1: usize, r0: usize, r1: usize) -> (f64, f64) {
    let (mut u, mut v, mut n) = (0.0, 0.0, 0.0);
    for r in r0..r1 {
        for p in x0 / 2..x1 / 2 {
            let o = (r * 360 + p) * 4;
            u += frame[o + 1] as f64 - 128.0;
            v += frame[o + 3] as f64 - 128.0;
            n += 1.0;
        }
    }
    (u / n, v / n)
}

fn check(input: Input, swing: f64) {
    let prep = |d: Vec<u8>| {
        if input == Input::Composite {
            composite_of(&d)
        } else {
            d
        }
    };
    let frames = if swing > 0.0 { 12 } else { 8 };
    let clean = decode(input, 2, &prep(synth(frames, |_| {})));
    let tape = decode(
        input,
        2,
        &prep(synth(frames, |s| {
            s.jitter = 1.5;
            s.noise = 2.0;
            s.fsc_scale = 1.0022;
            s.cjit = 30.0;
            s.swing = swing;
            s.swing_lines = 1200.0;
        })),
    );
    // the last frames (the first ones lock); the red-ish and the blue-ish bar
    for (f, (a, b)) in clean.iter().zip(&tape).enumerate().skip(4) {
        for (x0, x1) in [(140, 210), (260, 330)] {
            let (u0, v0) = uv(a, x0, x1, 150, 450);
            let (u1, v1) = uv(b, x0, x1, 150, 450);
            let hue = ((v1.atan2(u1) - v0.atan2(u0)).to_degrees() + 540.0) % 360.0 - 180.0;
            let sat = u1.hypot(v1) / u0.hypot(v0);
            assert!(hue.abs() < 6.0 && (0.85..1.15).contains(&sat), "{input:?} frame {f} bar {x0}: hue {hue:.1} sat {sat:.2} ({u0:.0},{v0:.0}) -> ({u1:.0},{v1:.0})");
        }
    }
}

#[test]
fn tape_colour_svideo() {
    check(Input::SVideo, 0.0);
}

#[test]
fn tape_colour_composite() {
    check(Input::Composite, 0.0);
}

/// The carrier swinging by +-0.4 % (0.8 % in 600 lines; the VHS copy: 0.4 % in ~600 lines after a
/// dropout; the decoder before 2026-12-20 lost the V switch in most rows at that rate):
/// the FLL follows it without slipping to the next turn (hue bands, frames 541-544 there).
#[test]
fn tape_colour_swing_svideo() {
    check(Input::SVideo, 0.004);
}

#[test]
fn tape_colour_swing_composite() {
    check(Input::Composite, 0.004);
}

/// Composite from a tape (carrier off frequency and jittery, line jitter) with fine luma detail
/// (4 MHz, the same on every line): the tape comb keeps it out of the chroma (cross-colour) and
/// in the luma, where the 1-D band-pass turns it into colour and takes it out of the luma.
#[test]
fn tape_comb_luma_detail() {
    let data = composite_of(&synth(8, |s| {
        s.jitter = 1.0;
        s.noise = 1.0;
        s.fsc_scale = 1.0022;
        s.cjit = 4.0;
        s.detail_mhz = 4.0;
    }));
    // (right half: frame x 380..700; chroma there should be 0, luma a sine of 0.3 x 219 codes)
    let measure = |f: &[u8]| {
        let (mut c2, mut nc, mut y, mut y2, mut ny) = (0.0, 0.0, 0.0, 0.0, 0.0);
        for r in 100..500 {
            for p in 190..350 {
                let o = (r * 360 + p) * 4;
                c2 += (f[o + 1] as f64 - 128.0).powi(2) + (f[o + 3] as f64 - 128.0).powi(2);
                nc += 1.0;
                for q in [0, 2] {
                    let v = f[o + q] as f64;
                    y += v;
                    y2 += v * v;
                    ny += 1.0;
                }
            }
        }
        (
            (c2 / nc).sqrt(),
            (y2 / ny - (y / ny).powi(2)).sqrt() * 2f64.sqrt(),
        )
    };
    let comb = decode_sep(Input::Composite, 2, &data, Sep::Transform);
    let oned = decode_sep(Input::Composite, 2, &data, Sep::OneD);
    for (f, (a, b)) in comb.iter().zip(&oned).enumerate().skip(4) {
        let ((xc_a, y_a), (xc_b, y_b)) = (measure(a), measure(b));
        assert!(
            xc_a < 0.4 * xc_b,
            "frame {f}: cross-colour comb {xc_a:.1} vs 1-D {xc_b:.1}"
        );
        assert!(
            y_a > 2.0 * y_b && y_a > 30.0,
            "frame {f}: 4 MHz luma comb {y_a:.1} vs 1-D {y_b:.1} (source ~66)"
        );
    }
}
