//! PAL composite: Y/C separation and chroma demodulation of a whole field (the worker side).
//!
//! The serial stage (`decoder.rs`) hands a field's lines over as one chunk: the picture lines and
//! the lines with a burst around them (context for the 2-D filters). Here every line is
//! resampled onto the line-locked grid (the TBC), so a sample sits at the same place in every
//! line, which is what a comb or a 2-D transform needs. Then:
//!
//! - **Burst phase per line** on the grid against one fixed reference carrier, smoothed over the
//!   lines around it (taking out the carrier's known advance of 283.7516 cycles a line). A field
//!   whose bursts do not follow that advance (a VCR's colour-under, a source whose carrier is
//!   not locked to its lines) is decoded with the 1-D filter: no comb can work there.
//! - **Separation** (`Sep`):
//!   - `Transform`: the 2-D Transform PAL filter (J. Easterbrook's method, as tbc-tools'
//!     ld-chroma-decoder uses it; re-implemented here): overlapping 32 x 16 tiles (samples x
//!     field lines), 2-D FFT, and a bin is kept as chroma only if its mirror image about the
//!     colour carrier (fsc horizontally, the U / V carriers' 1/4 cycle a field line vertically)
//!     has a similar magnitude: modulated chroma is symmetric about its carrier, luma detail is
//!     not. Luma = composite - chroma, so luma keeps its full bandwidth wherever there is no
//!     colour (no notch).
//!   - `OneD`: a horizontal band-pass around fsc for chroma, luma = composite - chroma.
//! - **Demodulation**: chroma times the reference carrier, rotated by the line's burst phase,
//!   V switched, low-passed (1.3 MHz) at the even samples, and averaged with the lines next to it
//!   in the field (PAL delay line; zero response at the alternating-line hue error).
//!
//! The grid at 13.5 MHz is not 4 fsc: fsc sits at bin 10.51 of 32 (mirror x -> 21 - x, 0.014 bin
//! off) and the vertical carriers at 3.97 / 4.03 of 16 (mirror y -> 8 - y, 0.03 bin off): close
//! enough for a magnitude comparison.

use crate::render::{line_uv, Chunk, Kernels, LineJob, Scratch, NUV, WIDTH};
use std::f64::consts::PI;

/// Grid samples before active sample 0 (the burst is among them) and after the last.
pub const PAD: usize = 72;
pub const TAIL: usize = 24;
pub const GN: usize = PAD + WIDTH + TAIL;

/// Separation method.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Sep {
    OneD,
    Transform,
}

const XT: usize = 32;
const YT: usize = 16;
const XLO: usize = 5; // 0.5 fsc
const XHI: usize = 10; // fsc (bin 10.51)
const XMIR: usize = 21; // 2 fsc in bins
const NB: usize = XT / 2 + 1;

/// Filter tables for composite.
pub struct CompKernels {
    win: [[f32; XT]; YT],
    tw32: [(f32, f32); XT],
    tw16: [(f32, f32); YT],
    br32: [usize; XT],
    br16: [usize; YT],
    /// band-pass around fsc (1-D separation)
    bp: Vec<f32>,
    /// chroma low-pass for the demodulated U / V
    lpf: Vec<f32>,
    pub threshold: f32,
}

fn bitrev(n: usize) -> Vec<usize> {
    let bits = n.trailing_zeros();
    (0..n).map(|i| i.reverse_bits() >> (usize::BITS - bits)).collect()
}

fn raised(e: usize, l: usize) -> f64 {
    0.5 - 0.5 * (2.0 * PI * (e as f64 + 0.5) / l as f64).cos()
}

