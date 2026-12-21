//! NTSC-M: S-Video and composite decode to the same picture as PAL does from the same bars (luma
//! levels with the 7.5 IRE setup taken out, chroma hue and saturation), 720 x 480, on any thread
//! count alike.

use marvindecode::bench::{composite_of, Synth};
use marvindecode::decoder::{Config, Decoder, Input, Standard};

fn decode(std: Standard, input: Input, threads: usize, data: &[u8]) -> (Vec<Vec<u8>>, usize) {
    let mut dec = Decoder::new(Config {
        threads,
        input,
        standard: std,
        y_phase: Some(0),
        ..Config::default()
    });
    let h = dec.frame_size().1;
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
    (out, h)
}

fn synth(ntsc: bool, frames: usize) -> Vec<u8> {
    let mut s = Synth::new();
    s.ntsc = ntsc;
    s.noise = 1.0;
    let mut v = Vec::new();
    for _ in 0..frames {
        s.frame(&mut v);
    }
    v
}

/// Mean Y, U - 128, V - 128 of a bar (x0..x1) over rows r0..r1.
fn bar(f: &[u8], x0: usize, x1: usize, r0: usize, r1: usize) -> (f64, f64, f64) {
    let (mut y, mut u, mut v, mut n) = (0.0, 0.0, 0.0, 0.0);
    for r in r0..r1 {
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

#[test]
fn ntsc_bars_as_pal() {
    let pal = synth(false, 6);
    let ntsc = synth(true, 7);
    for input in [Input::SVideo, Input::Composite] {
        let prep = |d: &Vec<u8>| {
            if input == Input::Composite {
                composite_of(d)
            } else {
                d.clone()
            }
        };
        let (p, hp) = decode(Standard::Pal, input, 2, &prep(&pal));
        let (n, hn) = decode(Standard::Ntsc, input, 2, &prep(&ntsc));
        assert_eq!((hp, hn), (576, 480));
        assert!(n.len() >= 5, "{input:?}: {} NTSC frames", n.len());
        let fp = &p[p.len() - 2];
        let fnt = &n[n.len() - 2];
        for (x0, x1) in [(20, 100), (140, 210), (260, 330)] {
            let (yp, up, vp) = bar(fp, x0, x1, 100, 470);
            let (yn, un, vn) = bar(fnt, x0, x1, 80, 400);
            assert!(
                (yp - yn).abs() < 2.0,
                "{input:?} bar {x0}: luma PAL {yp:.1} NTSC {yn:.1}"
            );
            if up.hypot(vp) > 10.0 {
                let hue = ((vn.atan2(un) - vp.atan2(up)).to_degrees() + 540.0) % 360.0 - 180.0;
                let sat = un.hypot(vn) / up.hypot(vp);
                assert!(
                    hue.abs() < 3.0 && (0.96..1.04).contains(&sat),
                    "{input:?} bar {x0}: hue {hue:.1} sat {sat:.3}"
                );
            }
        }
    }
}

#[test]
fn ntsc_same_frames_on_any_thread_count() {
    let data = composite_of(&synth(true, 8));
    let (one, _) = decode(Standard::Ntsc, Input::Composite, 1, &data);
    let (many, _) = decode(Standard::Ntsc, Input::Composite, 5, &data);
    assert_eq!(one.len(), many.len());
    for (i, (a, b)) in one.iter().zip(&many).enumerate() {
        assert!(a == b, "frame {i} differs");
    }
}

/// From a tape (carrier 0.15 % off and jittery, lines jittered): the colours as from a stable
/// source, both inputs. (NTSC's FLL pulls in from +-0.22 %: the burst from line to line is
/// ambiguous by fH.)
#[test]
fn ntsc_tape_colour() {
    let mk = |tape: bool| {
        let mut s = Synth::new();
        s.ntsc = true;
        s.noise = 1.0;
        if tape {
            s.jitter = 1.5;
            s.fsc_scale = 1.0015;
            s.cjit = 30.0;
        }
        let mut v = Vec::new();
        for _ in 0..8 {
            s.frame(&mut v);
        }
        v
    };
    let (clean, tape) = (mk(false), mk(true));
    for input in [Input::SVideo, Input::Composite] {
        let prep = |d: &Vec<u8>| {
            if input == Input::Composite {
                composite_of(d)
            } else {
                d.clone()
            }
        };
        let (a, _) = decode(Standard::Ntsc, input, 2, &prep(&clean));
        let (b, _) = decode(Standard::Ntsc, input, 2, &prep(&tape));
        for (f, (x, y)) in a.iter().zip(&b).enumerate().skip(4) {
            for (x0, x1) in [(140, 210), (260, 330)] {
                let (_, u0, v0) = bar(x, x0, x1, 80, 400);
                let (_, u1, v1) = bar(y, x0, x1, 80, 400);
                let hue = ((v1.atan2(u1) - v0.atan2(u0)).to_degrees() + 540.0) % 360.0 - 180.0;
                let sat = u1.hypot(v1) / u0.hypot(v0);
                assert!(
                    hue.abs() < 6.0 && (0.85..1.15).contains(&sat),
                    "{input:?} frame {f} bar {x0}: hue {hue:.1} sat {sat:.2}"
                );
            }
        }
    }
}
