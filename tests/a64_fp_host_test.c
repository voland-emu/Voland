/**
 * Host check of the soft-float library (core/cpu/a64/fp.c), native builds
 * only. The host's IEEE 754 arithmetic (SSE on x86-64, the FPU on AArch64)
 * computes the same operations in all four rounding modes; results must
 * match bit for bit and the exception flags must agree.
 *
 * What the host cannot judge, and is skipped here (a64_fp_test.c covers it
 * with hand-checked vectors):
 *   - NaN results: hosts pick NaN payloads by their own rules, so only
 *     "both are NaN" is checked.
 *   - FZ, DN, and the input-denormal flag: no portable host equivalent.
 *   - UFC when the rounded result is the smallest normal: Arm detects
 *     tininess before rounding, x86 after, and that is exactly where they
 *     differ.
 *   - Flags of a fused multiply-add with a NaN operand (hosts disagree on
 *     0 * infinity + quiet NaN).
 *   - Conversions to integers outside the target range (x86 returns its
 *     "integer indefinite" instead of saturating), and half precision when
 *     the compiler has no _Float16. AHP has no host equivalent.
 *
 * Usage: a64_fp_host_test [--seed N] [--iterations N]  (per op, mode, size)
 */
#define CHECK_NAME "a64_fp_host_test"
#include "check.h"

#include <fenv.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cpu/a64/fp.h"

#if (defined(__x86_64__) || defined(__aarch64__)) && !defined(__EMSCRIPTEN__) && \
    defined(FE_UPWARD) && defined(FE_DOWNWARD) && defined(FE_TOWARDZERO)
#define FP_HOST_CHECK 1
#endif

#ifdef FP_HOST_CHECK

#define DEFAULT_ITERATIONS 40000u
#define DEFAULT_SEED 1u

static uint64_t rng_state;
static uint64_t rng(void) {
  rng_state ^= rng_state >> 12;
  rng_state ^= rng_state << 25;
  rng_state ^= rng_state >> 27;
  return rng_state * UINT64_C(0x2545F4914F6CDD1D);
}

typedef struct Format {
  unsigned frac_bits, exp_bits;
} Format;
static const Format F32 = {23, 8};
static const Format F64 = {52, 11};

static uint64_t exp_max(const Format *f) { return (1u << f->exp_bits) - 1u; }
static uint64_t frac_mask(const Format *f) { return ((uint64_t)1 << f->frac_bits) - 1u; }
static uint64_t make(const Format *f, uint64_t sign, uint64_t e, uint64_t frac) {
  return (sign << (f->frac_bits + f->exp_bits)) | (e << f->frac_bits) | (frac & frac_mask(f));
}
static uint64_t exp_of(const Format *f, uint64_t bits) { return (bits >> f->frac_bits) & exp_max(f); }
static bool is_nan(const Format *f, uint64_t bits) {
  return exp_of(f, bits) == exp_max(f) && (bits & frac_mask(f)) != 0;
}

/* Few-bit fractions make exact and halfway cases likely. */
static uint64_t gen_frac(const Format *f) {
  switch (rng() % 4) {
    case 0: return rng() & frac_mask(f) & ~(frac_mask(f) >> (rng() % (f->frac_bits + 1u)));
    case 1: return frac_mask(f) - (rng() % 4);
    default: return rng();
  }
}

/* Edge-weighted operands. `near` (when nonzero) is an operand to stay close
 * to, for cancellation and overlapping-exponent cases. */
static uint64_t gen(const Format *f, uint64_t near) {
  const uint64_t sign = rng() & 1u;
  const uint64_t max_e = exp_max(f);
  switch (rng() % 20) {
    case 0: return make(f, sign, 0, 0);
    case 1: return make(f, sign, 0, gen_frac(f));
    case 2: return make(f, sign, max_e, 0);
    case 3: return make(f, sign, max_e, (rng() | ((uint64_t)1 << (f->frac_bits - 1))));
    case 4: return make(f, sign, max_e, (rng() & (frac_mask(f) >> 1)) | 1u);
    case 5: return make(f, sign, max_e - 1 - rng() % 3, gen_frac(f));
    case 6: return make(f, sign, 1 + rng() % 3, gen_frac(f));
    case 7: case 8: case 9: case 10:
      if (near != 0 && !is_nan(f, near)) {
        uint64_t e = exp_of(f, near) + rng() % 5;
        e = e < 2 ? 1 : e - 2;
        if (e >= max_e) e = max_e - 1;
        const uint64_t frac = (rng() & 1u) ? ((near & frac_mask(f)) ^ (rng() & 7u)) : gen_frac(f);
        return make(f, sign, e, frac);
      }
      return make(f, sign, 1 + rng() % (max_e - 1), gen_frac(f));
    case 11: {  /* moderate exponents, where products neither overflow nor underflow */
      const uint64_t bias = max_e / 2;
      return make(f, sign, bias - 20 + rng() % 40, gen_frac(f));
    }
    default: return make(f, sign, 1 + rng() % (max_e - 1), gen_frac(f));
  }
}

