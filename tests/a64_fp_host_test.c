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
  if (failures != 0) {
    fprintf(stderr, "[" CHECK_NAME "] FAIL: %llu mismatches\n", failures);
    return 1;
  }
  printf("[" CHECK_NAME "] ok (seed %" PRIu64 ", %u per op, mode and size)\n", seed, iterations);
  return 0;
}

#else

int main(void) {
  printf("[" CHECK_NAME "] skipped: no host IEEE 754 environment to compare with\n");
  return 0;
}

#endif
