//! Windowed-sinc interpolation for the line TBC: 8 taps, 64 phases (Lanczos window).
//!
//! `run` computes eight outputs at once: when their windows are consecutive in the source (the
//! TBC step is close to 1) and they use one or two table rows, as eight lanes that add the taps in
//! the same order as `at` does, so the results are the same to the bit; otherwise one by one.

use crate::lanes::{F8, L};

pub const TAPS: usize = 8;
const PHASES: usize = 64;

pub struct Sinc {
    table: Vec<[f32; TAPS]>, // PHASES + 1 rows
}

fn sinc(x: f64) -> f64 {
    if x.abs() < 1e-9 {
        1.0
    } else {
        let p = std::f64::consts::PI * x;
        p.sin() / p
    }
}

impl Sinc {
    pub fn new() -> Self {
        let half = (TAPS / 2) as f64;
        let table = (0..=PHASES)
            .map(|p| {
                let frac = p as f64 / PHASES as f64;
                let mut row = [0f32; TAPS];
                let mut sum = 0.0;
                let mut w = [0f64; TAPS];
                for (t, wt) in w.iter_mut().enumerate() {
                    let x = t as f64 - (half - 1.0) - frac;
                    *wt = sinc(x) * sinc(x / half);
                    sum += *wt;
                }
                for t in 0..TAPS {
                    row[t] = (w[t] / sum) as f32;
                }
                row
            })
            .collect();
        Sinc { table }
    }

    /// Resample `src` (whose element 0 is at absolute position `src_pos0`) at positions
    /// `start + i * step` for i in 0..out.len(). The caller keeps TAPS/2 samples of margin.
    #[inline]
    pub fn line(&self, src: &[f32], src_pos0: f64, start: f64, step: f64, out: &mut [f32]) {
        self.run([src], src_pos0, start, step, 0, [out]);
    }

    /// Like `line`, for outputs i0.. (out[q] is output i0 + q), of N sources at the same positions.
    #[inline]
    pub fn run<const N: usize>(
        &self,
        src: [&[f32]; N],
        src_pos0: f64,
        start: f64,
        step: f64,
        i0: usize,
        out: [&mut [f32]; N],
    ) {
        let len = out[0].len();
        let n = src[0].len() as isize;
        let mut q = 0;
        while q + L <= len {
            let i = i0 + q;
            let (b0, r0) = self.locate(src_pos0, start, step, i);
            let (b7, r7) = self.locate(src_pos0, start, step, i + L - 1);
            // positions rise linearly: with the last window L-1 after the first, every window in
            // between is consecutive too, and its row lies between the two ends'
            if b7 == b0 + L as isize - 1
                && b0 >= 0
                && b7 + TAPS as isize <= n
                && r0.abs_diff(r7) <= 1
            {
                let b = b0 as usize;
                let ra = &self.table[r0];
                let mut second = [0u32; L];
                if r0 != r7 {
                    for (k, mk) in second.iter_mut().enumerate().skip(1) {
                        *mk = if self.locate(src_pos0, start, step, i + k).1 == r7 {
                            !0
                        } else {
                            0
                        };
                    }
                }
                for s in 0..N {
                    let w = &src[s][b..b + L + TAPS - 1];
                    let mut acc = F8::splat(0.0);
                    for t in 0..TAPS {
                        acc = acc + F8::load(&w[t..]) * F8::splat(ra[t]);
                    }
                    if r0 != r7 {
                        let rb = &self.table[r7];
                        let mut acc_b = F8::splat(0.0);
                        for t in 0..TAPS {
                            acc_b = acc_b + F8::load(&w[t..]) * F8::splat(rb[t]);
                        }
                        acc = F8::select(&second, acc_b, acc);
                    }
                    acc.store(&mut out[s][q..]);
                }
            } else {
                for k in 0..L {
                    for s in 0..N {
                        out[s][q + k] = self.at(src[s], src_pos0, start, step, i + k);
                    }
                }
            }
            q += L;
        }
        for q in q..len {
            for s in 0..N {
                out[s][q] = self.at(src[s], src_pos0, start, step, i0 + q);
            }
        }
    }

    /// Window start and table row of output i (as `at` finds them).
    #[inline(always)]
    fn locate(&self, src_pos0: f64, start: f64, step: f64, i: usize) -> (isize, usize) {
        let half = (TAPS / 2) as isize - 1;
        let pos = start + i as f64 * step - src_pos0;
        let ip = pos.floor();
        let frac = pos - ip;
        (ip as isize - half, (frac * PHASES as f64 + 0.5) as usize)
    }

    /// One sample of `line`: the one at `start + i * step`.
    #[inline(always)]
    pub fn at(&self, src: &[f32], src_pos0: f64, start: f64, step: f64, i: usize) -> f32 {
        let n = src.len() as isize;
        let (base, r) = self.locate(src_pos0, start, step, i);
        let row = &self.table[r];
        if base >= 0 && base + TAPS as isize <= n {
            let s = &src[base as usize..base as usize + TAPS];
            let mut acc = 0f32;
            for t in 0..TAPS {
                acc += s[t] * row[t];
            }
            acc
        } else {
            let mut acc = 0f32;
            for t in 0..TAPS as isize {
                let k = (base + t).clamp(0, n - 1) as usize;
                acc += src[k] * row[t as usize];
            }
            acc
        }
    }
}
