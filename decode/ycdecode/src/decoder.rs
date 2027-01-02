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
//! - **Frames**: two fields woven into a 720 x 576 YUY2 frame, top (first) field first. Every frame
//!   comes out once, with the pair position it starts at (the caller fits the audio to it: the
//!   codec's clock is derived from the same LLC). Only a part of a frame (under half its lines,
//!   where the sync was lost or found again) is dropped, and a gap of more than half a frame is
//!   filled with repeats.
//! - **Chroma** (S-Video PAL): the C samples are demodulated against a local carrier whose phase
//!   comes from each line's burst (frequency tracked from burst to burst), the PAL V switch from
//!   the burst swing, U/V low-passed, PAL delay-line averaged, scaled by the burst amplitude (ACC).
//! - **Levels**: blanking and sync-tip levels tracked per line; luma is scaled from the sync
//!   amplitude (a software AGC). The decoder also asks for front-end gain steps
//!   (`Status::gain_step_db10`): down when the sync tips or the white peaks clip, up when even the
//!   brightest level to expect would stay far below the ADC's ceiling.

pub use crate::composite::Sep;
use crate::composite::{PAD, TAIL};
use crate::pipeline::Pipeline;
use crate::render::{
    lane_rotators, Chunk, Emit, LineJob, Op, PlainJob, C0, C1, CHUNK_LINES, FSC_443, FULL_WIDTH,
    FULL_X, NTSC_FSC, ROW_WORDS,
};
use crate::resample::TAPS;
use std::collections::VecDeque;
use std::f64::consts::PI;
use std::sync::Arc;

pub use crate::render::WIDTH;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Standard {
    Pal,
    Ntsc,
    /// 525 lines, NTSC's colour on PAL's 4.43 MHz carrier (a PAL VCR playing an NTSC tape).
    Ntsc443,
    /// 525 lines, PAL's colour (4.43 MHz carrier, V switch) and levels.
    Pal60,
}

