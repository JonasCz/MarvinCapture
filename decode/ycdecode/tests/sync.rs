//! Sync through a damaged source (composite, as araw captures a tape): fields coast through a
//! missing vertical sync with the picture intact, a stretch without any sync or with noise comes
//! out as unlocked frames on the frame grid (never as a picture), and the decoder locks again
//! after it, also when the source's field timing moved.

use marvindecode::bench::{composite_of, Synth};
use marvindecode::decoder::{Config, Decoder, Input, FRAME_REPEATED, FRAME_UNLOCKED};

const N: usize = 864;
const FRAME: usize = 625 * N;

struct Out {
    frames: Vec<(u64, u32, Vec<u8>)>,
    fields_coasted: u64,
    vsync_rejected: u64,
}

fn decode(data: &[u8]) -> Out {
    let mut dec = Decoder::new(Config {
        threads: 2,
        input: Input::Composite,
        ..Config::default()
    });
    let mut frames = Vec::new();
    let take = |dec: &mut Decoder, frames: &mut Vec<(u64, u32, Vec<u8>)>| {
        while let Some(f) = dec.next_frame() {
            frames.push((f.index, f.flags, f.yuyv.to_vec()));
            dec.recycle(f);
        }
    };
    for c in data.chunks(77_777) {
        dec.push(c);
        take(&mut dec, &mut frames);
    }
    dec.flush();
    take(&mut dec, &mut frames);
    let s = dec.status();
    Out {
        frames,
        fields_coasted: s.fields_coasted,
        vsync_rejected: s.vsync_rejected,
    }
}

fn synth(frames: usize) -> Vec<u8> {
    let mut s = Synth::new();
    s.jitter = 1.0;
    s.noise = 2.0;
    let mut v = Vec::new();
    for _ in 0..frames {
        s.frame(&mut v);
    }
    composite_of(&v)
}

/// Lines `lines` (0 = PAL line 1) of frame `f` at the blanking level (no sync: a dropout).
fn blank_lines(d: &mut [u8], f: usize, lines: std::ops::Range<usize>, level: u8) {
    for l in lines {
        let a = f * FRAME + l * N;
        d[a..a + N].fill(level);
    }
}

/// Mean absolute luma difference of two YUY2 frames.
fn luma_diff(a: &[u8], b: &[u8]) -> f64 {
    let s: u64 = a
        .iter()
        .zip(b)
        .step_by(2)
        .map(|(x, y)| (*x as i64 - *y as i64).unsigned_abs())
        .sum();
    s as f64 / (a.len() / 2) as f64
}

fn by_index(o: &Out, i: u64) -> Option<&(u64, u32, Vec<u8>)> {
    o.frames
        .iter()
        .find(|f| f.0 == i && f.1 & FRAME_REPEATED == 0)
}

#[test]
fn coasts_through_missing_vertical_syncs() {
    let clean = synth(30);
    let mut bad = clean.clone();
    // frames 10..16: both fields' vertical intervals gone (PAL lines 1-6 and 311-319)
    for f in 10..16 {
        blank_lines(&mut bad, f, 0..6, 64);
        blank_lines(&mut bad, f, 310..319, 64);
    }
    let a = decode(&clean);
    let b = decode(&bad);
    assert!(b.fields_coasted >= 10, "coasted {}", b.fields_coasted);
    for i in 3..28 {
        let fa = by_index(&a, i).expect("clean frame");
        let fb = by_index(&b, i).unwrap_or_else(|| panic!("frame {i} missing"));
        assert_eq!(fb.1 & FRAME_UNLOCKED, 0, "frame {i} unlocked");
        let d = luma_diff(&fa.2, &fb.2);
        assert!(d < 1.0, "frame {i}: luma differs by {d}");
    }
}

/// By how many lines each field of `b` is off against `a`: the best match over the picture's lower part.
fn field_shift(a: &[u8], b: &[u8]) -> [i32; 2] {
    let w = 1440;
    [0, 1].map(|p| {
        let cost = |k: i32| -> f64 {
            (30..270)
                .map(|r: i32| {
                    let ra = (2 * r as usize + p) * w;
                    let rb = (2 * (r + k) as usize + p) * w;
                    luma_diff(&a[ra..ra + w], &b[rb..rb + w])
                })
                .sum()
        };
        (-4..=4)
            .min_by(|&x, &y| cost(x).total_cmp(&cost(y)))
            .unwrap()
    })
}

