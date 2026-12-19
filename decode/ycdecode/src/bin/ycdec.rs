//! ycdec: decode a MarvinRawCapture .u8 file (line-locked, S-Video PAL) to y4m.
//!
//!   ycdec IN.u8 [-o OUT.y4m|-] [--skip SEC] [-t SEC] [--y-phase even|odd] [--composite]
//!         [--no-tbc] [--no-delay-line] [--chroma-delay N] [--hoffset N] [--stats] [--synth]
//!         [--bench SEC] [--threads N]
//!
//! Without -o only the statistics are printed. `--synth` decodes generated test video instead.
//! `--threads N`: rendering threads (default: the cores but one, at most 8; 1 = one thread).
//! `--bench` reports one thread and the threads given (or the default).

use marvindecode::bench::Synth;
use marvindecode::decoder::{Config, Decoder, Input, Sep};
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
            "--composite" => cfg.input = Input::Composite,
            // an old MarvinRawCapture composite file: both bytes of every pair the same
            "--composite-pairs" => {
                cfg.input = Input::Composite;
                pairs = true;
            }
            "--sep" => cfg.sep = if next(&mut i) == "1d" { Sep::OneD } else { Sep::Transform },
            "--no-tbc" => cfg.tbc = false,
            "--no-delay-line" => cfg.delay_line = false,
            "--chroma-delay" => cfg.chroma_delay = next(&mut i).parse().unwrap(),
            "--hoffset" => cfg.h_offset = next(&mut i).parse().unwrap(),
            "--saturation" => cfg.saturation = next(&mut i).parse().unwrap(),
            "--stats" => stats = true,
            "--synth" => synth = true,
            "--synth-jitter" => synth_jitter = next(&mut i).parse().unwrap(),
            "--bench" => bench = Some(next(&mut i).parse().unwrap()),
            "--threads" => cfg.threads = next(&mut i).parse().unwrap(),
            a if !a.starts_with('-') => input = Some(a.to_string()),
            a => {
                eprintln!("unknown option {a}");
                std::process::exit(2);
            }
        }
        i += 1;
    }
    if let Some(s) = bench {
        let level = unsafe { std::ffi::CStr::from_ptr(marvindecode::mcd_cpu_level()) }.to_string_lossy();
        let inp = cfg.input;
        let what = if inp == Input::Composite { "composite" } else { "S-Video" };
        println!("{level}, {what}, 1 thread: {:.2}x real time", marvindecode::bench::run_input(s, 1, inp));
        let n = Decoder::new(Config { threads: cfg.threads, ..Config::default() }).threads();
        if n > 1 {
            println!("{level}, {what}, {n} threads: {:.2}x real time", marvindecode::bench::run_input(s, cfg.threads, inp));
        }
        return;
    }
    if synth {
        cfg.y_phase = Some(0);
    }
    let mut dec = Decoder::new(cfg);
    let (w, h) = dec.frame_size();
    let mut out: Option<Box<dyn Write>> = out_path.map(|p| -> Box<dyn Write> {
        if p == "-" {
            Box::new(BufWriter::with_capacity(1 << 22, std::io::stdout()))
        } else {
            Box::new(BufWriter::with_capacity(1 << 22, File::create(p).expect("create output")))
        }
    });
    if let Some(o) = out.as_mut() {
        write!(o, "YUV4MPEG2 W{w} H{h} F25:1 It A16:15 C422\n").unwrap();
    }
    // composite (araw, decimated): one byte a sample
    let one = dec.config().input == Input::Composite && !pairs;
    let bytes_per_sec = if one { 13_500_000f64 } else { 27_000_000f64 };
    let limit = if secs.is_finite() { (secs * bytes_per_sec) as u64 } else { u64::MAX };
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
    } else {
        let mut f = File::open(input.expect("input file")).expect("open input");
        f.seek(SeekFrom::Start(((skip * bytes_per_sec) as u64) & !1)).unwrap();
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
    let mut sec = 0u64;
    while fed < limit {
        let want = buf.len().min((limit - fed) as usize);
        let n = src(&mut buf[..want]);
        if n == 0 {
            break;
        }
        fed += n as u64;
        dec.push(&buf[..n]);
        drain(&mut dec, &mut out, &mut planes, &mut frames);
        if stats && fed / bytes_per_sec as u64 > sec {
            sec = fed / bytes_per_sec as u64;
            let s = dec.status();
            eprintln!(
                "{:4}s yph {} H{} V{} C{} tip {:5.1} blank {:5.1} burst {:5.1} jit {:.2} per {:.3} coast {} rep {} drop {} tipclip {:.4} whclip {:.5} gain {:+}",
                sec, s.y_phase, s.h_locked as u8, s.v_locked as u8, s.colour as u8, s.sync_tip, s.blanking, s.burst, s.jitter_rms,
                s.line_period, s.lines_coasted, s.frames_repeated, s.frames_dropped, s.tip_clip, s.white_clip, s.gain_step_db10
            );
        }
    }
    // the end: the frames still being rendered
    dec.flush();
    drain(&mut dec, &mut out, &mut planes, &mut frames);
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
}

/// Frames ready into the y4m (planar 4:2:2).
fn drain(dec: &mut Decoder, out: &mut Option<Box<dyn Write>>, planes: &mut [u8], frames: &mut u64) {
    let (w, h) = dec.frame_size();
    while let Some(fr) = dec.next_frame() {
        *frames += 1;
        if let Some(o) = out.as_mut() {
            let (yp, rest) = planes.split_at_mut(w * h);
            let (up, vp) = rest.split_at_mut(w * h / 2);
            for (k, px) in fr.yuyv.chunks_exact(4).enumerate() {
                yp[2 * k] = px[0];
                yp[2 * k + 1] = px[2];
                up[k] = px[1];
                vp[k] = px[3];
            }
            o.write_all(b"FRAME\n").unwrap();
            o.write_all(planes).unwrap();
        }
        dec.recycle(fr);
    }
}
