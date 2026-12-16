/**
 * Hand-checked vectors for the soft-float library (core/cpu/a64/fp.c).
 * Each expected value and flag set was worked out from the Arm ARM
 * pseudocode (FPRound, FPProcessNaNs, FPMulAdd, FPMax, FPMaxNum,
 * FPCompare), not produced by the library. They cover what the host
 * comparison (a64_fp_host_test) cannot: FZ, DN, the order NaNs are chosen
 * in, tininess before rounding, min/max and compares.
 */
#define CHECK_NAME "a64_fp_test"
#include "check.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>

#include "cpu/a64/fp.h"

typedef enum Op {
  ADD, SUB, MUL, DIV, SQRT, MULADD, MAX, MIN, MAXNM, MINNM, CMP, CMPE
} Op;

typedef struct Fp_Case {
  int line;
  Op op;
  bool dbl;
  uint32_t fpcr;
  uint64_t a, b, c;  /* MULADD: c + a * b */
  uint64_t expect;   /* CMP, CMPE: NZCV in bits [31:28] */
  uint32_t flags;
} Fp_Case;

#define RN (A64_FP_RMODE_NEAREST << A64_FPCR_RMODE_SHIFT)
#define RP (A64_FP_RMODE_PLUS_INF << A64_FPCR_RMODE_SHIFT)
#define RM (A64_FP_RMODE_MINUS_INF << A64_FPCR_RMODE_SHIFT)
#define RZ (A64_FP_RMODE_ZERO << A64_FPCR_RMODE_SHIFT)
#define FZ A64_FPCR_FZ
#define DN A64_FPCR_DN

#define IOC A64_FPSR_IOC
#define DZC A64_FPSR_DZC
#define OFC A64_FPSR_OFC
#define UFC A64_FPSR_UFC
#define IXC A64_FPSR_IXC
#define IDC A64_FPSR_IDC

/* Single precision. */
#define S_ONE 0x3F800000u
#define S_TWO 0x40000000u
#define S_THREE 0x40400000u
#define S_FOUR 0x40800000u
#define S_HALF 0x3F000000u
#define S_NEG_ONE 0xBF800000u
#define S_NEG_TWO 0xC0000000u
#define S_ZERO 0x00000000u
#define S_NEG_ZERO 0x80000000u
#define S_INF 0x7F800000u
#define S_NEG_INF 0xFF800000u
#define S_MAX 0x7F7FFFFFu
#define S_NEG_MAX 0xFF7FFFFFu
#define S_MIN_NORMAL 0x00800000u
#define S_MIN_DENORMAL 0x00000001u
#define S_DNAN A64_FP32_DEFAULT_NAN

/* Double precision. */
#define D_ONE UINT64_C(0x3FF0000000000000)
#define D_NEG_ONE UINT64_C(0xBFF0000000000000)
#define D_TWO UINT64_C(0x4000000000000000)
#define D_THREE UINT64_C(0x4008000000000000)
#define D_HALF UINT64_C(0x3FE0000000000000)
#define D_INF UINT64_C(0x7FF0000000000000)
#define D_MAX UINT64_C(0x7FEFFFFFFFFFFFFF)
#define D_MIN_DENORMAL UINT64_C(0x0000000000000001)

#define NZCV(v) ((uint64_t)(v) << A64_FP_NZCV_SHIFT)

#define S(op, fpcr, a, b, c, expect, flags) {__LINE__, op, false, fpcr, a, b, c, expect, flags}
#define D(op, fpcr, a, b, c, expect, flags) {__LINE__, op, true, fpcr, a, b, c, expect, flags}

