//! The parallel half of the decoder: rendering lines into YUY2.
//!
//! The serial stage (`decoder.rs`: sync, flywheel, fields, the burst PLL, levels) turns every
//! picture line into a `LineJob`: where the line starts and ends, the oscillator phase and
//! frequency for its chroma, the burst's phase and ramp, the PAL V switch, the level and colour
//! scale factors, and a copy of the raw samples it needs. Jobs are grouped into `Chunk`s, which
//! workers render (`render_chunk`) in any order; the decoder puts them back in order and copies the
//! rows into the frame. Everything here depends only on the job, so a line renders the same on any
//! thread.

use crate::composite::{CompKernels, CompScratch, History, Sep};
use crate::lanes::{F8, L};
use crate::resample::{Sinc, TAPS};
use std::f64::consts::PI;

pub const WIDTH: usize = 720;
/// Full frame: the row's width, and the picture's first column in it (the blanking is all left of
/// it, as in BT.656; 525 lines have 138 samples of it, the six more are the line before's last).
pub const FULL_WIDTH: usize = 864;
pub const FULL_X: usize = 144;
/// Grid window of the C samples a line keeps (burst + picture + filter margin).
pub const C0: usize = 40;
pub const C1: usize = 870;
/// Chroma low-pass: 1.5 MHz at 13.5 MHz.
pub const LPF_TAPS: usize = 17;
/// Picture lines a chunk holds at most.
pub const CHUNK_LINES: usize = 24;
/// PAL colour carrier, cycles a grid sample (864 a line).
pub const PAL_FSC: f64 = (1135.0 / 4.0 + 1.0 / 625.0) / 864.0;
/// NTSC colour carrier, cycles a grid sample (858 a line).
pub const NTSC_FSC: f64 = 227.5 / 858.0;
/// The 4.43 MHz carrier of NTSC 4.43 and PAL-60 (PAL's, free of the 525-line grid).
pub const FSC_443: f64 = 4_433_618.75 / 13_500_000.0;

/// What the workers share: the filter tables.
pub struct Kernels {
    pub sinc: Sinc,
    pub lpf: [f32; LPF_TAPS],
    pub comp: CompKernels,
    /// 525 lines with the 4.43 MHz carrier (`Chunk::free`)
    pub comp443: CompKernels,
    /// composite: the last fields' grids (the 3-D comb)
    pub hist: History,
}

impl Kernels {
    pub fn new(ntsc: bool) -> Self {
        let mut lpf = [0f32; LPF_TAPS];
        let fc = 1.5 / 13.5;
        let mut sum = 0.0;
        for (i, t) in lpf.iter_mut().enumerate() {
            let x = i as f64 - (LPF_TAPS / 2) as f64;
            let s = if x == 0.0 {
                2.0 * fc
            } else {
                (2.0 * PI * fc * x).sin() / (PI * x)
            };
            let w = 0.54 + 0.46 * (PI * x / (LPF_TAPS / 2 + 1) as f64).cos();
            *t = (s * w) as f32;
            sum += s * w;
        }
        for t in lpf.iter_mut() {
            *t /= sum as f32;
        }
        Kernels {
            sinc: Sinc::new(),
            lpf,
            comp: if ntsc {
                CompKernels::new(NTSC_FSC)
            } else {
                CompKernels::new(PAL_FSC)
            },
            comp443: CompKernels::new(FSC_443),
            hist: History::default(),
        }
    }
}

