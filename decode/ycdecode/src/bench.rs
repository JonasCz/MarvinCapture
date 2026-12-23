//! Synthetic PAL S-Video for the benchmark and the tests: line-locked Y/C byte pairs (Y first)
//! with colour bars, a moving ramp, optional line jitter and noise. Made on the fly, nothing bundled.

use crate::decoder::{Config, Decoder, Input};
use std::f64::consts::PI;
use std::time::Instant;

pub struct Synth {
    pub jitter: f64, // peak line-start jitter, samples
    pub noise: f64,  // noise, codes peak
    pub tip: f64,
    pub blank: f64,
    pub burst: f64, // burst amplitude, codes
    /// the colour carrier's frequency against nominal in the sample clock (a tape whose lines
    /// run slow, its colour crystal-stable: 1.0022 measured on a VHS copy)
    pub fsc_scale: f64,
    /// the colour carrier's phase noise, line by line, degrees peak (a tape's colour)
    pub cjit: f64,
    /// the colour carrier's frequency swinging around `fsc_scale` (a triangle, this fraction
    /// peak, a period of `swing_lines` lines): a VCR's colour loop (0.4 % within ~600 lines
    /// measured after a dropout on a VHS copy)
    pub swing: f64,
    pub swing_lines: f64,
    /// luma detail: the picture's right half a grey with a sine of this frequency (MHz; 0: the
    /// moving ramp), the same on every line (a multiburst's)
    pub detail_mhz: f64,
    /// NTSC-M instead (858 samples, 525 lines, 7.5 IRE setup, burst at -U; no swing, no detail;
    /// jitter, noise, fsc_scale and cjit apply)
    pub ntsc: bool,
    /// (with `ntsc`) the 4.43 MHz carrier: NTSC 4.43
    pub sc443: bool,
    /// (with `ntsc`) the V switch, the swinging burst and PAL's levels (with `sc443`: PAL-60)
    pub vswitch: bool,
    /// (with a swing: the carrier's phase at the start of this line, and its frequency scale)
    cph_line: f64,
    scale_line: f64,
    n_line: f64,
    line: u64,
    cnoise: f64,
    phase: f64,
    rng: u64,
    jit_now: f64,
}

impl Synth {
    pub fn new() -> Self {
        Synth {
            jitter: 0.0,
            noise: 0.0,
            tip: 14.0,
            blank: 56.0,
            burst: 16.0,
            fsc_scale: 1.0,
            cjit: 0.0,
            swing: 0.0,
            swing_lines: 1200.0,
            detail_mhz: 0.0,
            ntsc: false,
            sc443: false,
            vswitch: false,
            cph_line: 0.0,
            scale_line: 1.0,
            n_line: 0.0,
            line: 0,
            cnoise: 0.0,
            phase: 0.3,
            rng: 0x9e3779b97f4a7c15,
            jit_now: 0.0,
        }
    }

    fn rnd(&mut self) -> f64 {
        self.rng ^= self.rng << 13;
        self.rng ^= self.rng >> 7;
        self.rng ^= self.rng << 17;
        (self.rng >> 11) as f64 / (1u64 << 53) as f64 * 2.0 - 1.0
    }