static const Fp_Case CASES[] = {
  /* Exact results raise nothing. */
  S(ADD, RN, S_ONE, S_TWO, 0, S_THREE, 0),
  S(SUB, RN, S_ONE, S_THREE, 0, S_NEG_TWO, 0),
  S(MUL, RN, S_TWO, S_HALF, 0, S_ONE, 0),
  S(SQRT, RN, S_FOUR, 0, 0, S_TWO, 0),

  /* NaN choice: signaling NaNs first, then quiet ones, in operand order; a
   * signaling NaN is quieted and raises IOC; DN replaces every NaN result. */
  S(ADD, RN, 0x7FC00001u, 0x7F800002u, 0, 0x7FC00002u, IOC),
  S(ADD, RN, 0x7F800001u, 0x7F800002u, 0, 0x7FC00001u, IOC),
  S(ADD, RN, 0x7FC00001u, 0xFFC00002u, 0, 0x7FC00001u, 0),
  S(ADD, RN, S_ONE, 0xFFC00005u, 0, 0xFFC00005u, 0),
  S(MUL, RN, 0xFFC00005u, S_INF, 0, 0xFFC00005u, 0),
  S(ADD, RN | DN, 0x7FC00001u, S_ONE, 0, S_DNAN, 0),
  S(ADD, RN | DN, S_ONE, 0x7F800001u, 0, S_DNAN, IOC),
  S(SQRT, RN, 0xFF800003u, 0, 0, 0xFFC00003u, IOC),
  D(ADD, RN, UINT64_C(0x7FF0000000000001), D_ONE, 0, UINT64_C(0x7FF8000000000001), IOC),

  /* FPMulAdd: NaNs in the order addend, a, b; a quiet-NaN addend does not
   * hide 0 * infinity, which is invalid. */
  S(MULADD, RN, 0x7F80000Bu, S_ONE, 0x7FC0000Au, 0x7FC0000Bu, IOC),
  S(MULADD, RN, 0x7FC0000Bu, S_ONE, 0x7FC0000Au, 0x7FC0000Au, 0),
  S(MULADD, RN, S_ZERO, S_INF, 0x7FC0000Au, S_DNAN, IOC),
  S(MULADD, RN, S_ZERO, S_INF, S_ONE, S_DNAN, IOC),
  S(MULADD, RN, S_INF, S_ONE, S_NEG_INF, S_DNAN, IOC),
  S(MULADD, RN, S_INF, S_NEG_ONE, S_NEG_INF, S_NEG_INF, 0),
  /* Signed zeros: equal signs keep the sign, opposite signs give +0, or -0
   * when rounding toward minus infinity. */
  S(MULADD, RN, S_ONE, S_NEG_ZERO, S_NEG_ZERO, S_NEG_ZERO, 0),
  S(MULADD, RN, S_ONE, S_NEG_ZERO, S_ZERO, S_ZERO, 0),
  S(MULADD, RM, S_ONE, S_NEG_ZERO, S_ZERO, S_NEG_ZERO, 0),
  S(MULADD, RN, S_ONE, S_ONE, S_NEG_ONE, S_ZERO, 0),
  S(MULADD, RM, S_ONE, S_ONE, S_NEG_ONE, S_NEG_ZERO, 0),
  /* Fused: (1 + 2^-27)^2 - 1 = 2^-26 + 2^-54 exactly; an unfused multiply
   * would round the 2^-54 away. */
  D(MULADD, RN, UINT64_C(0x3FF0000002000000), UINT64_C(0x3FF0000002000000), D_NEG_ONE,
    UINT64_C(0x3E50000001000000), 0),

  S(ADD, RN, S_ZERO, S_NEG_ZERO, 0, S_ZERO, 0),
  S(ADD, RM, S_ZERO, S_NEG_ZERO, 0, S_NEG_ZERO, 0),
  S(ADD, RN, S_NEG_ZERO, S_NEG_ZERO, 0, S_NEG_ZERO, 0),
  S(SUB, RN, S_ONE, S_ONE, 0, S_ZERO, 0),
  S(SUB, RM, S_ONE, S_ONE, 0, S_NEG_ZERO, 0),
  S(ADD, RN, S_INF, S_NEG_INF, 0, S_DNAN, IOC),
  S(SUB, RN, S_INF, S_INF, 0, S_DNAN, IOC),
  S(SUB, RN, S_INF, S_NEG_INF, 0, S_INF, 0),

  /* Rounding modes: 1/3 = 0x3EAAAAAA.AAA... */
  S(DIV, RN, S_ONE, S_THREE, 0, 0x3EAAAAABu, IXC),
  S(DIV, RP, S_ONE, S_THREE, 0, 0x3EAAAAABu, IXC),
  S(DIV, RM, S_ONE, S_THREE, 0, 0x3EAAAAAAu, IXC),
  S(DIV, RZ, S_ONE, S_THREE, 0, 0x3EAAAAAAu, IXC),
  S(DIV, RM, S_NEG_ONE, S_THREE, 0, 0xBEAAAAABu, IXC),
  D(DIV, RN, D_ONE, D_THREE, 0, UINT64_C(0x3FD5555555555555), IXC),
  D(ADD, RN, UINT64_C(0x3FB999999999999A), UINT64_C(0x3FC999999999999A), 0,
    UINT64_C(0x3FD3333333333334), IXC),
  S(SQRT, RN, S_TWO, 0, 0, 0x3FB504F3u, IXC),
  D(SQRT, RN, D_TWO, 0, 0, UINT64_C(0x3FF6A09E667F3BCD), IXC),

  /* Division and square root special cases. */
  S(DIV, RN, S_ONE, S_ZERO, 0, S_INF, DZC),
  S(DIV, RN, S_NEG_ONE, S_ZERO, 0, S_NEG_INF, DZC),
  S(DIV, RN, S_INF, S_ZERO, 0, S_INF, 0),
  S(DIV, RN, S_ZERO, S_ZERO, 0, S_DNAN, IOC),
  S(DIV, RN, S_INF, S_NEG_INF, 0, S_DNAN, IOC),
  S(DIV, RN, S_ONE, S_NEG_INF, 0, S_NEG_ZERO, 0),
  S(SQRT, RN, S_NEG_ONE, 0, 0, S_DNAN, IOC),
  S(SQRT, RN, S_NEG_INF, 0, 0, S_DNAN, IOC),
  S(SQRT, RN, S_NEG_ZERO, 0, 0, S_NEG_ZERO, 0),
  S(SQRT, RN, S_INF, 0, 0, S_INF, 0),

  /* Overflow: to infinity or the largest finite number by mode and sign. */
  S(MUL, RN, S_MAX, S_TWO, 0, S_INF, OFC | IXC),
  S(MUL, RZ, S_MAX, S_TWO, 0, S_MAX, OFC | IXC),
  S(MUL, RM, S_MAX, S_TWO, 0, S_MAX, OFC | IXC),
  S(MUL, RP, S_MAX, S_TWO, 0, S_INF, OFC | IXC),
  S(MUL, RM, S_MAX, S_NEG_TWO, 0, S_NEG_INF, OFC | IXC),
  S(MUL, RP, S_MAX, S_NEG_TWO, 0, S_NEG_MAX, OFC | IXC),
  D(ADD, RN, D_MAX, D_MAX, 0, D_INF, OFC | IXC),

  /* Underflow: only when tiny and inexact; tiny is judged before rounding. */
  S(MUL, RN, S_MIN_NORMAL, S_HALF, 0, 0x00400000u, 0),
  S(MUL, RN, 0x00800001u, S_HALF, 0, 0x00400000u, UFC | IXC),
  S(MUL, RN, 0x00800003u, S_HALF, 0, 0x00400002u, UFC | IXC),
  /* (1 - 2^-24) * 2^-126 rounds up to the smallest normal, but was tiny. */
  S(MUL, RN, 0x3F7FFFFFu, S_MIN_NORMAL, 0, S_MIN_NORMAL, UFC | IXC),
  D(MUL, RN, D_MIN_DENORMAL, D_HALF, 0, 0, UFC | IXC),
  D(MUL, RP, D_MIN_DENORMAL, D_HALF, 0, D_MIN_DENORMAL, UFC | IXC),

  /* FZ: denormal inputs become zero (IDC); tiny results become zero (UFC,
   * not IXC). */
  S(ADD, RN | FZ, S_MIN_DENORMAL, S_ONE, 0, S_ONE, IDC),
  S(MUL, RN | FZ, S_MIN_NORMAL, S_HALF, 0, S_ZERO, UFC),
  S(MUL, RN | FZ, S_MIN_NORMAL, 0xBF000000u, 0, S_NEG_ZERO, UFC),
  S(MUL, RN | FZ, 0x3F7FFFFFu, S_MIN_NORMAL, 0, S_ZERO, UFC),
  S(DIV, RN | FZ, S_ONE, S_MIN_DENORMAL, 0, S_INF, IDC | DZC),
  S(ADD, RN, S_MIN_DENORMAL, S_MIN_DENORMAL, 0, 0x00000002u, 0),

  /* FMAX/FMIN: -0 < +0; NaNs as in arithmetic. */
  S(MAX, RN, S_NEG_ZERO, S_ZERO, 0, S_ZERO, 0),
  S(MAX, RN, S_ZERO, S_NEG_ZERO, 0, S_ZERO, 0),
  S(MIN, RN, S_ZERO, S_NEG_ZERO, 0, S_NEG_ZERO, 0),
  S(MIN, RN, S_NEG_ZERO, S_ZERO, 0, S_NEG_ZERO, 0),
  S(MAX, RN, S_NEG_ONE, S_NEG_TWO, 0, S_NEG_ONE, 0),
  S(MIN, RN, S_ONE, S_TWO, 0, S_ONE, 0),
  S(MAX, RN, S_ONE, 0x7FC00001u, 0, 0x7FC00001u, 0),
  S(MIN, RN, 0x7F800001u, S_ONE, 0, 0x7FC00001u, IOC),
  S(MAX, RN, S_MIN_DENORMAL, S_ZERO, 0, S_MIN_DENORMAL, 0),
  S(MAX, RN | FZ, S_MIN_DENORMAL, S_NEG_ZERO, 0, S_ZERO, IDC),
  S(MIN, RN | FZ, S_MIN_DENORMAL, S_ZERO, 0, S_ZERO, IDC),
  D(MAX, RN, D_ONE, D_TWO, 0, D_TWO, 0),

  /* FMAXNM/FMINNM: a lone quiet NaN loses; signaling NaNs still win. */
  S(MAXNM, RN, S_ONE, 0x7FC00001u, 0, S_ONE, 0),
  S(MAXNM, RN, 0x7FC00001u, S_NEG_INF, 0, S_NEG_INF, 0),
  S(MINNM, RN, 0x7FC00001u, S_INF, 0, S_INF, 0),
  S(MINNM, RN, S_NEG_ONE, 0xFFC00001u, 0, S_NEG_ONE, 0),
  S(MAXNM, RN, 0x7FC00001u, 0x7FC00002u, 0, 0x7FC00001u, 0),
  S(MAXNM, RN, 0x7F800001u, S_ONE, 0, 0x7FC00001u, IOC),
  S(MAXNM, RN, S_ONE, 0x7F800001u, 0, 0x7FC00001u, IOC),
  S(MAXNM, RN, 0x7FC00002u, 0x7F800001u, 0, 0x7FC00001u, IOC),
  S(MAXNM, RN | DN, 0x7FC00001u, 0x7FC00002u, 0, S_DNAN, 0),
  D(MINNM, RN, D_ONE, UINT64_C(0x7FF8000000000001), 0, D_ONE, 0),

  /* FCMP/FCMPE. */
  S(CMP, RN, S_ONE, S_TWO, 0, NZCV(A64_FP_NZCV_LESS), 0),
  S(CMP, RN, S_TWO, S_ONE, 0, NZCV(A64_FP_NZCV_GREATER), 0),
  S(CMP, RN, S_ZERO, S_NEG_ZERO, 0, NZCV(A64_FP_NZCV_EQUAL), 0),
  S(CMP, RN, S_NEG_INF, S_NEG_MAX, 0, NZCV(A64_FP_NZCV_LESS), 0),
  S(CMP, RN, S_NEG_ONE, S_NEG_TWO, 0, NZCV(A64_FP_NZCV_GREATER), 0),
  S(CMP, RN, 0x7FC00001u, S_ONE, 0, NZCV(A64_FP_NZCV_UNORDERED), 0),
  S(CMPE, RN, 0x7FC00001u, S_ONE, 0, NZCV(A64_FP_NZCV_UNORDERED), IOC),
  S(CMP, RN, S_ONE, 0x7F800001u, 0, NZCV(A64_FP_NZCV_UNORDERED), IOC),
  S(CMPE, RN, S_ONE, S_ONE, 0, NZCV(A64_FP_NZCV_EQUAL), 0),
  S(CMP, RN, S_MIN_DENORMAL, S_ZERO, 0, NZCV(A64_FP_NZCV_GREATER), 0),
  S(CMP, RN | FZ, S_MIN_DENORMAL, S_ZERO, 0, NZCV(A64_FP_NZCV_EQUAL), IDC),
  D(CMP, RN, D_ONE, D_INF, 0, NZCV(A64_FP_NZCV_LESS), 0),
  D(CMPE, RN, D_ONE, UINT64_C(0x7FF8000000000000), 0, NZCV(A64_FP_NZCV_UNORDERED), IOC),
};