/// One picture line, everything the serial stage decided about it.
#[derive(Clone, Debug, Default)]
pub struct LineJob {
    /// Frame row (both fields woven).
    pub frow: u32,
    /// The line's Y samples in the chunk's data: offset, count, absolute position of the first.
    pub y_at: u32,
    pub y_len: u32,
    pub y_pos0: f64,
    /// The line's C samples (k0..k1 in raw time): offset, count, absolute position of the first.
    pub c_at: u32,
    pub c_len: u32,
    pub k0: f64,
    /// Position of active sample 0 (raw time) and the TBC step (raw samples per grid sample).
    pub y_start: f64,
    pub step: f64,
    /// Position of grid sample C0 for the chroma (raw time, chroma delay included).
    pub cstart: f64,
    /// Oscillator phase at k0 and its step (radians a sample).
    pub th0: f64,
    pub w: f64,
    /// C level of the blanking (DC removed before demodulation).
    pub dc: f32,
    /// Carrier phase against the oscillator, its ramp across the line (radians a grid sample) and
    /// the grid position the ramp is centred on (the burst's middle).
    pub phi: f64,
    pub ramp: f64,
    pub bc: f64,
    /// Grid position of active sample 0 (h_offset included).
    pub x0: f64,
    /// PAL V switch (+1 / -1).
    pub s: f64,
    pub pal: bool,
    pub colour: bool,
    /// PAL delay line: average with the previous picture line's U/V.
    pub use_prev: bool,
    pub ku: f32,
    pub kv: f32,
    pub ky: f32,
    pub yoff: f32,
    pub blank: f32,
}

/// Full frame (`Config::full_frame`): a stretch of a line outside the picture (the horizontal
/// blanking left of a picture line, or a whole line of the vertical interval), the raw signal
/// time-base corrected and scaled as the luma, no colour.
#[derive(Clone, Debug, Default)]
pub struct PlainJob {
    /// Row of the output frame.
    pub row: u32,
    /// Pixels, from the row's first.
    pub n: u32,
    pub at: u32,
    pub len: u32,
    pub pos0: f64,
    pub start: f64,
    pub step: f64,
    pub ky: f32,
    pub yoff: f32,
    pub blank: f32,
}

/// A finished frame on the frame grid (or stand-ins for a gap before it).
#[derive(Clone, Debug)]
pub struct Emit {
    /// Repeats of the last frame first (gap on the grid), indices from `repeat_from`.
    pub repeats: u32,
    pub repeat_from: u64,
    pub index: u64,
    pub pair_pos: u64,
    pub flags: u32,
    /// Frame rows not rendered since the last frame (bit r of word r / 64): they still show
    /// the frame before.
    pub stale: [u64; ROW_WORDS],
}

/// Words of a frame's row bitmap (576 rows, 628 with the vertical interval).
pub const ROW_WORDS: usize = 10;

#[derive(Clone, Debug)]
pub enum Op {
    /// Write the rendered row `jobs[i]` into the frame.
    Row(u32),
    /// Write the rendered stretch `plain[i]` into the frame.
    Plain(u32),
    /// The frame as it stands is finished.
    Emit(Emit),
}

/// A run of lines and frame ends in stream order, rendered as one piece of work.
#[derive(Default)]
pub struct Chunk {
    pub seq: u64,
    /// Raw samples of all jobs (and of `ctx`).
    pub data: Vec<u8>,
    /// The picture line before `jobs[0]`, when the delay line needs its U/V (only its chroma is made).
    pub ctx: Option<LineJob>,
    pub jobs: Vec<LineJob>,
    pub ops: Vec<Op>,
    /// Full frame: the stretches outside the picture, and their pixels (FULL_WIDTH * 2 bytes each).
    pub plain: Vec<PlainJob>,
    pub plain_out: Vec<u8>,
    /// Rendered rows, WIDTH * 2 bytes per job.
    pub out: Vec<u8>,
    /// Composite: the chunk is a field (`composite.rs`); the jobs are consecutive field lines,
    /// those with no frame row (`frow` u32::MAX) only context for the 2-D filters.
    pub composite: bool,
    pub sep: Sep,
    pub fsc: f64,
    pub delay_line: bool,
    /// composite: the field's number in the stream, the history's epoch (the 3-D comb uses fields
    /// of the same epoch only), the field (0 / 1)
    pub field_seq: u64,
    pub epoch: u64,
    pub parity: u8,
    /// composite: the carrier is not locked to the lines (NTSC 4.43, PAL-60): `fsc` is the
    /// measured one, no frame comb
    pub free: bool,
    /// composite: PAL (else NTSC), samples a line, the burst window (grid samples after 0H)
    pub pal: bool,
    pub line: f64,
    pub burst: (usize, usize),
}

impl Default for Sep {
    fn default() -> Self {
        Sep::Transform
    }
}