typedef enum Op { OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_SQRT, OP_FMA, OP_COUNT } Op;
static const char *const OP_NAMES[OP_COUNT] = {"add", "sub", "mul", "div", "sqrt", "fma"};

static const int HOST_MODES[4] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
static const uint32_t ARM_MODES[4] = {A64_FP_RMODE_NEAREST, A64_FP_RMODE_PLUS_INF,
                                      A64_FP_RMODE_MINUS_INF, A64_FP_RMODE_ZERO};

static uint32_t host_flags(void) {
  uint32_t flags = 0;
  if (fetestexcept(FE_INVALID)) flags |= A64_FPSR_IOC;
  if (fetestexcept(FE_DIVBYZERO)) flags |= A64_FPSR_DZC;
  if (fetestexcept(FE_OVERFLOW)) flags |= A64_FPSR_OFC;
  if (fetestexcept(FE_UNDERFLOW)) flags |= A64_FPSR_UFC;
  if (fetestexcept(FE_INEXACT)) flags |= A64_FPSR_IXC;
  return flags;
}

static uint64_t host32(Op op, uint64_t a, uint64_t b, uint64_t c) {
  volatile float x, y, z, r;
  uint32_t ua = (uint32_t)a, ub = (uint32_t)b, uc = (uint32_t)c, ur;
  float fx, fy, fz;
  memcpy(&fx, &ua, 4);
  memcpy(&fy, &ub, 4);
  memcpy(&fz, &uc, 4);
  x = fx;
  y = fy;
  z = fz;
  switch (op) {
    case OP_ADD: r = x + y; break;
    case OP_SUB: r = x - y; break;
    case OP_MUL: r = x * y; break;
    case OP_DIV: r = x / y; break;
    case OP_SQRT: r = sqrtf(x); break;
    default: r = fmaf(x, y, z); break;
  }
  const float fr = r;
  memcpy(&ur, &fr, 4);
  return ur;
}

static uint64_t host64(Op op, uint64_t a, uint64_t b, uint64_t c) {
  volatile double x, y, z, r;
  double fx, fy, fz;
  uint64_t ur;
  memcpy(&fx, &a, 8);
  memcpy(&fy, &b, 8);
  memcpy(&fz, &c, 8);
  x = fx;
  y = fy;
  z = fz;
  switch (op) {
    case OP_ADD: r = x + y; break;
    case OP_SUB: r = x - y; break;
    case OP_MUL: r = x * y; break;
    case OP_DIV: r = x / y; break;
    case OP_SQRT: r = sqrt(x); break;
    default: r = fma(x, y, z); break;
  }
  const double fr = r;
  memcpy(&ur, &fr, 8);
  return ur;
}

/* The library computes addend + a * b; the host fma(a, b, addend). */
static uint64_t lib(bool dbl, Op op, uint64_t a, uint64_t b, uint64_t c, A64_FP_Env *env) {
  if (dbl) {
    switch (op) {
      case OP_ADD: return a64_fp64_add(a, b, env);
      case OP_SUB: return a64_fp64_sub(a, b, env);
      case OP_MUL: return a64_fp64_mul(a, b, env);
      case OP_DIV: return a64_fp64_div(a, b, env);
      case OP_SQRT: return a64_fp64_sqrt(a, env);
      default: return a64_fp64_muladd(c, a, b, env);
    }
  }
  const uint32_t x = (uint32_t)a, y = (uint32_t)b, z = (uint32_t)c;
  switch (op) {
    case OP_ADD: return a64_fp32_add(x, y, env);
    case OP_SUB: return a64_fp32_sub(x, y, env);
    case OP_MUL: return a64_fp32_mul(x, y, env);
    case OP_DIV: return a64_fp32_div(x, y, env);
    case OP_SQRT: return a64_fp32_sqrt(x, env);
    default: return a64_fp32_muladd(z, x, y, env);
  }
}