fn design_lpf(fc: f64, taps: usize) -> Vec<f32> {
    let h = (taps / 2) as f64;
    let mut v: Vec<f64> = (0..taps)
        .map(|i| {
            let x = i as f64 - h;
            let s = if x == 0.0 { 2.0 * fc } else { (2.0 * PI * fc * x).sin() / (PI * x) };
            s * (0.42 + 0.5 * (PI * x / (h + 1.0)).cos() + 0.08 * (2.0 * PI * x / (h + 1.0)).cos())
        })
        .collect();
    let sum: f64 = v.iter().sum();
    for t in v.iter_mut() {
        *t /= sum;
    }
    v.into_iter().map(|t| t as f32).collect()
}

impl CompKernels {
    pub fn new(fsc: f64) -> Self {
        let mut win = [[0f32; XT]; YT];
        for (y, r) in win.iter_mut().enumerate() {
            for (x, w) in r.iter_mut().enumerate() {
                *w = (raised(y, YT) * raised(x, XT)) as f32;
            }
        }
        let mut tw32 = [(0f32, 0f32); XT];
        for (k, t) in tw32.iter_mut().enumerate() {
            let a = -2.0 * PI * k as f64 / XT as f64;
            *t = (a.cos() as f32, a.sin() as f32);
        }
        let mut tw16 = [(0f32, 0f32); YT];
        for (k, t) in tw16.iter_mut().enumerate() {
            let a = -2.0 * PI * k as f64 / YT as f64;
            *t = (a.cos() as f32, a.sin() as f32);
        }
        let b32 = bitrev(XT);
        let b16 = bitrev(YT);
        // band-pass: fsc +- 1.3 MHz (13.5 MHz grid), a low-pass shifted to fsc
        let lp = design_lpf(1.3 / 13.5, 25);
        let h = (lp.len() / 2) as f64;
        let bp = lp.iter().enumerate().map(|(i, &t)| 2.0 * t * (2.0 * PI * fsc * (i as f64 - h)).cos() as f32).collect();
        CompKernels {
            win,
            tw32,
            tw16,
            br32: b32.try_into().unwrap(),
            br16: b16.try_into().unwrap(),
            bp,
            lpf: design_lpf(1.3 / 13.5, 23),
            threshold: 0.4,
        }
    }
}

/// In-place radix-2 complex FFT (forward with the given twiddles, n a power of two).
fn fft(re: &mut [f32], im: &mut [f32], tw: &[(f32, f32)], br: &[usize], inverse: bool) {
    let n = re.len();
    for i in 0..n {
        let j = br[i];
        if j > i {
            re.swap(i, j);
            im.swap(i, j);
        }
    }
    let mut len = 2;
    while len <= n {
        let step = n / len;
        for s in (0..n).step_by(len) {
            for k in 0..len / 2 {
                let (wr, mut wi) = tw[k * step];
                if inverse {
                    wi = -wi;
                }
                let (a, b) = (s + k, s + k + len / 2);
                let xr = re[b] * wr - im[b] * wi;
                let xi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - xr;
                im[b] = im[a] - xi;
                re[a] += xr;
                im[a] += xi;
            }
        }
        len <<= 1;
    }
}

/// Per-thread buffers for composite.
#[derive(Default)]
pub struct CompScratch {
    src: Vec<f32>,
    grid: Vec<f32>,
    chroma: Vec<f32>,
    pu: Vec<f32>,
    pv: Vec<f32>,
    phase: Vec<f64>,
    amp: Vec<f64>,
    /// e^{-j w g} over the grid, and the w it was made for
    refc: Vec<(f32, f32)>,
    refw: f64,
}