    /// The signal at sample time `t_clock` of a picture whose time base is at `t_abs` (both in
    /// 13.5 MHz samples from the start): sync, luma and the colour content follow the picture's
    /// (jittered) time base, the colour carrier the stable clock, as from a VCR: (Y, C).
    fn signal(&self, t_abs: f64, t_clock: f64) -> (f64, f64) {
        if self.ntsc {
            return self.signal_ntsc(t_abs, t_clock);
        }
        const N: f64 = 864.0;
        let fsc = (1135.0 / 4.0 + 1.0 / 625.0) / 864.0;
        let white = self.blank + (self.blank - self.tip) * 7.0 / 3.0;
        let labs = (t_abs / N).floor();
        let t = t_abs - labs * N;
        let ln = (labs as i64).rem_euclid(625) + 1; // line number 1..625
        let frame = (labs as i64).div_euclid(625);
        let vswitch = if (labs as i64) % 2 == 0 { 1.0 } else { -1.0 };
        let half = N / 2.0;
        let first = t < half;
        let broad = matches!(
            (ln, first),
            (1, _) | (2, _) | (3, true) | (313, false) | (314, _) | (315, _)
        );
        // (line 623 starts with an hsync, its equalizing pulse is mid-line: ITU-R BT.470)
        let eq = matches!(
            (ln, first),
            (3, false)
                | (4, _)
                | (5, _)
                | (623, false)
                | (624, _)
                | (625, _)
                | (311, _)
                | (312, _)
                | (313, true)
                | (316, _)
                | (317, _)
                | (318, true)
        );
        // sync pulses with a ~200 ns rise time (a step sampled as-is has no sub-sample timing)
        let pulse = |x: f64, w: f64| -> f64 {
            let r = 1.4;
            let a = ((x + r) / (2.0 * r)).clamp(0.0, 1.0);
            let b = ((x - w + r) / (2.0 * r)).clamp(0.0, 1.0);
            let s = |v: f64| 0.5 - 0.5 * (PI * v).cos();
            s(a) - s(b)
        };
        let width = if broad {
            half - 63.0
        } else if eq {
            32.0
        } else {
            63.0
        };
        let (p0, p1) = if broad || eq {
            (pulse(t, width), pulse(t - half, width))
        } else {
            (pulse(t, width), 0.0)
        };
        // the previous line's pulse tail cannot reach this one; the next line's edge can start early
        let p2 = pulse(t - N, 63.0);
        let low = (p0 + p1 + p2).min(1.0);
        let mut y = self.blank - (self.blank - self.tip) * low;
        let carrier = if self.swing != 0.0 {
            self.cph_line
                + 2.0 * PI * fsc * self.scale_line * (t_clock - self.n_line)
                + self.phase
                + self.cnoise
        } else {
            2.0 * PI * fsc * self.fsc_scale * t_clock + self.phase + self.cnoise
        };
        let mut c = 128.0;
        // (line 623's picture is its first half: the equalizing pulse at its middle)
        let active = !(ln <= 22 || (311..=335).contains(&ln) || ln >= 624)
            && (132.0..852.0).contains(&t)
            && !(ln == 623 && t >= half - 12.0);
        if active {
            let x = (t - 132.0) / 720.0;
            let bar = ((x * 6.0) as usize).min(2);
            let lum = if x < 0.5 {
                [1.0, 0.6, 0.5][bar]
            } else if self.detail_mhz > 0.0 {
                0.5 + 0.3 * (2.0 * PI * self.detail_mhz / 13.5 * t).sin()
            } else {
                ((x - 0.5) * 2.0 + frame as f64 * 0.01) % 1.0
            };
            y = self.blank + (white - self.blank) * lum;
            if x < 0.5 {
                // white, red-ish, blue-ish bars: U / V as fractions of white
                let (u, v) = [(0.0, 0.0), (-0.1, 0.35), (0.3, -0.05)][bar];
                let sc = self.burst / 0.2143; // the 150 mV burst is 0.2143 of the 700 mV white
                c += sc * (u * carrier.sin() + vswitch * v * carrier.cos());
            }
        } else if (78.0..108.0).contains(&t) && !(ln <= 6 || (310..=318).contains(&ln) || ln >= 623)
        {
            let sc = self.burst / 2f64.sqrt();
            c += sc * (-carrier.sin() + vswitch * carrier.cos());
        }
        (y, c)
    }

    /// `signal` for NTSC-M (SMPTE 170M numbering: equalizing pulses from line 1 / 263.5, broad
    /// ones from 4 / 266.5; picture lines 23-262 and 285-524 from 122 samples after 0H).
    fn signal_ntsc(&self, t_abs: f64, t_clock: f64) -> (f64, f64) {
        const N: f64 = 858.0;
        let fsc = if self.sc443 {
            4_433_618.75 / 13_500_000.0
        } else {
            227.5 / N
        };
        let ire = (self.blank - self.tip) / 40.0;
        let labs = (t_abs / N).floor();
        let alt = if (labs as i64) % 2 == 0 { 1.0 } else { -1.0 };
        // white and black over the blanking, the chroma's scale, the burst's amplitude
        let (span, setup, chroma, burst) = if self.vswitch {
            let white = (self.blank - self.tip) * 7.0 / 3.0;
            (white, 0.0, white, white * 150.0 / 700.0)
        } else {
            (92.5 * ire, 7.5 * ire, 92.5 * ire, 20.0 * ire)
        };
        let vs = if self.vswitch { alt } else { 1.0 };
        let t = t_abs - labs * N;
        let ln = (labs as i64).rem_euclid(525) + 1;
        let frame = (labs as i64).div_euclid(525);
        let half = N / 2.0;
        let pulse = |x: f64, w: f64| -> f64 {
            let r = 1.4;
            let a = ((x + r) / (2.0 * r)).clamp(0.0, 1.0);
            let b = ((x - w + r) / (2.0 * r)).clamp(0.0, 1.0);
            let s = |v: f64| 0.5 - 0.5 * (PI * v).cos();
            s(a) - s(b)
        };
        // half-line slot from line 1's start
        let kind = |slot: i64| -> f64 {
            let slot = slot.rem_euclid(1050);
            if (6..12).contains(&slot) || (531..537).contains(&slot) {
                half - 63.0
            } else if (0..6).contains(&slot)
                || (12..18).contains(&slot)
                || (525..531).contains(&slot)
                || (537..543).contains(&slot)
            {
                31.0
            } else if slot % 2 == 0 {
                63.0
            } else {
                0.0
            }
        };
        let k0 = 2 * (ln - 1);
        let mut low =
            pulse(t, kind(k0)) + pulse(t - half, kind(k0 + 1)) + pulse(t - N, kind(k0 + 2));
        low = low.min(1.0);
        let mut y = self.blank - (self.blank - self.tip) * low;
        let carrier = 2.0 * PI * fsc * self.fsc_scale * t_clock + self.phase + self.cnoise;
        let mut c = 128.0;
        let active =
            ((23..=262).contains(&ln) || (285..=524).contains(&ln)) && (122.0..842.0).contains(&t);
        if active {
            let x = (t - 122.0) / 720.0;
            let bar = ((x * 6.0) as usize).min(2);
            let lum = if x < 0.5 {
                [1.0, 0.6, 0.5][bar]
            } else {
                ((x - 0.5) * 2.0 + frame as f64 * 0.01) % 1.0
            };
            y = self.blank + setup + span * lum;
            if x < 0.5 {
                let (u, v) = [(0.0, 0.0), (-0.1, 0.35), (0.3, -0.05)][bar];
                c += chroma * (u * carrier.sin() + vs * v * carrier.cos());
            }
        } else if (72.0..106.0).contains(&t) && !(ln <= 9 || (264..=272).contains(&ln)) {
            c += burst
                * if self.vswitch {
                    (-carrier.sin() + alt * carrier.cos()) / 2f64.sqrt()
                } else {
                    -carrier.sin()
                };
        }
        (y, c)
    }