static unsigned long long failures;

static void run(bool dbl, Op op, unsigned mode, uint32_t iterations) {
  const Format *f = dbl ? &F64 : &F32;
  const uint64_t min_normal_magnitude = make(f, 0, 1, 0);
  const uint64_t magnitude_mask = ((uint64_t)1 << (f->frac_bits + f->exp_bits)) - 1u;
  for (uint32_t i = 0; i < iterations; i++) {
    const uint64_t a = gen(f, 0);
    const uint64_t b = gen(f, a);
    uint64_t c = gen(f, 0);
    if (op == OP_FMA && (rng() & 1u)) {  /* an addend near the product, for cancellation */
      A64_FP_Env scratch = {0, 0};
      const uint64_t p = lib(dbl, OP_MUL, a, b, 0, &scratch);
      c = gen(f, p) ^ ((uint64_t)(rng() & 1u) << (f->frac_bits + f->exp_bits));
    }

    feclearexcept(FE_ALL_EXCEPT);
    fesetround(HOST_MODES[mode]);
    const uint64_t expect = dbl ? host64(op, a, b, c) : host32(op, a, b, c);
    const uint32_t expect_flags = host_flags();
    fesetround(FE_TONEAREST);

    A64_FP_Env env = {ARM_MODES[mode] << A64_FPCR_RMODE_SHIFT, 0};
    const uint64_t got = lib(dbl, op, a, b, c, &env);

    bool ok;
    uint32_t compare_mask = A64_FPSR_IOC | A64_FPSR_DZC | A64_FPSR_OFC | A64_FPSR_UFC | A64_FPSR_IXC;
    const bool any_nan_input = is_nan(f, a) || (op != OP_SQRT && is_nan(f, b)) ||
                               (op == OP_FMA && is_nan(f, c));
    if (is_nan(f, expect)) {
      ok = is_nan(f, got);
    } else {
      ok = got == expect;
    }
    if ((expect & magnitude_mask) == min_normal_magnitude) compare_mask &= ~A64_FPSR_UFC;
    if (op == OP_FMA && any_nan_input) compare_mask = 0;
    if ((env.flags & compare_mask) != (expect_flags & compare_mask)) ok = false;
    if (!ok) {
      if (failures < 20) {
        fprintf(stderr,
                "[" CHECK_NAME "] MISMATCH %s%s mode %u: a=%#" PRIx64 " b=%#" PRIx64 " c=%#" PRIx64
                " host=%#" PRIx64 " flags %#x, lib=%#" PRIx64 " flags %#x\n",
                OP_NAMES[op], dbl ? "64" : "32", mode, a, b, c, expect, expect_flags, got,
                env.flags);
      }
      failures++;
    }
  }
}


/* ------------------------------------------------------------------ */
/* FP-3: conversions and rounding to integral.                          */
/* ------------------------------------------------------------------ */

static void report(const char *what, unsigned mode, uint64_t input, uint64_t extra, uint64_t want,
                   uint32_t want_flags, uint64_t got, uint32_t got_flags) {
  if (failures < 20) {
    fprintf(stderr,
            "[" CHECK_NAME "] MISMATCH %s mode %u: in=%#" PRIx64 " extra=%#" PRIx64 " host=%#" PRIx64
            " flags %#x, lib=%#" PRIx64 " flags %#x\n",
            what, mode, input, extra, want, want_flags, got, got_flags);
  }
  failures++;
}

static double as_double(bool dbl, uint64_t bits) {
  if (dbl) {
    double d;
    memcpy(&d, &bits, 8);
    return d;
  }
  float f;
  const uint32_t u = (uint32_t)bits;
  memcpy(&f, &u, 4);
  return f;
}

static uint64_t bits_of(bool dbl, double value) {
  if (dbl) {
    uint64_t u;
    memcpy(&u, &value, 8);
    return u;
  }
  const float f = (float)value;  /* exact: callers pass float-representable values */
  uint32_t u;
  memcpy(&u, &f, 4);
  return u;
}

/* FRINT{N,P,M,Z} against nearbyint under the matching mode; FRINTX against
 * rint (whose FE_INEXACT is FRINTX's IXC); FRINTA against round(). Only
 * result bits are compared, except FRINTX's IXC. */