/// Transform PAL over the field: chroma (modulated) out of the composite grid.
fn transform(k: &CompKernels, grid: &[f32], n: usize, out: &mut [f32]) {
    out.iter_mut().for_each(|v| *v = 0.0);
    let th2 = k.threshold * k.threshold;
    let mut fr = [[0f32; NB]; YT];
    let mut fi = [[0f32; NB]; YT];
    let mut rr = [0f32; XT];
    let mut ri = [0f32; XT];
    let mut cr = [0f32; YT];
    let mut ci = [0f32; YT];
    let mut keep = [[false; NB]; YT];
    let mut ty = -(YT as isize / 2);
    while ty < n as isize {
        let mut tx = -(XT as isize / 2);
        while tx < GN as isize {
            // forward: rows (real, 32) then columns (complex, 16) for the bins we use
            for y in 0..YT {
                let line = ty + y as isize;
                for x in 0..XT {
                    let gx = tx + x as isize;
                    rr[x] = if line >= 0 && (line as usize) < n && gx >= 0 && (gx as usize) < GN {
                        grid[line as usize * GN + gx as usize] * k.win[y][x]
                    } else {
                        0.0
                    };
                    ri[x] = 0.0;
                }
                fft(&mut rr, &mut ri, &k.tw32, &k.br32, false);
                for b in XLO..NB {
                    fr[y][b] = rr[b];
                    fi[y][b] = ri[b];
                }
            }
            for b in XLO..NB {
                for y in 0..YT {
                    cr[y] = fr[y][b];
                    ci[y] = fi[y][b];
                }
                fft(&mut cr, &mut ci, &k.tw16, &k.br16, false);
                for y in 0..YT {
                    fr[y][b] = cr[y];
                    fi[y][b] = ci[y];
                    keep[y][b] = false;
                }
            }
            // the symmetry test (x in 0.5 fsc .. fsc against its mirror fsc .. 1.5 fsc)
            for y in 0..YT {
                let yr = (YT / 2 + YT - y) % YT;
                for x in XLO..=XHI {
                    let xr = XMIR - x;
                    let m1 = fr[y][x] * fr[y][x] + fi[y][x] * fi[y][x];
                    let m2 = fr[yr][xr] * fr[yr][xr] + fi[yr][xr] * fi[yr][xr];
                    if !(m1 < m2 * th2 || m2 < m1 * th2) {
                        keep[y][x] = true;
                        keep[yr][xr] = true;
                    }
                }
            }
            for y in 0..YT {
                for b in XLO..NB {
                    if !keep[y][b] {
                        fr[y][b] = 0.0;
                        fi[y][b] = 0.0;
                    }
                }
            }
            // inverse: columns, then rows (Hermitian: real output)
            for b in XLO..NB {
                for y in 0..YT {
                    cr[y] = fr[y][b];
                    ci[y] = fi[y][b];
                }
                fft(&mut cr, &mut ci, &k.tw16, &k.br16, true);
                for y in 0..YT {
                    fr[y][b] = cr[y];
                    fi[y][b] = ci[y];
                }
            }
            let norm = 1.0 / (XT * YT) as f32;
            for y in 0..YT {
                let line = ty + y as isize;
                if line < 0 || line as usize >= n {
                    continue;
                }
                rr.iter_mut().for_each(|v| *v = 0.0);
                ri.iter_mut().for_each(|v| *v = 0.0);
                for b in XLO..NB {
                    rr[b] = fr[y][b];
                    ri[b] = fi[y][b];
                    if b != 0 && b != XT / 2 {
                        rr[XT - b] = fr[y][b];
                        ri[XT - b] = -fi[y][b];
                    }
                }
                fft(&mut rr, &mut ri, &k.tw32, &k.br32, true);
                let o = &mut out[line as usize * GN..(line as usize + 1) * GN];
                for x in 0..XT {
                    let gx = tx + x as isize;
                    if gx >= 0 && (gx as usize) < GN {
                        o[gx as usize] += rr[x] * norm;
                    }
                }
            }
            tx += XT as isize / 2;
        }
        ty += YT as isize / 2;
    }
}

