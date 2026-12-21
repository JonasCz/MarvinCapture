//! Eight f32 lanes on stable Rust: NEON on aarch64, AVX (when the build targets it) or SSE2 on
//! x86-64, plain arrays elsewhere. Every lane does exactly the scalar operations, in the same
//! order and without fused multiply-adds, so a lane gives the same result as scalar code.
//! (Plain arrays alone are left to LLVM's SLP vectorizer, which turns the sinc's sliding windows
//! into shuffles.)

use std::ops::{Add, Mul, Sub};

pub const L: usize = 8;

#[cfg(target_arch = "aarch64")]
mod imp {
    use std::arch::aarch64::*;
    pub type V = (float32x4_t, float32x4_t);
    // SAFETY (all): NEON is part of the aarch64 baseline; loads and stores go through arrays.
    #[inline(always)]
    pub fn splat(v: f32) -> V {
        unsafe { (vdupq_n_f32(v), vdupq_n_f32(v)) }
    }
    #[inline(always)]
    pub fn load(a: &[f32; 8]) -> V {
        unsafe { (vld1q_f32(a.as_ptr()), vld1q_f32(a.as_ptr().add(4))) }
    }
    #[inline(always)]
    pub fn store(v: V, a: &mut [f32; 8]) {
        unsafe {
            vst1q_f32(a.as_mut_ptr(), v.0);
            vst1q_f32(a.as_mut_ptr().add(4), v.1);
        }
    }
    #[inline(always)]
    pub fn add(a: V, b: V) -> V {
        unsafe { (vaddq_f32(a.0, b.0), vaddq_f32(a.1, b.1)) }
    }
    #[inline(always)]
    pub fn sub(a: V, b: V) -> V {
        unsafe { (vsubq_f32(a.0, b.0), vsubq_f32(a.1, b.1)) }
    }
    #[inline(always)]
    pub fn mul(a: V, b: V) -> V {
        unsafe { (vmulq_f32(a.0, b.0), vmulq_f32(a.1, b.1)) }
    }
    #[inline(always)]
    pub fn select(m: &[u32; 8], a: V, b: V) -> V {
        unsafe {
            let (m0, m1) = (vld1q_u32(m.as_ptr()), vld1q_u32(m.as_ptr().add(4)));
            (vbslq_f32(m0, a.0, b.0), vbslq_f32(m1, a.1, b.1))
        }
    }
    /// max(lo) then min(hi), then + 0.5 truncated.
    #[inline(always)]
    pub fn to_u32_rounded(v: V, lo: f32, hi: f32) -> [u32; 8] {
        let mut r = [0u32; 8];
        unsafe {
            let (l, h, half) = (vdupq_n_f32(lo), vdupq_n_f32(hi), vdupq_n_f32(0.5));
            let a = vaddq_f32(vminq_f32(vmaxq_f32(v.0, l), h), half);
            let b = vaddq_f32(vminq_f32(vmaxq_f32(v.1, l), h), half);
            vst1q_u32(r.as_mut_ptr(), vcvtq_u32_f32(a));
            vst1q_u32(r.as_mut_ptr().add(4), vcvtq_u32_f32(b));
        }
        r
    }
}

#[cfg(all(target_arch = "x86_64", target_feature = "avx"))]
mod imp {
    use std::arch::x86_64::*;
    pub type V = __m256;
    // SAFETY (all): the build targets AVX (cfg above); loads and stores go through arrays.
    #[inline(always)]
    pub fn splat(v: f32) -> V {
        unsafe { _mm256_set1_ps(v) }
    }
    #[inline(always)]
    pub fn load(a: &[f32; 8]) -> V {
        unsafe { _mm256_loadu_ps(a.as_ptr()) }
    }
    #[inline(always)]
    pub fn store(v: V, a: &mut [f32; 8]) {
        unsafe { _mm256_storeu_ps(a.as_mut_ptr(), v) }
    }
    #[inline(always)]
    pub fn add(a: V, b: V) -> V {
        unsafe { _mm256_add_ps(a, b) }
    }
    #[inline(always)]
    pub fn sub(a: V, b: V) -> V {
        unsafe { _mm256_sub_ps(a, b) }
    }
    #[inline(always)]
    pub fn mul(a: V, b: V) -> V {
        unsafe { _mm256_mul_ps(a, b) }
    }
    #[inline(always)]
    pub fn select(m: &[u32; 8], a: V, b: V) -> V {
        unsafe { _mm256_blendv_ps(b, a, _mm256_loadu_ps(m.as_ptr() as *const f32)) }
    }
    #[inline(always)]
    pub fn to_u32_rounded(v: V, lo: f32, hi: f32) -> [u32; 8] {
        let mut r = [0u32; 8];
        unsafe {
            let a = _mm256_add_ps(
                _mm256_min_ps(_mm256_max_ps(v, _mm256_set1_ps(lo)), _mm256_set1_ps(hi)),
                _mm256_set1_ps(0.5),
            );
            _mm256_storeu_si256(r.as_mut_ptr() as *mut __m256i, _mm256_cvttps_epi32(a));
        }
        r
    }
}

