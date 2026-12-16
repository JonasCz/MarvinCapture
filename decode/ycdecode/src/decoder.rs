//! The streaming decoder: line-locked Y/C byte pairs in, YUY2 frames out.
//!
//! The SAA7113 keeps its horizontal PLL closed, so the sample clock (LLC/2, 13.5 MHz) already
//! follows the source's line rate: a line is close to 864 (PAL) samples long. What it leaves is the
//! line-to-line jiggle of a VCR. So this is a hybrid TBC:
//!
//! - **Lines**: every line's 0H (half-amplitude point of the hsync's falling edge) is measured to a
//!   fraction of a sample near where the flywheel predicts it (the previous 0H plus the tracked
//!   period). The line is then resampled from its 0H to the next onto the 864-sample grid. No edge
//!   near the prediction: the line coasts on the prediction. Many misses: the flywheel searches
//!   the whole line for an hsync-shaped pulse (acquisition).
//! - **Fields**: broad pulses mark the vertical sync and the field (they start on a line in the
//!   first field, mid-line in the second). Without them the field counter coasts at 312 / 313
//!   lines, so fields keep coming.
//! - **Frames**: two fields woven into a 720 x 576 YUY2 frame, top (first) field first. Each frame
//!   is placed on a fixed grid of the pair counter (625 x 864 pairs a frame): a frame that comes
//!   early is dropped, a gap is filled with repeats. With the clock line-locked the grid and the
//!   source agree, so this only acts when sync is lost or found again. The audio codec's clock is
//!   derived from the same LLC, so audio needs nothing: 1920 audio frames per video frame.
//! - **Chroma** (S-Video PAL): the C samples are demodulated against a local carrier whose phase
//!   comes from each line's burst (frequency tracked from burst to burst), the PAL V switch from
//!   the burst swing, U/V low-passed, PAL delay-line averaged, scaled by the burst amplitude (ACC).
//! - **Levels**: blanking and sync-tip levels tracked per line; luma is scaled from the sync
//!   amplitude (a software AGC). The decoder also asks for front-end gain steps when the sync tips
//!   or the white peaks clip (`Status::gain_step_db10`).

use crate::resample::{Sinc, TAPS};
use std::collections::VecDeque;
use std::f64::consts::PI;

