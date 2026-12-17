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


/* ------------------------------------------------------------------ */
/* FP-3: conversions and rounding to integral.                          */
/* ------------------------------------------------------------------ */

typedef enum Cvt {
  H_TO_S, H_TO_D, S_TO_H, D_TO_H, S_TO_D, D_TO_S, RINT_S, RINT_D, S_TO_FIX, D_TO_FIX, FIX_TO_S, FIX_TO_D
} Cvt;

typedef struct Cvt_Case {
  int line;
  Cvt kind;
  uint32_t fpcr;
  uint64_t input;
  uint32_t rounding;  /* RINT, TO_FIX: A64_FP_RMODE_* or A64_FP_ROUND_TIES_AWAY */
  bool exact;         /* RINT: FRINTX */
  uint32_t fbits, int_bits;
  bool is_unsigned;
  uint64_t expect;
  uint32_t flags;
} Cvt_Case;

#define AHP A64_FPCR_AHP
#define TA A64_FP_ROUND_TIES_AWAY
#define M_RN A64_FP_RMODE_NEAREST
#define M_RP A64_FP_RMODE_PLUS_INF
#define M_RM A64_FP_RMODE_MINUS_INF
#define M_RZ A64_FP_RMODE_ZERO

#define CV(kind, fpcr, in, expect, flags) {__LINE__, kind, fpcr, in, 0, false, 0, 0, false, expect, flags}
#define RI(kind, fpcr, in, rounding, exact, expect, flags) \
  {__LINE__, kind, fpcr, in, rounding, exact, 0, 0, false, expect, flags}
#define TOFIX(kind, fpcr, in, rounding, fbits, bits, uns, expect, flags) \
  {__LINE__, kind, fpcr, in, rounding, false, fbits, bits, uns, expect, flags}
#define FROMFIX(kind, fpcr, in, fbits, bits, uns, expect, flags) \
  {__LINE__, kind, fpcr, in, 0, false, fbits, bits, uns, expect, flags}

/* Half precision. */
#define H_ONE 0x3C00u
#define H_MAX 0x7BFFu
#define H_INF 0x7C00u
#define H_ALT_MAX 0x7FFFu  /* AHP: 131008 */
#define H_DNAN A64_FP16_DEFAULT_NAN

