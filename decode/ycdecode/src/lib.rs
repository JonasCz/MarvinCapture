//! marvindecode: the software video decoder for MarvinCapture's raw analog capture (the rawcap
//! FPGA design, SAA7113 in ADC bypass, line-locked). Rust, loaded by MarvinCapture at run time
//! through the C ABI below (`include/marvindecode.h`); one build per CPU level.

pub mod bench;
pub mod composite;
pub mod decoder;
mod lanes;
mod pipeline;
mod render;
mod resample;

use decoder::{Config, Decoder, Frame, Input, Standard};
use std::ffi::{c_char, c_int};
use std::panic::{catch_unwind, AssertUnwindSafe};

/// Bumped on any change of the C structs or functions.
pub const MCD_ABI_VERSION: u32 = 6;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct McdConfig {
    pub size: u32,
    pub standard: c_int, // 0 PAL, 1 NTSC, 2 NTSC 4.43, 3 PAL-60
    pub input: c_int,    // 0 composite, 1 S-Video
    pub y_phase: c_int,  // -1 find it, 0 / 1 the byte with Y
    pub chroma_delay: f32,
    pub h_offset: f32,
    pub saturation: f32,
    pub contrast: f32,
    pub brightness: f32,
    pub flags: u32, // MCD_NO_DELAY_LINE, MCD_FORCE_COLOUR
}

// 1 was MCD_NO_TBC (removed: every line is measured); the bit is ignored.
pub const MCD_NO_DELAY_LINE: u32 = 2;
pub const MCD_FORCE_COLOUR: u32 = 4;
/// Composite: the 1-D (band-pass) Y/C separation instead of the 2-D Transform PAL filter.
pub const MCD_SEP_1D: u32 = 8;
/// Composite: no 3-D (frame) comb on still pictures from a stable source (Transform PAL 2-D only).
pub const MCD_SEP_2D: u32 = 16;
pub const MCD_BFF: u32 = 32;
/// 525 lines: find the colour system (NTSC, NTSC 4.43, PAL-60) from the signal.
pub const MCD_AUTO_COLOUR: u32 = 64;
/// Whole frames, blanking and vertical interval included (`Config::full_frame`; at mcd_create only).
pub const MCD_FULL_FRAME: u32 = 128;

#[repr(C)]
pub struct McdFrame {
    pub size: u32,
    pub width: c_int,
    pub height: c_int,
    pub flags: u32,
    pub yuyv: *const u8, // width * 2 bytes a row; valid until the next mcd_ call on this decoder
    pub pair_pos: u64,
    pub index: u64,
    pub stale: *const u8, // height bytes, nonzero = row not renewed; valid as yuyv
}

#[repr(C)]
pub struct McdStatus {
    pub size: u32,
    pub y_phase: c_int,
    pub h_locked: c_int,
    pub v_locked: c_int,
    pub colour: c_int,
    pub gain_step_db10: c_int,
    pub peak_now: c_int,
    pub peak_recent: c_int,
    pub pairs_in: u64,
    pub lines: u64,
    pub lines_coasted: u64,
    pub frames_out: u64,
    pub frames_repeated: u64,
    pub frames_dropped: u64,
    pub fields_coasted: u64,
    pub fields_unlocked: u64,
    pub frames_unlocked: u64,
    pub frames_partial: u64,
    pub vsync_rejected: u64,
    pub sync_tip: f32,
    pub blanking: f32,
    pub burst: f32,
    pub jitter_rms: f32,
    pub line_period: f32,
    pub tip_clip: f32,
    pub white_clip: f32,
    pub standard: c_int, // as McdConfig's: the one decoded now
}

pub struct McdDecoder {
    dec: Decoder,
    held: Option<Frame>,
    /// the held frame's stale rows, one byte each
    stale: Vec<u8>,
}

