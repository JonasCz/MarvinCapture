//! ycdec: decode raw samples (line-locked SAA7113 ADC bytes) to y4m.
//!
//!   ycdec IN [-o OUT.y4m|-] [--skip SEC] [-t SEC] [--y-phase even|odd] [--composite]
//!         [--no-delay-line] [--chroma-delay N] [--hoffset N] [--stats] [--synth]
//!         [--bench SEC] [--threads N] [--unlocked pass|black|repeat] [--flags] [--ntsc] [--sep 1d|2d|3d]
//!         [--ntsc443|--pal60|--auto] [--full-frame] [--contrast N] [--brightness N]
//!
//! IN: the files MarvinCaptureCLI --write-raw-samples BASE writes (BASE or any of
//! BASE.pal.y.u8 + BASE.pal.c.u8 (S-Video: luma, chroma) / BASE.pal.cvbs.u8 (composite), ntsc in
//! place of pal for NTSC: the input and the standard come from the names, --composite / --ntsc
//! override them), or one
//! interleaved .u8 (MarvinFpgaTool fw-acap-capture, MarvinRawCapture: S-Video PAL unless
//! --composite / --ntsc say otherwise).
//! Without -o only the statistics are printed. `--synth` decodes generated test video instead.
//! `--threads N`: rendering threads (default: the cores but one, at most 8; 1 = one thread).
//! `--bench` reports one thread and the threads given (or the default).
//! `--unlocked`: what a frame shows when the decoder was not locked to the source's sync (noise, a
//! tape's blank stretch, the first fields after sync came back): the picture as decoded (pass, the
//! default), black, or the last locked frame (repeat). `--flags`: one line per frame on stderr
//! (index, flags, rows not renewed).
//! `--full-frame`: whole frames, 864 x 628 (525 lines: 864 x 528), the horizontal blanking left of the
//! picture and the vertical interval above and below it; the picture alone is ffmpeg's
//! crop=720:576:144:46 (720:480:144:38). `--contrast` (1 = nominal) and `--brightness` (output codes,
//! 0): 0.75 and 70 bring the sync pulses, below black, into the 8 bits.