impl Standard {
    pub fn is_525(self) -> bool {
        self != Standard::Pal
    }
    /// The chroma's V component alternates from line to line.
    fn vswitch(self) -> bool {
        matches!(self, Standard::Pal | Standard::Pal60)
    }
    /// The carrier is a crystal's, not locked to the lines.
    fn free_carrier(self) -> bool {
        matches!(self, Standard::Ntsc443 | Standard::Pal60)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Input {
    Composite,
    SVideo,
}

#[derive(Clone, Debug)]
pub struct Config {
    pub standard: Standard,
    /// 525 lines: find the colour system (NTSC, NTSC 4.43, PAL-60) from the signal; `standard`
    /// is what it starts with. (No effect on 625 lines.)
    pub auto_colour: bool,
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
    /// PAL delay line (average U/V of adjacent lines: removes hue errors).
    pub delay_line: bool,
    /// Colour even when the burst is weak or missing.
    pub force_colour: bool,
    /// Frames start with the bottom field (the odd rows), else with the top one.
    pub bff: bool,
    /// Whole frames: the horizontal blanking and the vertical interval too (864 x 628 / 528, the
    /// 720 x 576 / 480 picture unchanged at column 144, row 46 / 38; `Geometry::full_y`). Fixed
    /// when the decoder is made.
    pub full_frame: bool,
    /// Rendering threads: 0 = auto (the cores but one, at most 8), 1 = all on the caller's thread.
    pub threads: usize,
    /// Composite: Y/C separation (`composite.rs`).
    pub sep: Sep,
}

impl Default for Config {
    fn default() -> Self {
        Config {
            standard: Standard::Pal,
            auto_colour: false,
            input: Input::SVideo,
            y_phase: None,
            chroma_delay: 0.0,
            h_offset: 0.0,
            saturation: 1.0,
            contrast: 1.0,
            brightness: 0.0,
            delay_line: true,
            force_colour: false,
            bff: false,
            full_frame: false,
            threads: 0,
            sep: Sep::Transform3d,
        }
    }
}

pub const FRAME_REPEATED: u32 = 1;
pub const FRAME_NO_HLOCK: u32 = 2;
/// A field of the frame had no vertical sync of its own: placed by the field counter (coasted).
pub const FRAME_NO_VLOCK: u32 = 4;
pub const FRAME_NO_COLOUR: u32 = 8;
/// Not locked to the source's sync for (part of) the frame: noise, a tape's blank stretch, the
/// first fields after sync came back (their timing not found yet): no usable picture.
pub const FRAME_UNLOCKED: u32 = 16;
/// Some rows were not rendered for this frame (the field timing moved): they show the frame
/// before (`Frame::stale`).
pub const FRAME_PARTIAL: u32 = 32;

/// Lines without a sync where the flywheel expects one before acquisition (a search of the line).
const ACQ_MISSES: u32 = 30;
/// Bursts whose phase change (two lines apart) jitters by more than this from line to line (rad
/// RMS): a source with a time base error (a tape), whose colour carrier is not locked to its lines.
const TBE_JIT: f64 = 0.2;
/// A field is a picture when at least this fraction of its lines had their sync where expected.
const UNLOCK_HITS: f64 = 0.5;

/// The active line's chroma in NSEG segments of SEGW grid samples from SEG0: the carrier's
/// frequency from the picture (see `seg_freq`)
const NSEG: usize = 10;
const SEGW: usize = 64;
const SEG0: usize = 170;

pub struct Frame {
    /// Shared with the repeats of the same frame.
    pub yuyv: Arc<Vec<u8>>,
    pub width: usize,
    pub height: usize,
    /// Pair counter (from 0 at the first byte pushed) where the frame's first field starts.
    pub pair_pos: u64,
    /// Index on the frame grid.
    pub index: u64,
    pub flags: u32,
    /// Rows not rendered for this frame (FRAME_PARTIAL), bit r of word r / 64.
    pub stale: [u64; ROW_WORDS],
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
    /// Lines whose sync was found (near the prediction or as a jump).
    pub lines_measured: u64,
    /// Fields with no vertical sync of their own (coasted), fields not locked to the source.
    pub fields_coasted: u64,
    pub fields_unlocked: u64,
    /// Vertical syncs not where the field counter had them: not believed (one field's), taken.
    pub vsync_rejected: u64,
    pub vsync_moves: u64,
    /// Frames with FRAME_UNLOCKED / FRAME_PARTIAL.
    pub frames_unlocked: u64,
    pub frames_partial: u64,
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
    /// Peak luma (composite: with its chroma) of the last second, ADC codes; 0 = not measured yet.
    pub peak_now: i32,
    /// The highest peak of the last 5 minutes, scaled to the gain set now; 0 = not measured yet.
    pub peak_recent: i32,
    /// The colour system decoded now (with `auto_colour`: the one found).
    pub standard: Option<Standard>,
}

/// The front-end gain rule, in ADC codes: the expected peak is left alone from `GAIN_LOW` up to
/// clipping (a change flickers), and a raise aims at `GAIN_AIM`.
const GAIN_LOW: f32 = 165.0;
const GAIN_AIM: f32 = 215.0;
/// The highest regular level above the sync tip, in sync amplitudes (0.3 V): 100 % white in luma
/// (1 V), a saturated colour's carrier on composite (1.23 V). Assumed even where the picture shows
/// less: a dark scene must not raise the gain.
const PEAK_PER_SYNC: f32 = 3.33;
const PEAK_PER_SYNC_COMPOSITE: f32 = 4.1;
/// Seconds of peaks kept, and needed before a raise.
const PEAK_SECS: usize = 300;
const PEAK_SECS_MIN: usize = 5;
/// The largest raise at once, dB x 10.
const GAIN_UP_MAX: i32 = 30;

struct Geometry {
    line: f64,           // samples per line (nominal)
    field_len: [i32; 2], // lines per field, first / second
    act_start: [i32; 2], // first active line, from the field's vsync line
    act_lines: usize,
    act_x0: f64, // first active sample after 0H
    burst: (usize, usize),
    fsc: f64, // carrier, cycles per grid sample
    blank_win: (usize, usize),
    /// the back porch after the burst (the line's black clamp)
    porch: (usize, usize),
    /// the field a frame starts with (in time)
    /// the field's broad pulses start mid-line (its line 0 is half a line before)
    broad_mid: [bool; 2],
    /// the equalizing pulses' timing against the hsync after them says the other field
    post_flip: bool,
    /// white above blanking, in sync amplitudes (as a fraction, for f32 sums as before)
    white_frac: (f32, f32),
    /// white above blanking and the black setup, in sync amplitudes; the burst's amplitude and
    /// the chroma's white, mV
    white: f64,
    setup: f64,
    burst_mv: f64,
    chroma_mv: f64,
}

impl Geometry {
    /// Full frame: its height, a multiple of 4 (encoders), and the picture's first row in it. A
    /// field's line n (from its vertical sync's) is on row 2 (n - act_start) + field + full_y.
    fn full_y(&self) -> usize {
        2 * self.act_start[1] as usize
    }
    fn full_height(&self) -> usize {
        (self.field_len[0] + self.field_len[1] + 3) as usize / 4 * 4
    }
    /// Full frame: the row a field's line is on.
    fn full_row(&self, field: usize, fline: i32) -> usize {
        (2 * (fline - self.act_start[field]) + field as i32) as usize + self.full_y()
    }
}

fn geometry(std: Standard) -> Geometry {
    match std {
        Standard::Pal => Geometry {
            line: 864.0,
            field_len: [312, 313],
            act_start: [22, 23],
            act_lines: 288,
            act_x0: 132.0,
            // 10 cycles from 5.6 us (75.6 .. 106): the window inside it
            burst: (80, 104),
            fsc: (1135.0 / 4.0 + 1.0 / 625.0) / 864.0,
            blank_win: (85, 125),
            // after the burst (106), before a picture that starts early (a DVD player's at 124)
            porch: (107, 119),
            broad_mid: [false, true],
            post_flip: false,
            white_frac: (7.0, 3.0),
            white: 7.0 / 3.0,
            setup: 0.0,
            burst_mv: 150.0,
            chroma_mv: 700.0,
        },
        // NTSC-M (SMPTE 170M): field 1 (lines 1-262, broad pulses from line 4, picture lines
        // 23-262: the odd frame rows) is the decoder's field 1 and comes first in a frame; field
        // 2 (broad pulses from line 266.5, picture lines 285-524: the even rows) is its field 0.
        // Line 0 of a field is line 4 / 266. 7.5 IRE setup, sync 40 IRE, burst 40 IRE p-p,
        // chroma scaled with the luma (0.925).
        Standard::Ntsc => Geometry {
            line: 858.0,
            field_len: [263, 262],
            act_start: [19, 19],
            act_lines: 240,
            act_x0: 122.0,
            // 9 cycles from 5.3 us (71.6 .. 106): the window inside it (30 samples, 7.95 cycles:
            // the amplitude's estimate needs whole cycles)
            burst: (74, 104),
            fsc: (455.0 / 2.0) / 858.0,
            blank_win: (80, 118),
            // after the burst (106), before the picture (122)
            porch: (107, 118),
            broad_mid: [true, false],
            post_flip: true,
            white_frac: (5.0, 2.0),
            white: 2.5,
            setup: 0.1875,
            burst_mv: 1000.0 / 7.0,
            chroma_mv: 0.925 * 5000.0 / 7.0,
        },
        // NTSC's lines and levels, the carrier 281.78 cycles a line
        Standard::Ntsc443 => Geometry {
            fsc: FSC_443,
            ..geometry(Standard::Ntsc)
        },
        // the same lines, PAL's levels
        Standard::Pal60 => Geometry {
            fsc: FSC_443,
            white_frac: (7.0, 3.0),
            white: 7.0 / 3.0,
            setup: 0.0,
            burst_mv: 150.0,
            chroma_mv: 700.0,
            ..geometry(Standard::Ntsc)
        },
    }
}

/// The colour system's detection (525 lines, `Config::auto_colour`).
#[derive(Clone, Copy, Default)]
struct SysDetect {
    /// The burst's amplitude at 3.58 and at 4.43 MHz, averaged, and which is the larger one, line
    /// by line, averaged: -1 .. 1.
    amp: [f64; 2],
    carrier: f64,
    /// The burst swings from line to line, averaged: -1 .. 1.
    swing: f64,
}

fn wrap(a: f64) -> f64 {
    let mut a = a % (2.0 * PI);
    if a > PI {
        a -= 2.0 * PI;
    } else if a < -PI {
        a += 2.0 * PI;
    }
    a
}

/// The raw-time chroma oscillator of a line (decode_line), for composite from a VCR.
struct ChromaRef {
    cstart: f64,
    th0: f64,
    w: f64,
    ramp: f64,
    bc: f64,
    dc: f32,
}

pub struct Decoder {
    cfg: Config,
    g: Geometry,
    pipe: Pipeline,
    chunk: Chunk,

    // input
    carry: Option<u8>,
    pairs_in: u64,
    phase: usize,
    phase_known: bool,
    det: Vec<u8>,
    y: Vec<u8>,
    c: Vec<u8>,
    base: u64,

    // levels
    tip: f32,
    blank: f32,
    /// the black clamp: the blanking level near this line (the slow `blank` gives the sync's
    /// amplitude, the gain; the DC of the source moves faster: after each vertical interval and with
    /// the picture's content, through the input's coupling)
    black: f32,
    /// the sync's amplitude averaged over many fields (the gain), and the lines in it: the
    /// fast `blank - tip` moved with the tip's noise and differed between the two fields (a source's
    /// sync tips do), so the picture's brightness flickered with it
    sync_avg: f32,
    sync_n: u32,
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
    /// Broad pulses seen: where the first is (about), and the half-line guess of the field
    /// (parity, line of the run's start) for when the pulses around them cannot be read.
    vpend: Option<(f64, usize, u64)>,
    vpulse: Vec<(i64, i64)>,
    /// This line's sync came where the flywheel expected it.
    line_hit: bool,
    /// The last lines' starts (line count, position): a ring.
    line_starts: [(u64, f64); 16],
    line_no: u64,
    broad_start_line: u64,
    /// The field timing came from a vertical sync since sync was last lost.
    vtrust: bool,
    /// A vertical sync not believed yet: its field and the line its field starts on.
    vcand: Option<(usize, i64)>,
    /// Ones that said the same field is a line or two off: by how many lines, and how many in a row.
    vnear: (i64, u32),
    /// Lines per field as the source has them (`learn_field_len`): the standard's, or what a VCR's
    /// still picture has.
    vlen: [i32; 2],
    /// The last readable vertical sync's field and where its field starts (samples); the length it
    /// gave each field last, and how many times in a row.
    vlast: Option<(usize, f64)>,
    vlen_seen: [(i32, u32); 2],
    /// The field before had a vertical sync that was taken.
    prev_vsync: bool,
    /// Lines the time says have passed and the count does not have (`follow_time`), and the lines
    /// put right so far.
    slip: f64,
    line_adj: i64,
    /// This field: lines, lines whose sync came where expected, a vertical sync seen.
    fld_lines: u32,
    fld_hits: u32,
    fld_vsync: bool,
    /// Frame rows rendered since the last frame.
    rows_new: [u64; ROW_WORDS],
    /// Rows a frame has a line for (all, but for a few at a full frame's top and bottom).
    rows_used: [u64; ROW_WORDS],
    vdebug: bool,

    // the colour system
    std: Standard,
    /// the one to go to at the next field's start
    std_next: Option<Standard>,
    det_sys: SysDetect,

    // chroma
    /// the oscillator's frequency, cycles a raw sample
    f: f64,
    prev_beta: Option<f64>,
    /// the burst two lines back (same V switch: the FLL)
    prev_beta2: Option<f64>,
    /// mean square of the change, line to line, of the bursts' phase change two lines apart
    /// (the time base error's, rad^2; a steady frequency error has none, nor the V switch)
    pjit: f64,
    prev_d2: Option<f64>,
    /// the bursts' phase change two lines apart, averaged (as a unit vector)
    avg_d2: (f64, f64),
    /// the previous line's segments (burst-referenced), and adjacent lines' products, averaged
    prev_seg: Option<[(f64, f64); NSEG]>,
    prev_seg2: Option<[(f64, f64); NSEG]>,
    segq: [(f64, f64); NSEG],
    /// lines two apart (the same V switch), conjugated, averaged: chroma's is positive
    segc: [(f64, f64); NSEG],
    /// the carrier's frequency as the picture last measured it (debug output only)
    fref: f64,
    fref_new: u32,
    /// lines to go until the line timing is steady again
    unsteady: u32,
    cph: f64,
    cph_pos: f64,
    pll_on: bool,
    burst_miss: u32,
    rzr: Vec<f32>,
    rzi: Vec<f32>,
    zb: [[f32; 64]; 2],
    yfb: Vec<f32>,
    phi: f64,
    s: f64,
    vote: f64,
    amp: f64,
    colour: bool,
    /// The previous picture line is there for the delay line (its job, and its C samples).
    prev_valid: bool,
    last_row: Option<LineJob>,
    last_row_c: Vec<u8>,
    prev_line_no: u64,

    // composite: fields handed out (the 3-D comb's history) and where its continuity broke
    fseq: u64,
    h_epoch: u64,
    // frames (decided in the serial stage)
    frame_flags: u32,
    frame_start: u64,
    last_end: f64,
    last_index: i64,
    emitted: bool,
    // frames (assembled from the rendered chunks, in order)
    frame: Vec<u8>,
    last_frame: Option<Arc<Vec<u8>>>,
    out: VecDeque<Frame>,
    spare_frames: Vec<Vec<u8>>,

    // gain feedback
    st_lines: u64,
    st_tip_n: u64,
    st_tip_clip: u64,
    st_act_n: u64,
    st_hist: [u32; 256],
    /// Each locked second's peak above the sync tip, in sync amplitudes (independent of the gain).
    peaks: VecDeque<f32>,
    peak_now: i32,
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
        let vlen = g.field_len;
        let mut pipe = Pipeline::new(cfg.threads, cfg.standard.is_525());
        let std = cfg.standard;
        let chunk = pipe.chunk();
        let (width, height) = Self::size_of(&cfg, &g);
        let mut rows_used = [0u64; ROW_WORDS];
        if cfg.full_frame {
            for f in 0..2 {
                for l in 0..g.field_len[f] {
                    let r = g.full_row(f, l);
                    rows_used[r / 64] |= 1 << (r % 64);
                }
            }
        } else {
            for r in 0..height {
                rows_used[r / 64] |= 1 << (r % 64);
            }
        }
        let mut frame = vec![0u8; width * 2 * height];
        for px in frame.chunks_exact_mut(2) {
            px[0] = 16;
            px[1] = 128;
        }
        let phase = cfg.y_phase.unwrap_or(1);
        let f = g.fsc;
        let line = g.line;
        Decoder {
            std,
            std_next: None,
            det_sys: SysDetect::default(),
            phase,
            phase_known: cfg.y_phase.is_some() || cfg.input == Input::Composite,
            cfg,
            g,
            pipe,
            chunk,
            carry: None,
            pairs_in: 0,
            det: Vec::new(),
            y: Vec::new(),
            c: Vec::new(),
            base: 0,
            tip: 0.0,
            blank: 0.0,
            black: 0.0,
            sync_avg: 0.0,
            sync_n: 0,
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
            vpend: None,
            vpulse: Vec::new(),
            line_hit: false,
            line_starts: [(0, 0.0); 16],
            line_no: 0,
            broad_start_line: 0,
            vtrust: false,
            vcand: None,
            vnear: (0, 0),
            vlen,
            vlast: None,
            vlen_seen: [(0, 0); 2],
            prev_vsync: false,
            slip: 0.0,
            line_adj: 0,
            fld_lines: 0,
            fld_hits: 0,
            fld_vsync: false,
            rows_new: [0; ROW_WORDS],
            rows_used,
            vdebug: std::env::var_os("YCDEC_VDEBUG").is_some(),
            f,
            prev_beta: None,
            prev_beta2: None,
            pjit: 0.0,
            prev_d2: None,
            avg_d2: (0.0, 0.0),
            prev_seg: None,
            prev_seg2: None,
            segq: [(0.0, 0.0); NSEG],
            segc: [(0.0, 0.0); NSEG],
            fref: f,
            fref_new: 0,
            unsteady: 0,
            cph: 0.0,
            cph_pos: 0.0,
            pll_on: false,
            burst_miss: 0,
            rzr: Vec::new(),
            rzi: Vec::new(),
            zb: [[0.0; 64]; 2],
            yfb: Vec::new(),
            phi: 0.0,
            s: 1.0,
            vote: 0.0,
            amp: 0.0,
            colour: false,
            prev_valid: false,
            last_row: None,
            last_row_c: Vec::new(),
            prev_line_no: 0,
            fseq: 0,
            h_epoch: 0,
            frame_flags: 0,
            frame_start: 0,
            last_end: 0.0,
            last_index: -1,
            emitted: false,
            frame,
            last_frame: None,
            spare_frames: Vec::new(),
            out: VecDeque::new(),
            st_lines: 0,
            st_tip_n: 0,
            st_tip_clip: 0,
            st_act_n: 0,
            st_hist: [0; 256],
            peaks: VecDeque::new(),
            peak_now: 0,
            gain_hold: 0,
            gain_step: 0,
            tip_clip: 0.0,
            white_clip: 0.0,
            stats: Status::default(),
            debug: std::env::var_os("YCDEC_DEBUG").is_some(),
        }
    }

    /// Rendering threads in use (1: all on the caller's thread).
    pub fn threads(&self) -> usize {
        self.pipe.threads()
    }

    pub fn config(&self) -> &Config {
        &self.cfg
    }

    /// Picture options can change while running; the input, the Y phase, the lines (625 / 525) and
    /// `full_frame` cannot. Without `auto_colour` the colour system goes to `standard`'s.
    pub fn set_config(&mut self, cfg: Config) {
        let (std, input, yp, th, full) = (
            self.cfg.standard,
            self.cfg.input,
            self.cfg.y_phase,
            self.cfg.threads,
            self.cfg.full_frame,
        );
        self.cfg = cfg;
        if !(std.is_525() && self.cfg.standard.is_525()) {
            self.cfg.standard = std;
        }
        self.std_next = None;
        if !self.cfg.auto_colour && self.std != self.cfg.standard {
            self.std_next = Some(self.cfg.standard);
        }
        self.cfg.input = input;
        self.cfg.y_phase = yp;
        self.cfg.threads = th;
        self.cfg.full_frame = full;
    }

    pub fn frame_size(&self) -> (usize, usize) {
        Self::size_of(&self.cfg, &self.g)
    }

    fn size_of(cfg: &Config, g: &Geometry) -> (usize, usize) {
        if cfg.full_frame {
            (FULL_WIDTH, g.full_height())
        } else {
            (WIDTH, g.act_lines * 2)
        }
    }

    /// Where the 720 x 576 / 480 picture starts in the frame: column, row.
    pub fn picture_at(&self) -> (usize, usize) {
        if self.cfg.full_frame {
            (FULL_X, self.g.full_y())
        } else {
            (0, 0)
        }
    }

    /// The front-end gain was changed (by the decoder's request or by hand): the level
    /// statistics start over.
    pub fn gain_changed(&mut self) {
        self.gain_hold = 100;
        self.sync_n = 0;
        self.reset_gain_stats();
    }

    pub fn status(&mut self) -> Status {
        let mut s = self.stats.clone();
        s.y_phase = if self.phase_known {
            self.phase as i32
        } else {
            -1
        };
        s.standard = Some(self.std);
        s.h_locked = self.hlock;
        s.v_locked = self.vlock;
        s.colour = self.colour;
        s.pairs_in = self.pairs_in;
        s.sync_tip = self.tip;
        s.blanking = self.blank;
        s.burst = self.amp as f32;
        s.jitter_rms = if self.jit_n > 0 {
            (self.jit_acc / self.jit_n as f64).sqrt() as f32
        } else {
            0.0
        };
        s.line_period = self.period as f32;
        s.tip_clip = self.tip_clip;
        s.white_clip = self.white_clip;
        s.gain_step_db10 = self.gain_step;
        s.peak_now = self.peak_now;
        s.peak_recent = match self.peaks.iter().copied().reduce(f32::max) {
            Some(r) => (self.tip + r * self.sync_avg).round().clamp(0.0, 255.0) as i32,
            None => 0,
        };
        self.gain_step = 0;
        self.jit_acc = 0.0;
        self.jit_n = 0;
        s
    }

    pub fn next_frame(&mut self) -> Option<Frame> {
        self.out.pop_front()
    }

    /// A frame from `next_frame` that is done with: its buffer is used again (optional).
    pub fn recycle(&mut self, f: Frame) {
        if let Ok(buf) = Arc::try_unwrap(f.yuyv) {
            if self.spare_frames.len() < 4 {
                self.spare_frames.push(buf);
            }
        }
    }

    pub fn frames_ready(&self) -> usize {
        self.out.len()
    }

    /// Feed raw stream bytes (S-Video: Y/C pairs; composite: one byte a sample, as the araw
    /// image's decimated composite records and its .u8 files carry it).
    pub fn push(&mut self, mut data: &[u8]) {
        if self.cfg.input == Input::Composite {
            self.y.extend_from_slice(data);
            self.c.extend_from_slice(data);
            self.pairs_in += data.len() as u64;
            self.run();
            self.collect(false);
            return;
        }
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
        self.collect(false);
    }

    /// Wait for the lines given to the rendering threads and take the frames they finish (frames
    /// come out a few chunks later than the input that completes them otherwise).
    pub fn flush(&mut self) {
        self.dispatch();
        self.collect(true);
    }

    /// Wait for the oldest chunk the renderers have (in stream order) and take it and any others
    /// done; false when none is in flight.
    pub fn wait_one(&mut self) -> bool {
        match self.pipe.next(true) {
            Some(c) => {
                self.take_chunk(c);
                self.collect(false);
                true
            }
            None => false,
        }
    }

    /// Hand the chunk being filled to the renderers.
    fn dispatch(&mut self) {
        if self.chunk.ops.is_empty() {
            // composite context lines with no picture line after them
            self.chunk.clear();
            return;
        }
        // the last picture line, for the delay line of the next chunk's first
        if let Some(j) = self.chunk.jobs.last() {
            self.last_row_c.clear();
            self.last_row_c
                .extend_from_slice(&self.chunk.data[j.c_at as usize..(j.c_at + j.c_len) as usize]);
            self.last_row = Some(j.clone());
        }
        if self.chunk.composite {
            self.chunk.field_seq = self.fseq;
            self.chunk.epoch = self.h_epoch;
            self.fseq += 1;
        }
        let next = self.pipe.chunk();
        let c = std::mem::replace(&mut self.chunk, next);
        self.pipe.submit(c);
    }

    /// Rendered chunks, in order, into the frame; finished frames into the queue.
    fn collect(&mut self, wait: bool) {
        while let Some(c) = self.pipe.next(wait) {
            self.take_chunk(c);
        }
    }

    /// One rendered chunk (the next in order) into the frame; finished frames into the queue.
    fn take_chunk(&mut self, c: Chunk) {
        let row_bytes = WIDTH * 2;
        let (width, height) = self.frame_size();
        let (px, py) = self.picture_at();
        let stride = width * 2;
        for op in &c.ops {
            match op {
                Op::Row(i) => {
                    let i = *i as usize;
                    let at = (c.jobs[i].frow as usize + py) * stride + px * 2;
                    self.frame[at..at + row_bytes]
                        .copy_from_slice(&c.out[i * row_bytes..(i + 1) * row_bytes]);
                }
                Op::Plain(i) => {
                    let i = *i as usize;
                    let (at, n) = (c.plain[i].row as usize * stride, c.plain[i].n as usize * 2);
                    let from = i * FULL_WIDTH * 2;
                    self.frame[at..at + n].copy_from_slice(&c.plain_out[from..from + n]);
                }
                Op::Emit(e) => {
                    if let Some(last) = &self.last_frame {
                        for k in 0..e.repeats {
                            self.out.push_back(Frame {
                                yuyv: last.clone(),
                                width,
                                height,
                                pair_pos: e.pair_pos,
                                index: e.repeat_from + k as u64,
                                flags: FRAME_REPEATED | e.flags,
                                stale: [0; ROW_WORDS],
                            });
                        }
                    }
                    let mut buf = self.spare_frames.pop().unwrap_or_default();
                    buf.clear();
                    buf.extend_from_slice(&self.frame);
                    let f = Arc::new(buf);
                    self.last_frame = Some(f.clone());
                    self.out.push_back(Frame {
                        yuyv: f,
                        width,
                        height,
                        pair_pos: e.pair_pos,
                        index: e.index,
                        flags: e.flags,
                        stale: e.stale,
                    });
                }
            }
        }
        self.pipe.recycle(c);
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
        self.y.extend(d.chunks_exact(2).map(|p| p[py]));
        self.c.extend(d.chunks_exact(2).map(|p| p[pc]));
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
            let sm: Vec<f32> = (0..n)
                .map(|k| (0..9).map(|i| prof[(k + n + i - 4) % n]).sum::<f32>() / (9.0 * 64.0))
                .collect();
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
        self.y[i] as f32
    }

    #[inline]
    fn cat(&self, pos: i64) -> f32 {
        let i = (pos - self.base as i64).clamp(0, self.c.len() as i64 - 1) as usize;
        self.c[i] as f32
    }

    #[inline]
    fn yf(&self, pos: i64) -> f32 {
        (self.yat(pos - 1) + 2.0 * self.yat(pos) + self.yat(pos + 1)) * 0.25
    }

    /// `yf(p)` for p in lo..hi into `out` (the same arithmetic, over a slice where it can).
    fn fill_yf(&self, lo: i64, hi: i64, out: &mut Vec<f32>) {
        out.clear();
        let a = lo - 1 - self.base as i64;
        let b = hi + 1 - self.base as i64;
        if a >= 0 && b <= self.y.len() as i64 && lo < hi {
            let y = &self.y[a as usize..b as usize];
            out.extend(
                y.windows(3)
                    .map(|w| (w[0] as f32 + 2.0 * w[1] as f32 + w[2] as f32) * 0.25),
            );
        } else {
            out.extend((lo..hi).map(|p| self.yf(p)));
        }
    }

    fn mean_y(&self, a: f64, b: f64) -> f32 {
        let (a, b) = (a as i64, b as i64);
        let mut s = 0f32;
        let (ia, ib) = (a - self.base as i64, b - self.base as i64);
        if ia >= 0 && ib <= self.y.len() as i64 && ia <= ib {
            // integer sums: exact, so the same as adding the codes one by one as floats (< 2^24)
            s = self.y[ia as usize..ib as usize]
                .iter()
                .map(|&v| v as u32)
                .sum::<u32>() as f32;
        } else {
            for i in a..b {
                s += self.yat(i);
            }
        }
        s / (b - a).max(1) as f32
    }

    /// Samples in [a, b) above `level`.
    fn count_above(&self, a: f64, b: f64, level: f32) -> usize {
        let (a, b) = (a as i64, b as i64);
        (a..b).filter(|&i| self.yat(i) > level).count()
    }

    fn slice(&self) -> f32 {
        (self.tip + self.blank) * 0.5
    }

    /// The falling 0H crossing closest to `pred` within `w`, followed by a pulse.
    fn find_edge(&mut self, pred: f64, w: f64) -> Option<f64> {
        if !self.levels_ok {
            return None;
        }
        let sl = self.slice();
        let lo = (pred - w).floor() as i64;
        let hi = (pred + w).ceil() as i64;
        let mut best: Option<f64> = None;
        let mut f = std::mem::take(&mut self.yfb);
        self.fill_yf(lo, hi + 1, &mut f);
        for (k, i) in (lo..hi).enumerate() {
            let (a, b) = (f[k], f[k + 1]);
            // an hsync's shape: low for most of its 4.7 us, the back porch after it at blanking
            // (the burst averages to it), the front porch before it (noise, snow and a tape's
            // dropouts are full of falling edges: the nearest one is always close to a prediction)
            if a >= sl
                && b < sl
                && self.mean_y((i + 6) as f64, (i + 40) as f64) < sl
                && self.mean_y((i + 72) as f64, (i + 100) as f64) > sl
                && self.mean_y((i - 18) as f64, (i - 3) as f64) > sl
            {
                let t = i as f64 + ((a - sl) / (a - b)) as f64;
                // a jump only to a whole hsync: an equalizing pulse (2.35 us) sits at the half
                // lines too, and taking one puts the line grid half a line off
                if (t - pred).abs() > 30.0 && self.mean_y((i + 36) as f64, (i + 52) as f64) >= sl {
                    continue;
                }
                if best.map_or(true, |bt| (t - pred).abs() < (bt - pred).abs()) {
                    best = Some(t);
                }
            }
        }
        self.yfb = f;
        best
    }

    /// Search [from, to) for an hsync-shaped pulse (3-6.5 µs low), setting the levels from it.
    fn acquire(&mut self, from: f64, to: f64) -> Option<f64> {
        let (a, b) = (from as i64, to as i64);
        // yf over everything the search reads: a - 12 .. b + 120
        let mut f = std::mem::take(&mut self.yfb);
        let f0 = a - 12;
        self.fill_yf(f0, b + 121, &mut f);
        let yf = |p: i64| f[(p - f0) as usize];
        let mut lo = f32::MAX;
        for i in a..b {
            lo = lo.min(yf(i));
        }
        let thr = lo + 10.0;
        let mut i = a;
        let mut found = None;
        'scan: while i < b {
            if yf(i) < thr && yf(i - 1) >= thr {
                let mut run = 0;
                while run < 120 && yf(i + run) < thr {
                    run += 1;
                }
                if (40..=90).contains(&run) {
                    let tip = self.mean_y((i + 8) as f64, (i + run - 8) as f64);
                    let blank = self.mean_y((i + run + 15) as f64, (i + run + 50) as f64);
                    if blank - tip > 15.0 {
                        let sl = (tip + blank) * 0.5;
                        for j in (i - 12)..(i + 2) {
                            let (p, q) = (yf(j), yf(j + 1));
                            if p >= sl && q < sl {
                                found = Some((tip, blank, j as f64 + ((p - sl) / (p - q)) as f64));
                                break 'scan;
                            }
                        }
                    }
                }
                i += run.max(1);
            } else {
                i += 1;
            }
        }
        self.yfb = f;
        let (tip, blank, t) = found?;
        self.tip = tip;
        self.blank = blank;
        self.black = blank;
        self.levels_ok = true;
        Some(t)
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
            // acquisition confirms a pulse by the next line's: a line more of input
            let ahead = if self.miss_run >= ACQ_MISSES {
                2.5
            } else {
                1.25
            };
            if self.cur + self.period * ahead + margin + 16.0 > end {
                break;
            }
            self.step();
        }
        // drop what no line needs any more
        // (the vertical sync's pulses are read back up to a dozen lines: `vsync_pulses`)
        let keep_from = (self.cur - 64.0 - 16.0 * self.g.line).max(self.base as f64) as u64;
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
        // jumps by up to a few hundred samples there), but clear of the half-line pulses at 432;
        // after two lines without one wider still (a dropout over a head switch that moved the
        // lines by 250-340: measured on a VHS copy; 200 lost the lines until the vertical
        // interval, where a half-line pulse was taken for the line start and the field's parity
        // came out wrong)
        let w = if self.hlock && self.miss_run == 0 {
            10.0
        } else if self.miss_run >= 2 && (10..40).contains(&self.fline) {
            // (after the vertical interval the grid can be half a line off: noise behind a VCR's
            // sync block puts it on the half-line pulses that follow, and with 380 the hsyncs
            // after them were out of reach until acquisition, 30 lines on: the top of the picture
            // torn. The whole line is searched; `find_edge` jumps only to a whole hsync)
            450.0
        } else if self.miss_run >= 2 {
            380.0
        } else {
            200.0
        };
        let narrow = w < 100.0;
        let mut nxt = pred;
        let mut start_next = None;
        let mut measured = false;
        let mut hit = false;
        if self.miss_run < ACQ_MISSES {
            let found = self.find_edge(pred, w).or_else(|| {
                if narrow {
                    self.find_edge(pred, 200.0)
                } else {
                    None
                }
            });
            if let Some(t) = found {
                let d = t - pred;
                measured = true;
                if d.abs() > 30.0 {
                    // a jump: this line keeps its predicted length, the next starts at the edge
                    start_next = Some(t);
                } else {
                    hit = true;
                    nxt = t;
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
        } else {
            // Acquisition: an hsync-shaped pulse anywhere in the next line, taken only when the line
            // after it has one too (noise, snow, a tape's dropouts make single pulses). It gives the
            // phase only: this line keeps its length and the next starts at the pulse's line boundary
            // nearest the prediction, so lines keep following time (fields and frames stay on it).
            let levels = (self.tip, self.blank, self.black, self.levels_ok);
            let p = self.g.line;
            let got = self
                .acquire(self.cur + self.period * 0.25, self.cur + self.period * 1.25)
                .filter(|&t| self.find_edge(t + p, 12.0).is_some());
            match got {
                Some(t) => {
                    let mut d = t - pred;
                    if d < -p / 2.0 {
                        d += p;
                    } else if d >= p / 2.0 {
                        d -= p;
                    }
                    measured = true;
                    self.period = p;
                    start_next = Some(pred + d);
                }
                None => (self.tip, self.blank, self.black, self.levels_ok) = levels,
            }
        }
        if measured {
            self.stats.lines_measured += 1;
        } else {
            self.stats.lines_coasted += 1;
        }
        // Lock: lines whose sync comes where the flywheel says (a jump, a pulse found far off, is
        // not one: in noise there is always some edge within reach). Thirty lines without one: the
        // sync is lost, acquisition.
        if hit {
            self.miss_run = 0;
            self.hit_run += 1;
            if self.hit_run >= 8 {
                self.hlock = true;
            }
        } else {
            self.hit_run = 0;
            self.miss_run += 1;
            if self.miss_run >= ACQ_MISSES {
                self.hlock = false;
                self.period = self.g.line;
            }
        }
        if measured && start_next.is_some() && self.miss_run >= ACQ_MISSES {
            // the acquired pulse: tracking from the next line on
            self.miss_run = ACQ_MISSES - 1;
        }
        self.fld_hits += hit as u32;
        self.line_hit = hit;
        if self.debug {
            if !measured {
                eprintln!("miss f{} l{}", self.field, self.fline + 1);
            } else if start_next.is_some() {
                eprintln!(
                    "jump f{} l{} {:+.1}",
                    self.field,
                    self.fline + 1,
                    start_next.unwrap() - pred
                );
            }
        }
        // the period relaxes towards nominal while coasting
        if !measured {
            self.period += 0.05 * (self.g.line - self.period);
        }
        let cur = self.cur;
        self.process_line(cur, nxt, measured);
        self.cur = start_next.unwrap_or(nxt);
        self.follow_time(self.cur - cur);
        if start_next.is_some() {
            self.stats.jumps += 1;
        }
        self.stats.lines += 1;
    }

    /// The line count follows the time through a disturbance. The samples are line-locked, so a line
    /// takes `g.line` of them on average whatever the sync looks like; but in noise (a tape's
    /// tracking noise over the vertical interval) the line flywheel follows edges that are none, up
    /// to `w` away each, and after a few of them it is back on the line grid a line or two early
    /// or late. Without readable vertical syncs that stayed, and added up. So the lines' lengths
    /// (`len`) are added up, and once lines follow again whole lines gained or lost are put right.
    /// All lines count, also those with a steady sync: after a head switch the chip's PLL takes the
    /// skew back over many lines, each a few samples long or short.
    fn follow_time(&mut self, len: f64) {
        if !self.vtrust {
            self.slip = 0.0;
            return;
        }
        self.slip += len / self.g.line - 1.0;
        if self.hit_run < 4 || self.slip.abs() < 0.75 {
            return;
        }
        let k = self.slip.round();
        let to = self.fline + k as i32;
        if to < 0 || to >= self.vlen[self.field] {
            return; // (at a field's edge: a few lines on)
        }
        if self.vdebug {
            eprintln!(
                "{:11.6} s {:+} line(s) by the time (field {} line {})",
                self.cur / 13.5e6,
                k,
                self.field,
                self.fline
            );
        }
        self.slip -= k;
        self.line_adj += k as i64;
        self.fline = to;
        self.prev_valid = false;
    }

    fn process_line(&mut self, cur: f64, nxt: f64, measured: bool) {
        self.line_no += 1;
        self.line_starts[(self.line_no % 16) as usize] = (self.line_no, cur);
        let g_line = self.g.line;
        let sl = self.slice();

        // levels, from ordinary hsync lines (the pulse is still low at 40, over at 75)
        let normal =
            measured && self.yat((cur + 40.0) as i64) < sl && self.yat((cur + 75.0) as i64) > sl;
        if normal {
            let tip = self.mean_y(cur + 12.0, cur + 50.0);
            let blank = self.mean_y(
                cur + self.g.blank_win.0 as f64,
                cur + self.g.blank_win.1 as f64,
            );
            if blank - tip > 12.0 {
                self.tip += 0.02 * (tip - self.tip);
                self.blank += 0.02 * (blank - self.blank);
                // The clamp follows the DC within a few lines (the slow average lagged ~50 lines
                // behind the tilt after each vertical interval: a brightness offset between the
                // two fields, flicker). A step limited to a twentieth of the sync keeps a
                // dropout's or a head switch's porch from pulling it away.
                let porch = self.mean_y(
                    cur + self.g.porch.0 as f64,
                    cur + self.g.porch.1 as f64,
                );
                let lim = 0.05 * (self.blank - self.tip);
                self.black += 0.1 * (porch - self.black).clamp(-lim, lim);
                // the gain: an average that starts quickly (1/n) and settles to ~4000 lines
                // (a quarter of a second, 13 fields)
                self.sync_n = self.sync_n.saturating_add(1);
                let a = (1.0 / self.sync_n as f32).max(1.0 / 4000.0);
                self.sync_avg += a * ((blank - tip) - self.sync_avg);
            }
            self.level_stats(cur);
        }

        // a vertical sync seen a few lines back: its field and where its line 0 is
        if let Some((at, wf, wline)) = self.vpend {
            // (a VCR's unserrated vertical sync block is over 6 lines, its pulses after it end
            // past 8 lines: read once they are in)
            if cur >= at + 9.0 * g_line {
                self.vpend = None;
                // (unreadable: the half-line guess, which a time base jump puts half a line off,
                // only while acquiring; locked, the field coasts)
                let got = match self.vsync_pulses(at) {
                    Some((f, line0)) => {
                        self.learn_field_len(f, line0);
                        // the line (by count: the time base can jump between) starting nearest it
                        let (mut best, mut bd) = (None, f64::MAX);
                        for &(n, c) in self.line_starts.iter() {
                            if n != 0 && (c - line0).abs() < bd {
                                bd = (c - line0).abs();
                                best = Some(n);
                            }
                        }
                        best.filter(|_| bd < g_line / 3.0)
                            .map(|n| (f, (self.line_no - n) as i32))
                    }
                    None if !self.vtrust => Some((wf, (self.line_no - wline) as i32)),
                    None => None,
                };
                if let Some((field, fl)) = got {
                    // (this line is counted below)
                    self.vsync(field, fl - 1);
                }
            }
        }
        // vertical: the field counter coasts at 312 / 313 lines (or the source's own field lengths,
        // `learn_field_len`), the parity alternating; broad
        // pulses (low over a half line but its last 4.7 us, the serration) confirm or move it
        self.fline += 1;
        self.fld_lines += 1;
        if self.fline >= self.vlen[self.field] {
            self.vmiss += 1;
            if self.vmiss > 2 {
                self.vlock = false;
            }
            let f = self.field ^ 1;
            self.set_field(f, 0);
        }
        let half = (nxt - cur) / 2.0;
        let sc = (nxt - cur) / g_line;
        // (the windows allow the pulses +-60 samples off the line grid: on a VHS copy the
        // vertical interval's pulses are off the lines' timing by that much, the time base jumping
        // in it as at the head switch)
        // (or no serration at all: some VCRs' playback replaces the vertical sync's pulses by one
        // block at sync level, over 6 lines; the SAA7113 locks to it)
        let broad = |h: usize| {
            let a = cur + h as f64 * half;
            self.mean_y(a + 100.0 * sc, a + 300.0 * sc) < sl
                && (self.count_above(a + 300.0 * sc, a + 500.0 * sc, sl) >= 16
                    || self.mean_y(a + 300.0 * sc, a + 400.0 * sc) < sl)
        };
        let broad = [broad(0), broad(1)];
        for (h, &b) in broad.iter().enumerate() {
            if b {
                if self.broad_run == 0 {
                    self.broad_start_line = self.line_no;
                    self.broad_start_half = h;
                }
                self.broad_run += 1;
                if self.broad_run == 3 && self.vpend.is_none() {
                    // first field: broad from the start of its line 0 (PAL line 1); second: from
                    // the middle of its line 0 (PAL line 313). Decided a few lines on, from the
                    // pulses around them (`vsync_pulses`).
                    let at = cur - (self.line_no - self.broad_start_line) as f64 * g_line
                        + self.broad_start_half as f64 * g_line / 2.0;
                    self.vpend = Some((at, self.broad_start_half, self.broad_start_line));
                }
            } else {
                self.broad_run = 0;
            }
        }
        if !self.hlock {
            self.frame_flags |= FRAME_NO_HLOCK;
        }

        // the line's picture and burst
        let a0 = self.g.act_start[self.field];
        let row = self.fline - a0;
        let active = row >= 0 && (row as usize) < self.g.act_lines;
        if self.cfg.full_frame {
            self.full_line(cur, nxt, active);
        } else if active {
            let r = 2 * row as usize + self.field;
            self.rows_new[r / 64] |= 1 << (r % 64);
        }
        let has_burst = self.fline >= 7 && self.fline <= self.vlen[self.field] - 2;
        if active || has_burst {
            self.decode_line(
                cur,
                nxt,
                if active { Some(row as usize) } else { None },
                has_burst,
            );
        } else {
            self.prev_beta = None;
            self.prev_beta2 = None;
            self.prev_valid = false;
            // the V switch goes on line by line through the lines not decoded
            self.s = -self.s;
        }
    }

    /// Full frame: this line's part outside the picture, the horizontal blanking before it (the
    /// picture starts at the same place of the line, so they join) or, in the vertical interval,
    /// the whole line.
    fn full_line(&mut self, cur: f64, nxt: f64, active: bool) {
        // (`process_line` keeps fline in the field; a vertical sync can set it anywhere)
        if self.fline < 0 || self.fline >= self.g.field_len[self.field] {
            return;
        }
        let row = self.g.full_row(self.field, self.fline);
        self.rows_new[row / 64] |= 1 << (row % 64);
        let step = (nxt - cur) / self.g.line;
        let n = if active { FULL_X } else { FULL_WIDTH };
        let x0 = self.g.act_x0 + self.cfg.h_offset as f64 - FULL_X as f64;
        let start = cur + x0 * step;
        let from = start.floor() as i64 - TAPS as i64;
        let to = (start + (n - 1) as f64 * step).floor() as i64 + TAPS as i64 + 1;
        let (_, _, ky, yoff) = self.scales();
        let ch = &mut self.chunk;
        let at = ch.data.len() as u32;
        Self::copy_raw(&self.y, self.base, from, (to - from) as usize, &mut ch.data);
        ch.ops.push(Op::Plain(ch.plain.len() as u32));
        ch.plain.push(PlainJob {
            row: row as u32,
            n: n as u32,
            at,
            len: (to - from) as u32,
            pos0: from as f64,
            start,
            step,
            ky,
            yoff,
            blank: self.black,
        });
    }

    /// The vertical sync's pulses around `at` (about where the first broad pulse starts), read
    /// from the samples: the field from the equalizing pulses' timing against the hsyncs next to
    /// them, before and after the broad pulses (first field: the last hsync half a line before
    /// the first equalizing pulse, and the first hsync half a line after the last; second field:
    /// a whole line), so it does not depend on the line grid, which a VHS copy's time base jumps
    /// in and around the vertical interval can put half a line off. Returns the field and the
    /// position of its line 0 (first field: the first broad pulse; second: half a line before).
    /// (The idea of classifying the pulses by width and reading the field from their pattern is
    /// ld-decode's / vhs-decode's; this is a re-implementation for a streaming decoder.)
    fn vsync_pulses(&mut self, at: f64) -> Option<(usize, f64)> {
        let p = self.g.line;
        let (a, b) = ((at - 4.0 * p) as i64, (at + 10.0 * p) as i64);
        let sl = self.slice();
        let mut f = std::mem::take(&mut self.yfb);
        self.fill_yf(a, b, &mut f);
        let mut pulses = std::mem::take(&mut self.vpulse);
        pulses.clear();
        let mut start = None;
        for (k, &v) in f.iter().enumerate() {
            match (v < sl, start) {
                (true, None) => start = Some(k),
                (false, Some(s0)) => {
                    let w = (k - s0) as i64;
                    if w >= 15 {
                        pulses.push((a + s0 as i64, w));
                    }
                    start = None;
                }
                _ => {}
            }
        }
        self.yfb = f;
        // kinds: 0 equalizing, 1 hsync, 2 broad, 3 other, 4 a whole unserrated vertical sync
        let (lmin, lmax) = ((2.0 * p) as i64, (9.0 * p) as i64);
        let kind = |w: i64| -> u8 {
            match w {
                18..=44 => 0,
                45..=90 => 1,
                280..=420 => 2,
                _ if w >= lmin && w <= lmax => 4,
                _ => 3,
            }
        };
        let near = |d: i64, x: f64| (d as f64 - x).abs() < 110.0;
        let half = p / 2.0;
        // the first broad pulse followed by two more half a line apart
        let n = pulses.len();
        let first = (0..n.saturating_sub(2)).find(|&i| {
            kind(pulses[i].1) == 2
                && kind(pulses[i + 1].1) == 2
                && kind(pulses[i + 2].1) == 2
                && near(pulses[i + 1].0 - pulses[i].0, half)
                && near(pulses[i + 2].0 - pulses[i + 1].0, half)
        });
        // else one block, 2-9 lines at sync level without serrations (a VHS tape's: no equalizing
        // pulses before it, two after; measured on a 510-USB's composite; vhs-decode needs
        // --fallback_vsync for the same tape's RF)
        let block = if first.is_none() {
            (0..n).find(|&i| kind(pulses[i].1) == 4)
        } else {
            None
        };
        let first = first.or(block);
        let res = first.and_then(|i0| {
            let mut last = i0;
            while last + 1 < n && kind(pulses[last + 1].1) == 2 {
                last += 1;
            }
            let vote = |d: i64| {
                if near(d, half) {
                    Some(0usize)
                } else if near(d, p) {
                    Some(1usize)
                } else {
                    None
                }
            };
            // before: equalizing pulses back to an hsync
            let mut j = i0;
            while j > 0 && kind(pulses[j - 1].1) == 0 {
                j -= 1;
            }
            let pre = if j < i0 && j > 0 && kind(pulses[j - 1].1) == 1 {
                vote(pulses[j].0 - pulses[j - 1].0)
            } else {
                None
            };
            // after: equalizing pulses on to an hsync
            let mut k = last;
            while k + 1 < n && kind(pulses[k + 1].1) == 0 {
                k += 1;
            }
            let post = if k > last && k + 1 < n && kind(pulses[k + 1].1) == 1 {
                vote(pulses[k + 1].0 - pulses[k].0)
            } else {
                None
            };
            // (NTSC: the equalizing pulses after the broad ones end half a line later than PAL's
            // against the hsync after them: that vote is the other way round)
            let post = if self.g.post_flip {
                post.map(|v| v ^ 1)
            } else {
                post
            };
            let b0 = pulses[i0].0 as f64;
            if block.is_some() {
                // (vhs-decode's fallback vsync, the same idea: line 0 is the last line start before
                // the block, on the grid of the hsync after its pulses, or of the last one before
                // it; where the SAA7113 puts it too. The field from the pulses after it; without
                // them from where on its line the block starts, as the broad pulses would: that
                // tape's starts a third of a line in, the other field's half a line later)
                // (an hsync after it counts with another a line on: noise after the block has pulses
                // of any width. Without an hsync on either side, while acquiring:
                // the line grid's)
                let hsync_after = k > last
                    && k + 1 < n
                    && kind(pulses[k + 1].1) == 1
                    && pulses[k + 2..n]
                        .iter()
                        .any(|q| kind(q.1) == 1 && ((q.0 - pulses[k + 1].0) as f64 - p).abs() < 20.0);
                let h = if hsync_after {
                    pulses[k + 1].0 as f64
                } else if let Some(hb) = (0..i0).rev().find(|&j| kind(pulses[j].1) == 1) {
                    pulses[hb].0 as f64
                } else if self.vtrust {
                    // (the grid may have coasted here: the field coasts instead)
                    return None;
                } else {
                    self.line_starts
                        .iter()
                        .filter(|l| l.0 != 0 && l.1 < b0)
                        .map(|l| l.1)
                        .max_by(f64::total_cmp)?
                };
                // (a block that starts with its line is a few samples early or late)
                let line0 = h + ((b0 - h) / p + 0.06).floor() * p;
                let mid = b0 - line0 >= half;
                let mid = self.g.broad_mid.iter().position(|&m| m == mid)?;
                // (a still picture's block is put in by the VCR, and what follows it is noise and
                // the tape's own vertical interval, which can read as either field: where the
                // three do not agree, the majority, else the field that is due)
                let field = match (pre, post) {
                    (Some(x), Some(y)) if x == y => x,
                    (Some(_), Some(_)) => mid,
                    (Some(x), None) | (None, Some(x)) if x == mid || !self.vtrust => x,
                    (Some(_), None) | (None, Some(_)) => {
                        // (this is some lines after the block)
                        self.field ^ usize::from(self.fline > self.vlen[self.field] / 2)
                    }
                    (None, None) => mid,
                };
                return Some((field, line0));
            }
            let field = match (pre, post) {
                (Some(x), Some(y)) if x == y => x,
                (Some(x), None) | (None, Some(x)) => x,
                _ => return None,
            };
            let line0 = if self.g.broad_mid[field] {
                b0 - half
            } else {
                b0
            };
            Some((field, line0))
        });
        self.vpulse = pulses;
        if self.vdebug && res.is_none() {
            eprintln!(
                "{:11.6} s vertical sync pulses not readable: the half-line guess {:?}",
                self.cur / 13.5e6,
                self.vpulse
                    .iter()
                    .map(|&(p, w)| (p - at as i64, w))
                    .collect::<Vec<_>>()
            );
        }
        res
    }

    /// The field just ended (or cut short): was it a picture? Its lines' sync must mostly have come
    /// where the flywheel said, and the field timing must be one a vertical sync gave (not a guess
    /// carried over a loss of sync, which shows a rolled picture).
    fn end_field(&mut self) {
        let n = self.fld_lines;
        // (what a time base that really moved leaves is forgotten over some seconds)
        self.slip *= 0.99;
        if n < 20 {
            // a field start moved by a line or two: what it had counts with the next
            return;
        }
        // (a field cut short by a vertical sync that moved the timing: judged by what it had)
        let synced = self.fld_hits as f64 >= UNLOCK_HITS * n as f64;
        if !synced {
            // sync lost over a field: the field timing must be found again
            self.vtrust = false;
            self.vlen = self.g.field_len;
            self.vlast = None;
            self.vlen_seen = [(0, 0); 2];
        }
        let unlocked = !synced || !self.vtrust;
        if unlocked {
            // (the 3-D comb's history starts again)
            self.h_epoch += 1;
            self.frame_flags |= FRAME_UNLOCKED;
            self.stats.fields_unlocked += 1;
        }
        if !self.fld_vsync {
            self.frame_flags |= FRAME_NO_VLOCK;
            self.stats.fields_coasted += 1;
        }
        if self.vdebug {
            eprintln!(
                "{:11.6} s field {} lines {:3} hits {:3} vsync {} {}{}",
                self.cur / 13.5e6,
                self.field,
                n,
                self.fld_hits,
                if self.fld_vsync { "seen" } else { "coast" },
                if unlocked { "UNLOCKED" } else { "ok" },
                if self.vtrust {
                    ""
                } else {
                    " (timing not found yet)"
                }
            );
        }
        self.fld_lines = 0;
        self.fld_hits = 0;
        self.prev_vsync = self.fld_vsync;
        self.fld_vsync = false;
    }

    fn set_field(&mut self, field: usize, fline: i32) {
        self.end_field();
        // field 0 is the one on the even (top) rows
        let first = usize::from(self.cfg.bff);
        let entering_first = field == first && (self.field != first || self.fline > 2);
        if self.cfg.input == Input::Composite && !(entering_first && self.line_no > 1) {
            // a composite chunk is one field
            self.dispatch();
        }
        if entering_first && self.line_no > 1 {
            self.emit_frame();
        }
        self.field = field;
        self.fline = fline;
        self.prev_valid = false;
        if let Some(std) = self.std_next.take() {
            self.set_system(std);
        }
    }

    /// Another colour system on the same lines, from this field on.
    fn set_system(&mut self, std: Standard) {
        if self.debug || self.vdebug {
            eprintln!("{:11.6} s colour system {:?} -> {:?}", self.cur / 13.5e6, self.std, std);
        }
        self.g = geometry(std);
        self.vlen = self.g.field_len;
        self.vlast = None;
        self.vlen_seen = [(0, 0); 2];
        self.std = std;
        self.h_epoch += 1;
        self.f = self.g.fsc;
        self.amp = self.det_sys.amp[usize::from(std.free_carrier())];
        self.burst_miss = 0;
        self.det_sys.swing = 0.0;
        self.pll_on = false;
        self.vote = 0.0;
        self.prev_beta = None;
        self.prev_beta2 = None;
        self.prev_d2 = None;
        self.pjit = 0.0;
        self.avg_d2 = (0.0, 0.0);
        self.prev_seg = None;
        self.prev_seg2 = None;
    }

    /// Which carrier a line's burst has: its amplitude at 3.58 and 4.43 MHz. The window is 30
    /// samples, 8 and 10 cycles, so each one's amplitude at the other is small.
    fn detect_carrier(&mut self, cur: f64, step: f64, delay: f64) {
        const N: usize = 30;
        let k0 = (cur + self.g.burst.0 as f64 * step + delay).round() as i64;
        let mut x = [0f64; N];
        for (i, v) in x.iter_mut().enumerate() {
            *v = self.cat(k0 + i as i64) as f64;
        }
        let mean = x.iter().sum::<f64>() / N as f64;
        let amp = |f: f64| {
            let (sj, sr) = (2.0 * PI * f).sin_cos();
            let (mut c, mut s, mut r, mut i) = (1.0, 0.0, 0.0, 0.0);
            for v in x {
                r += (v - mean) * c;
                i += (v - mean) * s;
                (c, s) = (c * sr - s * sj, c * sj + s * sr);
            }
            2.0 / N as f64 * f64::hypot(r, i)
        };
        let a = [amp(NTSC_FSC), amp(FSC_443)];
        if a[0].max(a[1]) < 3.0 {
            return; // (no burst: black and white, a dropout)
        }
        let d = &mut self.det_sys;
        for (avg, a) in d.amp.iter_mut().zip(a) {
            *avg += 0.05 * (a - *avg);
        }
        let vote = if a[1] > 2.0 * a[0] {
            1.0
        } else if a[0] > 2.0 * a[1] {
            -1.0
        } else {
            0.0
        };
        d.carrier += 0.02 * (vote - d.carrier);
        let free = self.std.free_carrier();
        self.std_next = match self.std_next {
            _ if !free && d.carrier > 0.8 => Some(Standard::Ntsc443),
            _ if free && d.carrier < -0.8 => Some(Standard::Ntsc),
            // (what `detect_swing` asked for)
            n => n,
        };
    }

    /// NTSC 4.43 or PAL-60: PAL's burst swings by +-45 degrees about -U from line to line, NTSC's
    /// does not. The second difference of its phase (a frequency error has none) is 180 degrees
    /// with a swing, 0 without.
    fn detect_swing(&mut self, beta: f64) {
        if let (Some(b1), Some(b2)) = (self.prev_beta, self.prev_beta2) {
            let v = if wrap(beta - 2.0 * b1 + b2).abs() > PI / 2.0 {
                1.0
            } else {
                -1.0
            };
            let d = &mut self.det_sys;
            d.swing += 0.02 * (v - d.swing);
            if self.std == Standard::Ntsc443 && d.swing > 0.8 {
                self.std_next = Some(Standard::Pal60);
            } else if self.std == Standard::Pal60 && d.swing < -0.8 {
                self.std_next = Some(Standard::Ntsc443);
            }
        }
    }

    /// The source's own field lengths. A VCR's still picture (also one recorded onto another tape)
    /// does not have 312 / 313 lines a field: the tape stands, so the heads read the track at
    /// another speed (measured: 314 and 314, field after field). Counted at the standard's the
    /// picture slides by the difference every field until a sync is believed, and jumps back. So
    /// where the syncs give both fields the same lengths several times in a row, the counter takes
    /// those, and the same way the standard's again. Measured in time, not in counted lines: noise
    /// around the vertical sync makes the line flywheel count one too many or too few.
    fn learn_field_len(&mut self, field: usize, start: f64) {
        const SAME: u32 = 3;
        const MAX_OFF: i32 = 8;
        if let Some((f, s)) = self.vlast {
            let len = ((start - s) / self.g.line).round() as i32;
            if f ^ 1 == field && (len - self.g.field_len[f]).abs() <= MAX_OFF {
                let (seen, n) = self.vlen_seen[f];
                self.vlen_seen[f] = (len, if seen == len { n + 1 } else { 1 });
            } else {
                self.vlen_seen = [(0, 0); 2];
            }
        }
        self.vlast = Some((field, start));
        let [a, b] = self.vlen_seen;
        if a.1 >= SAME && b.1 >= SAME && self.vlen != [a.0, b.0] {
            self.vlen = [a.0, b.0];
            if self.vdebug {
                eprintln!("{:11.6} s field lengths {:?}", self.cur / 13.5e6, self.vlen);
            }
        }
    }

    /// A vertical sync: the broad pulses say this line is `fline` of field `field`.
    ///
    /// A flywheel, as for the lines: the field counter keeps 312 / 313 lines with the parity
    /// alternating, a sync where it predicts confirms it; one somewhere else (a tape's dropout over
    /// the vertical interval, noise, a head switch's skew) is not believed until the next field's
    /// sync agrees with it (then the source's timing did change: an edit, the start of another
    /// recording). A sync one line off with the other parity is the tape's interlace changing
    /// (a VCR's pause, an assemble edit): taken at once. After a loss of sync (no field timing to
    /// keep), the first clean one is taken.
    fn vsync(&mut self, field: usize, fline: i32) {
        if self.field == field && self.fline == fline {
            self.fld_vsync = true;
            self.vlock = true;
            self.vtrust = true;
            self.vmiss = 0;
            self.vbad = 0;
            self.vcand = None;
            self.vnear = (0, 0);
            return;
        }
        // the line (counted from the stream start) where this sync's field starts, and where the
        // counter has the current field start
        let now = self.line_no as i64 + self.line_adj;
        let start = now - fline as i64;
        let cur_start = now - self.fline as i64;
        let off = start - cur_start;
        // one line off with the other parity: the interlace changed (believed at once only while the
        // syncs are readable); up to two lines off with the same: a tape's timing, once the next
        // field's sync agrees or three in a row say so, however many fields without a readable one
        // are between them (noise moves a sync by a line or two)
        self.vnear = if field != self.field || off.abs() > 2 {
            (0, 0)
        } else if self.vnear.0 == off {
            (off, self.vnear.1 + 1)
        } else {
            (off, 1)
        };
        let near = if field != self.field {
            off.abs() <= 1 && (self.prev_vsync || !self.vtrust)
        } else {
            off.abs() <= 2 && (self.vnear.1 >= 3 || !self.vtrust)
        };
        let confirmed = match self.vcand {
            Some((f, s)) => {
                let agrees = |len: i32| (start - (s + len as i64)).abs() <= 1;
                f ^ 1 == field && (agrees(self.vlen[f]) || agrees(self.g.field_len[f]))
            }
            None => false,
        };
        // (while acquiring only with the lines locked: snow is full of broad-pulse look-alikes)
        if near || confirmed || (!self.vtrust && self.hlock) {
            if self.vdebug {
                eprintln!(
                    "{:11.6} s vsync field {} line {} taken (was field {} line {}{})",
                    self.cur / 13.5e6,
                    field,
                    fline,
                    self.field,
                    self.fline,
                    if confirmed {
                        ", confirmed"
                    } else if near {
                        ", near"
                    } else {
                        ", acquiring"
                    }
                );
            }
            self.vbad = 0;
            self.vmiss = 0;
            self.vlock = true;
            // (taken while acquiring, it is trusted once the next field's sync agrees: in noise
            // there are syncs anywhere)
            self.vtrust = confirmed || (near && self.vtrust);
            self.vcand = None;
            self.vnear = (0, 0);
            self.slip = 0.0;
            self.stats.vsync_moves += 1;
            self.h_epoch += 1;
            self.set_field(field, fline);
            self.fld_vsync = true;
        } else {
            if self.vdebug {
                eprintln!(
                    "{:11.6} s vsync field {} line {} not believed (field {} line {})",
                    self.cur / 13.5e6,
                    field,
                    fline,
                    self.field,
                    self.fline
                );
            }
            self.stats.vsync_rejected += 1;
            self.vbad += 1;
            self.vcand = Some((field, start));
        }
    }

    fn emit_frame(&mut self) {
        let pos = self.cur;
        let flen = self.g.line * (self.g.field_len[0] + self.g.field_len[1]) as f64;
        let start = self.frame_start;
        self.frame_start = pos.max(0.0) as u64;
        let mut flags = self.frame_flags;
        if !self.colour {
            flags |= FRAME_NO_COLOUR;
        }
        self.frame_flags = 0;
        if self.emitted && pos - (start as f64) < flen / 2.0 {
            self.stats.frames_dropped += 1;
            return;
        }
        // whole frames missing since the last one
        let repeats = if self.emitted {
            (((pos - self.last_end) / flen).round() as i64 - 1).clamp(0, 50) as u32
        } else {
            0
        };
        self.last_end = pos;
        let idx = self.last_index + 1 + repeats as i64;
        self.stats.frames_repeated += repeats as u64;
        self.stats.frames_out += repeats as u64 + 1;
        let height = self.frame_size().1;
        let mut stale = [0u64; ROW_WORDS];
        let mut nstale = 0;
        for r in 0..height {
            if self.rows_used[r / 64] & !self.rows_new[r / 64] & (1 << (r % 64)) != 0 {
                stale[r / 64] |= 1 << (r % 64);
                nstale += 1;
            }
        }
        self.rows_new = [0; ROW_WORDS];
        if nstale > 0 {
            flags |= FRAME_PARTIAL;
            self.stats.frames_partial += 1;
        }
        if flags & FRAME_UNLOCKED != 0 {
            self.stats.frames_unlocked += 1;
        }
        self.chunk.ops.push(Op::Emit(Emit {
            repeats,
            repeat_from: (self.last_index + 1) as u64,
            index: idx as u64,
            pair_pos: start,
            flags,
            stale,
        }));
        self.dispatch();
        self.emitted = true;
        self.last_index = idx;
    }

    fn level_stats(&mut self, cur: f64) {
        let b = self.base as i64;
        let ix = |p: f64| ((p as i64) - b).clamp(0, self.y.len() as i64 - 1) as usize;
        let (t0, t1) = (ix(cur + 12.0), ix(cur + 50.0));
        let (a0, a1) = (
            ix(cur + self.g.act_x0),
            ix(cur + self.g.act_x0 + WIDTH as f64),
        );
        let tips = &self.y[t0..t1];
        self.st_tip_n += tips.len() as u64;
        self.st_tip_clip += tips.iter().map(|&v| (v <= 1) as u32).sum::<u32>() as u64;
        let act = &self.y[a0..a1];
        self.st_act_n += act.len() as u64;
        for &v in act {
            self.st_hist[v as usize] += 1;
        }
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
            let n = self.st_act_n.max(1) as f32;
            let clipped: u64 = self.st_hist[254..].iter().map(|&c| c as u64).sum();
            self.white_clip = clipped as f32 / n;
            // the peak: the level only 1 in 10000 samples exceed (not single spikes)
            let mut above = 0u64;
            let peak = (1..256)
                .rev()
                .find(|&v| {
                    above += self.st_hist[v] as u64;
                    above > self.st_act_n / 10_000
                })
                .unwrap_or(0);
            self.peak_now = peak as i32;
            let clips = self.tip_clip > 0.005 || self.white_clip > 1e-4;
            let span = self.sync_avg;
            let measured = self.hlock && self.vlock && span > 4.0;
            if measured {
                // a clipped second counts as reaching the ceiling: no raise back into clipping
                let top = if clips { 255.0 } else { peak as f32 };
                if self.peaks.len() == PEAK_SECS {
                    self.peaks.pop_front();
                }
                self.peaks.push_back((top - self.tip).max(0.0) / span);
            }
            let step = if clips {
                -5
            } else if measured && self.peaks.len() >= PEAK_SECS_MIN {
                let regular = if self.cfg.input == Input::Composite {
                    PEAK_PER_SYNC_COMPOSITE
                } else {
                    PEAK_PER_SYNC
                };
                let most = self.peaks.iter().copied().fold(regular, f32::max);
                let expected = self.tip + most * span;
                if expected < GAIN_LOW {
                    // the gain is linear in amplitude, around the clamped sync tip
                    let db10 = 200.0 * ((GAIN_AIM - self.tip) / (expected - self.tip)).log10();
                    (db10.round() as i32).clamp(1, GAIN_UP_MAX)
                } else {
                    0
                }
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
        self.st_hist = [0; 256];
    }

    /// This line's chroma in segments, against the oscillator and turned back by the burst's
    /// phase `beta`.
    fn segments(
        &self,
        cur: f64,
        step: f64,
        delay: f64,
        dc: f32,
        w: f64,
        beta: f64,
    ) -> [(f64, f64); NSEG] {
        let mut out = [(0f64, 0f64); NSEG];
        let (sb, cb) = beta.sin_cos();
        for (q, o) in out.iter_mut().enumerate() {
            let k0 = (cur + (SEG0 + q * SEGW) as f64 * step + delay) as i64;
            let k1 = (cur + (SEG0 + (q + 1) * SEGW) as f64 * step + delay) as i64;
            let (co, si, _, _) = lane_rotators(self.cph + w * (k0 as f64 - self.cph_pos), w);
            let (mut co, mut si) = ([co[0], co[1], co[2], co[3]], [si[0], si[1], si[2], si[3]]);
            let (sj, sr) = (4.0 * w).sin_cos();
            let (mut nr, mut ni) = ([0f64; 4], [0f64; 4]);
            let mut k = k0;
            while k < k1 {
                for l in 0..4.min((k1 - k) as usize) {
                    let v = (self.cat(k + l as i64) - dc) as f64;
                    nr[l] += v * co[l];
                    ni[l] -= v * si[l];
                    (co[l], si[l]) = (co[l] * sr - si[l] * sj, co[l] * sj + si[l] * sr);
                }
                k += 4;
            }
            let (r, i) = (
                (nr[0] + nr[1]) + (nr[2] + nr[3]),
                (ni[0] + ni[1]) + (ni[2] + ni[3]),
            );
            *o = (r * cb + i * sb, i * cb - r * sb);
        }
        out
    }

    /// The oscillator's frequency error from the picture, radians a line, or None (too little
    /// colour). Two adjacent lines' burst-referenced chroma multiplied (not conjugated) is
    /// (U^2 + V^2) whatever the V switch, turned by twice the phase the oscillator has drifted
    /// since the burst: its turn from one segment to the next is the frequency error. Unlike
    /// the burst-to-burst advance it has no fH/2 alias, and unlike the burst's own slope or
    /// spectrum it is not bent by a tape's chroma filters (5 kHz off on a VHS copy).
    fn seg_freq(&self, step: f64, line: f64) -> Option<f64> {
        // Chroma, two lines apart, has the same phase against the bursts; luma at the carrier's
        // frequency, against bursts that moved half a turn, the opposite (a multiburst, a zone
        // plate) or none (moving pictures): only segments whose average is mostly chroma count.
        let chroma = |q: usize| {
            let (r, i) = self.segc[q];
            r > 0.0 && r > 0.8 * (r * r + i * i).sqrt()
        };
        let (mut r, mut i, mut e) = (0f64, 0f64, 0f64);
        for q in 0..NSEG - 1 {
            if !(chroma(q) && chroma(q + 1)) {
                continue;
            }
            let (a, b) = (self.segq[q], self.segq[q + 1]);
            r += b.0 * a.0 + b.1 * a.1;
            i += b.1 * a.0 - b.0 * a.1;
            e += (a.0 * a.0 + a.1 * a.1).sqrt() * (b.0 * b.0 + b.1 * b.1).sqrt();
        }
        // the colour against the burst's: a quarter of the burst's amplitude at least, and the
        // segments' turns agreeing
        let unit = (SEGW as f64 * self.amp / 2.0).powi(2);
        if e < 0.0625 * unit * 3.0 || (r * r + i * i).sqrt() < 0.9 * e {
            return None;
        }
        Some(i.atan2(r) / (2.0 * SEGW as f64 * step) * line)
    }

    /// The next line's burst phase against the oscillator (as `beta` is this line's), or None.
    fn next_burst(&self, nxt: f64, step: f64, delay: f64, dc: f32, w: f64) -> Option<f64> {
        let (b0, b1) = self.g.burst;
        let nb0 = (nxt + b0 as f64 * step + delay) as i64;
        let nb1 = (nxt + b1 as f64 * step + delay) as i64;
        let (mut nr, mut ni) = ([0f64; 4], [0f64; 4]);
        let (co, si, _, _) = lane_rotators(self.cph + w * (nb0 as f64 - self.cph_pos), w);
        let (mut co, mut si) = ([co[0], co[1], co[2], co[3]], [si[0], si[1], si[2], si[3]]);
        let (sj, sr) = (4.0 * w).sin_cos();
        let mut k = nb0;
        while k < nb1 {
            for l in 0..4.min((nb1 - k) as usize) {
                let v = (self.cat(k + l as i64) - dc) as f64;
                nr[l] += v * co[l];
                ni[l] -= v * si[l];
                (co[l], si[l]) = (co[l] * sr - si[l] * sj, co[l] * sj + si[l] * sr);
            }
            k += 4;
        }
        let (nr, ni) = (
            (nr[0] + nr[1]) + (nr[2] + nr[3]),
            (ni[0] + ni[1]) + (ni[2] + ni[3]),
        );
        let cnt = (nb1 - nb0).max(1) as f64;
        let (nr, ni) = (2.0 * nr / cnt, 2.0 * ni / cnt);
        if (nr * nr + ni * ni).sqrt() > 2.0 {
            Some(ni.atan2(nr))
        } else {
            None
        }
    }

    /// The line's scale factors: (ku, kv, ky, yoff), from the sync amplitude (luma) and the burst
    /// (chroma, ACC).
    fn scales(&self) -> (f32, f32, f32, f32) {
        let g = &self.g;
        let sync = if self.sync_n > 0 {
            self.sync_avg
        } else {
            self.blank - self.tip
        }
        .max(8.0);
        let ampn = if self.amp > 1.0 { self.amp } else { 16.0 };
        let mv = g.burst_mv / ampn; // ADC codes -> mV of chroma
        let sat = self.cfg.saturation as f64;
        // (black at the setup: the luma's span is white - setup)
        let span = 1.0 - (g.setup / g.white) as f32;
        let ky = 219.0 / (sync * g.white_frac.0 / g.white_frac.1) / span * self.cfg.contrast;
        (
            (sat * mv / 0.493 * 112.0 / (0.886 * g.chroma_mv)) as f32,
            (sat * mv / 0.877 * 112.0 / (0.701 * g.chroma_mv)) as f32,
            ky,
            16.0 + self.cfg.brightness - ky * sync * g.setup as f32,
        )
    }

    /// A composite line (picture or context) into the field chunk.
    #[allow(clippy::too_many_arguments)]
    fn composite_job(
        &mut self,
        cur: f64,
        step: f64,
        x0: f64,
        k0: i64,
        n: usize,
        row: Option<usize>,
        ch: ChromaRef,
    ) {
        let (ku, kv, ky, yoff) = self.scales();
        let pal = self.std.vswitch();
        let height = self.g.act_lines * 2;
        let job = LineJob {
            frow: row.map_or(u32::MAX, |r| (2 * r + self.field).min(height - 1) as u32),
            c_at: 0,
            c_len: n as u32,
            k0: k0 as f64,
            y_start: cur + x0 * step,
            step,
            x0,
            s: if pal { self.s } else { 1.0 },
            pal,
            colour: self.colour || self.cfg.force_colour,
            ku,
            kv,
            ky,
            yoff,
            blank: self.black,
            cstart: ch.cstart,
            th0: ch.th0,
            w: ch.w,
            phi: self.phi,
            ramp: ch.ramp,
            bc: ch.bc,
            dc: ch.dc,
            ..LineJob::default()
        };
        let ch = &mut self.chunk;
        if !ch.composite {
            ch.composite = true;
            ch.sep = self.cfg.sep;
            ch.free = self.std.free_carrier();
            // (a carrier not locked to the lines: as the FLL has it)
            ch.fsc = if ch.free { self.f } else { self.g.fsc };
            ch.delay_line = self.cfg.delay_line && pal;
            ch.parity = self.field as u8;
            ch.pal = pal;
            ch.line = self.g.line;
            ch.burst = self.g.burst;
        }
        let mut job = job;
        job.c_at = ch.data.len() as u32;
        Self::copy_raw(&self.c, self.base, k0, n, &mut ch.data);
        if row.is_some() {
            ch.ops.push(Op::Row(ch.jobs.len() as u32));
        }
        ch.jobs.push(job);
        if ch.jobs.len() >= 400 {
            // (a field in two chunks: not one the 3-D comb can line up)
            self.h_epoch += 1;
            self.dispatch();
        }
    }

    /// Copy raw samples [from, from + len) into `dst`, clamped at the ends of what is kept (as
    /// `yat` / `cat` read them).
    fn copy_raw(src: &[u8], base: u64, from: i64, len: usize, dst: &mut Vec<u8>) {
        let a = from - base as i64;
        if a >= 0 && a as usize + len <= src.len() {
            dst.extend_from_slice(&src[a as usize..a as usize + len]);
        } else {
            let last = src.len() as i64 - 1;
            dst.extend((0..len as i64).map(|i| src[(a + i).clamp(0, last) as usize]));
        }
    }

    /// The serial part of a line: the burst (phase, V switch, frequency, ACC) and the next line's
    /// burst for the ramp. A picture line becomes a job for the renderers.
    fn decode_line(&mut self, cur: f64, nxt: f64, row: Option<usize>, has_burst: bool) {
        let step = (nxt - cur) / self.g.line;
        let x0 = self.g.act_x0 + self.cfg.h_offset as f64;

        // chroma: demodulated in raw sample time against a continuous local carrier (a slow PLL on
        // the burst), then the baseband U/V resampled with the line's TBC map. The colour carrier of
        // a VCR is crystal-stable and the line-locked sample clock follows the tape only slowly, so
        // in raw time the burst is steady; in the TBC'd grid every line's timing error (a tenth of a
        // sample is 12 degrees of carrier) would become hue noise.
        let composite = self.cfg.input == Input::Composite;
        let delay = if composite {
            0.0
        } else {
            self.cfg.chroma_delay as f64
        };
        let cstart = cur + C0 as f64 * step + delay;
        let cend = cur + C1 as f64 * step + delay;
        let (k0, k1) = if composite {
            // the composite grid (composite.rs): PAD samples before active sample 0 .. TAIL after
            let ys = cur + x0 * step;
            (
                (ys - PAD as f64 * step).floor() as i64 - TAPS as i64,
                (ys + (WIDTH + TAIL) as f64 * step).ceil() as i64 + TAPS as i64,
            )
        } else {
            (
                cstart.floor() as i64 - TAPS as i64,
                cend.ceil() as i64 + TAPS as i64,
            )
        };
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
        let n = (k1 - k0) as usize;
        let (b0, b1) = self.g.burst;
        // the burst's grid samples need the demodulated C up to here (the renderers do the line)
        // (whole blocks of 8 grid samples for the resampler; the extra ones are not used)
        let nb = (b1 - b0 + 7) & !7;
        let first = cstart + (b0 - C0) as f64 * step - k0 as f64;
        let last = cstart + (b0 - C0 + nb - 1) as f64 * step - k0 as f64;
        let need = ((last.floor() as i64 + TAPS as i64).max(0) as usize).min(n);
        let d0 = ((first.floor() as i64) - (TAPS / 2) as i64 + 1).clamp(0, need as i64) as usize;
        {
            // four oscillators a step of 4 samples apart (independent chains)
            let (cr, ci, _, _) = lane_rotators(-(th0 + w * d0 as f64), -w);
            let (mut cr, mut ci) = ([cr[0], cr[1], cr[2], cr[3]], [ci[0], ci[1], ci[2], ci[3]]);
            let (s4, c4) = (4.0 * w).sin_cos();
            let (sr, si) = (c4, -s4);
            self.rzr.resize(need, 0.0);
            self.rzi.resize(need, 0.0);
            let a = k0 - self.base as i64;
            let direct = a >= 0 && (a as usize + need) <= self.c.len();
            let mut i = d0;
            while i < need {
                for l in 0..4.min(need - i) {
                    let raw = if direct {
                        self.c[a as usize + i + l] as f32
                    } else {
                        self.cat(k0 + (i + l) as i64)
                    };
                    let v = (raw - dc) as f64;
                    self.rzr[i + l] = (v * cr[l]) as f32;
                    self.rzi[i + l] = (v * ci[l]) as f32;
                    (cr[l], ci[l]) = (cr[l] * sr - ci[l] * si, cr[l] * si + ci[l] * sr);
                }
                i += 4;
            }
        }
        // the oscillator's phase moves on to the next line's start
        self.cph = wrap(self.cph + w * (nxt - self.cph_pos));
        self.cph_pos = nxt;

        let (mut br, mut bi) = (0f64, 0f64);
        {
            let [zr, zi] = &mut self.zb;
            self.pipe.kernels().sinc.run(
                [&self.rzr, &self.rzi],
                k0 as f64,
                cstart,
                step,
                b0 - C0,
                [&mut zr[..nb], &mut zi[..nb]],
            );
            for j in 0..b1 - b0 {
                br += self.zb[0][j] as f64;
                bi += self.zb[1][j] as f64;
            }
        }
        br *= 2.0 / (b1 - b0) as f64;
        bi *= 2.0 / (b1 - b0) as f64;
        let amp = (br * br + bi * bi).sqrt();
        let beta = bi.atan2(br);
        let consecutive = self.prev_line_no + 1 == self.line_no;
        self.prev_line_no = self.line_no;
        if self.cfg.auto_colour && has_burst && self.std.is_525() && self.line_hit {
            self.detect_carrier(cur, step, delay);
        }
        let pal = self.std.vswitch();
        // (a burst far below the usual amplitude is a dropout's noise, not a burst)
        let valid = has_burst && amp > 2.0 && amp > 0.4 * self.amp;
        // A line whose length is off by more than a few samples (a VCR's head switch, the skew
        // after it: up to 14 on a VHS copy) and the lines next to it: the sample clock is being
        // pulled, the carrier's phase from line to line means nothing for the V switch or the
        // frequency (it took both the wrong way for 20 lines after every head switch).
        // A line whose sync was not where expected (a dropout, a jump) is no steadier.
        if (nxt - cur - self.g.line).abs() > 3.0 || !self.line_hit {
            self.unsteady = 3;
        } else {
            self.unsteady = self.unsteady.saturating_sub(1);
        }
        let steady = self.unsteady == 0;
        if self.cfg.auto_colour && self.std.free_carrier() && valid && consecutive && steady {
            self.detect_swing(beta);
        }
        // PAL V switch: alternates line by line; the burst swing (+-45 deg, so -90 / +90 from one
        // line to the next against a continuous carrier) votes on its phase
        self.s = -self.s;
        // The burst of the next line (it is in already): for the V switch and the ramp below.
        let bnext = if valid {
            self.next_burst(nxt, step, delay, dc, w)
        } else {
            None
        };
        if valid && consecutive && steady {
            if let (Some(pb), Some(bn)) = (self.prev_beta, bnext) {
                // The swing against the mean of the lines before and after (whose swing is the
                // other way): the carrier's own advance over a line (a frequency error, up to
                // ~40 degrees on a tape, more while the oscillator is still off) cancels, so the
                // vote does not depend on the frequency being right.
                let d = wrap(beta - (pb + wrap(bn - pb) / 2.0));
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
            let meas_phi = if pal {
                beta - PI / 2.0 + PI / 4.0 * self.s
            } else {
                beta - PI / 2.0
            };
            meas_this = Some(meas_phi);
            if !self.pll_on {
                self.phi = meas_phi;
                self.pll_on = true;
            } else {
                // A tape's carrier phase wanders by tens of degrees over a few lines even in raw
                // time (measured on VHS): the phase follows each burst almost fully (a little
                // smoothing against noise), the frequency slowly, so the drift stays small.
                let e = wrap(meas_phi - self.phi);
                // how much the burst phase jumps from line to line (a tape whose sample clock
                // follows the tape's time base: tens of degrees): then every line takes its own
                // burst fully, else a little smoothing against noise
                let d2 = match self.prev_beta2 {
                    Some(pb2) if consecutive => Some(wrap(beta - pb2)),
                    _ => None,
                };
                if let (Some(d), Some(p), true) = (d2, self.prev_d2, steady) {
                    let j = wrap(d - p);
                    self.pjit += 0.02 * (j * j - self.pjit);
                }
                self.prev_d2 = d2;
                if let (Some(d), true) = (d2, steady) {
                    let (sn, cs) = d.sin_cos();
                    self.avg_d2 = (
                        self.avg_d2.0 + 0.05 * (cs - self.avg_d2.0),
                        self.avg_d2.1 + 0.05 * (sn - self.avg_d2.1),
                    );
                }
                let jittery = self.pjit.sqrt() > 0.3;
                self.phi = wrap(self.phi + if jittery { e } else { 0.8 * e });
                // Frequency: from the burst-to-burst phase change two lines apart (the same V
                // switch, so it needs none), an FLL: a tape's carrier, in the line-locked sample
                // clock, is off by its line rate's error (crystal chroma: a VHS copy whose lines
                // ran 0.22 % slow put it 10 kHz high) and swings with the VCR's own colour loop
                // (0.4 % within 40 ms after a dropout on that copy, the line length steady), which
                // the slow phase term alone never follows (hue turning along the line). That
                // change is known modulo half a turn a line (fH/2, 7.8 kHz), and a burst alone
                // cannot tell (that frequency with the V switch the other way gives the same
                // bursts): the FLL takes the turn nearest its own frequency (the carrier moves by
                // a few degrees a line from one line to the next, a turn is 180), and the
                // picture's measure (`seg_freq`, which has no such alias) moves it to another
                // turn when 30 lines in a row say so.
                // (Before, the turn was the one nearest the picture's last measure, kept through
                // blanking and grey pictures: on the VHS copy the carrier drifted 80-90 degrees a
                // line away from that stale measure, the FLL slipped to the next turn and the V
                // switch vote with it: bands of wrong hue, frames 541-544 at 14 s. And a gain of
                // 0.01 on jittery bursts lagged the swing by ~70 degrees a line: the same slip.)
                // The picture's measure only for a source with a time base error (its bursts'
                // phase change jitters by more than 0.2 rad from line to line; a stable source:
                // ~0.03, a VHS tape: 0.25-1): a stable one's carrier is locked to its lines, as the
                // standard has it, and its picture's luma at the carrier's frequency, a zone
                // plate's, would pass for chroma. It must agree with the bursts' own average
                // change two lines apart, modulo that change's alias, and lie within 3 turns a
                // line of the FLL (1 % of the carrier; the measure itself is unambiguous to 3.4
                // cycles a line): after a recording's start the FLL can sit turns away.
                let agrees = |c: &f64| {
                    let (r, i) = self.avg_d2;
                    c.abs() < 6.0 * PI
                        && (r * r + i * i).sqrt() > 0.3
                        && wrap(2.0 * c - i.atan2(r)).abs() < 0.35
                };
                if let Some(c) = self
                    .seg_freq(step, nxt - cur)
                    .filter(|c| self.pjit.sqrt() > TBE_JIT && agrees(c))
                {
                    let cand = self.f + c / (2.0 * PI * self.g.line);
                    self.fref = cand;
                    if ((cand - self.f) * self.g.line).abs() < 0.25 {
                        self.fref_new = 0;
                    } else {
                        self.fref_new += 1;
                        if self.fref_new >= 30 {
                            // (straight there: the FLL would take a hundred lines, in hue
                            // turning along them)
                            self.f = cand;
                            self.fref_new = 0;
                        }
                    }
                }
                // (NTSC has no V switch: the burst from one line to the next, ambiguous only by
                // a whole turn a line, fH (15.7 kHz, 0.44 %): the FLL pulls in from +-0.22 %)
                let fe = if !pal {
                    match self.prev_beta {
                        Some(pb) if consecutive => wrap(beta - pb),
                        _ => 0.0,
                    }
                } else {
                    match self.prev_beta2 {
                        Some(pb2) if consecutive => {
                            let t = wrap(beta - pb2) / 2.0;
                            t - PI * (t / PI).round()
                        }
                        _ => 0.0,
                    }
                };
                if self.debug && std::env::var_os("YCDEC_CHROMA").is_some() {
                    eprintln!(
                        "   fll picture {:.6} fe {:+.1} e {:+.1}",
                        self.fref,
                        fe.to_degrees(),
                        e.to_degrees()
                    );
                }
                let (e, fe) = if steady { (e, fe) } else { (0.0, 0.0) };
                self.f = (self.f + (0.002 * e + 0.05 * fe) / (2.0 * PI * self.g.line))
                    .clamp(self.g.fsc * 0.99, self.g.fsc * 1.01);
            }
            self.amp += 0.05 * (amp - self.amp);
            self.burst_miss = 0;
        } else if has_burst {
            self.burst_miss += 1;
            if self.burst_miss > 25 {
                // (a weaker burst for good, another recording: the level follows it down)
                self.amp *= 0.95;
            }
            if self.burst_miss > 50 {
                self.pll_on = false;
            }
        }
        if self.debug
            && std::env::var_os("YCDEC_CHROMA").is_some()
            && self.fline >= 20
            && self.fline < 300
        {
            eprintln!("{:.5} s f{} l{} s{:+} amp{:.1} beta{:+.1} phi{:+.1} f{:.6} vote{:.2} jit{:.2} steady{} len{:.2}", self.cur / 13.5e6, self.field, self.fline, self.s, amp, beta.to_degrees(), self.phi.to_degrees(), self.f, self.vote, self.pjit.sqrt(), self.unsteady == 0, nxt - cur);
        }
        // (the picture's measure is for sources with a time base error only, see below: a
        // stable one does not spend the time on it)
        if valid && pal && steady && self.pjit.sqrt() > TBE_JIT * 0.8 {
            let seg = self.segments(cur, step, delay, dc, w, beta);
            if let (Some(p), Some(p2), true) = (self.prev_seg, self.prev_seg2, consecutive) {
                for q in 0..NSEG {
                    let (a, b) = (seg[q], p[q]);
                    let (r, i) = (a.0 * b.0 - a.1 * b.1, a.0 * b.1 + a.1 * b.0);
                    let m = &mut self.segq[q];
                    *m = (m.0 + 0.05 * (r - m.0), m.1 + 0.05 * (i - m.1));
                    let b = p2[q];
                    let (r, i) = (a.0 * b.0 + a.1 * b.1, a.1 * b.0 - a.0 * b.1);
                    let m = &mut self.segc[q];
                    *m = (m.0 + 0.05 * (r - m.0), m.1 + 0.05 * (i - m.1));
                }
            }
            self.prev_seg2 = if consecutive { self.prev_seg } else { None };
            self.prev_seg = Some(seg);
        } else {
            self.prev_seg = None;
            self.prev_seg2 = None;
        }
        self.prev_beta2 = if valid && consecutive {
            self.prev_beta
        } else {
            None
        };
        self.prev_beta = if valid { Some(beta) } else { None };

        // The carrier's frequency within this line: the next line's burst (its samples are in
        // already) against this one gives the phase change over the line, ramped in across it.
        // Without it a line whose frequency is off drifts in hue towards its end, which the delay
        // line turns into dark bands in saturated colour.
        let bc = (b0 + b1) as f64 / 2.0;
        let mut ramp = 0.0;
        if let (Some(m_this), Some(bn)) = (meas_this, bnext) {
            let m_next = if pal {
                bn - PI / 2.0 - PI / 4.0 * self.s
            } else {
                bn - PI / 2.0
            };
            let d = wrap(m_next - m_this);
            if d.abs() < PI / 2.0 {
                ramp = d / self.g.line;
            }
        }
        if self.amp > 4.0 {
            self.colour = true;
        } else if self.amp < 2.5 {
            self.colour = false;
        }

        if composite {
            self.composite_job(
                cur,
                step,
                x0,
                k0,
                n,
                row,
                ChromaRef {
                    cstart,
                    th0,
                    w,
                    ramp,
                    bc,
                    dc,
                },
            );
            return;
        }
        let row = match row {
            Some(r) => r,
            None => return,
        };

        // the picture line, for the renderers
        let (ku, kv, ky, yoff) = self.scales();
        let height = self.g.act_lines * 2;
        let y_start = cur + x0 * step;
        let ya = y_start.floor() as i64 - TAPS as i64;
        let yb = (y_start + (WIDTH - 1) as f64 * step).floor() as i64 + TAPS as i64 + 1;
        let mut job = LineJob {
            frow: (2 * row + self.field).min(height - 1) as u32,
            y_at: 0,
            y_len: (yb - ya) as u32,
            y_pos0: ya as f64,
            c_at: 0,
            c_len: n as u32,
            k0: k0 as f64,
            y_start,
            step,
            cstart,
            th0,
            w,
            dc,
            phi: self.phi,
            ramp,
            bc,
            x0,
            s: self.s,
            pal,
            colour: self.colour || self.cfg.force_colour,
            use_prev: pal && self.cfg.delay_line && self.prev_valid,
            ku,
            kv,
            ky,
            yoff,
            blank: self.black,
        };
        let ch = &mut self.chunk;
        if ch.jobs.is_empty() && job.use_prev {
            // the delay line needs the previous line's U/V: it comes along (chroma only)
            if let Some(prev) = &self.last_row {
                let mut ctx = prev.clone();
                ctx.c_at = ch.data.len() as u32;
                ctx.y_len = 0;
                ch.data.extend_from_slice(&self.last_row_c);
                ch.ctx = Some(ctx);
            } else {
                job.use_prev = false;
            }
        }
        job.y_at = ch.data.len() as u32;
        Self::copy_raw(&self.y, self.base, ya, job.y_len as usize, &mut ch.data);
        job.c_at = ch.data.len() as u32;
        Self::copy_raw(&self.c, self.base, k0, n, &mut ch.data);
        ch.ops.push(Op::Row(ch.jobs.len() as u32));
        ch.jobs.push(job);
        self.prev_valid = true;
        if ch.jobs.len() >= CHUNK_LINES {
            self.dispatch();
        }
    }
}