static const Cvt_Case CVT_CASES[] = {
  /* FCVT to half: rounding, overflow (65520 is halfway to 65536, which
   * overflows IEEE half; under AHP it is the normal number 65536). */
  CV(S_TO_H, RN, S_ONE, H_ONE, 0),
  CV(S_TO_H, RN, 0x477FF000u, H_INF, OFC | IXC),
  CV(S_TO_H, RZ, 0x477FF000u, H_MAX, IXC),                   /* truncates to 65504: no overflow */
  CV(S_TO_H, RN | AHP, 0x477FF000u, 0x7C00u, IXC),
  CV(S_TO_H, RN | AHP, 0x48435000u, H_ALT_MAX, IOC),          /* 200000: saturates, invalid not inexact */
  CV(S_TO_H, RN | AHP, S_INF, H_ALT_MAX, IOC),
  CV(S_TO_H, RN | AHP, S_NEG_INF, 0xFFFFu, IOC),
  CV(S_TO_H, RN | AHP, 0x7FC00001u, 0x0000u, IOC),            /* a NaN becomes zero */
  CV(S_TO_H, RN | AHP, 0xFFC00000u, 0x8000u, IOC),
  /* NaNs: quieted, payload truncated from the top, DN. */
  CV(S_TO_H, RN, 0x7FC02000u, 0x7E01u, 0),
  CV(S_TO_H, RN, 0x7F802000u, 0x7E01u, IOC),
  CV(S_TO_H, RN, 0xFFC00001u, 0xFE00u, 0),
  CV(S_TO_H, RN | DN, 0x7FC02000u, H_DNAN, 0),
  /* Denormal half results; FZ does not apply to half precision. */
  CV(S_TO_H, RN, 0x33800000u, 0x0001u, 0),                    /* 2^-24 */
  CV(S_TO_H, RN, 0x33000000u, 0x0000u, UFC | IXC),            /* 2^-25: a tie, to even */
  CV(S_TO_H, RP, 0x33000000u, 0x0001u, UFC | IXC),
  CV(S_TO_H, RN | FZ, 0x33800000u, 0x0001u, 0),
  CV(S_TO_H, RN | FZ, S_MIN_DENORMAL, 0x0000u, IDC),          /* a single-precision input is flushed */
  CV(D_TO_H, RN, D_ONE, H_ONE, 0),
  CV(D_TO_H, RN, UINT64_C(0xFFF0000000000000), 0xFC00u, 0),
  /* From half: exact; AHP reads exponent 31 as a number. */
  CV(H_TO_S, RN, 0x0001u, 0x33800000u, 0),
  CV(H_TO_S, RN | FZ, 0x0001u, 0x33800000u, 0),
  CV(H_TO_S, RN, H_INF, S_INF, 0),
  CV(H_TO_S, RN | AHP, H_INF, 0x47800000u, 0),                /* 65536 */
  CV(H_TO_S, RN | AHP, H_ALT_MAX, 0x47FFE000u, 0),            /* 131008 */
  CV(H_TO_S, RN, 0x7E01u, 0x7FC02000u, 0),
  CV(H_TO_S, RN, 0x7C01u, 0x7FC02000u, IOC),
  CV(H_TO_D, RN, H_ONE, D_ONE, 0),
  CV(H_TO_D, RN, 0xFE00u, UINT64_C(0xFFF8000000000000), 0),
  /* Single <-> double. */
  CV(S_TO_D, RN, 0x7F800001u, UINT64_C(0x7FF8000020000000), IOC),
  CV(D_TO_S, RN, UINT64_C(0x7FF8000020000000), 0x7FC00001u, 0),
  CV(D_TO_S, RN, UINT64_C(0x7FF0000000000001), 0x7FC00000u, IOC),
  CV(D_TO_S, RN, UINT64_C(0x483D6329F1C35CA5), S_INF, OFC | IXC), /* 1e40 */
  CV(D_TO_S, RZ, UINT64_C(0x483D6329F1C35CA5), S_MAX, OFC | IXC),
  CV(D_TO_S, RN | FZ, UINT64_C(0x37A16C262777579C), S_ZERO, UFC), /* 1e-40: tiny, flushed */
  CV(D_TO_S, RN | FZ, D_MIN_DENORMAL, S_ZERO, IDC),

  /* FRINT*: ties by mode, a zero result keeps the sign. */
  RI(RINT_S, 0, 0x40200000u, M_RN, false, S_TWO, 0),          /* 2.5 */
  RI(RINT_S, 0, 0x40600000u, M_RN, false, S_FOUR, 0),         /* 3.5 */
  RI(RINT_S, 0, 0xC0200000u, M_RN, false, S_NEG_TWO, 0),
  RI(RINT_S, 0, 0x40200000u, TA, false, S_THREE, 0),
  RI(RINT_S, 0, 0xC0200000u, TA, false, 0xC0400000u, 0),
  RI(RINT_S, 0, 0x40200000u, M_RP, false, S_THREE, 0),
  RI(RINT_S, 0, 0xC0200000u, M_RP, false, S_NEG_TWO, 0),
  RI(RINT_S, 0, 0x40200000u, M_RM, false, S_TWO, 0),
  RI(RINT_S, 0, 0xC0200000u, M_RM, false, 0xC0400000u, 0),
  RI(RINT_S, 0, 0xC0200000u, M_RZ, false, S_NEG_TWO, 0),
  RI(RINT_S, 0, 0xBE99999Au, M_RN, false, S_NEG_ZERO, 0),     /* -0.3 */
  RI(RINT_S, 0, 0xBE99999Au, M_RP, false, S_NEG_ZERO, 0),
  RI(RINT_S, 0, 0xBE99999Au, M_RM, false, S_NEG_ONE, 0),
  RI(RINT_S, 0, S_HALF, M_RN, false, S_ZERO, 0),
  RI(RINT_S, 0, S_HALF, TA, false, S_ONE, 0),
  RI(RINT_S, 0, 0x40200000u, M_RN, true, S_TWO, IXC),         /* FRINTX */
  RI(RINT_S, 0, S_TWO, M_RN, true, S_TWO, 0),
  RI(RINT_S, 0, 0x4E800000u, M_RP, true, 0x4E800000u, 0),     /* 2^30 is an integer */
  RI(RINT_S, 0, S_INF, M_RN, true, S_INF, 0),
  RI(RINT_S, 0, 0x7F800001u, M_RN, false, 0x7FC00001u, IOC),
  RI(RINT_S, DN, 0x7FC00001u, M_RN, false, S_DNAN, 0),
  RI(RINT_S, 0, S_MIN_DENORMAL, M_RP, false, S_ONE, 0),
  RI(RINT_S, FZ, 0x80000001u, M_RP, false, S_NEG_ZERO, IDC),
  RI(RINT_D, 0, UINT64_C(0x4004000000000000), TA, false, D_THREE, 0),
  RI(RINT_D, 0, UINT64_C(0x432FFFFFFFFFFFFF), M_RN, true, UINT64_C(0x4330000000000000), IXC), /* 2^52 - 0.5 */

  /* FCVT*S/U and fixed point: rounding, saturation, NaN. */
  TOFIX(S_TO_FIX, 0, 0x40200000u, M_RN, 0, 32, false, 2, IXC),
  TOFIX(S_TO_FIX, 0, 0xC0200000u, M_RN, 0, 32, false, 0xFFFFFFFEu, IXC),
  TOFIX(S_TO_FIX, 0, 0xC0200000u, M_RN, 0, 64, false, UINT64_C(0xFFFFFFFFFFFFFFFE), IXC),
  TOFIX(S_TO_FIX, 0, 0x40200000u, TA, 0, 32, false, 3, IXC),
  TOFIX(S_TO_FIX, 0, 0xC0200000u, M_RM, 0, 32, false, 0xFFFFFFFDu, IXC),
  TOFIX(S_TO_FIX, 0, 0xC0200000u, M_RP, 0, 32, false, 0xFFFFFFFEu, IXC),
  TOFIX(S_TO_FIX, 0, 0x4F32D05Eu, M_RZ, 0, 32, false, 0x7FFFFFFFu, IOC),       /* 3e9 */
  TOFIX(S_TO_FIX, 0, 0x4F32D05Eu, M_RZ, 0, 32, true, 0xB2D05E00u, 0),
  TOFIX(S_TO_FIX, 0, S_NEG_ONE, M_RZ, 0, 32, true, 0, IOC),
  TOFIX(S_TO_FIX, 0, 0xBE99999Au, M_RZ, 0, 32, true, 0, IXC),                  /* -0.3 */
  TOFIX(S_TO_FIX, 0, 0x7FC00000u, M_RZ, 0, 64, false, 0, IOC),
  TOFIX(S_TO_FIX, 0, S_INF, M_RZ, 0, 64, false, UINT64_C(0x7FFFFFFFFFFFFFFF), IOC),
  TOFIX(S_TO_FIX, 0, S_NEG_INF, M_RZ, 0, 64, false, UINT64_C(0x8000000000000000), IOC),
  TOFIX(S_TO_FIX, 0, S_NEG_INF, M_RZ, 0, 64, true, 0, IOC),
  TOFIX(S_TO_FIX, 0, 0x5F000000u, M_RZ, 0, 64, false, UINT64_C(0x7FFFFFFFFFFFFFFF), IOC), /* 2^63 */
  TOFIX(S_TO_FIX, 0, 0x5F000000u, M_RZ, 0, 64, true, UINT64_C(0x8000000000000000), 0),
  TOFIX(S_TO_FIX, 0, 0xDF000000u, M_RZ, 0, 64, false, UINT64_C(0x8000000000000000), 0),   /* -2^63 */
  TOFIX(S_TO_FIX, 0, 0x5F800000u, M_RZ, 0, 64, true, UINT64_C(0xFFFFFFFFFFFFFFFF), IOC),  /* 2^64 */
  TOFIX(S_TO_FIX, 0, 0xCF000000u, M_RZ, 0, 32, false, 0x80000000u, 0),                    /* -2^31 */
  TOFIX(S_TO_FIX, 0, 0xCF000001u, M_RZ, 0, 32, false, 0x80000000u, IOC),
  TOFIX(S_TO_FIX, 0, 0x3FC00000u, M_RZ, 4, 32, false, 24, 0),                  /* 1.5, #4 */
  TOFIX(S_TO_FIX, 0, 0x3D000000u, M_RZ, 4, 32, false, 0, IXC),                 /* 2^-5, #4 */
  TOFIX(S_TO_FIX, 0, S_MIN_DENORMAL, M_RP, 0, 32, false, 1, IXC),
  TOFIX(S_TO_FIX, FZ, S_MIN_DENORMAL, M_RP, 0, 32, false, 0, IDC),
  TOFIX(D_TO_FIX, 0, UINT64_C(0x41EFFFFFFFF00000), M_RN, 0, 32, true, 0xFFFFFFFFu, IOC), /* 2^32 - 0.5 */
  TOFIX(D_TO_FIX, 0, UINT64_C(0x41EFFFFFFFF00000), M_RZ, 0, 32, true, 0xFFFFFFFFu, IXC),
  TOFIX(D_TO_FIX, 0, UINT64_C(0x3FD0000000000000), M_RZ, 64, 64, false, UINT64_C(0x4000000000000000), 0),
  TOFIX(D_TO_FIX, 0, UINT64_C(0x3FE0000000000000), M_RZ, 64, 64, false, UINT64_C(0x7FFFFFFFFFFFFFFF), IOC),

  /* SCVTF/UCVTF and fixed point: FPCR's rounding; bits above int_bits ignored. */
  FROMFIX(FIX_TO_S, RN, UINT64_C(0xFFFFFFFFFFFFFFFF), 0, 64, false, S_NEG_ONE, 0),
  FROMFIX(FIX_TO_S, RN, UINT64_C(0xFFFFFFFFFFFFFFFF), 0, 64, true, 0x5F800000u, IXC),
  FROMFIX(FIX_TO_S, RZ, UINT64_C(0xFFFFFFFFFFFFFFFF), 0, 64, true, 0x5F7FFFFFu, IXC),
  FROMFIX(FIX_TO_S, RN, 0x80000000u, 0, 32, false, 0xCF000000u, 0),
  FROMFIX(FIX_TO_S, RN, 0x80000000u, 0, 32, true, 0x4F000000u, 0),
  FROMFIX(FIX_TO_S, RN, 16777217u, 0, 32, false, 0x4B800000u, IXC),          /* 2^24 + 1: a tie */
  FROMFIX(FIX_TO_S, RP, 16777217u, 0, 32, false, 0x4B800001u, IXC),
  FROMFIX(FIX_TO_S, RN, 0, 0, 64, false, S_ZERO, 0),
  FROMFIX(FIX_TO_S, RM, 0, 0, 64, false, S_ZERO, 0),
  FROMFIX(FIX_TO_S, RN, 24, 4, 32, false, 0x3FC00000u, 0),
  FROMFIX(FIX_TO_S, RN, 1, 64, 64, true, 0x1F800000u, 0),                    /* 2^-64 */
  FROMFIX(FIX_TO_S, RN, UINT64_C(0xFFFFFFFF00000001), 0, 32, false, S_ONE, 0),
  FROMFIX(FIX_TO_D, RN, UINT64_C(9007199254740993), 0, 64, false, UINT64_C(0x4340000000000000), IXC),
  FROMFIX(FIX_TO_D, RM, (uint64_t)0 - UINT64_C(9007199254740993), 0, 64, false,
          UINT64_C(0xC340000000000001), IXC),
};