use marvindecode::bench::Synth;
use marvindecode::decoder::{
    Config, Decoder, Input, Sep, Standard, FRAME_NO_COLOUR, FRAME_NO_HLOCK, FRAME_NO_VLOCK,
    FRAME_PARTIAL, FRAME_REPEATED, FRAME_UNLOCKED,
};
use std::fs::File;
use std::io::{BufWriter, Read, Seek, SeekFrom, Write};

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut cfg = Config::default();
    let mut input = None;
    let mut out_path: Option<String> = None;
    let mut skip = 0.0f64;
    let mut secs = f64::INFINITY;
    let mut stats = false;
    let mut synth = false;
    let mut synth_jitter = 2.0;
    let mut bench: Option<f64> = None;
    let mut pairs = false;
    let mut unlocked = Unlocked::Pass;
    let mut flags = false;
    let mut explicit_input = false;
    let mut explicit_std = false;
    let mut i = 0;
    let next = |i: &mut usize| -> String {
        *i += 1;
        args.get(*i).cloned().unwrap_or_else(|| {
            eprintln!("missing value");
            std::process::exit(2)
        })
    };
    while i < args.len() {
        match args[i].as_str() {
            "-o" => out_path = Some(next(&mut i)),
            "--skip" => skip = next(&mut i).parse().unwrap(),
            "-t" => secs = next(&mut i).parse().unwrap(),
            "--y-phase" => cfg.y_phase = Some(if next(&mut i) == "even" { 0 } else { 1 }),
            "--composite" => {
                cfg.input = Input::Composite;
                explicit_input = true;
            }
            // an old MarvinRawCapture composite file: both bytes of every pair the same
            "--composite-pairs" => {
                cfg.input = Input::Composite;
                pairs = true;
            }
            "--sep" => {
                cfg.sep = match next(&mut i).as_str() {
                    "1d" => Sep::OneD,
                    "2d" => Sep::Transform,
                    _ => Sep::Transform3d,
                }
            }
            "--no-delay-line" => cfg.delay_line = false,
            "--chroma-delay" => cfg.chroma_delay = next(&mut i).parse().unwrap(),
            "--hoffset" => cfg.h_offset = next(&mut i).parse().unwrap(),
            "--saturation" => cfg.saturation = next(&mut i).parse().unwrap(),
            "--contrast" => cfg.contrast = next(&mut i).parse().unwrap(),
            "--brightness" => cfg.brightness = next(&mut i).parse().unwrap(),
            "--full-frame" => cfg.full_frame = true,
            "--stats" => stats = true,
            "--synth" => synth = true,
            "--synth-jitter" => synth_jitter = next(&mut i).parse().unwrap(),
            "--bench" => bench = Some(next(&mut i).parse().unwrap()),
            "--threads" => cfg.threads = next(&mut i).parse().unwrap(),
            "--unlocked" => {
                unlocked = match next(&mut i).as_str() {
                    "pass" => Unlocked::Pass,
                    "black" => Unlocked::Black,
                    "repeat" => Unlocked::Repeat,
                    v => {
                        eprintln!("--unlocked: pass, black or repeat, not {v}");
                        std::process::exit(2)
                    }
                }
            }
            "--flags" => flags = true,
            "--ntsc443" => {
                cfg.standard = Standard::Ntsc443;
                explicit_std = true;
            }
            "--pal60" => {
                cfg.standard = Standard::Pal60;
                explicit_std = true;
            }
            // (525 lines: the colour system from the signal, starting with NTSC)
            "--auto" => cfg.auto_colour = true,
            "--ntsc" => {
                cfg.standard = Standard::Ntsc;
                explicit_std = true;
            }
            a if !a.starts_with('-') => input = Some(a.to_string()),
            a => {
                eprintln!("unknown option {a}");
                std::process::exit(2);
            }
        }
        i += 1;
    }
    if let Some(s) = bench {
        let level =
            unsafe { std::ffi::CStr::from_ptr(marvindecode::mcd_cpu_level()) }.to_string_lossy();
        let inp = cfg.input;
        let what = if inp == Input::Composite {
            "composite"
        } else {
            "S-Video"
        };
        println!(
            "{level}, {what}, 1 thread: {:.2}x real time",
            marvindecode::bench::run_input(s, 1, inp)
        );
        let n = Decoder::new(Config {
            threads: cfg.threads,
            ..Config::default()
        })
        .threads();
        if n > 1 {
            println!(
                "{level}, {what}, {n} threads: {:.2}x real time",
                marvindecode::bench::run_input(s, cfg.threads, inp)
            );
        }
        return;
    }
    if synth {
        cfg.y_phase = Some(0);
    }
    // a --write-raw-samples set: separate files, the format in their names
    let set = if synth || bench.is_some() {
        None
    } else {
        input.as_deref().and_then(RawSet::find)
    };
    if let Some(rs) = &set {
        if !explicit_input {
            cfg.input = if rs.chroma.is_some() {
                Input::SVideo
            } else {
                Input::Composite
            };
        }
        if !explicit_std {
            cfg.standard = if rs.ntsc { Standard::Ntsc } else { Standard::Pal };
        }
        if rs.chroma.is_some() && cfg.input == Input::SVideo {
            cfg.y_phase = Some(0);
        }
        eprintln!("{}", rs.describe());
    }
    let mut dec = Decoder::new(cfg);
    let (w, h) = dec.frame_size();
    let mut out: Option<Box<dyn Write>> = out_path.map(|p| -> Box<dyn Write> {
        if p == "-" {
            Box::new(BufWriter::with_capacity(1 << 22, std::io::stdout()))
        } else {
            Box::new(BufWriter::with_capacity(
                1 << 22,
                File::create(p).expect("create output"),
            ))
        }
    });
    if let Some(o) = out.as_mut() {
        // (NTSC: field 1, the odd rows, first in time)
        let (rate, order, aspect) = if dec.config().standard.is_525() {
            ("30000:1001", "Ib", "10:11")
        } else {
            ("25:1", "It", "16:15")
        };
        write!(o, "YUV4MPEG2 W{w} H{h} F{rate} {order} A{aspect} C422\n").unwrap();
    }
    // composite (araw, decimated): one byte a sample
    let one = dec.config().input == Input::Composite && !pairs;
    let bytes_per_sec = if one { 13_500_000f64 } else { 27_000_000f64 };
    let limit = if secs.is_finite() {
        (secs * bytes_per_sec) as u64
    } else {
        u64::MAX
    };
    let mut fed = 0u64;
    let mut buf = vec![0u8; 1 << 20];
    let mut src: Box<dyn FnMut(&mut [u8]) -> usize> = if synth {
        let mut s = Synth::new();
        s.jitter = synth_jitter;
        s.noise = 3.0;
        let mut pend: Vec<u8> = Vec::new();
        Box::new(move |b: &mut [u8]| {
            while pend.len() < b.len() {
                s.frame(&mut pend);
            }
            b.copy_from_slice(&pend[..b.len()]);
            pend.drain(..b.len());
            b.len()
        })
    } else if let Some(rs) = set {
        rs.reader(skip, cfg_svideo_pairs(&dec))
    } else {
        let mut f = File::open(input.expect("input file")).expect("open input");
        f.seek(SeekFrom::Start(((skip * bytes_per_sec) as u64) & !1))
            .unwrap();
        if pairs {
            let mut tmp = Vec::new();
            Box::new(move |b: &mut [u8]| {
                tmp.resize(b.len() * 2, 0);
                let n = f.read(&mut tmp).unwrap_or(0) / 2;
                for k in 0..n {
                    b[k] = tmp[2 * k];
                }
                n
            })
        } else {
            Box::new(move |b: &mut [u8]| f.read(b).unwrap_or(0))
        }
    };
    let t0 = std::time::Instant::now();
    let mut frames = 0u64;
    let mut planes = vec![0u8; w * h * 2];
    let mut sink = Sink {
        unlocked,
        flags,
        planes: Vec::new(),
        have_good: false,
        unlocked_n: 0,
        partial_n: 0,
    };
    let mut sec = 0u64;
    while fed < limit {
        let want = buf.len().min((limit - fed) as usize);
        let n = src(&mut buf[..want]);
        if n == 0 {
            break;
        }
        fed += n as u64;
        dec.push(&buf[..n]);
        drain(&mut dec, &mut out, &mut planes, &mut frames, &mut sink);
        if stats && fed / bytes_per_sec as u64 > sec {
            sec = fed / bytes_per_sec as u64;
            let s = dec.status();
            eprintln!(
                "{:4}s yph {} H{} V{} C{} tip {:5.1} blank {:5.1} burst {:5.1} jit {:.2} per {:.3} coast {} rep {} drop {} tipclip {:.4} whclip {:.5} peak {} / {} gain {:+}",
                sec, s.y_phase, s.h_locked as u8, s.v_locked as u8, s.colour as u8, s.sync_tip, s.blanking, s.burst, s.jitter_rms,
                s.line_period, s.lines_coasted, s.frames_repeated, s.frames_dropped, s.tip_clip, s.white_clip, s.peak_now, s.peak_recent, s.gain_step_db10
            );
        }
    }
    // the end: the frames still being rendered
    dec.flush();
    drain(&mut dec, &mut out, &mut planes, &mut frames, &mut sink);
    if let Some(o) = out.as_mut() {
        o.flush().unwrap();
    }
    let el = t0.elapsed().as_secs_f64();
    let s = dec.status();
    eprintln!(
        "{} frames, {:.1} s of input in {:.2} s ({:.1}x), lines {} coasted {} repeated {} dropped {}",
        frames,
        fed as f64 / bytes_per_sec,
        el,
        fed as f64 / bytes_per_sec / el,
        s.lines,
        s.lines_coasted,
        s.frames_repeated,
        s.frames_dropped
    );
    eprintln!(
        "frames unlocked {} partial {}; fields coasted {} unlocked {}; vertical syncs moved {} not believed {}",
        sink.unlocked_n, sink.partial_n, s.fields_coasted, s.fields_unlocked, s.vsync_moves, s.vsync_rejected
    );
}