/// Tracking noise over the vertical interval, field after field (a VHS tape, 2026-12-27): the line
/// flywheel follows edges in it that are none and comes out a line early or late now and then;
/// the fields must stay where they are.
#[test]
fn fields_stay_through_noise_over_the_vertical_interval() {
    let clean = synth(90);
    let mut bad = clean.clone();
    let mut x = 12345u32;
    for f in 8..88 {
        for (a, b) in [(0, 14), (310, 327), (622, 625)] {
            // (slow enough for dips that look like syncs)
            for v in bad[f * FRAME + a * N..f * FRAME + b * N].chunks_mut(50) {
                x ^= x << 13;
                x ^= x >> 17;
                x ^= x << 5;
                v.fill((x >> 8) as u8 % 165);
            }
        }
    }
    let a = decode(&clean);
    let b = decode(&bad);
    assert!(b.fields_coasted >= 100, "coasted {}", b.fields_coasted);
    let moved: Vec<u64> = (10..88)
        .filter(|&i| {
            let fa = by_index(&a, i).expect("clean frame");
            by_index(&b, i).is_none_or(|fb| field_shift(&fa.2, &fb.2) != [0, 0])
        })
        .collect();
    assert!(moved.len() <= 1, "frames moved: {moved:?}");
}

#[test]
fn false_vertical_sync_is_not_believed() {
    let clean = synth(24);
    let mut bad = clean.clone();
    // a vertical interval in the middle of frame 10's first field (a dropout over the picture
    // showing the pulses of another field: PAL lines 622-8 copied over lines 150-161)
    let src = 9 * FRAME + 621 * N;
    let piece = clean[src..src + 12 * N].to_vec();
    bad[10 * FRAME + 150 * N..10 * FRAME + 162 * N].copy_from_slice(&piece);
    let a = decode(&clean);
    let b = decode(&bad);
    assert!(b.vsync_rejected >= 1, "rejected {}", b.vsync_rejected);
    for i in 3..22 {
        let fa = by_index(&a, i).expect("clean frame");
        let fb = by_index(&b, i).unwrap_or_else(|| panic!("frame {i} missing"));
        assert_eq!(fb.1 & FRAME_UNLOCKED, 0, "frame {i} unlocked");
        if i != 10 {
            assert!(luma_diff(&fa.2, &fb.2) < 1.0, "frame {i} moved");
        }
    }
}

#[test]
fn blank_stretch_and_noise_are_unlocked_then_locks_again() {
    let mut d = synth(12);
    // frames 6..12: no sync at all (a blank stretch between recordings)
    for f in 6..12 {
        blank_lines(&mut d, f, 0..625, 64);
    }
    // then noise (snow) for 4 frames (12..16)
    let mut x = 12345u32;
    let mut noise = vec![0u8; 4 * FRAME];
    for v in noise.iter_mut() {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        *v = (x % 165) as u8;
    }
    // then the next recording, its field timing 137 lines on
    let mut s = Synth::new();
    s.noise = 2.0;
    let mut v = Vec::new();
    for _ in 0..14 {
        s.frame(&mut v);
    }
    let next = composite_of(&v);
    d.extend_from_slice(&noise);
    d.extend_from_slice(&next[137 * N..]);
    let o = decode(&d);
    // the frame grid goes on: about 12 + 4 + 13.8 frames, each index once
    let n = o.frames.len();
    assert!((28..=31).contains(&n), "{n} frames");
    for w in o.frames.windows(2) {
        assert_eq!(w[1].0, w[0].0 + 1, "frame indices");
    }
    let unlocked: Vec<u64> = o
        .frames
        .iter()
        .filter(|f| f.1 & FRAME_UNLOCKED != 0)
        .map(|f| f.0)
        .collect();
    // the blank stretch and the noise: unlocked (frame 6's first lines still had sync)
    for i in 7..16 {
        assert!(
            unlocked.contains(&i),
            "frame {i} not unlocked: {unlocked:?}"
        );
    }
    // the next recording: locked again within three frames
    for f in o.frames.iter().filter(|f| f.0 >= 19) {
        assert_eq!(f.1 & FRAME_UNLOCKED, 0, "frame {} still unlocked", f.0);
    }
    // and before the stretch, locked
    for f in o.frames.iter().filter(|f| (2..6).contains(&f.0)) {
        assert_eq!(f.1 & FRAME_UNLOCKED, 0, "frame {} unlocked", f.0);
    }
}