static void run_round_int(bool dbl, unsigned mode, uint32_t iterations) {
  const Format *f = dbl ? &F64 : &F32;
  for (uint32_t i = 0; i < iterations; i++) {
    uint64_t a = gen(f, 0);
    if (rng() & 1u) {  /* values near integers and halves */
      const double base = (double)(int64_t)(rng() % 2000u) - 1000.0;
      const double offsets[] = {0.0, 0.5, 0.25, 0.75, 0.4999999, 0.5000001};
      a = bits_of(dbl, base + offsets[rng() % 6]);
    }
    const double x = as_double(dbl, a);
    const bool ties_away = (rng() % 3u) == 0;
    const bool exact = !ties_away && (rng() & 1u);
    volatile double vx = x;
    double r;
    feclearexcept(FE_ALL_EXCEPT);
    fesetround(HOST_MODES[mode]);
    if (dbl) {
      r = ties_away ? round(vx) : (exact ? rint(vx) : nearbyint(vx));
    } else {
      volatile float fx = (float)vx;
      r = ties_away ? roundf(fx) : (exact ? rintf(fx) : nearbyintf(fx));
    }
    const bool host_inexact = fetestexcept(FE_INEXACT) != 0;
    fesetround(FE_TONEAREST);
    const uint64_t want = bits_of(dbl, r);
    A64_FP_Env env = {0, 0};
    const uint32_t rounding = ties_away ? A64_FP_ROUND_TIES_AWAY : ARM_MODES[mode];
    const uint64_t got = dbl ? a64_fp64_round_int(a, rounding, exact, &env)
                             : a64_fp32_round_int((uint32_t)a, rounding, exact, &env);
    bool ok = is_nan(f, want) ? is_nan(f, got) : got == want;
    if (exact && !is_nan(f, a) && (((env.flags & A64_FPSR_IXC) != 0) != host_inexact)) ok = false;
    if (!ok) report(dbl ? "frint64" : "frint32", mode, a, rounding, want, host_inexact, got, env.flags);
  }
}

/* FP to integer and fixed point: the host rounds (nearbyint/round/trunc)
 * and the integer is checked inside its range only (x86 does not saturate);
 * IXC must agree. Saturation is covered by a64_fp_test. */
static void run_to_fixed(bool dbl, unsigned mode, uint32_t iterations) {
  const Format *f = dbl ? &F64 : &F32;
  for (uint32_t i = 0; i < iterations; i++) {
    uint64_t a = gen(f, 0);
    const uint32_t int_bits = (rng() & 1u) ? 64u : 32u;
    const bool is_unsigned = (rng() & 1u) != 0;
    const uint32_t fbits = (rng() & 1u) ? 0u : (uint32_t)(1u + rng() % int_bits);
    const bool ties_away = (rng() % 4u) == 0;
    if (rng() & 1u) {
      const double offsets[] = {0.0, 0.5, 0.25, 0.75, -0.5, -0.25};
      a = bits_of(dbl, ldexp((double)(int64_t)(rng() % 200000u) - 100000.0 + offsets[rng() % 6],
                             -(int)fbits));
    }
    if (is_nan(f, a)) continue;
    const double scaled = ldexp(as_double(dbl, a), (int)fbits);  /* exact: double has the range */
    if (!isfinite(scaled)) continue;
    volatile double vs = scaled;
    fesetround(HOST_MODES[mode]);
    const double r = ties_away ? round(vs) : nearbyint(vs);
    fesetround(FE_TONEAREST);
    const double lo = is_unsigned ? 0.0 : -ldexp(1.0, (int)int_bits - 1);
    const double hi = is_unsigned ? ldexp(1.0, (int)int_bits) : ldexp(1.0, (int)int_bits - 1);
    if (!(r >= lo && r < hi)) continue;  /* saturates */
    uint64_t want;
    if (r < 0) {
      want = (uint64_t)0 - (uint64_t)(-r);
    } else {
      want = (uint64_t)r;
    }
    if (int_bits == 32u) want &= 0xFFFFFFFFu;
    const uint32_t want_flags = r != scaled ? A64_FPSR_IXC : 0u;
    A64_FP_Env env = {0, 0};
    const uint32_t rounding = ties_away ? A64_FP_ROUND_TIES_AWAY : ARM_MODES[mode];
    const uint64_t got = dbl ? a64_fp64_to_fixed(a, fbits, int_bits, is_unsigned, rounding, &env)
                             : a64_fp32_to_fixed((uint32_t)a, fbits, int_bits, is_unsigned, rounding, &env);
    if (got != want || env.flags != want_flags) {
      report(dbl ? "fcvt-to-int64" : "fcvt-to-int32", mode, a,
             ((uint64_t)fbits << 16) | (int_bits << 1) | is_unsigned, want, want_flags, got, env.flags);
    }
  }
}