/// S-Video decoding of a two-file set: the decoder gets Y, C pairs.
fn cfg_svideo_pairs(dec: &Decoder) -> bool {
    dec.config().input == Input::SVideo
}

/// The files of MarvinCaptureCLI --write-raw-samples BASE (src/engine/marvin_rawsamples.h):
/// BASE.<pal|ntsc>.y.u8 + .c.u8 (S-Video) or BASE.<pal|ntsc>.cvbs.u8 (composite).
struct RawSet {
    base: String,
    /// the luma or the composite file
    luma: String,
    /// the chroma file (S-Video)
    chroma: Option<String>,
    ntsc: bool,
}

impl RawSet {
    /// IN as BASE or one of its files; None for any other file (an interleaved .u8).
    fn find(arg: &str) -> Option<RawSet> {
        let exists = |f: &str| std::path::Path::new(f).exists();
        let mut cands: Vec<(String, bool)> = Vec::new();
        let mut named = false;
        for std in ["pal", "ntsc"] {
            for kind in ["y", "c", "cvbs"] {
                if let Some(b) = arg.strip_suffix(&format!(".{std}.{kind}.u8")) {
                    cands = vec![(b.to_string(), std == "ntsc")];
                    named = true;
                }
            }
        }
        if !named {
            cands = vec![(arg.to_string(), false), (arg.to_string(), true)];
        }
        let mut found = Vec::new();
        for (base, ntsc) in cands {
            let std = if ntsc { "ntsc" } else { "pal" };
            let (y, c, cv) = (
                format!("{base}.{std}.y.u8"),
                format!("{base}.{std}.c.u8"),
                format!("{base}.{std}.cvbs.u8"),
            );
            if exists(&y) || exists(&c) {
                if !(exists(&y) && exists(&c)) {
                    eprintln!("{base}: {y} and {c} belong together, one is missing");
                    std::process::exit(2);
                }
                found.push(RawSet { base: base.clone(), luma: y, chroma: Some(c), ntsc });
            }
            if exists(&cv) {
                found.push(RawSet { base, luma: cv, chroma: None, ntsc });
            }
        }
        match found.len() {
            0 if named => {
                eprintln!("{arg}: not found");
                std::process::exit(2)
            }
            0 => None,
            1 => found.pop(),
            _ => {
                eprintln!("{arg}: more than one set of raw samples; name one file:");
                for f in &found {
                    eprintln!("  {}", f.luma);
                }
                std::process::exit(2)
            }
        }
    }

