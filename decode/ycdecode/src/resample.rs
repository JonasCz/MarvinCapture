//! Windowed-sinc interpolation for the line TBC: 8 taps, 64 phases (Lanczos window).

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
        let half = (TAPS / 2) as isize - 1;
        let n = src.len() as isize;
        for (i, o) in out.iter_mut().enumerate() {
            let pos = start + i as f64 * step - src_pos0;
            let ip = pos.floor();
            let frac = pos - ip;
            let base = ip as isize - half;
            let row = &self.table[(frac * PHASES as f64 + 0.5) as usize];
            if base >= 0 && base + TAPS as isize <= n {
                let s = &src[base as usize..base as usize + TAPS];
                let mut acc = 0f32;
                for t in 0..TAPS {
                    acc += s[t] * row[t];
                }
                *o = acc;
            } else {
                let mut acc = 0f32;
                for t in 0..TAPS as isize {
                    let k = (base + t).clamp(0, n - 1) as usize;
                    acc += src[k] * row[t as usize];
                }
                *o = acc;
            }
        }
    }
}