fn to_config(c: &McdConfig) -> Config {
    Config {
        standard: match c.standard {
            1 => Standard::Ntsc,
            2 => Standard::Ntsc443,
            3 => Standard::Pal60,
            _ => Standard::Pal,
        },
        auto_colour: c.flags & MCD_AUTO_COLOUR != 0,
        input: if c.input == 0 {
            Input::Composite
        } else {
            Input::SVideo
        },
        y_phase: if c.y_phase == 0 || c.y_phase == 1 {
            Some(c.y_phase as usize)
        } else {
            None
        },
        chroma_delay: c.chroma_delay,
        h_offset: c.h_offset,
        saturation: c.saturation,
        contrast: c.contrast,
        brightness: c.brightness,
        delay_line: c.flags & MCD_NO_DELAY_LINE == 0,
        force_colour: c.flags & MCD_FORCE_COLOUR != 0,
        bff: c.flags & MCD_BFF != 0,
        full_frame: c.flags & MCD_FULL_FRAME != 0,
        threads: 0,
        sep: if c.flags & MCD_SEP_1D != 0 {
            decoder::Sep::OneD
        } else if c.flags & MCD_SEP_2D != 0 {
            decoder::Sep::Transform
        } else {
            decoder::Sep::Transform3d
        },
    }
}

fn guard<T>(fallback: T, f: impl FnOnce() -> T) -> T {
    catch_unwind(AssertUnwindSafe(f)).unwrap_or(fallback)
}

#[no_mangle]
pub extern "C" fn mcd_abi_version() -> u32 {
    MCD_ABI_VERSION
}

/// The CPU level this build was made for ("x86-64-v3", "x86-64-v2", "aarch64", ...).
#[no_mangle]
pub extern "C" fn mcd_cpu_level() -> *const c_char {
    let s: &'static [u8] = if cfg!(all(
        target_arch = "x86_64",
        target_feature = "avx2",
        target_feature = "fma"
    )) {
        b"x86-64-v3\0"
    } else if cfg!(all(target_arch = "x86_64", target_feature = "sse4.2")) {
        b"x86-64-v2\0"
    } else if cfg!(target_arch = "x86_64") {
        b"x86-64\0"
    } else if cfg!(target_arch = "aarch64") {
        b"aarch64\0"
    } else {
        b"other\0"
    };
    s.as_ptr() as *const c_char
}

/// Defaults into *cfg (cfg->size must be set).
#[no_mangle]
pub unsafe extern "C" fn mcd_config_defaults(cfg: *mut McdConfig) -> c_int {
    if cfg.is_null() || (*cfg).size as usize != std::mem::size_of::<McdConfig>() {
        return -1;
    }
    *cfg = McdConfig {
        size: std::mem::size_of::<McdConfig>() as u32,
        standard: 0,
        input: 1,
        y_phase: -1,
        chroma_delay: 0.0,
        h_offset: 0.0,
        saturation: 1.0,
        contrast: 1.0,
        brightness: 0.0,
        flags: 0,
    };
    0
}

#[no_mangle]
pub unsafe extern "C" fn mcd_create(cfg: *const McdConfig) -> *mut McdDecoder {
    if cfg.is_null() || (*cfg).size as usize != std::mem::size_of::<McdConfig>() {
        return std::ptr::null_mut();
    }
    let c = to_config(&*cfg);
    guard(std::ptr::null_mut(), || {
        Box::into_raw(Box::new(McdDecoder {
            dec: Decoder::new(c),
            held: None,
            stale: Vec::new(),
        }))
    })
}

#[no_mangle]
pub unsafe extern "C" fn mcd_destroy(d: *mut McdDecoder) {
    if !d.is_null() {
        drop(Box::from_raw(d));
    }
}

/// Picture options while running (the input, the Y phase, the lines and MCD_FULL_FRAME stay as created; the colour
/// system of 525 lines follows `standard` unless MCD_AUTO_COLOUR).
#[no_mangle]
pub unsafe extern "C" fn mcd_set_config(d: *mut McdDecoder, cfg: *const McdConfig) -> c_int {
    if d.is_null() || cfg.is_null() || (*cfg).size as usize != std::mem::size_of::<McdConfig>() {
        return -1;
    }
    let c = to_config(&*cfg);
    guard(-1, || {
        (*d).dec.set_config(c);
        0
    })
}

/// Raw stream bytes in capture order. Returns the number of frames ready, -1 on error. The lines
/// are rendered on worker threads, so a frame is ready a little after the input that completes
/// it; len 0 waits for the rendering of everything pushed so far (at the end of a stream).
#[no_mangle]
pub unsafe extern "C" fn mcd_push(d: *mut McdDecoder, data: *const u8, len: usize) -> c_int {
    if d.is_null() || (data.is_null() && len > 0) {
        return -1;
    }
    let s = if len == 0 {
        &[][..]
    } else {
        std::slice::from_raw_parts(data, len)
    };
    guard(-1, || {
        if let Some(f) = (*d).held.take() {
            (*d).dec.recycle(f);
        }
        if len == 0 {
            (*d).dec.flush();
        }
        (*d).dec.push(s);
        (*d).dec.frames_ready() as c_int
    })
}

