//! Full frame (`Config::full_frame`): the picture in it is the plain decoder's to the byte, for
//! every input and standard, and what is around it is the signal's blanking.

use marvindecode::bench::{composite_of, Synth};
use marvindecode::decoder::{Config, Decoder, Input, Standard, FRAME_PARTIAL};

struct Out {
    frames: Vec<(Vec<u8>, u32, u64)>,
    size: (usize, usize),
    at: (usize, usize),
}

fn decode(data: &[u8], cfg: Config) -> Out {
    let mut dec = Decoder::new(cfg);
    let mut frames = Vec::new();
    for c in data.chunks(65_432) {
        dec.push(c);
        while let Some(f) = dec.next_frame() {
            frames.push((f.yuyv.to_vec(), f.flags, f.pair_pos));
        }
    }
    dec.flush();
    while let Some(f) = dec.next_frame() {
        frames.push((f.yuyv.to_vec(), f.flags, f.pair_pos));
    }
    Out { frames, size: dec.frame_size(), at: dec.picture_at() }
}

fn signal(ntsc: bool, input: Input) -> Vec<u8> {
    let mut s = Synth::new();
    s.ntsc = ntsc;
    s.noise = 1.0;
    s.jitter = 1.0;
    let mut v = Vec::new();
    for _ in 0..8 {
        s.frame(&mut v);
    }
    if input == Input::Composite { composite_of(&v) } else { v }
}

fn cfg(ntsc: bool, input: Input, full_frame: bool) -> Config {
    Config {
        standard: if ntsc { Standard::Ntsc } else { Standard::Pal },
        input,
        y_phase: Some(0),
        full_frame,
        threads: 2,
        ..Config::default()
    }
}

#[test]
fn picture_is_unchanged() {
    for ntsc in [false, true] {
        for input in [Input::SVideo, Input::Composite] {
            for bff in [false, true] {
                let data = signal(ntsc, input);
                let mk = |full| Config { bff, h_offset: 3.0, ..cfg(ntsc, input, full) };
                let (a, b) = (decode(&data, mk(false)), decode(&data, mk(true)));
                let what = format!("ntsc {ntsc} {input:?} bff {bff}");
                assert_eq!(b.size, if ntsc { (864, 528) } else { (864, 628) }, "{what}");
                assert_eq!(b.at, if ntsc { (144, 38) } else { (144, 46) }, "{what}");
                assert!(a.frames.len() >= 6, "{what}");
                assert_eq!(a.frames.len(), b.frames.len(), "{what}");
                for (k, (p, f)) in a.frames.iter().zip(&b.frames).enumerate() {
                    assert_eq!(p.2, f.2, "{what} frame {k}: position");
                    for r in 0..a.size.1 {
                        let o = ((r + b.at.1) * 864 + b.at.0) * 2;
                        assert!(
                            p.0[r * 1440..(r + 1) * 1440] == f.0[o..o + 1440],
                            "{what} frame {k} row {r}"
                        );
                    }
                }
                // every row with a line is renewed (the first frame starts anywhere)
                assert!(b.frames[2..].iter().all(|f| f.1 & FRAME_PARTIAL == 0), "{what}");
            }
        }
    }
}

/// With the contrast and brightness the help names, the sync pulses are inside the 8 bits: the
/// hsync in the blanking of every picture row, broad pulses in the vertical interval.
#[test]
fn sync_shows() {
    for ntsc in [false, true] {
        let c = Config { contrast: 0.75, brightness: 70.0, ..cfg(ntsc, Input::SVideo, true) };
        let out = decode(&signal(ntsc, Input::SVideo), c);
        let f = &out.frames[4].0;
        let mean = |r: usize, a: usize, b: usize| {
            (a..b).map(|x| f[(r * 864 + x) * 2] as f64).sum::<f64>() / (b - a) as f64
        };
        // 0H is `144 - act_x0` columns in; the pulse 63 samples long
        let h = if ntsc { 22 } else { 12 };
        let setup = if ntsc { 13.0 } else { 0.0 };
        for r in [100, 101, 300, 401] {
            let (tip, porch) = (mean(r, h + 8, h + 50), mean(r, h + 108, h + 116));
            assert!((porch - (86.0 - setup)).abs() < 3.0, "ntsc {ntsc} row {r}: porch {porch}");
            assert!(tip > 1.5 && (porch - tip - 71.0).abs() < 4.0, "ntsc {ntsc} row {r}: tip {tip}");
        }
        // the first field line of the vertical sync is low over most of its first half
        let r = if ntsc { 1 } else { 2 };
        assert!(mean(r, h + 100, h + 300) < 30.0, "ntsc {ntsc}: broad pulse");
        assert!(f.chunks_exact(2).take(40 * 432).all(|p| p[1] > 100), "no colour garbage");
    }
}