static uint64_t run32(const Fp_Case *c, A64_FP_Env *env) {
  const uint32_t a = (uint32_t)c->a, b = (uint32_t)c->b, addend = (uint32_t)c->c;
  switch (c->op) {
    case ADD: return a64_fp32_add(a, b, env);
    case SUB: return a64_fp32_sub(a, b, env);
    case MUL: return a64_fp32_mul(a, b, env);
    case DIV: return a64_fp32_div(a, b, env);
    case SQRT: return a64_fp32_sqrt(a, env);
    case MULADD: return a64_fp32_muladd(addend, a, b, env);
    case MAX: return a64_fp32_max(a, b, env);
    case MIN: return a64_fp32_min(a, b, env);
    case MAXNM: return a64_fp32_maxnum(a, b, env);
    case MINNM: return a64_fp32_minnum(a, b, env);
    case CMP: return a64_fp32_compare(a, b, false, env);
    case CMPE: return a64_fp32_compare(a, b, true, env);
  }
  return 0;
}

static uint64_t run64(const Fp_Case *c, A64_FP_Env *env) {
  switch (c->op) {
    case ADD: return a64_fp64_add(c->a, c->b, env);
    case SUB: return a64_fp64_sub(c->a, c->b, env);
    case MUL: return a64_fp64_mul(c->a, c->b, env);
    case DIV: return a64_fp64_div(c->a, c->b, env);
    case SQRT: return a64_fp64_sqrt(c->a, env);
    case MULADD: return a64_fp64_muladd(c->c, c->a, c->b, env);
    case MAX: return a64_fp64_max(c->a, c->b, env);
    case MIN: return a64_fp64_min(c->a, c->b, env);
    case MAXNM: return a64_fp64_maxnum(c->a, c->b, env);
    case MINNM: return a64_fp64_minnum(c->a, c->b, env);
    case CMP: return a64_fp64_compare(c->a, c->b, false, env);
    case CMPE: return a64_fp64_compare(c->a, c->b, true, env);
  }
  return 0;
}

