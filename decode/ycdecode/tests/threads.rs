//! The rendering threads change nothing: the same frames with one thread as with several, and a
//! decoder with threads shuts down when dropped (also mid-stream).

use marvindecode::bench::Synth;
use marvindecode::decoder::{Config, Decoder};

fn decode(threads: usize, input: &[u8]) -> Vec<(u64, u32, Vec<u8>)> {
    let mut dec = Decoder::new(Config { threads, y_phase: Some(0), ..Config::default() });
    let mut out = Vec::new();
    // odd chunk sizes, so pairs and lines straddle the pushes
    for c in input.chunks(123_457) {
        dec.push(c);
        while let Some(f) = dec.next_frame() {
            out.push((f.index, f.flags, f.yuyv.to_vec()));
            dec.recycle(f);
        }
    }
    dec.flush();
    while let Some(f) = dec.next_frame() {
        out.push((f.index, f.flags, f.yuyv.to_vec()));
    }
    out
}

#[test]
fn same_frames_on_any_thread_count() {
    let mut s = Synth::new();
    s.jitter = 2.0;
    s.noise = 3.0;
    let mut input = Vec::new();
    for _ in 0..8 {
        s.frame(&mut input);
    }
    let one = decode(1, &input);
    assert!(one.len() >= 6, "{} frames", one.len());
    for t in [2, 3, 8] {
        let many = decode(t, &input);
        assert_eq!(one.len(), many.len(), "{t} threads");
        for (a, b) in one.iter().zip(&many) {
            assert!(a == b, "{t} threads: frame {} differs", a.0);
        }
    }
}

#[test]
fn drop_mid_stream() {
    let mut s = Synth::new();
    let mut input = Vec::new();
    for _ in 0..3 {
        s.frame(&mut input);
    }
    for _ in 0..20 {
        let mut dec = Decoder::new(Config { threads: 4, y_phase: Some(0), ..Config::default() });
        assert_eq!(dec.threads(), 4);
        dec.push(&input);
        drop(dec);
    }
}