/// Render a field chunk (composite) into `chunk.out` (rows for the jobs with a frame row).
pub fn render_field(k: &Kernels, chunk: &mut Chunk, s: &mut Scratch) {
    let ck = &k.comp;
    let cs = &mut s.comp;
    let n = chunk.jobs.len();
    let fsc = chunk.fsc;
    let w = 2.0 * PI * fsc;
    cs.grid.resize(n * GN, 0.0);
    cs.chroma.resize(n * GN, 0.0);
    cs.phase.resize(n, 0.0);
    if cs.refw != w || cs.refc.len() != GN {
        cs.refw = w;
        cs.refc = (0..GN).map(|g| { let (sn, cn) = (-(w * g as f64)).sin_cos(); (cn as f32, sn as f32) }).collect();
    }
    cs.amp.resize(n, 0.0);
    // 1. TBC onto the grid, blanking at 0
    for (i, j) in chunk.jobs.iter().enumerate() {
        let c = &chunk.data[j.c_at as usize..(j.c_at + j.c_len) as usize];
        cs.src.clear();
        cs.src.extend(c.iter().map(|&v| v as f32));
        let start = j.y_start - PAD as f64 * j.step;
        let row = &mut cs.grid[i * GN..(i + 1) * GN];
        k.sinc.run([&cs.src], j.k0, start, j.step, 0, [row]);
        let b = j.blank;
        row.iter_mut().for_each(|v| *v -= b);
    }
    // 2. burst phase per line against the fixed reference e^{j w g}
    for (i, j) in chunk.jobs.iter().enumerate() {
        let row = &cs.grid[i * GN..(i + 1) * GN];
        let b0 = (80.0 - (j.x0 - PAD as f64)).round().max(0.0) as usize;
        let b1 = (b0 + 24).min(GN);
        let mean = row[b0..b1].iter().sum::<f32>() / (b1 - b0) as f32;
        let (mut br, mut bi) = (0f64, 0f64);
        for g in b0..b1 {
            let v = (row[g] - mean) as f64;
            let a = w * g as f64;
            br += v * a.cos();
            bi -= v * a.sin();
        }
        let amp = 2.0 * (br * br + bi * bi).sqrt() / (b1 - b0) as f64;
        let beta = bi.atan2(br);
        cs.amp[i] = amp;
        cs.phase[i] = beta - PI / 2.0 + PI / 4.0 * j.s;
    }
    // the carrier advance per line, and how well the bursts follow it
    let dl = 2.0 * PI * (864.0 * fsc).fract();
    let wrap = |a: f64| (a + PI).rem_euclid(2.0 * PI) - PI;
    let (mut e2, mut ne) = (0.0, 0);
    for i in 2..n {
        if cs.amp[i] > 2.0 && cs.amp[i - 2] > 2.0 {
            let d = wrap(cs.phase[i] - cs.phase[i - 2] - 2.0 * dl);
            e2 += d * d;
            ne += 1;
        }
    }
    let coherent = ne > 20 && (e2 / ne as f64).sqrt() < 0.2;
    let sep = if coherent { chunk.sep } else { Sep::OneD };
    // smoothed phase: lines n-2 .. n+2, the advance taken out
    let raw_phase = cs.phase.clone();
    if coherent {
        for i in 0..n {
            let (mut sr, mut si) = (0.0, 0.0);
            for d in -2isize..=2 {
                let m = i as isize + d;
                if m < 0 || m as usize >= n || cs.amp[m as usize] <= 2.0 {
                    continue;
                }
                let a = raw_phase[m as usize] - d as f64 * dl;
                let wgt = cs.amp[m as usize];
                sr += wgt * a.cos();
                si += wgt * a.sin();
            }
            if sr != 0.0 || si != 0.0 {
                cs.phase[i] = si.atan2(sr);
            }
        }
    }
    // 3. separation: chroma (modulated) of every line
    let colour_any = chunk.jobs.iter().any(|j| j.colour);
    if !colour_any {
        cs.chroma.iter_mut().for_each(|v| *v = 0.0);
    } else {
        match sep {
            Sep::Transform => transform(ck, &cs.grid, n, &mut cs.chroma),
            Sep::OneD => {
                let h = ck.bp.len() / 2;
                for i in 0..n {
                    let row = &cs.grid[i * GN..(i + 1) * GN];
                    let o = &mut cs.chroma[i * GN..(i + 1) * GN];
                    for g in 0..GN {
                        let mut acc = 0f32;
                        for (t, &c) in ck.bp.iter().enumerate() {
                            let x = (g + t).saturating_sub(h).min(GN - 1);
                            acc += row[x] * c;
                        }
                        o[g] = acc;
                    }
                }
            }
        }
    }
    // 4. demodulate: U, V (+ the lines' delay-line average) at the even active samples
    let nuv = WIDTH / 2;
    cs.pu.resize(n * nuv, 0.0);
    cs.pv.resize(n * nuv, 0.0);
    let h = ck.lpf.len() / 2;
    let mut zr = vec![0f32; GN];
    let mut zi = vec![0f32; GN];
    if coherent {
    for (i, j) in chunk.jobs.iter().enumerate() {
        let ch = &cs.chroma[i * GN..(i + 1) * GN];
        // r = 2 z e^{-j phi}: z = chroma e^{-j w g}
        let (ps, pc) = (-cs.phase[i]).sin_cos();
        let (ps, pc) = (2.0 * ps as f32, 2.0 * pc as f32);
        for g in 0..GN {
            // e^{-j w g} e^{-j phi}
            let (rr, ri) = cs.refc[g];
            let (er, ei) = (rr * pc - ri * ps, rr * ps + ri * pc);
            zr[g] = ch[g] * er;
            zi[g] = ch[g] * ei;
        }
        for m in 0..nuv {
            let g = PAD + 2 * m;
            let (mut ar, mut ai) = (0f32, 0f32);
            for (t, &c) in ck.lpf.iter().enumerate() {
                let x = g + t - h;
                ar += zr[x] * c;
                ai += zi[x] * c;
            }
            cs.pu[i * nuv + m] = -ai;
            cs.pv[i * nuv + m] = ar * j.s as f32;
        }
    }
    } else {
        // Not locked to the lines (a VCR): chroma demodulated in raw sample time against the serial
        // stage's burst-locked oscillator (render::line_uv, as for S-Video), from the band-passed
        // raw composite; only the baseband U / V is time-base corrected.
        let mut pu = std::mem::take(&mut cs.pu);
        let mut pv = std::mem::take(&mut cs.pv);
        let mut src = std::mem::take(&mut cs.src);
        let mut bpv: Vec<f32> = Vec::new();
        let (mut u, mut v) = ([0f32; NUV], [0f32; NUV]);
        let hb = ck.bp.len() / 2;
        for (i, j) in chunk.jobs.iter().enumerate() {
            let c = &chunk.data[j.c_at as usize..(j.c_at + j.c_len) as usize];
            src.clear();
            src.extend(c.iter().map(|&v| v as f32));
            let m = src.len();
            bpv.resize(m, 0.0);
            for x in 0..m {
                let mut acc = 0f32;
                for (t, &cf) in ck.bp.iter().enumerate() {
                    let q = (x + t).saturating_sub(hb).min(m - 1);
                    acc += src[q] * cf;
                }
                bpv[x] = acc;
            }
            let mut jj = j.clone();
            jj.dc = 0.0;
            line_uv(k, &jj, &bpv, s, &mut u, &mut v);
            pu[i * nuv..(i + 1) * nuv].copy_from_slice(&u);
            pv[i * nuv..(i + 1) * nuv].copy_from_slice(&v);
        }
        let cs = &mut s.comp;
        cs.pu = pu;
        cs.pv = pv;
        cs.src = src;
    }
    let cs = &mut s.comp;
    // 5. YUY2 rows
    let row_bytes = WIDTH * 2;
    chunk.out.resize(n * row_bytes, 0);
    let dline = chunk.delay_line;
    for (i, j) in chunk.jobs.iter().enumerate() {
        if j.frow == u32::MAX {
            continue;
        }
        let line = &mut chunk.out[i * row_bytes..(i + 1) * row_bytes];
        let g = &cs.grid[i * GN..(i + 1) * GN];
        let c = &cs.chroma[i * GN..(i + 1) * GN];
        let lum = |x: usize| -> u32 {
            let v = if j.colour { g[x] - c[x] } else { g[x] };
            (j.yoff + v * j.ky).round().clamp(1.0, 254.0) as u32
        };
        let up = if i > 0 { i - 1 } else { i };
        let dn = if i + 1 < n { i + 1 } else { i };
        for m in 0..nuv {
            let (u, v) = if dline {
                (
                    0.5 * cs.pu[i * nuv + m] + 0.25 * (cs.pu[up * nuv + m] + cs.pu[dn * nuv + m]),
                    0.5 * cs.pv[i * nuv + m] + 0.25 * (cs.pv[up * nuv + m] + cs.pv[dn * nuv + m]),
                )
            } else {
                (cs.pu[i * nuv + m], cs.pv[i * nuv + m])
            };
            let (cb, cr) = if j.colour {
                ((128.0 + u * j.ku).round().clamp(1.0, 254.0) as u32, (128.0 + v * j.kv).round().clamp(1.0, 254.0) as u32)
            } else {
                (128, 128)
            };
            let y0 = lum(PAD + 2 * m);
            let y1 = lum(PAD + 2 * m + 1);
            let wv = y0 | cb << 8 | y1 << 16 | cr << 24;
            line[4 * m..4 * m + 4].copy_from_slice(&wv.to_le_bytes());
        }
    }
}