/* Integer and fixed point to FP: the host's conversion under the mode,
 * then an exact scaling by 2^-fbits. */
static uint64_t gen_integer(void) {
  switch (rng() % 6u) {
    case 0: return rng() >> (rng() % 64u);
    case 1: return (uint64_t)0 - (rng() >> (rng() % 64u));
    case 2: return ((uint64_t)1 << (rng() % 64u)) + (rng() % 3u) - 1u;
    case 3: return (rng() | 1u) << (rng() % 40u);  /* long runs: ties in single precision */
    default: return rng();
  }
}

static void run_from_fixed(bool dbl, unsigned mode, uint32_t iterations) {
  for (uint32_t i = 0; i < iterations; i++) {
    const uint32_t int_bits = (rng() & 1u) ? 64u : 32u;
    const bool is_unsigned = (rng() & 1u) != 0;
    const uint32_t fbits = (rng() & 1u) ? 0u : (uint32_t)(1u + rng() % int_bits);
    uint64_t value = gen_integer();
    if (int_bits == 32u) value &= 0xFFFFFFFFu;
    feclearexcept(FE_ALL_EXCEPT);
    fesetround(HOST_MODES[mode]);
    uint64_t want;
    if (dbl) {
      volatile double d;
      if (int_bits == 64u) {
        d = is_unsigned ? (double)value : (double)(int64_t)value;
      } else {
        d = is_unsigned ? (double)(uint32_t)value : (double)(int32_t)(uint32_t)value;
      }
      const double scaled = ldexp(d, -(int)fbits);
      memcpy(&want, &scaled, 8);
    } else {
      volatile float s;
      if (int_bits == 64u) {
        s = is_unsigned ? (float)value : (float)(int64_t)value;
      } else {
        s = is_unsigned ? (float)(uint32_t)value : (float)(int32_t)(uint32_t)value;
      }
      const float scaled = ldexpf(s, -(int)fbits);
      uint32_t u;
      memcpy(&u, &scaled, 4);
      want = u;
    }
    const uint32_t want_flags = fetestexcept(FE_INEXACT) ? A64_FPSR_IXC : 0u;
    fesetround(FE_TONEAREST);
    A64_FP_Env env = {ARM_MODES[mode] << A64_FPCR_RMODE_SHIFT, 0};
    const uint64_t got = dbl ? a64_fixed_to_fp64(value, fbits, int_bits, is_unsigned, &env)
                             : a64_fixed_to_fp32(value, fbits, int_bits, is_unsigned, &env);
    if (got != want || env.flags != want_flags) {
      report(dbl ? "cvtf64" : "cvtf32", mode, value, ((uint64_t)fbits << 16) | (int_bits << 1) | is_unsigned,
             want, want_flags, got, env.flags);
    }
  }
}

/* FCVT between single and double (widening is exact; narrowing rounds). */
static void run_fcvt_sd(unsigned mode, uint32_t iterations) {
  const uint64_t min_normal32 = make(&F32, 0, 1, 0);
  for (uint32_t i = 0; i < iterations; i++) {
    const bool narrow = (rng() & 1u) != 0;
    uint64_t a = narrow ? gen(&F64, 0) : gen(&F32, 0);
    if (narrow && (rng() & 1u)) {  /* doubles in or near single's range */
      a = make(&F64, rng() & 1u, 1023u - 160u + rng() % 300u, rng());
    }
    feclearexcept(FE_ALL_EXCEPT);
    fesetround(HOST_MODES[mode]);
    uint64_t want;
    if (narrow) {
      double d;
      memcpy(&d, &a, 8);
      volatile double vd = d;
      const float r = (float)vd;
      uint32_t u;
      memcpy(&u, &r, 4);
      want = u;
    } else {
      float s;
      const uint32_t u = (uint32_t)a;
      memcpy(&s, &u, 4);
      volatile float vs = s;
      const double r = (double)vs;
      memcpy(&want, &r, 8);
    }
    const uint32_t want_flags = host_flags();
    fesetround(FE_TONEAREST);
    A64_FP_Env env = {ARM_MODES[mode] << A64_FPCR_RMODE_SHIFT, 0};
    const uint64_t got = narrow ? a64_fp64_to_fp32(a, &env) : a64_fp32_to_fp64((uint32_t)a, &env);
    const Format *to = narrow ? &F32 : &F64;
    bool ok = is_nan(to, want) ? is_nan(to, got) : got == want;
    uint32_t mask = A64_FPSR_IOC | A64_FPSR_OFC | A64_FPSR_UFC | A64_FPSR_IXC;
    if (narrow && (want & 0x7FFFFFFFu) == min_normal32) mask &= ~A64_FPSR_UFC;
    if ((env.flags & mask) != (want_flags & mask)) ok = false;
    if (!ok) report(narrow ? "fcvt-d-to-s" : "fcvt-s-to-d", mode, a, 0, want, want_flags, got, env.flags);
  }
}