#[cfg(all(target_arch = "x86_64", not(target_feature = "avx")))]
mod imp {
    use std::arch::x86_64::*;
    pub type V = (__m128, __m128);
    // SAFETY (all): SSE2 is part of the x86-64 baseline; loads and stores go through arrays.
    #[inline(always)]
    pub fn splat(v: f32) -> V {
        unsafe { (_mm_set1_ps(v), _mm_set1_ps(v)) }
    }
    #[inline(always)]
    pub fn load(a: &[f32; 8]) -> V {
        unsafe { (_mm_loadu_ps(a.as_ptr()), _mm_loadu_ps(a.as_ptr().add(4))) }
    }
    #[inline(always)]
    pub fn store(v: V, a: &mut [f32; 8]) {
        unsafe {
            _mm_storeu_ps(a.as_mut_ptr(), v.0);
            _mm_storeu_ps(a.as_mut_ptr().add(4), v.1);
        }
    }
    #[inline(always)]
    pub fn add(a: V, b: V) -> V {
        unsafe { (_mm_add_ps(a.0, b.0), _mm_add_ps(a.1, b.1)) }
    }
    #[inline(always)]
    pub fn sub(a: V, b: V) -> V {
        unsafe { (_mm_sub_ps(a.0, b.0), _mm_sub_ps(a.1, b.1)) }
    }
    #[inline(always)]
    pub fn mul(a: V, b: V) -> V {
        unsafe { (_mm_mul_ps(a.0, b.0), _mm_mul_ps(a.1, b.1)) }
    }
    #[inline(always)]
    pub fn select(m: &[u32; 8], a: V, b: V) -> V {
        unsafe {
            let p = m.as_ptr() as *const f32;
            let (m0, m1) = (_mm_loadu_ps(p), _mm_loadu_ps(p.add(4)));
            (
                _mm_or_ps(_mm_and_ps(m0, a.0), _mm_andnot_ps(m0, b.0)),
                _mm_or_ps(_mm_and_ps(m1, a.1), _mm_andnot_ps(m1, b.1)),
            )
        }
    }
    #[inline(always)]
    pub fn to_u32_rounded(v: V, lo: f32, hi: f32) -> [u32; 8] {
        let mut r = [0u32; 8];
        unsafe {
            let (l, h, half) = (_mm_set1_ps(lo), _mm_set1_ps(hi), _mm_set1_ps(0.5));
            let a = _mm_add_ps(_mm_min_ps(_mm_max_ps(v.0, l), h), half);
            let b = _mm_add_ps(_mm_min_ps(_mm_max_ps(v.1, l), h), half);
            _mm_storeu_si128(r.as_mut_ptr() as *mut __m128i, _mm_cvttps_epi32(a));
            _mm_storeu_si128(r.as_mut_ptr().add(4) as *mut __m128i, _mm_cvttps_epi32(b));
        }
        r
    }
}

#[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
mod imp {
    pub type V = [f32; 8];
    #[inline(always)]
    pub fn splat(v: f32) -> V {
        [v; 8]
    }
    #[inline(always)]
    pub fn load(a: &[f32; 8]) -> V {
        *a
    }
    #[inline(always)]
    pub fn store(v: V, a: &mut [f32; 8]) {
        *a = v;
    }
    #[inline(always)]
    fn zip(a: V, b: V, f: impl Fn(f32, f32) -> f32) -> V {
        std::array::from_fn(|k| f(a[k], b[k]))
    }
    #[inline(always)]
    pub fn add(a: V, b: V) -> V {
        zip(a, b, |x, y| x + y)
    }
    #[inline(always)]
    pub fn sub(a: V, b: V) -> V {
        zip(a, b, |x, y| x - y)
    }
    #[inline(always)]
    pub fn mul(a: V, b: V) -> V {
        zip(a, b, |x, y| x * y)
    }
    #[inline(always)]
    pub fn select(m: &[u32; 8], a: V, b: V) -> V {
        std::array::from_fn(|k| if m[k] != 0 { a[k] } else { b[k] })
    }
    #[inline(always)]
    pub fn to_u32_rounded(v: V, lo: f32, hi: f32) -> [u32; 8] {
        std::array::from_fn(|k| (v[k].max(lo).min(hi) + 0.5) as u32)
    }
}

#[derive(Clone, Copy)]
pub struct F8(imp::V);

impl F8 {
    #[inline(always)]
    pub fn splat(v: f32) -> Self {
        F8(imp::splat(v))
    }

    #[inline(always)]
    pub fn from_array(a: [f32; L]) -> Self {
        F8(imp::load(&a))
    }

    /// The first L values of `s`.
    #[inline(always)]
    pub fn load(s: &[f32]) -> Self {
        F8(imp::load(s[..L].try_into().unwrap()))
    }

    #[inline(always)]
    pub fn store(self, s: &mut [f32]) {
        imp::store(self.0, (&mut s[..L]).try_into().unwrap())
    }

    /// Lane k from `a` where `m[k]` is all ones, else from `b`.
    #[inline(always)]
    pub fn select(m: &[u32; L], a: Self, b: Self) -> Self {
        F8(imp::select(m, a.0, b.0))
    }

    /// Clamped to [lo, hi] and rounded half up to a whole number. For lo >= 1 and hi < 2^23 the
    /// same as `x.round().clamp(lo, hi) as u32`: x + 0.5 is exact there.
    #[inline(always)]
    pub fn to_u32_rounded(self, lo: f32, hi: f32) -> [u32; L] {
        imp::to_u32_rounded(self.0, lo, hi)
    }
}

impl Add for F8 {
    type Output = F8;
    #[inline(always)]
    fn add(self, o: F8) -> F8 {
        F8(imp::add(self.0, o.0))
    }
}

impl Sub for F8 {
    type Output = F8;
    #[inline(always)]
    fn sub(self, o: F8) -> F8 {
        F8(imp::sub(self.0, o.0))
    }
}

impl Mul for F8 {
    type Output = F8;
    #[inline(always)]
    fn mul(self, o: F8) -> F8 {
        F8(imp::mul(self.0, o.0))
    }
}
