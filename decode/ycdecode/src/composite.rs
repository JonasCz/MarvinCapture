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

use crate::lanes::{F8, L};
use crate::render::{line_uv, Chunk, Kernels, LineJob, Scratch, C0, NUV, WIDTH};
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
    /// Transform PAL 2-D and, on still pictures from a stable source, the 3-D (frame) comb
    Transform3d,
}

const XT: usize = 32;
const YT: usize = 16;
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
    /// bins: 0.5 fsc, fsc, 2 fsc (the mirror); PAL 5, 10, 21 (fsc at 10.51 of 32), NTSC 4, 8, 17
    /// (8.48)
    xlo: usize,
    xhi: usize,
    xmir: usize,
}

fn bitrev(n: usize) -> Vec<usize> {
    let bits = n.trailing_zeros();
    (0..n)
        .map(|i| i.reverse_bits() >> (usize::BITS - bits))
        .collect()
}

fn raised(e: usize, l: usize) -> f64 {
    0.5 - 0.5 * (2.0 * PI * (e as f64 + 0.5) / l as f64).cos()
}

fn design_lpf(fc: f64, taps: usize) -> Vec<f32> {
    let h = (taps / 2) as f64;
    let mut v: Vec<f64> = (0..taps)
        .map(|i| {
            let x = i as f64 - h;
            let s = if x == 0.0 {
                2.0 * fc
            } else {
                (2.0 * PI * fc * x).sin() / (PI * x)
            };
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
        let bp = lp
            .iter()
            .enumerate()
            .map(|(i, &t)| 2.0 * t * (2.0 * PI * fsc * (i as f64 - h)).cos() as f32)
            .collect();
        CompKernels {
            win,
            tw32,
            tw16,
            br32: b32.try_into().unwrap(),
            br16: b16.try_into().unwrap(),
            bp,
            lpf: design_lpf(1.3 / 13.5, 23),
            threshold: 0.4,
            xlo: (fsc * XT as f64 / 2.0).floor() as usize,
            xhi: (fsc * XT as f64).floor() as usize,
            xmir: (2.0 * fsc * XT as f64).round() as usize,
        }
    }
}

/// FIR filter, output aligned with the input (taps centred), the ends clamped. The middle eight
/// outputs at a time (lanes; taps added in the same order as one at a time: the same result).
fn fir_same(src: &[f32], taps: &[f32], out: &mut [f32]) {
    let n = src.len();
    let h = taps.len() / 2;
    let one = |x: usize| -> f32 {
        let mut acc = 0f32;
        for (t, &c) in taps.iter().enumerate() {
            acc += src[(x + t).saturating_sub(h).min(n - 1)] * c;
        }
        acc
    };
    // outputs x whose window x - h .. x - h + taps lies inside
    let lo = h.min(n);
    let hi = if n + h >= taps.len() {
        (n + h + 1 - taps.len()).max(lo)
    } else {
        lo
    };
    let mut x = lo;
    while x + L <= hi {
        let mut acc = F8::splat(0.0);
        for (t, &c) in taps.iter().enumerate() {
            acc = acc + F8::load(&src[x - h + t..]) * F8::splat(c);
        }
        acc.store(&mut out[x..]);
        x += L;
    }
    for x in (0..lo).chain(x..n) {
        out[x] = one(x);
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
    /// tape comb (`tape_comb`): per line the demodulation phase at output 0 and its step per
    /// output; per output the comb's U / V and its weight against the 1-D result
    th: Vec<(f64, f64)>,
    cu: Vec<f32>,
    cv: Vec<f32>,
    /// the luma around the carrier the comb found on the line, demodulated (H b_n, weighted)
    hb: Vec<(f32, f32)>,
    /// e^{-j theta} per line and output
    b: Vec<(f64, f64)>,
    /// 3-D comb: motion per grid sample
    mot: Vec<f32>,
}

/// The chroma's vertical carrier mirror (y -> ymir - y, modulo 16) for a carrier of `cyc` cycles a
/// line: PAL's U / V at a quarter cycle a field line give 24 (y -> 8 - y), NTSC's at a half 16
/// (y -> 16 - y), NTSC 4.43 and PAL-60 (281.779 cycles) 25.
fn vmirror(cyc: f64) -> usize {
    (2.0 * cyc.rem_euclid(1.0) * YT as f64).round() as usize
}

/// Transform PAL over the field: chroma (modulated) out of the composite grid.
fn transform(k: &CompKernels, ymir: usize, grid: &[f32], n: usize, out: &mut [f32]) {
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
                for b in k.xlo..NB {
                    fr[y][b] = rr[b];
                    fi[y][b] = ri[b];
                }
            }
            for b in k.xlo..NB {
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
                let yr = (ymir + YT - y) % YT;
                for x in k.xlo..=k.xhi {
                    let xr = k.xmir - x;
                    let m1 = fr[y][x] * fr[y][x] + fi[y][x] * fi[y][x];
                    let m2 = fr[yr][xr] * fr[yr][xr] + fi[yr][xr] * fi[yr][xr];
                    if !(m1 < m2 * th2 || m2 < m1 * th2) {
                        keep[y][x] = true;
                        keep[yr][xr] = true;
                    }
                }
            }
            for y in 0..YT {
                for b in k.xlo..NB {
                    if !keep[y][b] {
                        fr[y][b] = 0.0;
                        fi[y][b] = 0.0;
                    }
                }
            }
            // inverse: columns, then rows (Hermitian: real output)
            for b in k.xlo..NB {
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
                for b in k.xlo..NB {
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

/// Tape comb: Y/C separation for a source whose colour carrier is not locked to its lines (a VCR).
///
/// No fixed comb works there: the carrier's phase from one line to the next is whatever the tape
/// did. But each line's demodulation phase is known (the raw-time oscillator, the burst's phase
/// and ramp: `line_uv`), and luma sits on the TBC grid. Demodulated, a line k is
///
///   u_k = U - Im(H b_k),   v_k = V + s_k Re(H b_k),   b_k = e^{-j theta_k(x)}
///
/// with U, V the chroma (the same on the lines around, as the PAL delay line has it), s_k the V
/// switch, theta_k the demodulation phase at x, and H the luma's content around the carrier,
/// shifted to baseband on the grid (the same on the lines around where the picture has no
/// vertical detail). Over three field lines (weights 1, 2, 1; five where three do not tell luma
/// from chroma apart) that is a least-squares problem in
/// (U, V, H): with a broadcast PAL carrier (the lines' b_k half a turn apart two lines on) it is
/// the PAL line comb; on a tape it separates luma from chroma whatever the phases did, as long
/// as they differ enough between the lines (the problem's conditioning) and the lines agree with
/// the model (its residual). Where either fails the result goes back towards the 1-D one (the
/// band-pass and the delay line's average: H = 0). The luma then is the composite minus the
/// chroma modulated again, so it keeps its detail around the carrier where the comb holds.
/// (Our own formulation: a least-squares generalisation of the PAL line comb to arbitrary line
/// phases; no code from elsewhere.)
fn tape_comb(chunk: &Chunk, cs: &mut CompScratch) {
    let n = chunk.jobs.len();
    let nuv = WIDTH / 2;
    cs.th.clear();
    for j in &chunk.jobs {
        // as line_uv: output m sits at grid x = C0 + round(x0 - C0) + 2m
        let xr = C0 as f64 + (j.x0 - C0 as f64).round();
        let t0 = j.th0
            + j.w * (j.cstart + (xr - C0 as f64) * j.step - j.k0)
            + j.phi
            + j.ramp * (j.x0 - j.bc);
        let dt = 2.0 * (j.w * j.step + j.ramp);
        cs.th.push((t0, dt));
    }
    cs.cu.resize(n * nuv, 0.0);
    cs.cv.resize(n * nuv, 0.0);
    cs.hb.resize(n * nuv, (0.0, 0.0));
    // e^{-j theta} of every line at every output
    cs.b.resize(n * nuv, (0.0, 0.0));
    for (k, &(t0, dt)) in cs.th.iter().enumerate() {
        let (s0, c0) = (-t0).sin_cos();
        let (sd, cd) = (-dt).sin_cos();
        let (mut c, mut s_) = (c0, s0);
        for m in 0..nuv {
            cs.b[k * nuv + m] = (c, s_);
            (c, s_) = (c * cd - s_ * sd, c * sd + s_ * cd);
        }
    }
    let cs_ = &*cs;
    let line = |k: usize, m: usize| -> Obs {
        let (br, bi) = cs_.b[k * nuv + m];
        Obs {
            u: cs_.pu[k * nuv + m] as f64,
            v: cs_.pv[k * nuv + m] as f64,
            s: chunk.jobs[k].s,
            br,
            bi,
        }
    };
    const SETS: [(&[(isize, f64)], [isize; 2]); 2] = [
        (&[(-1, 1.0), (0, 2.0), (1, 1.0)], [-2, 2]),
        (
            &[(-2, 1.0), (-1, 1.0), (0, 2.0), (1, 1.0), (2, 1.0)],
            [-3, 3],
        ),
    ];
    let mut res = Vec::with_capacity(n * nuv);
    for i in 0..n {
        let j = &chunk.jobs[i];
        if j.frow == u32::MAX || !j.colour {
            // (no row of the frame: context for the lines around only)
            res.extend((0..nuv).map(|m| (cs_.pu[i * nuv + m], cs_.pv[i * nuv + m], (0f32, 0f32))));
            continue;
        }
        let at = |d: isize| -> Option<usize> {
            let k = i as isize + d;
            (k >= 0 && (k as usize) < n).then_some(k as usize)
        };
        for m in 0..nuv {
            // three lines (the PAL delay line's), or five where three do not tell luma from chroma
            let mut best: Option<(Fit, f64)> = None;
            let mut d1 = (0.0, 0.0);
            for (si, (rows, out)) in SETS.iter().enumerate() {
                let mut o = [(Obs::default(), 0.0); 5];
                let mut no = 0;
                for &(d, w) in rows.iter() {
                    if let Some(k) = at(d) {
                        o[no] = (line(k, m), w);
                        no += 1;
                    }
                }
                let f = fit(&o[..no]);
                if si == 0 {
                    // (the 1-D answer: the delay line's, lines i-1, i, i+1 at 1, 2, 1)
                    d1 = (f.u1, f.v1);
                    if f.kappa > CK.0 + CK.1 && f.hr.hypot(f.hi) < CE.1 {
                        // no luma around the carrier to speak of: nothing for a comb to do
                        best = Some((f, 0.0));
                        break;
                    }
                }
                let mut a = f.weight();
                // the lines outside the fit: does its model (C and H) predict them better than
                // the 1-D one (C alone)? Luma detail the same down the lines: much better; a colour
                // edge whose step H took up, or no luma detail at all: no better
                if a > 0.0 {
                    let (mut e, mut e0, mut any) = (NF, NF, false);
                    for &d in out.iter() {
                        if let Some(k) = at(d) {
                            let o = line(k, m);
                            let (pu, pv) = f.predict(&o);
                            e += (o.u - pu).powi(2) + (o.v - pv).powi(2);
                            e0 += (o.u - f.u1).powi(2) + (o.v - f.v1).powi(2);
                            any = true;
                        }
                    }
                    if any {
                        a *= ((1.0 - e / e0 - CP.0) / CP.1).clamp(0.0, 1.0);
                    }
                }
                if best.as_ref().map_or(true, |b| a > b.1) {
                    best = Some((f, a));
                }
                if a >= 1.0 {
                    break;
                }
            }
            let (f, a) = best.unwrap();
            let me = line(i, m);
            // the luma: only an H well above what the chroma's own phase errors from line to line
            // (a tape's: degrees) make the fit put there
            let hm = f.hr.hypot(f.hi);
            let ce = CE.0 * f.uc.hypot(f.vc) + CE.1;
            let b = a * ((hm - ce) / ce).clamp(0.0, 1.0);
            res.push((
                (d1.0 + a * (f.uc - f.u1)) as f32,
                (d1.1 + a * (f.vc - f.v1)) as f32,
                (
                    (b * (f.hr * me.br - f.hi * me.bi)) as f32,
                    (b * (f.hr * me.bi + f.hi * me.br)) as f32,
                ),
            ));
        }
    }
    for (q, (u, v, h)) in res.into_iter().enumerate() {
        cs.cu[q] = u;
        cs.cv[q] = v;
        cs.hb[q] = h;
    }
}

/// One line's demodulated output at an output position: U, V (V switch removed), the V switch,
/// e^{-j theta}.
#[derive(Default, Clone, Copy)]
struct Obs {
    u: f64,
    v: f64,
    s: f64,
    br: f64,
    bi: f64,
}

/// The tape comb's least-squares fit over some lines.
struct Fit {
    /// the 1-D answer (H = 0: the lines' weighted mean)
    u1: f64,
    v1: f64,
    /// the comb's
    uc: f64,
    vc: f64,
    hr: f64,
    hi: f64,
    /// conditioning (1: luma and chroma fully apart in these lines' phases, 0: the same) and the
    /// residual against the correction
    kappa: f64,
    rho: f64,
}

impl Fit {
    fn predict(&self, o: &Obs) -> (f64, f64) {
        (
            self.uc - (self.hr * o.bi + self.hi * o.br),
            self.vc + o.s * (self.hr * o.br - self.hi * o.bi),
        )
    }

    fn weight(&self) -> f64 {
        ((self.kappa - CK.0) / CK.1).clamp(0.0, 1.0)
            * (1.0 - (self.rho - CR.0) / CR.1).clamp(0.0, 1.0)
    }
}

/// u_k = U - Im(H b_k), v_k = V + s_k Re(H b_k): normal equations
/// [[W I, M], [M^T, W I]] (U, V, Hr, Hi) = (g1, g2), M = [[-B_i, -B_r], [S_r, -S_i]]; H from the
/// Schur complement K = W I - M^T M / W.
fn fit(obs: &[(Obs, f64)]) -> Fit {
    let (mut w, mut gu, mut gv, mut g3, mut g4) = (0f64, 0f64, 0f64, 0f64, 0f64);
    let (mut sbi, mut sbr, mut ssbr, mut ssbi, mut yy) = (0f64, 0f64, 0f64, 0f64, 0f64);
    for (o, wk) in obs {
        w += wk;
        gu += wk * o.u;
        gv += wk * o.v;
        g3 += wk * (-o.bi * o.u + o.s * o.br * o.v);
        g4 += wk * (-o.br * o.u - o.s * o.bi * o.v);
        sbi += wk * o.bi;
        sbr += wk * o.br;
        ssbr += wk * o.s * o.br;
        ssbi += wk * o.s * o.bi;
        yy += wk * (o.u * o.u + o.v * o.v);
    }
    let (u1, v1) = (gu / w, gv / w);
    let mut f = Fit {
        u1,
        v1,
        uc: u1,
        vc: v1,
        hr: 0.0,
        hi: 0.0,
        kappa: 0.0,
        rho: 0.0,
    };
    let (m11, m12, m21, m22) = (-sbi, -sbr, ssbr, -ssbi);
    let k11 = w - (m11 * m11 + m21 * m21) / w;
    let k12 = -(m11 * m12 + m21 * m22) / w;
    let k22 = w - (m12 * m12 + m22 * m22) / w;
    let det = k11 * k22 - k12 * k12;
    f.kappa = det / (w * w);
    if f.kappa > CK.0 {
        let r1 = g3 - (m11 * gu + m21 * gv) / w;
        let r2 = g4 - (m12 * gu + m22 * gv) / w;
        f.hr = (k22 * r1 - k12 * r2) / det;
        f.hi = (k11 * r2 - k12 * r1) / det;
        let du = -(m11 * f.hr + m12 * f.hi) / w;
        let dv = -(m21 * f.hr + m22 * f.hi) / w;
        f.uc = u1 + du;
        f.vc = v1 + dv;
        // what the fit leaves of the lines against the correction it makes (plus a noise floor):
        // as large as the correction, the lines do not fit the model
        let res = (yy - (f.uc * gu + f.vc * gv + f.hr * g3 + f.hi * g4)).max(0.0);
        f.rho = res / (w * (du * du + dv * dv + NF));
    }
    f
}

/// The tape comb's thresholds: conditioning (where it starts, its ramp), residual against the
/// correction (start, ramp), the noise floor (codes^2), the chroma's own phase error from line to
/// line (fraction) and floor (codes) below which an H is not taken as luma, and the outer lines'
/// prediction gain (start, ramp). Tuned on the synthetic set (tools/compare, README).
const CK: (f64, f64) = (0.05, 0.15);
const CR: (f64, f64) = (0.25, 0.5);
const NF: f64 = 4.0;
const CE: (f64, f64) = (0.1, 1.0);
const CP: (f64, f64) = (0.3, 0.3);

/// The tape comb's luma: the composite minus the band-pass (chroma and the luma around the
/// carrier), plus that luma as the comb found it (H b modulated again on the line's phase), so
/// luma keeps its detail where the comb holds. (Not the comb's chroma modulated again: a tape's
/// chroma phase errs by a few degrees from line to line, the 3-line chroma would leave that much
/// of it in the luma.)
fn remodulate(chunk: &Chunk, cs: &mut CompScratch) {
    let nuv = WIDTH / 2;
    for (i, j) in chunk.jobs.iter().enumerate() {
        if j.frow == u32::MAX || !j.colour {
            continue;
        }
        let (t0, dt) = cs.th[i];
        let hb = &cs.hb[i * nuv..(i + 1) * nuv];
        let c = &mut cs.chroma[i * GN..(i + 1) * GN];
        // theta at grid sample PAD + x: t0 + dt / 2 * x (output m at x = 2m)
        let (mut ct, mut st) = (t0.cos(), t0.sin());
        let (sd, cd) = (dt / 2.0).sin_cos();
        for x in 0..WIDTH {
            let m = x / 2;
            let (r, im) = if x % 2 == 0 || m + 1 >= nuv {
                hb[m]
            } else {
                (0.5 * (hb[m].0 + hb[m + 1].0), 0.5 * (hb[m].1 + hb[m + 1].1))
            };
            // Re{H b e^{j theta}}
            let y = r * ct as f32 - im * st as f32;
            c[PAD + x] -= y;
            (ct, st) = (ct * cd - st * sd, ct * sd + st * cd);
        }
    }
}

/// A field's TBC'd composite grid, kept for the 3-D comb of the fields after it.
pub struct FieldGrid {
    seq: u64,
    epoch: u64,
    parity: u8,
    /// its bursts followed the line-locked carrier (a stable source)
    coherent: bool,
    /// frame row of every grid row (u32::MAX: context)
    rows: Vec<u32>,
    grid: Vec<f32>,
    /// carrier phase per row (the bursts', smoothed) against the fixed reference
    phase: Vec<f64>,
}

/// The last fields' grids, shared by the workers (each field publishes its grid as soon as it has
/// it; the 3-D comb waits for the ones it needs, which were handed out earlier, so a worker has
/// them or had them). Fields are kept while a field handed out after them may still need them (the
/// chunks in flight and 8 more), so what a field gets does not depend on the threads' timing.
#[derive(Default)]
pub struct History {
    m: std::sync::Mutex<HistQ>,
    cv: std::sync::Condvar,
}

#[derive(Default)]
struct HistQ {
    q: std::collections::VecDeque<std::sync::Arc<FieldGrid>>,
    /// fields below this were let go
    gone_below: u64,
    keep: usize,
}

impl History {
    /// Chunks that can be in flight at once (the pipeline's limit).
    pub fn set_in_flight(&self, n: usize) {
        self.m.lock().unwrap_or_else(|e| e.into_inner()).keep = n + 10;
    }

    fn publish(&self, f: FieldGrid) {
        let mut h = self.m.lock().unwrap_or_else(|e| e.into_inner());
        let newest = h.q.iter().map(|g| g.seq).max().unwrap_or(0).max(f.seq);
        h.q.push_back(std::sync::Arc::new(f));
        let keep = h.keep.max(10) as u64;
        while h.q.front().map_or(false, |g| g.seq + keep < newest) {
            let g = h.q.pop_front().unwrap();
            h.gone_below = h.gone_below.max(g.seq + 1);
        }
        self.cv.notify_all();
    }

    /// Field `seq`, waiting for it if it is not there yet; None if it was let go, or after 2 s (a
    /// worker that failed on it).
    fn get(&self, seq: u64) -> Option<std::sync::Arc<FieldGrid>> {
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(2);
        let mut h = self.m.lock().unwrap_or_else(|e| e.into_inner());
        loop {
            if let Some(f) = h.q.iter().find(|f| f.seq == seq) {
                return Some(f.clone());
            }
            if seq < h.gone_below {
                return None;
            }
            let now = std::time::Instant::now();
            if now >= deadline {
                return None;
            }
            h = self
                .cv
                .wait_timeout(h, deadline - now)
                .unwrap_or_else(|e| e.into_inner())
                .0;
        }
    }
}

/// 3-D comb for still pictures from a stable source: PAL's carrier is inverted on the same line two
/// frames on (1250 lines x 283.7516 cycles = 354691.5) with the same V switch, so there chroma =
/// (this - two frames ago) / 2 exactly, at full resolution in every direction (no 2-D filter's
/// cross-colour on fine diagonal luma, no hanging dots at colour edges). Where the picture moved it
/// is not: the motion detector compares this field with four frames ago (carrier in phase again:
/// a still picture is the same to the noise) and checks that this field less two frames ago has
/// nothing below the chroma band (luma that changed between the two), smoothed over 9 samples and 3
/// lines, and blends to the
/// Transform PAL 2-D chroma from 2 to 6 codes of difference. Only past fields (a streaming decoder:
/// no latency added); a field's history starts again when sync was lost or the field timing moved.
/// (tbc-tools' transformpal3d and vapoursynth-composite's transform3d separate in a 3-D FFT over 8
/// fields centred on the output, which needs the fields after it too; this is the classic frame
/// comb with motion detection, our own code.)
fn comb3d(chunk: &Chunk, cs: &mut CompScratch, h: &History, fg: &FieldGrid) {
    // PAL: two frames (four fields) back the carrier is inverted, four frames in phase; NTSC: one
    // frame (two fields) and two (four)
    let (back, back2) = if chunk.pal { (4, 8) } else { (2, 4) };
    if chunk.free || !fg.coherent || chunk.field_seq < back2 {
        return;
    }
    let ok = |f: &Option<std::sync::Arc<FieldGrid>>| {
        f.as_ref().map_or(false, |f| {
            f.epoch == fg.epoch && f.parity == fg.parity && f.coherent
        })
    };
    let f2 = h.get(chunk.field_seq - back);
    let f4 = h.get(chunk.field_seq - back2);
    if !(ok(&f2) && ok(&f4)) {
        return;
    }
    let (f2, f4) = (f2.unwrap(), f4.unwrap());
    let index = |f: &FieldGrid| {
        let mut m = vec![u32::MAX; 1024];
        for (i, &r) in f.rows.iter().enumerate() {
            if (r as usize) < m.len() {
                m[r as usize] = i as u32;
            }
        }
        m
    };
    let (i2, i4) = (index(&f2), index(&f4));
    let n = chunk.jobs.len();
    // A history row, moved onto this row: the carrier must be half a turn (two frames) or whole
    // turns (four) off; what the bursts say beyond that is the two lines' timing difference (the
    // TBC's 0H, a few hundredths of a sample: 0.05 leaves 10 % of the chroma in the luma), taken
    // out by a cubic interpolation.
    let w = 2.0 * PI * chunk.fsc;
    let moved = |f: &FieldGrid, k: usize, i: usize, half: bool, out: &mut Vec<f32>| {
        let src = &f.grid[k * GN..(k + 1) * GN];
        let want = cs.phase[i] + if half { PI } else { 0.0 };
        let e = (f.phase[k] - want + PI).rem_euclid(2.0 * PI) - PI;
        // (the history's carrier e ahead: its row is read dx = e / w samples back)
        let dx = (e / w).clamp(-0.5, 0.5);
        out.clear();
        out.resize(GN, 0.0);
        for x in 0..GN {
            let p = x as f64 - dx;
            let i0 = p.floor();
            let t = (p - i0) as f32;
            let at = |q: isize| src[q.clamp(0, GN as isize - 1) as usize];
            let q = i0 as isize;
            let (y0, y1, y2, y3) = (at(q - 1), at(q), at(q + 1), at(q + 2));
            // Catmull-Rom
            out[x] = y1
                + 0.5
                    * t
                    * (y2 - y0
                        + t * (2.0 * y0 - 5.0 * y1 + 4.0 * y2 - y3
                            + t * (3.0 * (y1 - y2) + y3 - y0)));
        }
    };
    let (mut ra, mut rb) = (Vec::new(), Vec::new());
    // |this - 4 frames ago| per row (picture rows with both pasts), then the box
    cs.mot.clear();
    cs.mot.resize(n * GN, f32::INFINITY);
    let mut have = vec![false; n];
    for (i, j) in chunk.jobs.iter().enumerate() {
        let r = j.frow as usize;
        if j.frow == u32::MAX || r >= 1024 || i2[r] == u32::MAX || i4[r] == u32::MAX {
            continue;
        }
        have[i] = true;
        moved(&f2, i2[r] as usize, i, true, &mut ra);
        moved(&f4, i4[r] as usize, i, false, &mut rb);
        let g = &cs.grid[i * GN..(i + 1) * GN];
        let (a, b) = (&ra, &rb);
        let d = &mut cs.mot[i * GN..(i + 1) * GN];
        // horizontal boxes of 9 (running sums; 9 samples are 2.96 carrier cycles: the box nearly
        // nulls chroma): |this - 4 frames ago| (anything changed, chroma too), and |box(this - 2
        // frames ago)| (for a still picture that difference is twice the chroma, nothing below
        // it: what is left is luma that changed between the two frames the comb takes)
        let (mut run4, mut run2) = (0f32, 0f32);
        for x in 0..GN {
            run4 += (g[x] - b[x]).abs();
            run2 += g[x] - a[x];
            if x >= 9 {
                run4 -= (g[x - 9] - b[x - 9]).abs();
                run2 -= g[x - 9] - a[x - 9];
            }
            if x >= 4 {
                d[x - 4] = (run4 / 9.0).max(2.0 * (run2 / 9.0).abs());
            }
        }
        for x in GN - 4..GN {
            d[x] = d[GN - 5];
        }
    }
    // the noise: the same difference over the blanking after the burst (the burst itself and
    // the blanking are the same four frames on), as the motion detector's box sees it
    let (mut nz, mut nn) = (0f64, 0f64);
    for i in 0..n {
        if have[i] {
            for x in 50..PAD - 8 {
                nz += cs.mot[i * GN + x] as f64;
                nn += 1.0;
            }
        }
    }
    let base = if nn > 0.0 { (nz / nn) as f32 } else { 1.6 };
    let (t0, t1) = ((M3D.0 * base).max(1.0), (M3D.1 * base).max(2.5));
    for i in 0..n {
        if !have[i] {
            continue;
        }
        let j = &chunk.jobs[i];
        let r = j.frow as usize;
        moved(&f2, i2[r] as usize, i, true, &mut ra);
        let g = &cs.grid[i * GN..(i + 1) * GN];
        let a = &ra;
        let up = if i > 0 && have[i - 1] { i - 1 } else { i };
        let dn = if i + 1 < n && have[i + 1] { i + 1 } else { i };
        for x in 0..GN {
            // (the most motion of the line and its neighbours)
            let m = cs.mot[i * GN + x]
                .max(cs.mot[up * GN + x])
                .max(cs.mot[dn * GN + x]);
            let k = ((t1 - m) / (t1 - t0)).clamp(0.0, 1.0);
            if k > 0.0 {
                let c3 = 0.5 * (g[x] - a[x]);
                let c = &mut cs.chroma[i * GN + x];
                *c += k * (c3 - *c);
            }
        }
    }
}

/// Lines each side whose burst phases make a line's reference (burst TBC).
const BURST_TBC_LINES: usize = 8;

/// The 3-D comb's motion thresholds, in multiples of the noise's own difference (measured in the
/// blanking each field): all 3-D below the first, all 2-D above the second. (Synthetic, noise 1
/// code: 1.5 / 4 codes; tighter kept moving pictures as good as 2-D, looser lost a still zone
/// plate's gain.)
const M3D: (f32, f32) = (1.1, 2.9);

/// Render a field chunk (composite) into `chunk.out` (rows for the jobs with a frame row).
pub fn render_field(k: &Kernels, chunk: &mut Chunk, s: &mut Scratch) {
    let ck = if chunk.free { &k.comp443 } else { &k.comp };
    let cs = &mut s.comp;
    let n = chunk.jobs.len();
    let fsc = chunk.fsc;
    let w = 2.0 * PI * fsc;
    cs.grid.resize(n * GN, 0.0);
    cs.chroma.resize(n * GN, 0.0);
    cs.phase.resize(n, 0.0);
    if cs.refw != w || cs.refc.len() != GN {
        cs.refw = w;
        cs.refc = (0..GN)
            .map(|g| {
                let (sn, cn) = (-(w * g as f64)).sin_cos();
                (cn as f32, sn as f32)
            })
            .collect();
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
        let b0 = (chunk.burst.0 as f64 - (j.x0 - PAD as f64))
            .round()
            .max(0.0) as usize;
        let b1 = (b0 + chunk.burst.1 - chunk.burst.0).min(GN);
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
        // (the burst: -U, and PAL's V switch +-45 degrees about it)
        cs.phase[i] = beta - PI / 2.0 + if chunk.pal { PI / 4.0 * j.s } else { 0.0 };
    }
    // the carrier advance per line, and how well the bursts follow it
    let dl = 2.0 * PI * (chunk.line * fsc).fract();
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
    // (not coherent: the 1-D band-pass on the grid; the tape comb below refines it)
    let sep_grid = if coherent {
        if chunk.sep == Sep::OneD {
            Sep::OneD
        } else {
            Sep::Transform
        }
    } else {
        Sep::OneD
    };
    let sep = chunk.sep;
    // smoothed phase: lines n-R .. n+R, the advance taken out
    let raw_phase = cs.phase.clone();
    if coherent {
        let rad = BURST_TBC_LINES as isize;
        for i in 0..n {
            let (mut sr, mut si) = (0.0, 0.0);
            for d in -rad..=rad {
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
        // Burst TBC: on a stable source the carrier is locked to the lines, so a line's burst
        // phase against its neighbours' is its own timing error (the 0H measurement's: a few
        // hundredths of a sample, from noise on the sync edge), measured to a few thousandths;
        // the line is resampled again that much moved. The combs need it: a line 0.05 samples
        // off against the one it is combed with leaves 10 % of the chroma in the luma.
        // (ld-decode refines its line starts from the burst the same way for stable sources.)
        // And the line's length: on a stable source every line is as long as the flywheel's
        // period; the measured 0H-to-0H length has the edges' noise (+-1e-4 of the line, 0.08
        // samples at its end), so the step is the mean of the lines around.
        let rad = BURST_TBC_LINES as isize;
        for (i, j) in chunk.jobs.iter().enumerate() {
            let (mut ss, mut ns) = (0.0, 0.0);
            for d in -rad..=rad {
                let m = i as isize + d;
                if m >= 0 && (m as usize) < n {
                    ss += chunk.jobs[m as usize].step;
                    ns += 1.0;
                }
            }
            let step = ss / ns;
            let mut dx = 0.0;
            if cs.amp[i] > 2.0 {
                let e = wrap(raw_phase[i] - cs.phase[i]);
                dx = -e / (2.0 * PI * fsc);
                if dx.abs() > 0.5 {
                    dx = 0.0;
                }
            }
            let c = &chunk.data[j.c_at as usize..(j.c_at + j.c_len) as usize];
            cs.src.clear();
            cs.src.extend(c.iter().map(|&v| v as f32));
            let start = j.y_start + (dx - PAD as f64) * step;
            let row = &mut cs.grid[i * GN..(i + 1) * GN];
            k.sinc.run([&cs.src], j.k0, start, step, 0, [row]);
            let b = j.blank;
            row.iter_mut().for_each(|v| *v -= b);
        }
    }
    // the grid for the fields after this one (3-D comb)
    let fg = FieldGrid {
        seq: chunk.field_seq,
        epoch: chunk.epoch,
        parity: chunk.parity,
        coherent,
        rows: chunk.jobs.iter().map(|j| j.frow).collect(),
        grid: cs.grid[..n * GN].to_vec(),
        phase: cs.phase[..n].to_vec(),
    };
    // 3. separation: chroma (modulated) of every line
    let colour_any = chunk.jobs.iter().any(|j| j.colour);
    if !colour_any {
        cs.chroma.iter_mut().for_each(|v| *v = 0.0);
        k.hist.publish(fg);
    } else {
        match sep_grid {
            Sep::Transform => {
                transform(ck, vmirror(chunk.line * fsc), &cs.grid, n, &mut cs.chroma);
                let (pseq, pep, ppar) = (fg.seq, fg.epoch, fg.parity);
                k.hist.publish(fg);
                if sep == Sep::Transform3d {
                    let me = FieldGrid {
                        seq: pseq,
                        epoch: pep,
                        parity: ppar,
                        coherent,
                        rows: Vec::new(),
                        grid: Vec::new(),
                        phase: Vec::new(),
                    };
                    comb3d(chunk, cs, &k.hist, &me);
                }
            }
            Sep::OneD | Sep::Transform3d => {
                k.hist.publish(fg);
                for i in 0..n {
                    fir_same(
                        &cs.grid[i * GN..(i + 1) * GN],
                        &ck.bp,
                        &mut cs.chroma[i * GN..(i + 1) * GN],
                    );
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
    let mut comb = false;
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
        for (i, j) in chunk.jobs.iter().enumerate() {
            let c = &chunk.data[j.c_at as usize..(j.c_at + j.c_len) as usize];
            src.clear();
            src.extend(c.iter().map(|&v| v as f32));
            let m = src.len();
            bpv.resize(m, 0.0);
            fir_same(&src, &ck.bp, &mut bpv);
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
        if sep != Sep::OneD && chunk.jobs.iter().any(|j| j.colour) {
            tape_comb(chunk, cs);
            comb = true;
        }
    }
    let cs = &mut s.comp;
    if comb {
        remodulate(chunk, cs);
    }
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
            let (u, v) = if comb {
                (cs.cu[i * nuv + m], cs.cv[i * nuv + m])
            } else if dline {
                (
                    0.5 * cs.pu[i * nuv + m] + 0.25 * (cs.pu[up * nuv + m] + cs.pu[dn * nuv + m]),
                    0.5 * cs.pv[i * nuv + m] + 0.25 * (cs.pv[up * nuv + m] + cs.pv[dn * nuv + m]),
                )
            } else {
                (cs.pu[i * nuv + m], cs.pv[i * nuv + m])
            };
            let (cb, cr) = if j.colour {
                (
                    (128.0 + u * j.ku).round().clamp(1.0, 254.0) as u32,
                    (128.0 + v * j.kv).round().clamp(1.0, 254.0) as u32,
                )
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
    fn mirrors() {
        use crate::render::{FSC_443, NTSC_FSC};
        assert_eq!(vmirror(864.0 * PAL_FSC), 24);
        assert_eq!(vmirror(858.0 * NTSC_FSC), 16);
        assert_eq!(vmirror(858.0 * FSC_443), 25);
    }

    #[test]
    fn transform_keeps_flat_chroma() {
        let k = CompKernels::new(PAL_FSC);
        let n = 64;
        let g = flat_chroma(n, 20.0, 30.0);
        let mut out = vec![0f32; n * GN];
        transform(&k, 24, &g, n, &mut out);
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
        transform(&k, 24, &g, n, &mut out);
        let rms = |i: usize| {
            ((250..350)
                .map(|x| (out[i * GN + x] - g[i * GN + x]).powi(2))
                .sum::<f32>()
                / 100.0)
                .sqrt()
        };
        for i in (8..24).chain(41..56) {
            assert!(rms(i) < 0.5, "line {i}: {}", rms(i));
        }
        assert!(rms(32) < 10.0);
    }
}