#ifdef __FLT16_MAX__
/* FCVT to and from IEEE half precision (AHP = 0) through the compiler's
 * _Float16. The compiler's conversions honour the rounding mode and raise
 * the IEEE flags; widening from half is exact. */
static const Format F16 = {10, 5};
__extension__ typedef _Float16 Host_Half; /* GCC/Clang extension; -Wpedantic otherwise */

static void run_fcvt_half(unsigned mode, uint32_t iterations) {
  const uint64_t min_normal16 = make(&F16, 0, 1, 0);
  for (uint32_t i = 0; i < iterations; i++) {
    const unsigned kind = (unsigned)(rng() % 3u);  /* 0: S->H, 1: D->H, 2: H->S and H->D */
    uint64_t a;
    if (kind == 2u) {
      a = gen(&F16, 0) & 0xFFFFu;
    } else if (rng() & 1u) {  /* in or near half's range */
      a = kind == 0u ? make(&F32, rng() & 1u, 127u - 30u + rng() % 50u, rng())
                     : make(&F64, rng() & 1u, 1023u - 30u + rng() % 50u, rng());
    } else {
      a = gen(kind == 0u ? &F32 : &F64, 0);
    }
    feclearexcept(FE_ALL_EXCEPT);
    fesetround(HOST_MODES[mode]);
    uint64_t want, want_wide = 0;
    if (kind == 0u) {
      float s;
      const uint32_t u = (uint32_t)a;
      memcpy(&s, &u, 4);
      volatile float vs = s;
      const Host_Half h = (Host_Half)vs;
      uint16_t hb;
      memcpy(&hb, &h, 2);
      want = hb;
    } else if (kind == 1u) {
      double d;
      memcpy(&d, &a, 8);
      volatile double vd = d;
      const Host_Half h = (Host_Half)vd;
      uint16_t hb;
      memcpy(&hb, &h, 2);
      want = hb;
    } else {
      Host_Half h;
      const uint16_t hb = (uint16_t)a;
      memcpy(&h, &hb, 2);
      volatile Host_Half vh = h;
      const float s = (float)vh;
      const double d = (double)vh;
      uint32_t u;
      memcpy(&u, &s, 4);
      want = u;
      memcpy(&want_wide, &d, 8);
    }
    const uint32_t want_flags = host_flags();
    fesetround(FE_TONEAREST);
    A64_FP_Env env = {ARM_MODES[mode] << A64_FPCR_RMODE_SHIFT, 0};
    uint64_t got, got_wide = 0;
    if (kind == 0u) {
      got = a64_fp32_to_fp16((uint32_t)a, &env);
    } else if (kind == 1u) {
      got = a64_fp64_to_fp16(a, &env);
    } else {
      got = a64_fp16_to_fp32((uint16_t)a, &env);
      got_wide = a64_fp16_to_fp64((uint16_t)a, &env);
    }
    const Format *to = kind == 2u ? &F32 : &F16;
    bool ok = is_nan(to, want) ? is_nan(to, got) : got == want;
    if (kind == 2u) ok = ok && (is_nan(&F64, want_wide) ? is_nan(&F64, got_wide) : got_wide == want_wide);
    uint32_t mask = A64_FPSR_IOC | A64_FPSR_OFC | A64_FPSR_UFC | A64_FPSR_IXC;
    if (kind != 2u && (want & 0x7FFFu) == min_normal16) mask &= ~A64_FPSR_UFC;
    if ((env.flags & mask) != (want_flags & mask)) ok = false;
    if (!ok) report(kind == 0u ? "fcvt-s-to-h" : (kind == 1u ? "fcvt-d-to-h" : "fcvt-h-to-sd"), mode, a, 0,
                    want, want_flags, got, env.flags);
  }
}
#define HALF_CHECKED 1
#else
#define HALF_CHECKED 0
#endif