/// A VHS deck's playback (measured from a 510-USB's composite): no equalizing pulses
/// before the vertical sync, the broad pulses one block at sync level without serrations (6.3
/// lines from a third of a line into the field's first line), two equalizing pulses after it, then
/// the hsyncs. The SAA7113 locks to it; the picture must come out where a standard sync puts it.
/// Also without the equalizing pulses (the field then from where the block starts on its line).
fn vcr_vertical_sync(d: &mut [u8], frames: usize, eq_after: bool) {
    const TIP: u8 = 14;
    const BLANK: u8 = 56;
    let fill = |d: &mut [u8], a: usize, w: usize, v: u8| d[a..a + w].fill(v);
    for f in 0..frames {
        // field line 0: PAL line 1 / line 313 (0-based 0 / 312); the block's start and length,
        // its equalizing pulses and the hsync after them, samples from it (the deck's)
        for (l0, start, len, eq, hs) in [
            (0usize, 330usize, 5453usize, [6044usize, 6478], 6912usize),
            (312, 748, 5472, [6478, 6912], 7776),
        ] {
            let base = f * FRAME + l0 * N;
            if base < 3 * N {
                continue;
            }
            // from two lines before line 0 (the standard's equalizing pulses) to the hsync after
            let a = base - 2 * N;
            fill(d, a, base + hs - a, BLANK);
            for l in 0..2 {
                fill(d, a + l * N, 63, TIP);
            }
            fill(d, base, 63, TIP);
            fill(d, base + start, len, TIP);
            if eq_after {
                for e in eq {
                    fill(d, base + e, 30, TIP);
                }
            } else {
                // hsyncs straight after the block
                let mut l = (start + len) / N + 1;
                while l * N < hs {
                    fill(d, base + l * N, 63, TIP);
                    l += 1;
                }
            }
        }
    }
}

#[test]
fn unserrated_vertical_sync_block_locks_in_place() {
    let clean = synth(30);
    let mut vcr = clean.clone();
    vcr_vertical_sync(&mut vcr, 30, true);
    let mut bare = clean.clone();
    vcr_vertical_sync(&mut bare, 30, false);
    let a = decode(&clean);
    for vcr in [vcr, bare] {
        let b = decode(&vcr);
        assert!(b.fields_coasted <= 4, "coasted {}", b.fields_coasted);
        for i in 3..28 {
            let fa = by_index(&a, i).expect("clean frame");
            let fb = by_index(&b, i).unwrap_or_else(|| panic!("frame {i} missing"));
            assert_eq!(fb.1 & FRAME_UNLOCKED, 0, "frame {i} unlocked");
            let d = luma_diff(&fa.2, &fb.2);
            assert!(d < 1.0, "frame {i}: luma differs by {d} (moved)");
        }
    }
}

/// A VCR's still picture (also recorded onto another tape, 2027-01-02: `slv-e730-paused`): every
/// field has 314 lines, not 312 / 313. The counter takes the source's lengths, so the picture
/// stands still, and the standard's again when the tape plays on. With the standard's broad
/// pulses and with a VCR's sync block.
#[test]
fn still_picture_with_long_fields_stands_still() {
    const STILL: usize = 40;
    let clean = synth(STILL + 20);
    let mut vcr = clean.clone();
    vcr_vertical_sync(&mut vcr, STILL + 20, true);
    let a = decode(&clean);
    for src in [&clean, &vcr] {
        let mut d = Vec::new();
        for f in 0..STILL {
            // two lines more at the end of the first field, one at the second's (copies of a
            // picture line: clear of the vertical intervals)
            let at = f * FRAME;
            for (from, to, more) in [(0usize, 300usize, 2usize), (300, 615, 1), (615, 625, 0)] {
                d.extend_from_slice(&src[at + from * N..at + to * N]);
                for _ in 0..more {
                    d.extend_from_slice(&src[at + (to - 1) * N..at + to * N]);
                }
            }
        }
        d.extend_from_slice(&src[STILL * FRAME..]);
        let b = decode(&d);
        let n = b.frames.len() as u64;
        for i in (8..STILL as u64 - 1).chain(STILL as u64 + 8..n - 2) {
            let fa = by_index(&a, i).expect("clean frame");
            let fb = by_index(&b, i).unwrap_or_else(|| panic!("frame {i} missing"));
            assert_eq!(fb.1 & FRAME_UNLOCKED, 0, "frame {i} unlocked");
            assert_eq!(field_shift(&fa.2, &fb.2), [0, 0], "frame {i} moved");
        }
    }
}