/* The environment's flags accumulate and are never cleared; other FPCR bits
 * are ignored. */
static void test_env_contract(void) {
  A64_FP_Env env = {RN | A64_FPCR_AHP | 0x00370000u, A64_FPSR_IDC};
  CHECK(a64_fp32_add(S_ONE, S_TWO, &env) == S_THREE);
  CHECK(env.flags == A64_FPSR_IDC);
  (void)a64_fp32_div(S_ONE, S_THREE, &env);
  CHECK(env.flags == (A64_FPSR_IDC | A64_FPSR_IXC));
  CHECK(env.fpcr == (RN | A64_FPCR_AHP | 0x00370000u));
}

int main(void) {
  unsigned failures = 0;
  const size_t count = sizeof(CASES) / sizeof(CASES[0]);
  for (size_t i = 0; i < count; i++) {
    const Fp_Case *c = &CASES[i];
    A64_FP_Env env = {c->fpcr, 0};
    const uint64_t got = c->dbl ? run64(c, &env) : run32(c, &env);
    if (got != c->expect || env.flags != c->flags) {
      fprintf(stderr,
              "[" CHECK_NAME "] FAIL line %d: got %#" PRIx64 " flags %#x, expected %#" PRIx64
              " flags %#x\n",
              c->line, got, env.flags, c->expect, c->flags);
      failures++;
    }
  }
  CHECK(failures == 0);
  test_env_contract();
  printf("[" CHECK_NAME "] ok (%zu vectors)\n", count);
  return 0;
}