impl Chunk {
    pub fn clear(&mut self) {
        self.data.clear();
        self.ctx = None;
        self.jobs.clear();
        self.ops.clear();
        self.plain.clear();
        self.plain_out.clear();
        self.out.clear();
        self.composite = false;
    }
}

/// LPF outputs a line has (U/V at the even active samples) and the grid samples they read.
pub const NUV: usize = WIDTH / 2;
const NZ: usize = WIDTH + LPF_TAPS - 1; // 736
const NZH: usize = NZ / 2; // 368 even and 368 odd

/// Per-thread buffers.
pub struct Scratch {
    rzr: Vec<f32>,
    rzi: Vec<f32>,
    zr: Vec<f32>,
    zi: Vec<f32>,
    // the grid samples the LPF reads, even and odd apart: [re even, re odd, im even, im odd]
    zh: [[f32; NZH]; 4],
    yf: Vec<f32>,
    yl: Vec<f32>,
    u: [f32; NUV],
    v: [f32; NUV],
    pu: [f32; NUV],
    pv: [f32; NUV],
    pub comp: CompScratch,
}

impl Scratch {
    pub fn new() -> Self {
        Scratch {
            rzr: Vec::new(),
            rzi: Vec::new(),
            zr: vec![0.0; C1 - C0],
            zi: vec![0.0; C1 - C0],
            zh: [[0.0; NZH]; 4],
            yf: Vec::new(),
            yl: vec![0.0; WIDTH],
            u: [0.0; NUV],
            v: [0.0; NUV],
            pu: [0.0; NUV],
            pv: [0.0; NUV],
            comp: CompScratch::default(),
        }
    }
}

/// exp(i (th + l w)) for the L lanes, and exp(i L w): (re, im, step re, step im).
pub fn lane_rotators(th: f64, w: f64) -> ([f64; L], [f64; L], f64, f64) {
    let (s0, c0) = th.sin_cos();
    let (sw, cw) = w.sin_cos();
    let (mut re, mut im) = ([0f64; L], [0f64; L]);
    let (mut r, mut i) = (c0, s0);
    for l in 0..L {
        re[l] = r;
        im[l] = i;
        (r, i) = (r * cw - i * sw, r * sw + i * cw);
    }
    // the step from the lanes' own rotations (exact enough: L steps of f64)
    let (mut sr, mut si) = (1.0, 0.0);
    for _ in 0..L {
        (sr, si) = (sr * cw - si * sw, sr * sw + si * cw);
    }
    (re, im, sr, si)
}