static uint64_t run_cvt(const Cvt_Case *c, A64_FP_Env *env) {
  switch (c->kind) {
    case H_TO_S: return a64_fp16_to_fp32((uint16_t)c->input, env);
    case H_TO_D: return a64_fp16_to_fp64((uint16_t)c->input, env);
    case S_TO_H: return a64_fp32_to_fp16((uint32_t)c->input, env);
    case D_TO_H: return a64_fp64_to_fp16(c->input, env);
    case S_TO_D: return a64_fp32_to_fp64((uint32_t)c->input, env);
    case D_TO_S: return a64_fp64_to_fp32(c->input, env);
    case RINT_S: return a64_fp32_round_int((uint32_t)c->input, c->rounding, c->exact, env);
    case RINT_D: return a64_fp64_round_int(c->input, c->rounding, c->exact, env);
    case S_TO_FIX:
      return a64_fp32_to_fixed((uint32_t)c->input, c->fbits, c->int_bits, c->is_unsigned, c->rounding, env);
    case D_TO_FIX: return a64_fp64_to_fixed(c->input, c->fbits, c->int_bits, c->is_unsigned, c->rounding, env);
    case FIX_TO_S: return a64_fixed_to_fp32(c->input, c->fbits, c->int_bits, c->is_unsigned, env);
    case FIX_TO_D: return a64_fixed_to_fp64(c->input, c->fbits, c->int_bits, c->is_unsigned, env);
  }
  return 0;
}