#[allow(dead_code)]
pub fn job_is_row(j: &LineJob) -> bool {
    j.frow != u32::MAX
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::render::PAL_FSC;

    /// Flat PAL chroma on the grid, n lines.
    fn flat_chroma(n: usize, u: f64, v: f64) -> Vec<f32> {
        let w = 2.0 * PI * PAL_FSC;
        let mut g = vec![0f32; n * GN];
        for i in 0..n {
            let s = if i % 2 == 0 { 1.0 } else { -1.0 };
            for x in 0..GN {
                let th = w * (i * 864 + x) as f64 + 0.3;
                g[i * GN + x] = (u * th.sin() + s * v * th.cos()) as f32;
            }
        }
        g
    }

    #[test]
    fn transform_keeps_flat_chroma() {
        let k = CompKernels::new(PAL_FSC);
        let n = 64;
        let g = flat_chroma(n, 20.0, 30.0);
        let mut out = vec![0f32; n * GN];
        transform(&k, &g, n, &mut out);
        let mut e2 = 0.0;
        let mut s2 = 0.0;
        for i in 16..48 {
            for x in 64..GN - 64 {
                let d = (out[i * GN + x] - g[i * GN + x]) as f64;
                e2 += d * d;
                s2 += (g[i * GN + x] as f64).powi(2);
            }
        }
        let rel = (e2 / s2).sqrt();
        assert!(rel < 0.05, "residual {rel}");
    }
}

#[cfg(test)]
mod edge {
    use super::*;
    use crate::render::PAL_FSC;

    /// A horizontal colour edge: the transform's error stays within a tile height of it.
    #[test]
    fn transform_edge_error_is_local() {
        let k = CompKernels::new(PAL_FSC);
        let n = 64;
        let w = 2.0 * PI * PAL_FSC;
        let mut g = vec![0f32; n * GN];
        for i in 32..n {
            let s = if i % 2 == 0 { 1.0 } else { -1.0 };
            for x in 200..400 {
                let th = w * (i * 864 + x) as f64 + 0.3;
                g[i * GN + x] = (40.0 * th.sin() + s * -50.0 * th.cos()) as f32;
            }
        }
        let mut out = vec![0f32; n * GN];
        transform(&k, &g, n, &mut out);
        let rms = |i: usize| ((250..350).map(|x| (out[i * GN + x] - g[i * GN + x]).powi(2)).sum::<f32>() / 100.0).sqrt();
        for i in (8..24).chain(41..56) {
            assert!(rms(i) < 0.5, "line {i}: {}", rms(i));
        }
        assert!(rms(32) < 10.0);
    }
}