/// Chroma: demodulated in raw sample time against the local carrier, the baseband resampled with
/// the line's TBC map, low-passed at the even grid samples, rotated to the burst, V switched.
/// `c`: the line's C samples (raw time, from `j.k0`), as stored (u8) or filtered (f32).
pub fn line_uv<T: Copy + Into<f32>>(
    k: &Kernels,
    j: &LineJob,
    c: &[T],
    s: &mut Scratch,
    u: &mut [f32; NUV],
    v: &mut [f32; NUV],
) {
    let n = c.len();
    let nz = C1 - C0;

    // the grid samples the LPF reads: kz0 - 8 .. kz0 - 8 + NZ (clamped to the window, as before)
    let xs = j.x0 - C0 as f64; // index in the grid window of active sample 0
    let kz0 = xs.round() as isize - (LPF_TAPS / 2) as isize;
    let g_lo = kz0.clamp(0, nz as isize - 1) as usize;
    let g_hi = (kz0 + NZ as isize - 1).clamp(0, nz as isize - 1) as usize + 1;
    // ... and the raw samples those read
    let rel = |g: usize| j.cstart + g as f64 * j.step - j.k0;
    let d0 = ((rel(g_lo).floor() as isize) - (TAPS / 2) as isize + 1).clamp(0, n as isize) as usize;
    let d1 = ((rel(g_hi - 1).floor() as isize) + (TAPS / 2) as isize + 1)
        .clamp(d0 as isize, n as isize) as usize;

    // demodulate: eight oscillators a step of 8 samples apart (f64, so no drift over the line)
    s.rzr.resize(n, 0.0);
    s.rzi.resize(n, 0.0);
    {
        let (cr, ci, dr, di) = lane_rotators(j.th0 + j.w * d0 as f64, j.w);
        let (mut cr, mut ci) = (cr.map(|v| v), ci.map(|v| -v));
        let di = -di;
        let dc = j.dc;
        let mut i = d0;
        while i + L <= d1 {
            let cc = &c[i..i + L];
            let (or, oi) = (&mut s.rzr[i..i + L], &mut s.rzi[i..i + L]);
            for l in 0..L {
                let x = (cc[l].into() - dc) as f64;
                or[l] = (x * cr[l]) as f32;
                oi[l] = (x * ci[l]) as f32;
                let nr = cr[l] * dr - ci[l] * di;
                ci[l] = cr[l] * di + ci[l] * dr;
                cr[l] = nr;
            }
            i += L;
        }
        for (l, i) in (i..d1).enumerate() {
            let x = (c[i].into() - dc) as f64;
            s.rzr[i] = (x * cr[l]) as f32;
            s.rzi[i] = (x * ci[l]) as f32;
        }
    }

    // resample to the grid (TBC)
    k.sinc.run(
        [&s.rzr, &s.rzi],
        j.k0,
        j.cstart,
        j.step,
        g_lo,
        [&mut s.zr[g_lo..g_hi], &mut s.zi[g_lo..g_hi]],
    );
    if g_hi - g_lo == NZ && kz0 >= 0 {
        for p in 0..NZH {
            let g = kz0 as usize + 2 * p;
            s.zh[0][p] = s.zr[g];
            s.zh[1][p] = s.zr[g + 1];
            s.zh[2][p] = s.zi[g];
            s.zh[3][p] = s.zi[g + 1];
        }
    } else {
        let at = |q: usize| (kz0 + q as isize).clamp(0, nz as isize - 1) as usize;
        for p in 0..NZH {
            let (ge, go) = (at(2 * p), at(2 * p + 1));
            s.zh[0][p] = s.zr[ge];
            s.zh[1][p] = s.zr[go];
            s.zh[2][p] = s.zi[ge];
            s.zh[3][p] = s.zi[go];
        }
    }

    // low-pass at the even samples (lanes: 8 outputs, taps in order), rotate by -(phi + ramp):
    // a rotator per block of 8 outputs, a fixed rotation per lane
    let th0 = -(j.phi + j.ramp * (j.x0 - j.bc));
    let dth = -2.0 * j.ramp;
    let (lr, li, sr, si) = lane_rotators(0.0, dth);
    let (lr, li) = (
        F8::from_array(lr.map(|v| v as f32)),
        F8::from_array(li.map(|v| v as f32)),
    );
    let (mut bi, mut br) = th0.sin_cos();
    let vs = if j.pal { j.s as f32 } else { 1.0 };
    for m0 in (0..NUV).step_by(L) {
        let (mut a, mut b) = (F8::splat(0.0), F8::splat(0.0));
        for t in 0..LPF_TAPS {
            let (e, o) = (t / 2, t & 1);
            let w = F8::splat(k.lpf[t]);
            a = a + F8::load(&s.zh[o][m0 + e..]) * w;
            b = b + F8::load(&s.zh[2 + o][m0 + e..]) * w;
        }
        let two = F8::splat(2.0);
        let (a, b) = (a * two, b * two);
        let (cr, ci) = (F8::splat(br as f32), F8::splat(bi as f32));
        let cp = cr * lr - ci * li;
        let sp = cr * li + ci * lr;
        // z' = V' - jU
        let re = a * cp - b * sp;
        let im = a * sp + b * cp;
        (F8::splat(0.0) - im).store(&mut u[m0..]);
        (re * F8::splat(vs)).store(&mut v[m0..]);
        let nr = br * sr - bi * si;
        bi = br * si + bi * sr;
        br = nr;
    }
}