/// The next finished frame: 1 = *out filled, 0 = none.
#[no_mangle]
pub unsafe extern "C" fn mcd_pull_frame(d: *mut McdDecoder, out: *mut McdFrame) -> c_int {
    if d.is_null() || out.is_null() || (*out).size as usize != std::mem::size_of::<McdFrame>() {
        return -1;
    }
    guard(-1, || {
        let dd = &mut *d;
        if let Some(f) = dd.held.take() {
            dd.dec.recycle(f);
        }
        dd.held = dd.dec.next_frame();
        match &dd.held {
            None => 0,
            Some(f) => {
                let o = &mut *out;
                o.width = f.width as c_int;
                o.height = f.height as c_int;
                o.flags = f.flags;
                o.yuyv = f.yuyv.as_ptr();
                o.pair_pos = f.pair_pos;
                o.index = f.index;
                dd.stale.clear();
                dd.stale
                    .extend((0..f.height).map(|r| ((f.stale[r / 64] >> (r % 64)) & 1) as u8));
                o.stale = dd.stale.as_ptr();
                1
            }
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn mcd_get_status(d: *mut McdDecoder, out: *mut McdStatus) -> c_int {
    if d.is_null() || out.is_null() || (*out).size as usize != std::mem::size_of::<McdStatus>() {
        return -1;
    }
    guard(-1, || {
        let s = (*d).dec.status();
        let o = &mut *out;
        o.y_phase = s.y_phase;
        o.h_locked = s.h_locked as c_int;
        o.v_locked = s.v_locked as c_int;
        o.colour = s.colour as c_int;
        o.gain_step_db10 = s.gain_step_db10;
        o.peak_now = s.peak_now;
        o.peak_recent = s.peak_recent;
        o.pairs_in = s.pairs_in;
        o.lines = s.lines;
        o.lines_coasted = s.lines_coasted;
        o.frames_out = s.frames_out;
        o.frames_repeated = s.frames_repeated;
        o.frames_dropped = s.frames_dropped;
        o.fields_coasted = s.fields_coasted;
        o.fields_unlocked = s.fields_unlocked;
        o.frames_unlocked = s.frames_unlocked;
        o.frames_partial = s.frames_partial;
        o.vsync_rejected = s.vsync_rejected;
        o.sync_tip = s.sync_tip;
        o.blanking = s.blanking;
        o.burst = s.burst;
        o.jitter_rms = s.jitter_rms;
        o.line_period = s.line_period;
        o.tip_clip = s.tip_clip;
        o.white_clip = s.white_clip;
        o.standard = match s.standard {
            Some(Standard::Ntsc) => 1,
            Some(Standard::Ntsc443) => 2,
            Some(Standard::Pal60) => 3,
            _ => 0,
        };
        0
    })
}

/// Waits for the oldest piece of work the rendering threads have (a composite field, or a chunk of
/// S-Video lines) and takes the frames finished with it: 1 = it waited for one, 0 = none in
/// flight (everything pushed that can be rendered yet is out), -1 error. For a caller that needs
/// the frame of some input now (its frame slot is due) and must not take "not out yet" for "none":
/// a frame is otherwise ready up to the rendering threads' queue later than the input that
/// completes it (a composite field each: up to 13 frames with 8 threads), which a replay or a
/// backlog after a host stall, pushed faster than real time, reaches. The input stays as it is
/// (unlike a push of length 0, no partial work is handed out).
#[no_mangle]
pub unsafe extern "C" fn mcd_wait(d: *mut McdDecoder) -> c_int {
    if d.is_null() {
        return -1;
    }
    guard(-1, || if (*d).dec.wait_one() { 1 } else { 0 })
}

/// The front-end gain changed: the level statistics start over.
#[no_mangle]
pub unsafe extern "C" fn mcd_gain_changed(d: *mut McdDecoder) {
    if !d.is_null() {
        (*d).dec.gain_changed();
    }
}

/// Decode `seconds` of synthetic PAL S-Video (made on the fly) with the threads a decoder made by
/// mcd_create uses; returns the speed as a multiple of real time (2.0 = twice as fast as needed),
/// or a negative value on error.
#[no_mangle]
pub extern "C" fn mcd_benchmark(seconds: f64) -> f64 {
    guard(-1.0, || bench::run(seconds, 0))
}