    fn describe(&self) -> String {
        format!(
            "{}: {} {}, {}",
            self.base,
            if self.ntsc { "NTSC" } else { "PAL" },
            if self.chroma.is_some() { "S-Video" } else { "composite" },
            match &self.chroma {
                Some(c) => format!("{} + {}", self.luma, c),
                None => self.luma.clone(),
            }
        )
    }

    /// The decoder's input: Y, C pairs (S-Video), or the one file's bytes. `skip` in seconds.
    fn reader(self, skip: f64, pairs: bool) -> Box<dyn FnMut(&mut [u8]) -> usize> {
        let at = (skip * 13_500_000f64) as u64;
        let mut fy = File::open(&self.luma).expect("open luma");
        fy.seek(SeekFrom::Start(at)).unwrap();
        match self.chroma {
            Some(c) => {
                let mut fc = File::open(&c).expect("open chroma");
                fc.seek(SeekFrom::Start(at)).unwrap();
                let (mut ty, mut tc) = (Vec::new(), Vec::new());
                Box::new(move |b: &mut [u8]| {
                    let n = b.len() / 2;
                    ty.resize(n, 0);
                    tc.resize(n, 0);
                    let ny = read_full(&mut fy, &mut ty);
                    let nc = read_full(&mut fc, &mut tc);
                    let m = ny.min(nc);
                    if pairs {
                        for k in 0..m {
                            b[2 * k] = ty[k];
                            b[2 * k + 1] = tc[k];
                        }
                        2 * m
                    } else {
                        // --composite on an S-Video set: the luma file alone
                        b[..m].copy_from_slice(&ty[..m]);
                        m
                    }
                })
            }
            None => Box::new(move |b: &mut [u8]| read_full(&mut fy, b)),
        }
    }
}