static unsigned test_conversions(void) {
  unsigned failures = 0;
  const size_t count = sizeof(CVT_CASES) / sizeof(CVT_CASES[0]);
  for (size_t i = 0; i < count; i++) {
    const Cvt_Case *c = &CVT_CASES[i];
    A64_FP_Env env = {c->fpcr, 0};
    const uint64_t got = run_cvt(c, &env);
    if (got != c->expect || env.flags != c->flags) {
      fprintf(stderr,
              "[" CHECK_NAME "] FAIL line %d: got %#" PRIx64 " flags %#x, expected %#" PRIx64
              " flags %#x\n",
              c->line, got, env.flags, c->expect, c->flags);
      failures++;
    }
  }
  return failures;
}


/* ------------------------------------------------------------------ */
/* SIMD-2: FMULX, the fused steps, the estimates, FRECPX, FCVTXN.        */
/* ------------------------------------------------------------------ */

typedef enum Simd_Op { MULX, RECPS, RSQRTS, RECPE, RSQRTE, RECPX, URECPE, URSQRTE, CVTXN } Simd_Op;

typedef struct Simd_Case {
  int line;
  Simd_Op op;
  bool dbl;
  uint32_t fpcr;
  uint64_t a, b;
  uint64_t expect;
  uint32_t flags;
} Simd_Case;