/* ------------------------------------------------------------------ */
/* SIMD-2: FMULX, FRECPS, FRSQRTS and FCVTXN.                          */
/* ------------------------------------------------------------------ */

typedef enum Step_Op { STEP_MULX, STEP_RECPS, STEP_RSQRTS, STEP_OP_COUNT } Step_Op;
static const char *const STEP_NAMES[STEP_OP_COUNT] = {"fmulx", "frecps", "frsqrts"};

/* On operands that are neither NaN nor 0 * infinity: FMULX is a plain
 * product; FRECPS is fma(-a, b, 2); FRSQRTS is (3 - a*b) / 2, which the host
 * computes in one rounding as fma(-a, b / 2, 1.5) whenever halving b is
 * exact (b normal and not the smallest normal). */
static bool step_host(bool dbl, Step_Op op, uint64_t a, uint64_t b, uint64_t *out) {
  const Format *f = dbl ? &F64 : &F32;
  if (is_nan(f, a) || is_nan(f, b)) return false;
  const bool inf_a = exp_of(f, a) == exp_max(f), inf_b = exp_of(f, b) == exp_max(f);
  const uint64_t magnitude_mask = ((uint64_t)1 << (f->frac_bits + f->exp_bits)) - 1u;
  const bool zero_a = (a & magnitude_mask) == 0, zero_b = (b & magnitude_mask) == 0;
  if ((inf_a && zero_b) || (zero_a && inf_b)) return false;
  if (op == STEP_RSQRTS && exp_of(f, b) <= 1u) return false;
  if (dbl) {
    volatile double x, y, r;
    memcpy((double *)&x, &a, 8);
    memcpy((double *)&y, &b, 8);
    switch (op) {
      case STEP_MULX: r = x * y; break;
      case STEP_RECPS: r = fma(-x, y, 2.0); break;
      default: r = fma(-x, y / 2.0, 1.5); break;
    }
    const double fr = r;
    memcpy(out, &fr, 8);
  } else {
    volatile float x, y, r;
    uint32_t ua = (uint32_t)a, ub = (uint32_t)b, ur;
    memcpy((float *)&x, &ua, 4);
    memcpy((float *)&y, &ub, 4);
    switch (op) {
      case STEP_MULX: r = x * y; break;
      case STEP_RECPS: r = fmaf(-x, y, 2.0f); break;
      default: r = fmaf(-x, y / 2.0f, 1.5f); break;
    }
    const float fr = r;
    memcpy(&ur, &fr, 4);
    *out = ur;
  }
  return true;
}

static uint64_t step_lib(bool dbl, Step_Op op, uint64_t a, uint64_t b, A64_FP_Env *env) {
  if (dbl) {
    switch (op) {
      case STEP_MULX: return a64_fp64_mulx(a, b, env);
      case STEP_RECPS: return a64_fp64_recip_step(a, b, env);
      default: return a64_fp64_rsqrt_step(a, b, env);
    }
  }
  switch (op) {
    case STEP_MULX: return a64_fp32_mulx((uint32_t)a, (uint32_t)b, env);
    case STEP_RECPS: return a64_fp32_recip_step((uint32_t)a, (uint32_t)b, env);
    default: return a64_fp32_rsqrt_step((uint32_t)a, (uint32_t)b, env);
  }
}