/// The stretches outside the picture (`Chunk::plain`) into `chunk.plain_out`.
fn render_plain(k: &Kernels, chunk: &mut Chunk, s: &mut Scratch) {
    let row_bytes = FULL_WIDTH * 2;
    chunk.plain_out.resize(chunk.plain.len() * row_bytes, 0);
    let mut px = [0f32; FULL_WIDTH];
    for (j, line) in chunk
        .plain
        .iter()
        .zip(chunk.plain_out.chunks_exact_mut(row_bytes))
    {
        let raw = &chunk.data[j.at as usize..(j.at + j.len) as usize];
        s.yf.clear();
        s.yf.extend(raw.iter().map(|&v| v as f32));
        let px = &mut px[..j.n as usize];
        k.sinc.line(&s.yf, j.pos0, j.start, j.step, px);
        for (v, o) in px.iter().zip(line.chunks_exact_mut(2)) {
            o[0] = (j.yoff + (v - j.blank) * j.ky).round().clamp(1.0, 254.0) as u8;
            o[1] = 128;
        }
    }
}

/// Render a chunk's lines into `chunk.out` (and `chunk.plain_out`).
pub fn render_chunk(k: &Kernels, chunk: &mut Chunk, s: &mut Scratch) {
    if !chunk.plain.is_empty() {
        render_plain(k, chunk, s);
    }
    if chunk.composite {
        crate::composite::render_field(k, chunk, s);
        return;
    }
    let (mut u, mut v) = (s.u, s.v);
    let (mut pu, mut pv) = (s.pu, s.pv);
    if let Some(ctx) = &chunk.ctx {
        line_uv(
            k,
            ctx,
            &chunk.data[ctx.c_at as usize..(ctx.c_at + ctx.c_len) as usize],
            s,
            &mut pu,
            &mut pv,
        );
    }
    chunk.out.resize(chunk.jobs.len() * WIDTH * 2, 0);
    for (j, line) in chunk.jobs.iter().zip(chunk.out.chunks_exact_mut(WIDTH * 2)) {
        line_uv(
            k,
            j,
            &chunk.data[j.c_at as usize..(j.c_at + j.c_len) as usize],
            s,
            &mut u,
            &mut v,
        );

        // luma
        let y = &chunk.data[j.y_at as usize..(j.y_at + j.y_len) as usize];
        s.yf.clear();
        s.yf.extend(y.iter().map(|&v| v as f32));
        k.sinc.line(&s.yf, j.y_pos0, j.y_start, j.step, &mut s.yl);

        // YUY2, 8 pixel pairs at a time
        let (yoff, blank, ky) = (F8::splat(j.yoff), F8::splat(j.blank), F8::splat(j.ky));
        let (ku, kv, half, mid) = (
            F8::splat(j.ku),
            F8::splat(j.kv),
            F8::splat(0.5),
            F8::splat(128.0),
        );
        for m0 in (0..NUV).step_by(L) {
            let (mut y0, mut y1) = ([0f32; L], [0f32; L]);
            for l in 0..L {
                y0[l] = s.yl[2 * (m0 + l)];
                y1[l] = s.yl[2 * (m0 + l) + 1];
            }
            let y0 = (yoff + (F8::from_array(y0) - blank) * ky).to_u32_rounded(1.0, 254.0);
            let y1 = (yoff + (F8::from_array(y1) - blank) * ky).to_u32_rounded(1.0, 254.0);
            let (mut cu, mut cv) = (F8::load(&u[m0..]), F8::load(&v[m0..]));
            if j.use_prev {
                cu = half * (cu + F8::load(&pu[m0..]));
                cv = half * (cv + F8::load(&pv[m0..]));
            }
            let (cb, crv) = if j.colour {
                (
                    (mid + cu * ku).to_u32_rounded(1.0, 254.0),
                    (mid + cv * kv).to_u32_rounded(1.0, 254.0),
                )
            } else {
                ([128; L], [128; L])
            };
            let o = &mut line[4 * m0..4 * (m0 + L)];
            for l in 0..L {
                let w = y0[l] | cb[l] << 8 | y1[l] << 16 | crv[l] << 24;
                o[4 * l..4 * l + 4].copy_from_slice(&w.to_le_bytes());
            }
        }
        std::mem::swap(&mut u, &mut pu);
        std::mem::swap(&mut v, &mut pv);
    }
    (s.u, s.v, s.pu, s.pv) = (u, v, pu, pv);
}