pub const WIDTH: usize = 720;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Standard {
    Pal,
    Ntsc,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Input {
    Composite,
    SVideo,
}

#[derive(Clone, Debug)]
pub struct Config {
    pub standard: Standard,
    pub input: Input,
    /// Byte of each pair that carries Y: None = find it from the sync tips.
    pub y_phase: Option<usize>,
    /// C against Y, in samples (positive: C taken later).
    pub chroma_delay: f32,
    /// Horizontal position of the picture, samples (positive: picture moves left).
    pub h_offset: f32,
    pub saturation: f32,
    pub contrast: f32,
    pub brightness: f32,
    /// Measure and correct every line (the TBC). Off: lines are cut at the flywheel's prediction.
    pub tbc: bool,
    /// PAL delay line (average U/V of adjacent lines: removes hue errors).
    pub delay_line: bool,
    /// Colour even when the burst is weak or missing.
    pub force_colour: bool,
}

impl Default for Config {
    fn default() -> Self {
        Config {
            standard: Standard::Pal,
            input: Input::SVideo,
            y_phase: None,
            chroma_delay: 0.0,
            h_offset: 0.0,
            saturation: 1.0,
            contrast: 1.0,
            brightness: 0.0,
            tbc: true,
            delay_line: true,
            force_colour: false,
        }
    }
}

pub const FRAME_REPEATED: u32 = 1;
pub const FRAME_NO_HLOCK: u32 = 2;
pub const FRAME_NO_VLOCK: u32 = 4;
pub const FRAME_NO_COLOUR: u32 = 8;

pub struct Frame {
    pub yuyv: Vec<u8>,
    pub width: usize,
    pub height: usize,
    /// Pair counter (from 0 at the first byte pushed) where the frame's first field starts.
    pub pair_pos: u64,
    /// Index on the frame grid.
    pub index: u64,
    pub flags: u32,
}

#[derive(Clone, Debug, Default)]
pub struct Status {
    /// Byte that carries Y (0 / 1), -1 while not known yet.
    pub y_phase: i32,
    pub h_locked: bool,
    pub v_locked: bool,
    pub colour: bool,
    pub pairs_in: u64,
    pub lines: u64,
    pub lines_coasted: u64,
    /// Time-base jumps followed (VHS head switches, edits).
    pub jumps: u64,
    pub frames_out: u64,
    pub frames_repeated: u64,
    pub frames_dropped: u64,
    pub sync_tip: f32,
    pub blanking: f32,
    pub burst: f32,
    /// RMS of the measured 0H against the flywheel's prediction, samples (the line jiggle the TBC removed).
    pub jitter_rms: f32,
    /// Line period the flywheel tracks, samples.
    pub line_period: f32,
    /// Fraction of sync-tip samples at the ADC floor / of picture samples at its ceiling, last second.
    pub tip_clip: f32,
    pub white_clip: f32,
    /// Front-end gain change the decoder asks for (dB x 10, 0 = none). Cleared once read.
    pub gain_step_db10: i32,
}

struct Geometry {
    line: f64,           // samples per line (nominal)
    field_len: [i32; 2], // lines per field, first / second
    act_start: [i32; 2], // first active line, from the field's vsync line
    act_lines: usize,
    act_x0: f64, // first active sample after 0H
    burst: (usize, usize),
    fsc: f64, // carrier, cycles per grid sample
    blank_win: (usize, usize),
}

fn geometry(std: Standard) -> Geometry {
    match std {
        Standard::Pal => Geometry {
            line: 864.0,
            field_len: [312, 313],
            act_start: [22, 23],
            act_lines: 288,
            act_x0: 132.0,
            burst: (78, 108),
            fsc: (1135.0 / 4.0 + 1.0 / 625.0) / 864.0,
            blank_win: (85, 125),
        },
        // Not done yet: the geometry is here so the flywheel runs; chroma is PAL only.
        Standard::Ntsc => Geometry {
            line: 858.0,
            field_len: [262, 263],
            act_start: [19, 20],
            act_lines: 240,
            act_x0: 122.0,
            burst: (72, 102),
            fsc: (455.0 / 2.0) / 858.0,
            blank_win: (80, 118),
        },
    }
}

// grid window of the C samples a line keeps (burst + picture + filter margin)
const C0: usize = 40;
const C1: usize = 870;
// chroma low-pass: 1.5 MHz at 13.5 MHz
const LPF_TAPS: usize = 17;

fn wrap(a: f64) -> f64 {
    let mut a = a % (2.0 * PI);
    if a > PI {
        a -= 2.0 * PI;
    } else if a < -PI {
        a += 2.0 * PI;
    }
    a
}

pub struct Decoder {
    cfg: Config,
    g: Geometry,
    sinc: Sinc,
    lpf: [f32; LPF_TAPS],

    // input
    carry: Option<u8>,
    pairs_in: u64,
    phase: usize,
    phase_known: bool,
    det: Vec<u8>,
    y: Vec<f32>,
    c: Vec<f32>,
    base: u64,

    // levels
    tip: f32,
    blank: f32,
    levels_ok: bool,

    // horizontal flywheel
    cur: f64,
    started: bool,
    period: f64,
    hit_run: u32,
    miss_run: u32,
    hlock: bool,
    jit_acc: f64,
    jit_n: u64,

    // vertical
    field: usize,
    fline: i32,
    vlock: bool,
    vmiss: u32,
    vbad: u32,
    broad_run: u32,
    broad_start_half: usize,
    line_no: u64,
    broad_start_line: u64,

    // chroma
    f: f64,
    prev_beta: Option<f64>,
    cph: f64,
    cph_pos: f64,
    pll_on: bool,
    burst_miss: u32,
    rzr: Vec<f32>,
    rzi: Vec<f32>,
    phi: f64,
    s: f64,
    vote: f64,
    amp: f64,
    colour: bool,
    prev_uv: Option<Vec<[f32; 2]>>,
    prev_line_no: u64,

    // scratch
    yl: Vec<f32>,
    zr: Vec<f32>,
    zi: Vec<f32>,
    uv: Vec<[f32; 2]>,

    // frames
    frame: Vec<u8>,
    frame_flags: u32,
    frame_start: u64,
    origin: Option<f64>,
    last_index: i64,
    last_frame: Option<Vec<u8>>,
    out: VecDeque<Frame>,

    // gain feedback
    st_lines: u64,
    st_tip_n: u64,
    st_tip_clip: u64,
    st_act_n: u64,
    st_white_clip: u64,
    st_hi: u64,
    gain_hold: u32,
    gain_step: i32,
    tip_clip: f32,
    white_clip: f32,

    stats: Status,
    debug: bool,
}

impl Decoder {
    pub fn new(cfg: Config) -> Self {
        let g = geometry(cfg.standard);
        let mut lpf = [0f32; LPF_TAPS];
        let fc = 1.5 / 13.5;
        let mut sum = 0.0;
        for (i, t) in lpf.iter_mut().enumerate() {
            let x = i as f64 - (LPF_TAPS / 2) as f64;
            let s = if x == 0.0 { 2.0 * fc } else { (2.0 * PI * fc * x).sin() / (PI * x) };
            let w = 0.54 + 0.46 * (PI * x / (LPF_TAPS / 2 + 1) as f64).cos();
            *t = (s * w) as f32;
            sum += s * w;
        }
        for t in lpf.iter_mut() {
            *t /= sum as f32;
        }
        let height = g.act_lines * 2;
        let mut frame = vec![0u8; WIDTH * 2 * height];
        for px in frame.chunks_exact_mut(2) {
            px[0] = 16;
            px[1] = 128;
        }
        let phase = cfg.y_phase.unwrap_or(1);
        let f = g.fsc;
        let line = g.line;
        Decoder {
            phase,
            phase_known: cfg.y_phase.is_some(),
            cfg,
            g,
            sinc: Sinc::new(),
            lpf,
            carry: None,
            pairs_in: 0,
            det: Vec::new(),
            y: Vec::new(),
            c: Vec::new(),
            base: 0,
            tip: 0.0,
            blank: 0.0,
            levels_ok: false,
            cur: 0.0,
            started: false,
            period: line,
            hit_run: 0,
            miss_run: 1000,
            hlock: false,
            jit_acc: 0.0,
            jit_n: 0,
            field: 0,
            fline: 0,
            vlock: false,
            vmiss: 0,
            vbad: 0,
            broad_run: 0,
            broad_start_half: 0,
            line_no: 0,
            broad_start_line: 0,
            f,
            prev_beta: None,
            cph: 0.0,
            cph_pos: 0.0,
            pll_on: false,
            burst_miss: 0,
            rzr: Vec::new(),
            rzi: Vec::new(),
            phi: 0.0,
            s: 1.0,
            vote: 0.0,
            amp: 0.0,
            colour: false,
            prev_uv: None,
            prev_line_no: 0,
            yl: vec![0.0; WIDTH],
            zr: vec![0.0; C1 - C0],
            zi: vec![0.0; C1 - C0],
            uv: vec![[0.0; 2]; WIDTH / 2],
            frame,
            frame_flags: 0,
            frame_start: 0,
            origin: None,
            last_index: -1,
            last_frame: None,
            out: VecDeque::new(),
            st_lines: 0,
            st_tip_n: 0,
            st_tip_clip: 0,
            st_act_n: 0,
            st_white_clip: 0,
            st_hi: 0,
            gain_hold: 0,
            gain_step: 0,
            tip_clip: 0.0,
            white_clip: 0.0,
            stats: Status::default(),
            debug: std::env::var_os("YCDEC_DEBUG").is_some(),
        }
    }

    pub fn config(&self) -> &Config {
        &self.cfg
    }

    /// Picture options can change while running; the standard, input and Y phase cannot.
    pub fn set_config(&mut self, cfg: Config) {
        let (std, input, yp) = (self.cfg.standard, self.cfg.input, self.cfg.y_phase);
        self.cfg = cfg;
        self.cfg.standard = std;
        self.cfg.input = input;
        self.cfg.y_phase = yp;
    }

    pub fn frame_size(&self) -> (usize, usize) {
        (WIDTH, self.g.act_lines * 2)
    }

    /// The front-end gain was changed (by the decoder's request or by hand): the level
    /// statistics start over.
    pub fn gain_changed(&mut self) {
        self.gain_hold = 100;
        self.reset_gain_stats();
    }

    pub fn status(&mut self) -> Status {
        let mut s = self.stats.clone();
        s.y_phase = if self.phase_known { self.phase as i32 } else { -1 };
        s.h_locked = self.hlock;
        s.v_locked = self.vlock;
        s.colour = self.colour;
        s.pairs_in = self.pairs_in;
        s.sync_tip = self.tip;
        s.blanking = self.blank;
        s.burst = self.amp as f32;
        s.jitter_rms = if self.jit_n > 0 { (self.jit_acc / self.jit_n as f64).sqrt() as f32 } else { 0.0 };
        s.line_period = self.period as f32;
        s.tip_clip = self.tip_clip;
        s.white_clip = self.white_clip;
        s.gain_step_db10 = self.gain_step;
        self.gain_step = 0;
        self.jit_acc = 0.0;
        self.jit_n = 0;
        s
    }

    pub fn next_frame(&mut self) -> Option<Frame> {
        self.out.pop_front()
    }

    pub fn frames_ready(&self) -> usize {
        self.out.len()
    }

    /// Feed raw stream bytes (S-Video: Y/C pairs; composite: both bytes of a pair the same).
    pub fn push(&mut self, mut data: &[u8]) {
        if let Some(b) = self.carry.take() {
            if data.is_empty() {
                self.carry = Some(b);
                return;
            }
            self.push_pairs(&[b, data[0]]);
            data = &data[1..];
        }
        let n = data.len() & !1;
        self.push_pairs(&data[..n]);
        if n < data.len() {
            self.carry = Some(data[n]);
        }
        self.run();
    }

    fn push_pairs(&mut self, d: &[u8]) {
        if !self.phase_known {
            self.detect_phase(d);
        }
        let (py, pc) = match self.cfg.input {
            Input::SVideo => (self.phase, self.phase ^ 1),
            Input::Composite => (self.phase, self.phase),
        };
        self.y.reserve(d.len() / 2);
        self.c.reserve(d.len() / 2);
        for p in d.chunks_exact(2) {
            self.y.push(p[py] as f32);
            self.c.push(p[pc] as f32);
        }
        self.pairs_in += (d.len() / 2) as u64;
    }

    /// The Y byte has the sync tips. The clock is line-locked, so a profile of 64 lines folded on
    /// the line length shows the sync as a deep dip in Y and nothing in C.
    fn detect_phase(&mut self, d: &[u8]) {
        let pl = (self.g.line as usize) * 2;
        let need = pl * 64;
        let take = (need - self.det.len()).min(d.len());
        self.det.extend_from_slice(&d[..take]);
        if self.det.len() < need {
            return;
        }
        let n = self.g.line as usize;
        let mut dips = [0f32; 2];
        for p in 0..2 {
            let mut prof = vec![0f32; n];
            for l in 0..64 {
                for k in 0..n {
                    prof[k] += self.det[l * pl + 2 * k + p] as f32;
                }
            }
            let sm: Vec<f32> = (0..n).map(|k| (0..9).map(|i| prof[(k + n + i - 4) % n]).sum::<f32>() / (9.0 * 64.0)).collect();
            let mut sorted = sm.clone();
            sorted.sort_by(|a, b| a.partial_cmp(b).unwrap());
            dips[p] = sorted[n / 2] - sorted[0];
        }
        self.det.clear();
        let (best, other) = if dips[0] > dips[1] { (0, 1) } else { (1, 0) };
        if dips[best] > 12.0 && dips[best] > 2.0 * dips[other] {
            if best != self.phase && self.cfg.input == Input::SVideo {
                std::mem::swap(&mut self.y, &mut self.c);
            }
            self.phase = best;
            self.phase_known = true;
        }
    }

    #[inline]
    fn yat(&self, pos: i64) -> f32 {
        let i = (pos - self.base as i64).clamp(0, self.y.len() as i64 - 1) as usize;
        self.y[i]
    }

    #[inline]
    fn cat(&self, pos: i64) -> f32 {
        let i = (pos - self.base as i64).clamp(0, self.c.len() as i64 - 1) as usize;
        self.c[i]
    }

    #[inline]
    fn yf(&self, pos: i64) -> f32 {
        (self.yat(pos - 1) + 2.0 * self.yat(pos) + self.yat(pos + 1)) * 0.25
    }

    fn mean_y(&self, a: f64, b: f64) -> f32 {
        let (a, b) = (a as i64, b as i64);
        let mut s = 0f32;
        for i in a..b {
            s += self.yat(i);
        }
        s / (b - a).max(1) as f32
    }

    fn slice(&self) -> f32 {
        (self.tip + self.blank) * 0.5
    }

    /// The falling 0H crossing closest to `pred` within `w`, followed by a pulse.
    fn find_edge(&self, pred: f64, w: f64) -> Option<f64> {
        if !self.levels_ok {
            return None;
        }
        let sl = self.slice();
        let lo = (pred - w).floor() as i64;
        let hi = (pred + w).ceil() as i64;
        let mut best: Option<f64> = None;
        for i in lo..hi {
            let a = self.yf(i);
            let b = self.yf(i + 1);
            if a >= sl && b < sl && self.mean_y((i + 6) as f64, (i + 22) as f64) < sl {
                let t = i as f64 + ((a - sl) / (a - b)) as f64;
                if best.map_or(true, |bt| (t - pred).abs() < (bt - pred).abs()) {
                    best = Some(t);
                }
            }
        }
        best
    }

    /// Search [from, to) for an hsync-shaped pulse (3-6.5 µs low), setting the levels from it.
    fn acquire(&mut self, from: f64, to: f64) -> Option<f64> {
        let (a, b) = (from as i64, to as i64);
        let mut lo = f32::MAX;
        for i in a..b {
            lo = lo.min(self.yf(i));
        }
        let thr = lo + 10.0;
        let mut i = a;
        while i < b {
            if self.yf(i) < thr && self.yf(i - 1) >= thr {
                let mut run = 0;
                while run < 120 && self.yf(i + run) < thr {
                    run += 1;
                }
                if (40..=90).contains(&run) {
                    let tip = self.mean_y((i + 8) as f64, (i + run - 8) as f64);
                    let blank = self.mean_y((i + run + 15) as f64, (i + run + 50) as f64);
                    if blank - tip > 15.0 {
                        let sl = (tip + blank) * 0.5;
                        for j in (i - 12)..(i + 2) {
                            let (p, q) = (self.yf(j), self.yf(j + 1));
                            if p >= sl && q < sl {
                                self.tip = tip;
                                self.blank = blank;
                                self.levels_ok = true;
                                return Some(j as f64 + ((p - sl) / (p - q)) as f64);
                            }
                        }
                    }
                }
                i += run.max(1);
            } else {
                i += 1;
            }
        }
        None
    }

    fn run(&mut self) {
        let margin = 64.0 + TAPS as f64;
        loop {
            let end = (self.base + self.y.len() as u64) as f64;
            if !self.started {
                if self.y.len() < (self.g.line as usize) * 2 {
                    return;
                }
                self.cur = self.base as f64 + 8.0;
                self.started = true;
            }
            if self.cur + self.period * 1.25 + margin + 16.0 > end {
                break;
            }
            self.step();
        }
        // drop what no line needs any more
        let keep_from = (self.cur - 64.0).max(self.base as f64) as u64;
        let drop = (keep_from - self.base) as usize;
        if drop > 1 << 20 {
            self.y.drain(..drop);
            self.c.drain(..drop);
            self.base += drop as u64;
        }
    }

    fn step(&mut self) {
        let pred = self.cur + self.period;
        // narrow while lines follow; after a miss wide enough for a VHS head switch (the time base
        // jumps by up to a few hundred samples there), but clear of the half-line pulses at 432
        let w = if self.hlock && self.miss_run == 0 { 10.0 } else { 200.0 };
        let narrow = w < 200.0;
        let mut nxt = pred;
        let mut start_next = None;
        let mut measured = false;
        if self.miss_run < 30 {
            let found = self.find_edge(pred, w).or_else(|| if narrow { self.find_edge(pred, 200.0) } else { None });
            if let Some(t) = found {
                let d = t - pred;
                measured = true;
                if d.abs() > 30.0 {
                    // a jump: this line keeps its predicted length, the next starts at the edge
                    start_next = Some(t);
                } else {
                    if self.cfg.tbc || !self.hlock {
                        nxt = t;
                    }
                    if self.hlock && d.abs() < 10.0 {
                        self.jit_acc += d * d;
                        self.jit_n += 1;
                    }
                    // the PLL settles after a jump with lines a few samples long or short:
                    // the flywheel follows quickly
                    let len = t - self.cur;
                    if (len - self.g.line).abs() < self.g.line * 0.03 {
                        self.period += 0.3 * (len - self.period);
                    }
                }
            }
        } else if let Some(t) = self.acquire(self.cur + self.period * 0.25, self.cur + self.period * 1.25) {
            nxt = t;
            measured = true;
        }
        if measured {
            self.miss_run = 0;
            self.hit_run += 1;
            if self.hit_run >= 8 {
                self.hlock = true;
            }
        } else {
            self.hit_run = 0;
            self.miss_run += 1;
            self.stats.lines_coasted += 1;
            if self.miss_run >= 30 {
                self.hlock = false;
                self.period = self.g.line;
            }
        }
        if self.debug {
            if !measured {
                eprintln!("miss f{} l{}", self.field, self.fline + 1);
            } else if start_next.is_some() {
                eprintln!("jump f{} l{} {:+.1}", self.field, self.fline + 1, start_next.unwrap() - pred);
            }
        }
        // the period relaxes towards nominal while coasting
        if !measured {
            self.period += 0.05 * (self.g.line - self.period);
        }
        let cur = self.cur;
        self.process_line(cur, nxt, measured);
        self.cur = start_next.unwrap_or(nxt);
        if start_next.is_some() {
            self.stats.jumps += 1;
        }
        self.stats.lines += 1;
    }

    fn process_line(&mut self, cur: f64, nxt: f64, measured: bool) {
        self.line_no += 1;
        let g_line = self.g.line;
        let sl = self.slice();

        // levels, from ordinary hsync lines (the pulse is still low at 40, over at 75)
        let normal = measured
            && self.yat((cur + 40.0) as i64) < sl
            && self.yat((cur + 75.0) as i64) > sl;
        if normal {
            let tip = self.mean_y(cur + 12.0, cur + 50.0);
            let blank = self.mean_y(cur + self.g.blank_win.0 as f64, cur + self.g.blank_win.1 as f64);
            if blank - tip > 12.0 {
                self.tip += 0.02 * (tip - self.tip);
                self.blank += 0.02 * (blank - self.blank);
            }
            self.level_stats(cur);
        }

        // vertical: broad pulses (low over most of a half line)
        self.fline += 1;
        if self.fline >= self.g.field_len[self.field] {
            self.vmiss += 1;
            if self.vmiss > 2 {
                self.vlock = false;
            }
            let f = self.field ^ 1;
            self.set_field(f, 0);
        }
        let half = g_line / 2.0;
        let broad = [
            self.mean_y(cur + 100.0, cur + 300.0) < sl,
            self.mean_y(cur + half + 100.0, cur + half + 300.0) < sl,
        ];
        for (h, &b) in broad.iter().enumerate() {
            if b {
                if self.broad_run == 0 {
                    self.broad_start_line = self.line_no;
                    self.broad_start_half = h;
                }
                self.broad_run += 1;
                if self.broad_run == 2 {
                    // first field: broad from the start of its line 1; second: from mid line 313
                    let (wf, wl) = if self.broad_start_half == 0 { (0, 0) } else { (1, 1) };
                    let wl = wl + (self.line_no - self.broad_start_line - if wf == 0 { 0 } else { 1 }) as i32;
                    self.vsync(wf, wl);
                }
            } else {
                self.broad_run = 0;
            }
        }
        if !self.hlock {
            self.frame_flags |= FRAME_NO_HLOCK;
        }
        if !self.vlock {
            self.frame_flags |= FRAME_NO_VLOCK;
        }

        // the line's picture and burst
        let a0 = self.g.act_start[self.field];
        let row = self.fline - a0;
        let active = row >= 0 && (row as usize) < self.g.act_lines;
        let has_burst = self.fline >= 7 && self.fline <= self.g.field_len[self.field] - 2;
        if active || has_burst {
            self.decode_line(cur, nxt, if active { Some(row as usize) } else { None }, has_burst);
        } else {
            self.prev_beta = None;
            self.prev_uv = None;
        }
    }

    fn set_field(&mut self, field: usize, fline: i32) {
        let entering_first = field == 0 && (self.field != 0 || self.fline > 2);
        if entering_first && self.line_no > 1 {
            self.emit_frame();
        }
        self.field = field;
        self.fline = fline;
        self.prev_uv = None;
    }

    fn vsync(&mut self, field: usize, fline: i32) {
        if self.field == field && self.fline == fline {
            self.vlock = true;
            self.vmiss = 0;
            self.vbad = 0;
            return;
        }
        let near_end = self.fline >= self.g.field_len[self.field] - 8;
        if !self.vlock || near_end || self.vbad >= 2 {
            self.vbad = 0;
            self.vmiss = 0;
            self.vlock = near_end;
            self.set_field(field, fline);
        } else {
            self.vbad += 1;
        }
    }

    fn emit_frame(&mut self) {
        let pos = self.cur;
        let flen = self.g.line * (self.g.field_len[0] + self.g.field_len[1]) as f64;
        let origin = *self.origin.get_or_insert(pos);
        let idx = ((pos - origin) / flen).round() as i64;
        let mut flags = self.frame_flags;
        if !self.colour {
            flags |= FRAME_NO_COLOUR;
        }
        self.frame_flags = 0;
        if idx <= self.last_index {
            self.stats.frames_dropped += 1;
            return;
        }
        if let Some(last) = &self.last_frame {
            let gap = (idx - self.last_index - 1).min(50);
            for k in 0..gap {
                self.out.push_back(Frame {
                    yuyv: last.clone(),
                    width: WIDTH,
                    height: self.g.act_lines * 2,
                    pair_pos: self.frame_start,
                    index: (self.last_index + 1 + k) as u64,
                    flags: FRAME_REPEATED | flags,
                });
                self.stats.frames_repeated += 1;
                self.stats.frames_out += 1;
            }
        }
        self.last_index = idx;
        let f = Frame {
            yuyv: self.frame.clone(),
            width: WIDTH,
            height: self.g.act_lines * 2,
            pair_pos: self.frame_start,
            index: idx as u64,
            flags,
        };
        self.last_frame = Some(f.yuyv.clone());
        self.out.push_back(f);
        self.stats.frames_out += 1;
        self.frame_start = pos.max(0.0) as u64;
    }

    fn level_stats(&mut self, cur: f64) {
        let b = self.base as i64;
        let ix = |p: f64| ((p as i64) - b).clamp(0, self.y.len() as i64 - 1) as usize;
        let (t0, t1) = (ix(cur + 12.0), ix(cur + 50.0));
        let (a0, a1) = (ix(cur + self.g.act_x0), ix(cur + self.g.act_x0 + WIDTH as f64));
        let tips = &self.y[t0..t1];
        self.st_tip_n += tips.len() as u64;
        self.st_tip_clip += tips.iter().filter(|&&v| v <= 1.0).count() as u64;
        let act = &self.y[a0..a1];
        self.st_act_n += act.len() as u64;
        self.st_white_clip += act.iter().filter(|&&v| v >= 254.0).count() as u64;
        self.st_hi += act.iter().filter(|&&v| v >= 230.0).count() as u64;
        self.st_lines += 1;
        if self.gain_hold > 0 {
            self.gain_hold -= 1;
            if self.gain_hold == 0 {
                self.reset_gain_stats();
            }
            return;
        }
        let per_sec = (self.g.line * 0.0 + 15625.0) as u64;
        if self.st_lines >= per_sec {
            self.tip_clip = self.st_tip_clip as f32 / self.st_tip_n.max(1) as f32;
            self.white_clip = self.st_white_clip as f32 / self.st_act_n.max(1) as f32;
            let hi = self.st_hi as f32 / self.st_act_n.max(1) as f32;
            // aim: sync tips clear of the ADC floor (but low, for resolution), peaks clear of the top
            let step = if self.tip_clip > 0.005 || self.white_clip > 1e-4 {
                -5
            } else if self.tip > 30.0 && hi < 1e-5 {
                5
            } else {
                0
            };
            if step != 0 && self.gain_step == 0 {
                self.gain_step = step;
                self.gain_hold = 2 * per_sec as u32;
            }
            self.reset_gain_stats();
        }
    }

    fn reset_gain_stats(&mut self) {
        self.st_lines = 0;
        self.st_tip_n = 0;
        self.st_tip_clip = 0;
        self.st_act_n = 0;
        self.st_white_clip = 0;
        self.st_hi = 0;
    }

    fn decode_line(&mut self, cur: f64, nxt: f64, row: Option<usize>, has_burst: bool) {
        let step = (nxt - cur) / self.g.line;
        let x0 = self.g.act_x0 + self.cfg.h_offset as f64;
        let base = self.base as f64;

        // chroma: demodulated in raw sample time against a continuous local carrier (a slow PLL on
        // the burst), then the baseband U/V resampled with the line's TBC map. The colour carrier of
        // a VCR is crystal-stable and the line-locked sample clock follows the tape only slowly, so
        // in raw time the burst is steady; in the TBC'd grid every line's timing error (a tenth of a
        // sample is 12 degrees of carrier) would become hue noise.
        let delay = self.cfg.chroma_delay as f64;
        let cstart = cur + C0 as f64 * step + delay;
        let cend = cur + C1 as f64 * step + delay;
        let k0 = cstart.floor() as i64 - TAPS as i64;
        let k1 = cend.ceil() as i64 + TAPS as i64;
        let dc = {
            let mut sum = 0f32;
            let mut n = 0;
            for j in (64..74).chain(112..128) {
                sum += self.cat((cur + j as f64 * step + delay) as i64);
                n += 1;
            }
            sum / n as f32
        };
        let w = 2.0 * PI * self.f;
        let th0 = self.cph + w * (k0 as f64 - self.cph_pos);
        let (mut cr, mut ci) = (th0.cos(), -th0.sin());
        let (dr, di) = (w.cos(), -w.sin());
        let n = (k1 - k0) as usize;
        self.rzr.resize(n, 0.0);
        self.rzi.resize(n, 0.0);
        for i in 0..n {
            let v = (self.cat(k0 + i as i64) - dc) as f64;
            self.rzr[i] = (v * cr) as f32;
            self.rzi[i] = (v * ci) as f32;
            let nr = cr * dr - ci * di;
            ci = cr * di + ci * dr;
            cr = nr;
        }
        self.sinc.line(&self.rzr, k0 as f64, cstart, step, &mut self.zr);
        self.sinc.line(&self.rzi, k0 as f64, cstart, step, &mut self.zi);
        // the oscillator's phase moves on to the next line's start
        self.cph = wrap(self.cph + w * (nxt - self.cph_pos));
        self.cph_pos = nxt;

        let (b0, b1) = self.g.burst;
        let (mut br, mut bi) = (0f64, 0f64);
        for j in b0..b1 {
            br += self.zr[j - C0] as f64;
            bi += self.zi[j - C0] as f64;
        }
        br *= 2.0 / (b1 - b0) as f64;
        bi *= 2.0 / (b1 - b0) as f64;
        let amp = (br * br + bi * bi).sqrt();
        let beta = bi.atan2(br);
        let consecutive = self.prev_line_no + 1 == self.line_no;
        self.prev_line_no = self.line_no;
        let pal = self.cfg.standard == Standard::Pal;
        let valid = has_burst && amp > 2.0;
        // PAL V switch: alternates line by line; the burst swing (+-45 deg, so -90 / +90 from one
        // line to the next against a continuous carrier) votes on its phase
        self.s = -self.s;
        if valid && consecutive {
            if let Some(pb) = self.prev_beta {
                let d = wrap(beta - pb);
                let meas = if d < 0.0 { 1.0 } else { -1.0 };
                self.vote = self.vote * 0.9 + if meas == self.s { 0.1 } else { -0.1 };
                if self.vote < -0.3 {
                    self.s = -self.s;
                    self.vote = 0.3;
                }
            }
        }
        let mut meas_this = None;
        if valid {
            // the carrier's phase against the oscillator, from this burst
            let meas_phi = if pal { beta - PI / 2.0 + PI / 4.0 * self.s } else { beta - PI };
            meas_this = Some(meas_phi);
            if !self.pll_on {
                self.phi = meas_phi;
                self.pll_on = true;
            } else {
                // A tape's carrier phase wanders by tens of degrees over a few lines even in raw
                // time (measured on VHS): the phase follows each burst almost fully (a little
                // smoothing against noise), the frequency slowly, so the drift stays small.
                let e = wrap(meas_phi - self.phi);
                self.phi = wrap(self.phi + 0.8 * e);
                self.f = (self.f + 0.002 * e / (2.0 * PI * self.g.line)).clamp(self.g.fsc * 0.995, self.g.fsc * 1.005);
            }
            self.amp += 0.05 * (amp - self.amp);
            self.burst_miss = 0;
        } else if has_burst {
            self.burst_miss += 1;
            if self.burst_miss > 50 {
                self.pll_on = false;
            }
        }
        if self.debug && std::env::var_os("YCDEC_CHROMA").is_some() && self.fline >= 20 && self.fline < 300 {
            eprintln!("f{} l{} s{:+} amp{:.1} beta{:+.1} phi{:+.1} f{:.6} vote{:.2}", self.field, self.fline, self.s, amp, beta.to_degrees(), self.phi.to_degrees(), self.f, self.vote);
        }
        self.prev_beta = if valid { Some(beta) } else { None };

        // The carrier's frequency within this line: the next line's burst (its samples are in
        // already) against this one gives the phase change over the line, ramped in across it.
        // Without it a line whose frequency is off drifts in hue towards its end, which the delay
        // line turns into dark bands in saturated colour.
        let bc = (b0 + b1) as f64 / 2.0;
        let mut ramp = 0.0;
        if let Some(m_this) = meas_this {
            let nb0 = (nxt + b0 as f64 * step + delay) as i64;
            let nb1 = (nxt + b1 as f64 * step + delay) as i64;
            let (mut nr, mut ni) = (0f64, 0f64);
            for k in nb0..nb1 {
                let v = (self.cat(k) - dc) as f64;
                let th = self.cph + w * (k as f64 - self.cph_pos);
                nr += v * th.cos();
                ni -= v * th.sin();
            }
            let cnt = (nb1 - nb0).max(1) as f64;
            let (nr, ni) = (2.0 * nr / cnt, 2.0 * ni / cnt);
            if (nr * nr + ni * ni).sqrt() > 2.0 {
                let bn = ni.atan2(nr);
                let m_next = if pal { bn - PI / 2.0 - PI / 4.0 * self.s } else { bn - PI };
                let d = wrap(m_next - m_this);
                if d.abs() < PI / 2.0 {
                    ramp = d / self.g.line;
                }
            }
        }
        if self.amp > 4.0 {
            self.colour = true;
        } else if self.amp < 2.5 {
            self.colour = false;
        }

        let row = match row {
            Some(r) => r,
            None => return,
        };

        // luma
        self.sinc.line(&self.y, base, cur + x0 * step, step, &mut self.yl);
        let sync = (self.blank - self.tip).max(8.0);
        let ky = 219.0 / (sync * 7.0 / 3.0) * self.cfg.contrast;
        let yoff = 16.0 + self.cfg.brightness;

        // U / V: low-pass at the even samples, rotate to the burst, V switch, delay line
        let colour = self.colour || self.cfg.force_colour;
        let ampn = if self.amp > 1.0 { self.amp } else { 16.0 };
        let mv = 150.0 / ampn; // ADC codes -> mV of chroma (burst = 150 mV)
        let sat = self.cfg.saturation as f64;
        let ku = (sat * mv / 0.493 * 112.0 / (0.886 * 700.0)) as f32;
        let kv = (sat * mv / 0.877 * 112.0 / (0.701 * 700.0)) as f32;
        let xs = x0 - C0 as f64; // index in zr of active sample 0 (grid units)
        let half = (LPF_TAPS / 2) as isize;
        for m in 0..WIDTH / 2 {
            let k = (xs + 2.0 * m as f64).round() as isize;
            let (mut a, mut b) = (0f32, 0f32);
            for t in 0..LPF_TAPS as isize {
                let i = (k + t - half).clamp(0, (C1 - C0) as isize - 1) as usize;
                a += self.zr[i] * self.lpf[t as usize];
                b += self.zi[i] * self.lpf[t as usize];
            }
            let (a, b) = (2.0 * a as f64, 2.0 * b as f64);
            let (sp, cp) = (-(self.phi + ramp * (x0 + 2.0 * m as f64 - bc))).sin_cos();
            // rotate by -phi: z' = V' - jU
            let re = a * cp - b * sp;
            let im = a * sp + b * cp;
            let u = -im;
            let v = if pal { self.s * re } else { re };
            self.uv[m] = [u as f32, v as f32];
        }
        let use_prev = pal && self.cfg.delay_line && self.prev_uv.is_some();
        let fr = &mut self.frame;
        let height = self.g.act_lines * 2;
        let frow = (2 * row + self.field).min(height - 1);
        let line = &mut fr[frow * WIDTH * 2..(frow + 1) * WIDTH * 2];
        let prev = self.prev_uv.as_deref();
        for m in 0..WIDTH / 2 {
            let [mut u, mut v] = self.uv[m];
            if use_prev {
                let [pu, pv] = prev.unwrap()[m];
                u = 0.5 * (u + pu);
                v = 0.5 * (v + pv);
            }
            let (cb, crv) = if colour { (128.0 + u * ku, 128.0 + v * kv) } else { (128.0, 128.0) };
            let y0 = yoff + (self.yl[2 * m] - self.blank) * ky;
            let y1 = yoff + (self.yl[2 * m + 1] - self.blank) * ky;
            let o = &mut line[4 * m..4 * m + 4];
            o[0] = y0.round().clamp(1.0, 254.0) as u8;
            o[1] = cb.round().clamp(1.0, 254.0) as u8;
            o[2] = y1.round().clamp(1.0, 254.0) as u8;
            o[3] = crv.round().clamp(1.0, 254.0) as u8;
        }
        match &mut self.prev_uv {
            Some(p) => p.copy_from_slice(&self.uv),
            None => self.prev_uv = Some(self.uv.clone()),
        }
    }
}