    /// One frame (625 lines) of Y/C pairs appended to out. The picture's lines start up to
    /// `jitter` samples off (a VCR's time base error, which the line-locked clock does not follow
    /// line by line); the colour carrier stays on the clock, as a VCR's reconverted colour does.
    pub fn frame(&mut self, out: &mut Vec<u8>) {
        let (n_line, lines) = if self.ntsc {
            (858usize, 525u64)
        } else {
            (864usize, 625u64)
        };
        let l0 = self.line;
        for l in 0..lines {
            let j0 = self.jit_now;
            let j1 = if self.jitter > 0.0 {
                self.rnd() * self.jitter
            } else {
                0.0
            };
            self.jit_now = j1;
            self.cnoise = if self.cjit > 0.0 {
                self.rnd() * self.cjit.to_radians()
            } else {
                0.0
            };
            if self.swing != 0.0 {
                // the frequency of this line (a triangle), the phase carried on from the last
                let fsc = (1135.0 / 4.0 + 1.0 / 625.0) / 864.0;
                let n0 = ((l0 + l) * n_line as u64) as f64;
                self.cph_line = (self.cph_line
                    + 2.0 * PI * fsc * self.scale_line * (n0 - self.n_line))
                    % (2.0 * PI);
                self.n_line = n0;
                let x = ((l0 + l) as f64 / self.swing_lines).fract();
                let tri = if x < 0.5 {
                    4.0 * x - 1.0
                } else {
                    3.0 - 4.0 * x
                };
                self.scale_line = self.fsc_scale + self.swing * tri;
            }
            for k in 0..n_line {
                let n = ((l0 + l) * n_line as u64 + k as u64) as f64;
                let t = n + j0 + (j1 - j0) * k as f64 / n_line as f64;
                let (y, c) = self.signal(t, n);
                let ny = if self.noise > 0.0 {
                    self.rnd() * self.noise
                } else {
                    0.0
                };
                let nc = if self.noise > 0.0 {
                    self.rnd() * self.noise
                } else {
                    0.0
                };
                out.push((y + ny).round().clamp(0.0, 255.0) as u8);
                out.push((c + nc).round().clamp(0.0, 255.0) as u8);
            }
        }
        self.line += lines;
    }
}

/// Speed of the decoder as a multiple of real time on `seconds` of synthetic video, with
/// `threads` rendering threads (0 = auto, as a capture runs it; 1 = one thread).
pub fn run(seconds: f64, threads: usize) -> f64 {
    run_input(seconds, threads, Input::SVideo)
}

/// `run` for S-Video or composite (Y + C, one byte a sample).
pub fn run_input(seconds: f64, threads: usize, input: Input) -> f64 {
    let mut synth = Synth::new();
    synth.jitter = 1.5;
    synth.noise = 2.0;
    let frames = (seconds * 25.0).ceil().max(5.0) as usize;
    // a few frames, decoded over and over: making them is slower than decoding them
    let mut chunk = Vec::new();
    for _ in 0..5 {
        synth.frame(&mut chunk);
    }
    if input == Input::Composite {
        chunk = composite_of(&chunk);
    }
    let mut dec = Decoder::new(Config {
        threads,
        input,
        y_phase: Some(0),
        ..Config::default()
    });
    let t0 = Instant::now();
    let mut done = 0;
    while done < frames {
        dec.push(&chunk);
        while let Some(f) = dec.next_frame() {
            dec.recycle(f);
        }
        done += 5;
    }
    dec.flush();
    while let Some(f) = dec.next_frame() {
        dec.recycle(f);
    }
    let el = t0.elapsed().as_secs_f64();
    (done as f64 / 25.0) / el
}

/// Y/C pairs (Y first) -> composite samples (Y + C - 128).
pub fn composite_of(pairs: &[u8]) -> Vec<u8> {
    pairs
        .chunks_exact(2)
        .map(|p| (p[0] as i32 + p[1] as i32 - 128).clamp(0, 255) as u8)
        .collect()
}
