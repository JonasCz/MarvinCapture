//! The 3-D (frame) comb on a stable composite source: the same frames on any thread count (the
//! fields' history is shared by the workers), and on still fine luma detail no more cross-colour
//! than Transform PAL 2-D.

use marvindecode::bench::{composite_of, Synth};
use marvindecode::decoder::{Config, Decoder, Input, Sep};

fn decode(threads: usize, sep: Sep, data: &[u8]) -> Vec<Vec<u8>> {
    let mut dec = Decoder::new(Config {
        threads,
        input: Input::Composite,
        y_phase: Some(0),
        sep,
        ..Config::default()
    });
    let mut out = Vec::new();
    for c in data.chunks(77_777) {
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

fn stable(frames: usize, detail: f64) -> Vec<u8> {
    let mut s = Synth::new();
    s.noise = 1.0;
    s.detail_mhz = detail;
    let mut v = Vec::new();
    for _ in 0..frames {
        s.frame(&mut v);
    }
    composite_of(&v)
}

#[test]
fn comb3d_same_frames_on_any_thread_count() {
    // (bars still, the ramp moving)
    let data = stable(10, 0.0);
    let one = decode(1, Sep::Transform3d, &data);
    assert!(one.len() >= 8, "{} frames", one.len());
    for t in [3, 8] {
        let many = decode(t, Sep::Transform3d, &data);
        assert_eq!(one.len(), many.len());
        for (i, (a, b)) in one.iter().zip(&many).enumerate() {
            assert!(a == b, "{t} threads: frame {i} differs");
        }
    }
}

#[test]
fn comb3d_still_detail() {
    let data = stable(10, 4.3);
    let d2 = decode(2, Sep::Transform, &data);
    let d3 = decode(2, Sep::Transform3d, &data);
    // chroma in the right half (none in the source), the later frames (history there)
    let xc = |f: &[u8]| {
        let (mut c2, mut n) = (0.0, 0.0);
        for r in 100..500 {
            for p in 190..350 {
                let o = (r * 360 + p) * 4;
                c2 += (f[o + 1] as f64 - 128.0).powi(2) + (f[o + 3] as f64 - 128.0).powi(2);
                n += 1.0;
            }
        }
        (c2 / n).sqrt()
    };
    for (f, (a, b)) in d2.iter().zip(&d3).enumerate().skip(6) {
        let (x2, x3) = (xc(a), xc(b));
        assert!(
            x3 <= x2 + 0.3 && x3 < 2.0,
            "frame {f}: cross-colour 3-D {x3:.2} vs 2-D {x2:.2}"
        );
    }
}