static void run_steps(bool dbl, Step_Op op, unsigned mode, uint32_t iterations) {
  const Format *f = dbl ? &F64 : &F32;
  const uint64_t min_normal_magnitude = make(f, 0, 1, 0);
  const uint64_t magnitude_mask = ((uint64_t)1 << (f->frac_bits + f->exp_bits)) - 1u;
  const uint64_t one = make(f, 0, exp_max(f) / 2u, 0);
  for (uint32_t i = 0; i < iterations; i++) {
    uint64_t a = gen(f, 0), b = gen(f, a);
    if (op != STEP_MULX && (rng() & 1u)) {
      /* Products near 2 or 3, for cancellation: b near 1/a's neighbourhood. */
      a = gen(f, one);
      b = gen(f, one);
    }
    feclearexcept(FE_ALL_EXCEPT);
    fesetround(HOST_MODES[mode]);
    uint64_t want;
    const bool comparable = step_host(dbl, op, a, b, &want);
    const uint32_t want_flags = host_flags();
    fesetround(FE_TONEAREST);
    if (!comparable) continue;
    A64_FP_Env env = {ARM_MODES[mode] << A64_FPCR_RMODE_SHIFT, 0};
    const uint64_t got = step_lib(dbl, op, a, b, &env);
    uint32_t mask = A64_FPSR_IOC | A64_FPSR_DZC | A64_FPSR_OFC | A64_FPSR_UFC | A64_FPSR_IXC;
    if ((want & magnitude_mask) == min_normal_magnitude) mask &= ~A64_FPSR_UFC;
    const bool ok = got == want && (env.flags & mask) == (want_flags & mask);
    if (!ok) report(STEP_NAMES[op], mode, a, b, want, want_flags, got, env.flags);
  }
}

/* FCVTXN rounds to odd: the host truncates (round toward zero) and the
 * lowest bit is set when the conversion was inexact. */
static void run_fcvtxn(uint32_t iterations) {
  for (uint32_t i = 0; i < iterations; i++) {
    uint64_t a = gen(&F64, 0);
    if (rng() & 1u) a = make(&F64, rng() & 1u, 1023u - 160u + rng() % 300u, rng());
    if (is_nan(&F64, a)) continue;
    feclearexcept(FE_ALL_EXCEPT);
    fesetround(FE_TOWARDZERO);
    double d;
    memcpy(&d, &a, 8);
    volatile double vd = d;
    const float r = (float)vd;
    const uint32_t host = host_flags();
    fesetround(FE_TONEAREST);
    uint32_t u;
    memcpy(&u, &r, 4);
    if (host & A64_FPSR_IXC) u |= 1u;
    A64_FP_Env env = {0, 0};
    const uint32_t got = a64_fp64_to_fp32_round_odd(a, &env);
    const uint32_t mask = A64_FPSR_IOC | A64_FPSR_OFC | A64_FPSR_IXC;
    if (got != u || (env.flags & mask) != (host & mask)) report("fcvtxn", 0, a, 0, u, host, got, env.flags);
  }
}

int main(int argc, char **argv) {
  uint64_t seed = DEFAULT_SEED;
  uint32_t iterations = DEFAULT_ITERATIONS;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (strcmp(argv[i], "--seed") == 0) seed = strtoull(argv[i + 1], NULL, 0);
    if (strcmp(argv[i], "--iterations") == 0) iterations = (uint32_t)strtoul(argv[i + 1], NULL, 0);
  }
  rng_state = seed * UINT64_C(0x9E3779B97F4A7C15) + 1u;
  for (int dbl = 0; dbl < 2; dbl++) {
    for (int op = 0; op < OP_COUNT; op++) {
      for (unsigned mode = 0; mode < 4; mode++) run(dbl != 0, (Op)op, mode, iterations);
    }
  }
  for (unsigned mode = 0; mode < 4; mode++) {
    for (int dbl = 0; dbl < 2; dbl++) {
      run_round_int(dbl != 0, mode, iterations);
      run_to_fixed(dbl != 0, mode, iterations);
      run_from_fixed(dbl != 0, mode, iterations);
    }
    run_fcvt_sd(mode, iterations);
    for (int dbl = 0; dbl < 2; dbl++) {
      for (int op = 0; op < STEP_OP_COUNT; op++) run_steps(dbl != 0, (Step_Op)op, mode, iterations);
    }
#if HALF_CHECKED
    run_fcvt_half(mode, iterations);
#endif
  }
  run_fcvtxn(iterations);
  if (failures != 0) {
    fprintf(stderr, "[" CHECK_NAME "] FAIL: %llu mismatches\n", failures);
    return 1;
  }
  printf("[" CHECK_NAME "] ok (seed %" PRIu64 ", %u per op, mode and size%s)\n", seed, iterations,
         HALF_CHECKED ? "" : "; half precision skipped: no _Float16");
  return 0;
}

#else

int main(void) {
  printf("[" CHECK_NAME "] skipped: no host IEEE 754 environment to compare with\n");
  return 0;
}

#endif