#define S2(op, fpcr, a, b, expect, flags) {__LINE__, op, false, fpcr, a, b, expect, flags}
#define D2(op, fpcr, a, b, expect, flags) {__LINE__, op, true, fpcr, a, b, expect, flags}

/* Known anchors: FRECPE(1.0) = FRSQRTE(1.0) = 0.998046875 (0x3F7F8000),
 * URECPE(0.5) = 0xFF800000. The rest were produced by an independent model
 * of the Arm ARM pseudocode (Python Fractions) and checked by hand where the
 * comment states a value. */
static const Simd_Case SIMD_CASES[] = {
  S2(MULX, RN, UINT64_C(0x00000000), UINT64_C(0x7F800000), UINT64_C(0x40000000), 0), /* 0 * inf = +2 */
  S2(MULX, RN, UINT64_C(0x80000000), UINT64_C(0x7F800000), UINT64_C(0xC0000000), 0), /* -0 * inf = -2 */
  D2(MULX, RN, UINT64_C(0xFFF0000000000000), UINT64_C(0x0000000000000000), UINT64_C(0xC000000000000000), 0), /* -inf * 0 = -2 */
  S2(MULX, RN, UINT64_C(0x40400000), UINT64_C(0x3F000000), UINT64_C(0x3FC00000), 0), /* a plain product otherwise */
  S2(MULX, RN, UINT64_C(0x7F800001), UINT64_C(0x00000000), UINT64_C(0x7FC00001), IOC), /* NaN first: quieted */
  S2(MULX, RN | FZ, UINT64_C(0x00000001), UINT64_C(0x7F800000), UINT64_C(0x40000000), IDC), /* FZ: a denormal is zero, so 2.0 */
  D2(MULX, RZ, UINT64_C(0x7FEFFFFFFFFFFFFF), UINT64_C(0x4000000000000000), UINT64_C(0x7FEFFFFFFFFFFFFF), OFC | IXC), /* overflow toward zero: max normal */
  S2(RECPS, RN, UINT64_C(0x40000000), UINT64_C(0x3F000000), UINT64_C(0x3F800000), 0), /* 2 - 2*0.5 = 1 */
  S2(RECPS, RN, UINT64_C(0x3F800000), UINT64_C(0x40000000), UINT64_C(0x00000000), 0), /* 2 - 1*2 = 0: +0 */
  S2(RECPS, RM, UINT64_C(0x3F800000), UINT64_C(0x40000000), UINT64_C(0x80000000), 0), /* 2 - 1*2 = 0: -0 toward minus infinity */
  S2(RECPS, RN, UINT64_C(0x00000000), UINT64_C(0x7F800000), UINT64_C(0x40000000), 0), /* 0 * inf: +2 */
  D2(RECPS, RN, UINT64_C(0x7FF0000000000000), UINT64_C(0x4000000000000000), UINT64_C(0xFFF0000000000000), 0), /* inf * 2: 2 - inf = -inf */
  S2(RECPS, RN, UINT64_C(0x7FC00001), UINT64_C(0x3F800000), UINT64_C(0xFFC00001), 0), /* a NaN in the first operand comes back negated */
  S2(RECPS, RN | DN, UINT64_C(0x7FC00001), UINT64_C(0x3F800000), UINT64_C(0x7FC00000), 0), /* DN: the default NaN */
  D2(RECPS, RN, UINT64_C(0x3FF0000000000001), UINT64_C(0x3FEFFFFFFFFFFFFE), UINT64_C(0x3FF0000000000000), IXC), /* fused: 2 - (1+u)(1-2u) keeps every bit */
  S2(RECPS, RN, UINT64_C(0x3F800001), UINT64_C(0x3F7FFFFE), UINT64_C(0x3F800000), IXC), /* fused, single */
  S2(RSQRTS, RN, UINT64_C(0x3F800000), UINT64_C(0x3F800000), UINT64_C(0x3F800000), 0), /* (3 - 1) / 2 = 1 */
  S2(RSQRTS, RN, UINT64_C(0x40400000), UINT64_C(0x3F800000), UINT64_C(0x00000000), 0), /* (3 - 3) / 2 = +0 */
  S2(RSQRTS, RN, UINT64_C(0x00000000), UINT64_C(0xFF800000), UINT64_C(0x3FC00000), 0), /* 0 * -inf: +1.5 */
  D2(RSQRTS, RN, UINT64_C(0x3FF0000000000000), UINT64_C(0x4000000000000000), UINT64_C(0x3FE0000000000000), 0), /* (3 - 2) / 2 = 0.5 */
  D2(RSQRTS, RN, UINT64_C(0x3FF0000000000001), UINT64_C(0x4007FFFFFFFFFFFE), UINT64_C(0x3CA0000000000004), 0), /* fused and halved once */
  S2(RSQRTS, RN, UINT64_C(0x7F800001), UINT64_C(0x3F800000), UINT64_C(0xFFC00001), IOC), /* a signaling NaN: quieted and negated */
  S2(RECPE, RN, UINT64_C(0x3F800000), UINT64_C(0x00000000), UINT64_C(0x3F7F8000), 0), /* 1.0: 0.998046875 */
  S2(RECPE, RN, UINT64_C(0x40000000), UINT64_C(0x00000000), UINT64_C(0x3EFF8000), 0), /* 2.0 */
  S2(RECPE, RN, UINT64_C(0x3FC00000), UINT64_C(0x00000000), UINT64_C(0x3F2A8000), 0), /* 1.5 */
  D2(RECPE, RN, UINT64_C(0x3FF0000000000000), UINT64_C(0x0000000000000000), UINT64_C(0x3FEFF00000000000), 0), /* 1.0 */
  D2(RECPE, RN, UINT64_C(0xC00921FB54442D18), UINT64_C(0x0000000000000000), UINT64_C(0xBFD4600000000000), 0), /* -pi */
  S2(RECPE, RN, UINT64_C(0x00000000), UINT64_C(0x00000000), UINT64_C(0x7F800000), DZC), /* +0: +inf, DZC */
  S2(RECPE, RN, UINT64_C(0x80000000), UINT64_C(0x00000000), UINT64_C(0xFF800000), DZC), /* -0: -inf */
  S2(RECPE, RN, UINT64_C(0xFF800000), UINT64_C(0x00000000), UINT64_C(0x80000000), 0), /* -inf: -0 */
  S2(RECPE, RN, UINT64_C(0x7F800001), UINT64_C(0x00000000), UINT64_C(0x7FC00001), IOC), /* signaling NaN */
  S2(RECPE, RN, UINT64_C(0x00000001), UINT64_C(0x00000000), UINT64_C(0x7F800000), OFC | IXC), /* smallest denormal: overflows to inf */
  S2(RECPE, RZ, UINT64_C(0x00000001), UINT64_C(0x00000000), UINT64_C(0x7F7FFFFF), OFC | IXC), /* ...or to the largest normal toward zero */
  S2(RECPE, RP, UINT64_C(0x80000001), UINT64_C(0x00000000), UINT64_C(0xFF7FFFFF), OFC | IXC), /* -denormal toward plus infinity: -max */
  S2(RECPE, RM, UINT64_C(0x80000001), UINT64_C(0x00000000), UINT64_C(0xFF800000), OFC | IXC), /* -denormal toward minus infinity: -inf */
  D2(RECPE, RN, UINT64_C(0x0000000000000001), UINT64_C(0x0000000000000000), UINT64_C(0x7FF0000000000000), OFC | IXC), /* double, smallest denormal */
  S2(RECPE, RN, UINT64_C(0x00200000), UINT64_C(0x00000000), UINT64_C(0x7F7F8000), 0), /* denormal 2^-128: 2^128 overflows */
  S2(RECPE, RN, UINT64_C(0x00400000), UINT64_C(0x00000000), UINT64_C(0x7EFF8000), 0), /* denormal 2^-127: estimate from fraction<50:0> */
  S2(RECPE, RN, UINT64_C(0x00300000), UINT64_C(0x00000000), UINT64_C(0x7F2A8000), 0), /* denormal with fraction<51> clear: exp -1 */
  D2(RECPE, RN, UINT64_C(0x0008000000000000), UINT64_C(0x0000000000000000), UINT64_C(0x7FDFF00000000000), 0), /* double denormal 2^-1023 */
  S2(RECPE, RN, UINT64_C(0x7E800000), UINT64_C(0x00000000), UINT64_C(0x007FC000), 0), /* 2^126: result is a denormal */
  S2(RECPE, RN | FZ, UINT64_C(0x7E800000), UINT64_C(0x00000000), UINT64_C(0x00000000), UFC), /* FZ: that denormal is flushed, UFC */
  S2(RECPE, RN, UINT64_C(0x7F7FFFFF), UINT64_C(0x00000000), UINT64_C(0x00200000), 0), /* largest normal: result_exp -1 */
  S2(RECPE, RN | FZ, UINT64_C(0x00000001), UINT64_C(0x00000000), UINT64_C(0x7F800000), DZC | IDC), /* FZ: a denormal input is zero: inf, DZC */
  S2(RSQRTE, RN, UINT64_C(0x3F800000), UINT64_C(0x00000000), UINT64_C(0x3F7F8000), 0), /* 1.0 (odd exponent) */
  S2(RSQRTE, RN, UINT64_C(0x40800000), UINT64_C(0x00000000), UINT64_C(0x3EFF8000), 0), /* 4.0 */
  S2(RSQRTE, RN, UINT64_C(0x40000000), UINT64_C(0x00000000), UINT64_C(0x3F348000), 0), /* 2.0 (even exponent) */
  D2(RSQRTE, RN, UINT64_C(0x4000000000000000), UINT64_C(0x0000000000000000), UINT64_C(0x3FE6900000000000), 0), /* double 2.0 */
  D2(RSQRTE, RN, UINT64_C(0x400921FB54442D18), UINT64_C(0x0000000000000000), UINT64_C(0x3FE2100000000000), 0), /* pi */
  S2(RSQRTE, RN, UINT64_C(0x00000000), UINT64_C(0x00000000), UINT64_C(0x7F800000), DZC), /* +0: +inf, DZC */
  S2(RSQRTE, RN, UINT64_C(0x80000000), UINT64_C(0x00000000), UINT64_C(0xFF800000), DZC), /* -0: -inf, DZC */
  S2(RSQRTE, RN, UINT64_C(0xBF800000), UINT64_C(0x00000000), UINT64_C(0x7FC00000), IOC), /* negative: invalid */
  S2(RSQRTE, RN, UINT64_C(0x7F800000), UINT64_C(0x00000000), UINT64_C(0x00000000), 0), /* +inf: +0 */
  S2(RSQRTE, RN, UINT64_C(0x00000001), UINT64_C(0x00000000), UINT64_C(0x64B48000), 0), /* smallest denormal: normalized */
  S2(RSQRTE, RN, UINT64_C(0x00000003), UINT64_C(0x00000000), UINT64_C(0x64510000), 0), /* denormal, odd count */
  D2(RSQRTE, RN, UINT64_C(0x0000000000000001), UINT64_C(0x0000000000000000), UINT64_C(0x617FF00000000000), 0), /* double, smallest denormal */
  S2(RSQRTE, RN | FZ, UINT64_C(0x00000001), UINT64_C(0x00000000), UINT64_C(0x7F800000), DZC | IDC), /* FZ: a denormal is zero */
  S2(RSQRTE, RN, UINT64_C(0x7FC00002), UINT64_C(0x00000000), UINT64_C(0x7FC00002), 0), /* quiet NaN kept */
  S2(RECPX, RN, UINT64_C(0x3F800000), UINT64_C(0x00000000), UINT64_C(0x40000000), 0), /* 1.0: 2.0 */
  S2(RECPX, RN, UINT64_C(0xC0490FDB), UINT64_C(0x00000000), UINT64_C(0xBF800000), 0), /* -pi: exponent inverted, fraction dropped */
  S2(RECPX, RN, UINT64_C(0x00000000), UINT64_C(0x00000000), UINT64_C(0x7F000000), 0), /* +0: largest finite exponent */
  S2(RECPX, RN, UINT64_C(0x80000001), UINT64_C(0x00000000), UINT64_C(0xFF000000), 0), /* -denormal: the same */
  S2(RECPX, RN | FZ, UINT64_C(0x00000001), UINT64_C(0x00000000), UINT64_C(0x7F000000), IDC), /* FZ: flushed (IDC), same result */
  S2(RECPX, RN, UINT64_C(0x7F800000), UINT64_C(0x00000000), UINT64_C(0x00000000), 0), /* inf: exponent 0 */
  D2(RECPX, RN, UINT64_C(0x7FEFFFFFFFFFFFFF), UINT64_C(0x0000000000000000), UINT64_C(0x0010000000000000), 0), /* double max */
  D2(RECPX, RN, UINT64_C(0x7FF0000000000001), UINT64_C(0x0000000000000000), UINT64_C(0x7FF8000000000001), IOC), /* signaling NaN */
  S2(URECPE, RN, UINT64_C(0x80000000), UINT64_C(0x00000000), UINT64_C(0xFF800000), 0), /* 0.5 */
  S2(URECPE, RN, UINT64_C(0xFFFFFFFF), UINT64_C(0x00000000), UINT64_C(0x80000000), 0), /* just under 1 */
  S2(URECPE, RN, UINT64_C(0x7FFFFFFF), UINT64_C(0x00000000), UINT64_C(0xFFFFFFFF), 0), /* below 0.5: all ones */
  S2(URECPE, RN, UINT64_C(0xC0000000), UINT64_C(0x00000000), UINT64_C(0xAA800000), 0), /* 0.75 */
  S2(URSQRTE, RN, UINT64_C(0x40000000), UINT64_C(0x00000000), UINT64_C(0xFF800000), 0), /* 0.25 */
  S2(URSQRTE, RN, UINT64_C(0x3FFFFFFF), UINT64_C(0x00000000), UINT64_C(0xFFFFFFFF), 0), /* below 0.25: all ones */
  S2(URSQRTE, RN, UINT64_C(0x80000000), UINT64_C(0x00000000), UINT64_C(0xB4800000), 0), /* 0.5 */
  S2(URSQRTE, RN, UINT64_C(0xFFFFFFFF), UINT64_C(0x00000000), UINT64_C(0x80000000), 0), /* just under 1 */
  D2(CVTXN, RN, UINT64_C(0x3FF0000000000000), UINT64_C(0x0000000000000000), UINT64_C(0x3F800000), 0), /* 1.0: exact */
  D2(CVTXN, RN, UINT64_C(0x3FF0000010000000), UINT64_C(0x0000000000000000), UINT64_C(0x3F800001), IXC), /* 1 + 2^-24: a tie, rounds to odd */
  D2(CVTXN, RN, UINT64_C(0x3FF0000030000000), UINT64_C(0x0000000000000000), UINT64_C(0x3F800001), IXC), /* lsb already 1: truncated */
  D2(CVTXN, RP, UINT64_C(0xBFF0000000000001), UINT64_C(0x0000000000000000), UINT64_C(0xBF800001), IXC), /* FPCR.RMode is ignored */
  D2(CVTXN, RN, UINT64_C(0x47F0000000000000), UINT64_C(0x0000000000000000), UINT64_C(0x7F7FFFFF), OFC | IXC), /* 2^128 overflows to the largest normal */
  D2(CVTXN, RN, UINT64_C(0x3690000000000001), UINT64_C(0x0000000000000000), UINT64_C(0x00000001), UFC | IXC), /* tiny: denormal with lsb forced */
  D2(CVTXN, RN | FZ, UINT64_C(0x3690000000000001), UINT64_C(0x0000000000000000), UINT64_C(0x00000000), UFC), /* FZ: flushed to zero, UFC */
  D2(CVTXN, RN, UINT64_C(0x7FF0000000000001), UINT64_C(0x0000000000000000), UINT64_C(0x7FC00000), IOC), /* signaling NaN: quieted, payload truncated */
  D2(CVTXN, RN | DN, UINT64_C(0x7FF8000000000001), UINT64_C(0x0000000000000000), UINT64_C(0x7FC00000), 0), /* DN */
};