/// Reads until b is full or the file ends.
fn read_full(f: &mut File, b: &mut [u8]) -> usize {
    let mut n = 0;
    while n < b.len() {
        match f.read(&mut b[n..]) {
            Ok(0) | Err(_) => break,
            Ok(k) => n += k,
        }
    }
    n
}

#[derive(Clone, Copy, PartialEq)]
enum Unlocked {
    Pass,
    Black,
    Repeat,
}

struct Sink {
    unlocked: Unlocked,
    flags: bool,
    /// the last frame written that was locked (planar), for --unlocked repeat
    planes: Vec<u8>,
    have_good: bool,
    unlocked_n: u64,
    partial_n: u64,
}

/// Frames ready into the y4m (planar 4:2:2).
fn drain(
    dec: &mut Decoder,
    out: &mut Option<Box<dyn Write>>,
    planes: &mut [u8],
    frames: &mut u64,
    sink: &mut Sink,
) {
    let (w, h) = dec.frame_size();
    while let Some(fr) = dec.next_frame() {
        *frames += 1;
        let bad = fr.flags & FRAME_UNLOCKED != 0;
        sink.unlocked_n += bad as u64;
        let stale = (0..h)
            .filter(|&r| fr.stale[r / 64] & (1 << (r % 64)) != 0)
            .count();
        sink.partial_n += (fr.flags & FRAME_PARTIAL != 0) as u64;
        if sink.flags {
            let names = [
                (FRAME_REPEATED, "repeated"),
                (FRAME_NO_HLOCK, "no-hlock"),
                (FRAME_NO_VLOCK, "coasted"),
                (FRAME_NO_COLOUR, "no-colour"),
                (FRAME_UNLOCKED, "UNLOCKED"),
                (FRAME_PARTIAL, "partial"),
            ];
            let f: Vec<&str> = names
                .iter()
                .filter(|(b, _)| fr.flags & b != 0)
                .map(|(_, n)| *n)
                .collect();
            eprintln!(
                "frame {} index {} {} stale rows {}",
                *frames - 1,
                fr.index,
                f.join(" "),
                stale
            );
        }
        if let Some(o) = out.as_mut() {
            let (yp, rest) = planes.split_at_mut(w * h);
            let (up, vp) = rest.split_at_mut(w * h / 2);
            for (k, px) in fr.yuyv.chunks_exact(4).enumerate() {
                yp[2 * k] = px[0];
                yp[2 * k + 1] = px[2];
                up[k] = px[1];
                vp[k] = px[3];
            }
            match (bad, sink.unlocked) {
                (true, Unlocked::Black) | (true, Unlocked::Repeat)
                    if !(sink.unlocked == Unlocked::Repeat && sink.have_good) =>
                {
                    yp.fill(16);
                    up.fill(128);
                    vp.fill(128);
                }
                (true, Unlocked::Repeat) => planes.copy_from_slice(&sink.planes),
                (false, _) => {
                    sink.planes.clear();
                    sink.planes.extend_from_slice(planes);
                    sink.have_good = true;
                }
                _ => {}
            }
            o.write_all(b"FRAME\n").unwrap();
            o.write_all(planes).unwrap();
        }
        dec.recycle(fr);
    }
}