static uint64_t run_simd(const Simd_Case *c, A64_FP_Env *env) {
  const uint32_t a = (uint32_t)c->a, b = (uint32_t)c->b;
  switch (c->op) {
    case MULX: return c->dbl ? a64_fp64_mulx(c->a, c->b, env) : a64_fp32_mulx(a, b, env);
    case RECPS: return c->dbl ? a64_fp64_recip_step(c->a, c->b, env) : a64_fp32_recip_step(a, b, env);
    case RSQRTS: return c->dbl ? a64_fp64_rsqrt_step(c->a, c->b, env) : a64_fp32_rsqrt_step(a, b, env);
    case RECPE: return c->dbl ? a64_fp64_recip_estimate(c->a, env) : a64_fp32_recip_estimate(a, env);
    case RSQRTE: return c->dbl ? a64_fp64_rsqrt_estimate(c->a, env) : a64_fp32_rsqrt_estimate(a, env);
    case RECPX: return c->dbl ? a64_fp64_recpx(c->a, env) : a64_fp32_recpx(a, env);
    case URECPE: return a64_unsigned_recip_estimate(a);
    case URSQRTE: return a64_unsigned_rsqrt_estimate(a);
    case CVTXN: return a64_fp64_to_fp32_round_odd(c->a, env);
  }
  return 0;
}

static unsigned test_simd(void) {
  unsigned failed = 0;
  for (size_t i = 0; i < sizeof(SIMD_CASES) / sizeof(SIMD_CASES[0]); i++) {
    const Simd_Case *c = &SIMD_CASES[i];
    A64_FP_Env env = {c->fpcr, 0};
    const uint64_t got = run_simd(c, &env);
    if (got != c->expect || env.flags != c->flags) {
      fprintf(stderr,
              "[" CHECK_NAME "] FAIL line %d: got %#" PRIx64 " flags %#x, expected %#" PRIx64 " flags %#x\n",
              c->line, got, env.flags, c->expect, c->flags);
      failed++;
    }
  }
  return failed;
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
  failures += test_conversions();
  failures += test_simd();
  CHECK(failures == 0);
  test_env_contract();
  printf("[" CHECK_NAME "] ok (%zu vectors, %zu conversion vectors, %zu SIMD-2 vectors)\n", count,
         sizeof(CVT_CASES) / sizeof(CVT_CASES[0]), sizeof(SIMD_CASES) / sizeof(SIMD_CASES[0]));
  return 0;
}
