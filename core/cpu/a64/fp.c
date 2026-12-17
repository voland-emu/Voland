/**
 * Voland's soft-float library (fp.h). Written from the Arm ARM pseudocode
 * (Armv8.0, shared/functions/float): every operation unpacks its operands
 * with FZ applied (FPUnpack), handles NaNs in Arm's order (FPProcessNaNs,
 * FPProcessNaNs3), handles infinities and zeros by the pseudocode's case
 * analysis, computes the finite result exactly or with a sticky bit, and
 * rounds once (FPRound). Both precisions share one implementation driven by
 * an Fp_Format.
 *
 * Exactness: a finite result is carried as `sig * 2^exp` with sig a 128-bit
 * integer. Sums align with a sticky ("jam") bit, products and the
 * remainders of division and square root are exact, and the jammed bit is
 * always far below the rounding position, so the single rounding in
 * round_pack() sees the true value's round and sticky information.
 */
#include "cpu/a64/fp.h"

#include <stddef.h>

#include "common/assert.h"

/* ------------------------------------------------------------------ */
/* Formats.                                                            */
/* ------------------------------------------------------------------ */

typedef struct Fp_Format {
  uint32_t frac_bits;  /* F: stored fraction bits */
  uint32_t exp_bits;   /* E: exponent field bits */
} Fp_Format;

#define FP32_FRAC_BITS 23u
#define FP32_EXP_BITS 8u
#define FP64_FRAC_BITS 52u
#define FP64_EXP_BITS 11u
#define FP16_FRAC_BITS 10u
#define FP16_EXP_BITS 5u

static const Fp_Format FP16 = {FP16_FRAC_BITS, FP16_EXP_BITS};
static const Fp_Format FP32 = {FP32_FRAC_BITS, FP32_EXP_BITS};
static const Fp_Format FP64 = {FP64_FRAC_BITS, FP64_EXP_BITS};

/* Half precision is only converted to and from (FP-3). In Armv8.0 FPCR.FZ
 * does not apply to it (FZ16 would, and is Armv8.2), and FPCR.AHP selects
 * the alternative format, whose largest exponent is an ordinary number:
 * no infinities, no NaNs. */
static bool fmt_is_half(const Fp_Format *f) { return f->exp_bits == FP16_EXP_BITS; }
static bool fmt_alt_half(const Fp_Format *f, const A64_FP_Env *env) {
  return fmt_is_half(f) && (env->fpcr & A64_FPCR_AHP) != 0;
}
static bool fmt_flushes(const Fp_Format *f, const A64_FP_Env *env) {
  return !fmt_is_half(f) && (env->fpcr & A64_FPCR_FZ) != 0;
}

static uint64_t fmt_frac_mask(const Fp_Format *f) { return ((uint64_t)1 << f->frac_bits) - 1u; }
static uint64_t fmt_hidden_bit(const Fp_Format *f) { return (uint64_t)1 << f->frac_bits; }
static uint64_t fmt_quiet_bit(const Fp_Format *f) { return (uint64_t)1 << (f->frac_bits - 1u); }
static int32_t fmt_exp_max_field(const Fp_Format *f) { return (int32_t)((1u << f->exp_bits) - 1u); }
static int32_t fmt_bias(const Fp_Format *f) { return (int32_t)((1u << (f->exp_bits - 1u)) - 1u); }
/* Exponent of the smallest normal number, 1 - bias. */
static int32_t fmt_emin(const Fp_Format *f) { return 1 - fmt_bias(f); }
static uint32_t fmt_sign_shift(const Fp_Format *f) { return f->frac_bits + f->exp_bits; }

static uint64_t fp_pack(const Fp_Format *f, bool sign, uint64_t exp_field, uint64_t frac) {
  return ((uint64_t)sign << fmt_sign_shift(f)) | (exp_field << f->frac_bits) | frac;
}
static uint64_t fp_zero(const Fp_Format *f, bool sign) { return fp_pack(f, sign, 0, 0); }
static uint64_t fp_infinity(const Fp_Format *f, bool sign) {
  return fp_pack(f, sign, (uint64_t)fmt_exp_max_field(f), 0);
}
static uint64_t fp_max_normal(const Fp_Format *f, bool sign) {
  return fp_pack(f, sign, (uint64_t)fmt_exp_max_field(f) - 1u, fmt_frac_mask(f));
}
static uint64_t fp_default_nan(const Fp_Format *f) {
  return fp_pack(f, false, (uint64_t)fmt_exp_max_field(f), fmt_quiet_bit(f));
}

/* Round to odd (FPRounding_ODD): FCVTXN only, never an FPCR mode. A value
 * past A64_FP_ROUND_TIES_AWAY and A64_FP_ROUND_FPCR (insn.h), private to
 * this file. */
#define FP_ROUND_ODD 6u

static uint32_t fpcr_rmode(const A64_FP_Env *env) {
  return (env->fpcr >> A64_FPCR_RMODE_SHIFT) & A64_FPCR_RMODE_MASK;
}

/* ------------------------------------------------------------------ */
/* 128-bit unsigned integers.                                          */
/* ------------------------------------------------------------------ */

#define U64_BITS 64u
#define U128_BITS 128u
#define U32_MASK UINT64_C(0xFFFFFFFF)
#define HALF_BITS 32u

typedef struct U128 {
  uint64_t hi, lo;
} U128;

static U128 u128_from(uint64_t lo) { return (U128){0, lo}; }
static bool u128_is_zero(U128 x) { return (x.hi | x.lo) == 0; }

static U128 u128_shl(U128 x, uint32_t n) {
  if (n == 0) return x;
  if (n >= U128_BITS) return (U128){0, 0};
  if (n >= U64_BITS) return (U128){x.lo << (n - U64_BITS), 0};
  return (U128){(x.hi << n) | (x.lo >> (U64_BITS - n)), x.lo << n};
}

static U128 u128_shr(U128 x, uint32_t n) {
  if (n == 0) return x;
  if (n >= U128_BITS) return (U128){0, 0};
  if (n >= U64_BITS) return (U128){0, x.hi >> (n - U64_BITS)};
  return (U128){x.hi >> n, (x.lo >> n) | (x.hi << (U64_BITS - n))};
}

/* The bits below position n, nonzero? */
static bool u128_low_bits_nonzero(U128 x, uint32_t n) {
  if (n == 0) return false;
  if (n >= U128_BITS) return !u128_is_zero(x);
  if (n >= U64_BITS) {
    const uint32_t k = n - U64_BITS;
    const uint64_t hi_mask = k == 0 ? 0 : (((uint64_t)1 << k) - 1u);
    return x.lo != 0 || (x.hi & hi_mask) != 0;
  }
  return (x.lo & (((uint64_t)1 << n) - 1u)) != 0;
}

/* Shift right, ORing every bit shifted out into bit 0 (sticky). */
static U128 u128_shr_jam(U128 x, uint32_t n) {
  const bool lost = u128_low_bits_nonzero(x, n);
  U128 r = u128_shr(x, n);
  r.lo |= (uint64_t)lost;
  return r;
}

static bool u128_bit(U128 x, uint32_t n) {
  if (n >= U128_BITS) return false;
  return n >= U64_BITS ? ((x.hi >> (n - U64_BITS)) & 1u) != 0 : ((x.lo >> n) & 1u) != 0;
}

static U128 u128_add(U128 a, U128 b) {
  U128 r = {a.hi + b.hi, a.lo + b.lo};
  r.hi += (uint64_t)(r.lo < a.lo);
  return r;
}

static U128 u128_sub(U128 a, U128 b) {
  U128 r = {a.hi - b.hi, a.lo - b.lo};
  r.hi -= (uint64_t)(a.lo < b.lo);
  return r;
}

static int u128_cmp(U128 a, U128 b) {
  if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
  if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
  return 0;
}

static U128 u128_mul64(uint64_t a, uint64_t b) {
  const uint64_t a_lo = a & U32_MASK, a_hi = a >> HALF_BITS;
  const uint64_t b_lo = b & U32_MASK, b_hi = b >> HALF_BITS;
  const uint64_t ll = a_lo * b_lo, lh = a_lo * b_hi, hl = a_hi * b_lo, hh = a_hi * b_hi;
  const uint64_t mid = (ll >> HALF_BITS) + (lh & U32_MASK) + (hl & U32_MASK);
  U128 r;
  r.lo = (ll & U32_MASK) | (mid << HALF_BITS);
  r.hi = hh + (lh >> HALF_BITS) + (hl >> HALF_BITS) + (mid >> HALF_BITS);
  return r;
}

/* Position of the most significant set bit; x must be nonzero. */
static uint32_t u64_msb(uint64_t x) {
  uint32_t n = 0;
  while (x >>= 1) n++;
  return n;
}
static uint32_t u128_msb(U128 x) { return x.hi != 0 ? U64_BITS + u64_msb(x.hi) : u64_msb(x.lo); }

/* ------------------------------------------------------------------ */
/* Unpacked values (FPUnpack).                                         */
/* ------------------------------------------------------------------ */

typedef enum Fp_Type { FP_ZERO, FP_FINITE, FP_INFINITY, FP_QNAN, FP_SNAN } Fp_Type;

typedef struct Fp_Value {
  Fp_Type type;
  bool sign;
  int32_t exp;   /* FP_FINITE: the value is sig * 2^exp */
  uint64_t sig;
} Fp_Value;

static Fp_Value fp_unpack(const Fp_Format *f, uint64_t bits, A64_FP_Env *env) {
  Fp_Value v = {FP_ZERO, ((bits >> fmt_sign_shift(f)) & 1u) != 0, 0, 0};
  const int32_t exp_field = (int32_t)((bits >> f->frac_bits) & (uint64_t)fmt_exp_max_field(f));
  const uint64_t frac = bits & fmt_frac_mask(f);
  if (exp_field == 0) {
    if (frac == 0) return v;
    if (fmt_flushes(f, env)) {
      env->flags |= A64_FPSR_IDC;
      return v;
    }
    v.type = FP_FINITE;
    v.sig = frac;
    v.exp = fmt_emin(f) - (int32_t)f->frac_bits;
  } else if (exp_field == fmt_exp_max_field(f) && !fmt_alt_half(f, env)) {
    v.type = frac == 0 ? FP_INFINITY : ((frac & fmt_quiet_bit(f)) ? FP_QNAN : FP_SNAN);
  } else {
    v.type = FP_FINITE;
    v.sig = frac | fmt_hidden_bit(f);
    v.exp = exp_field - fmt_bias(f) - (int32_t)f->frac_bits;
  }
  return v;
}

static bool fp_is_nan(Fp_Type t) { return t == FP_QNAN || t == FP_SNAN; }

/* ------------------------------------------------------------------ */
/* NaN processing (FPProcessNaN, FPProcessNaNs, FPProcessNaNs3).        */
/* ------------------------------------------------------------------ */

static uint64_t fp_process_nan(const Fp_Format *f, Fp_Type type, uint64_t bits, A64_FP_Env *env) {
  if (type == FP_SNAN) {
    env->flags |= A64_FPSR_IOC;
    bits |= fmt_quiet_bit(f);
  }
  return (env->fpcr & A64_FPCR_DN) ? fp_default_nan(f) : bits;
}

/* Signaling NaNs first, then quiet ones, each in operand order. Returns
 * true with *out set when an operand is a NaN. */
static bool fp_process_nans(const Fp_Format *f, const Fp_Value *v, const uint64_t *bits,
                            size_t count, uint64_t *out, A64_FP_Env *env) {
  for (size_t i = 0; i < count; i++) {
    if (v[i].type == FP_SNAN) {
      *out = fp_process_nan(f, v[i].type, bits[i], env);
      return true;
    }
  }
  for (size_t i = 0; i < count; i++) {
    if (v[i].type == FP_QNAN) {
      *out = fp_process_nan(f, v[i].type, bits[i], env);
      return true;
    }
  }
  return false;
}

static uint64_t fp_invalid(const Fp_Format *f, A64_FP_Env *env) {
  env->flags |= A64_FPSR_IOC;
  return fp_default_nan(f);
}

/* ------------------------------------------------------------------ */
/* Rounding (FPRound).                                                 */
/* ------------------------------------------------------------------ */

/* Rounds the nonzero value sig * 2^exp to the format. Bit 0 of sig may be a
 * sticky bit standing for nonzero bits below it; callers guarantee sig then
 * holds at least frac_bits + 3 significant bits, so it lies below the round
 * bit. Tininess is detected before rounding, as Arm does. */
static uint64_t fp_round_with(const Fp_Format *f, bool sign, int32_t exp, U128 sig, uint32_t rounding,
                              A64_FP_Env *env) {
  const int32_t emin = fmt_emin(f);
  const int32_t frac_bits = (int32_t)f->frac_bits;
  const int32_t lead = exp + (int32_t)u128_msb(sig);  /* value in [2^lead, 2^(lead+1)) */

  if (fmt_flushes(f, env) && lead < emin) {
    env->flags |= A64_FPSR_UFC;
    return fp_zero(f, sign);
  }

  const bool tiny = lead < emin;
  int32_t biased = tiny ? 0 : lead + fmt_bias(f);
  const int32_t lsb_exp = (tiny ? emin : lead) - frac_bits;
  const int32_t shift = lsb_exp - exp;

  uint64_t mant;
  bool half = false, rest = false;
  if (shift <= 0) {
    mant = u128_shl(sig, (uint32_t)-shift).lo;
  } else {
    mant = u128_shr(sig, (uint32_t)shift).lo;
    half = u128_bit(sig, (uint32_t)shift - 1u);
    rest = u128_low_bits_nonzero(sig, (uint32_t)shift - 1u);
  }
  const bool inexact = half || rest;
  if (tiny && inexact) env->flags |= A64_FPSR_UFC;

  bool round_up = false;
  switch (rounding) {
    case A64_FP_RMODE_NEAREST: round_up = half && (rest || (mant & 1u)); break;
    case A64_FP_RMODE_PLUS_INF: round_up = inexact && !sign; break;
    case A64_FP_RMODE_MINUS_INF: round_up = inexact && sign; break;
    case A64_FP_ROUND_TIES_AWAY: round_up = half; break;
    case FP_ROUND_ODD: mant |= (uint64_t)inexact; break; /* truncate, then force the lsb */
    default: break;  /* toward zero */
  }
  if (round_up) {
    mant++;
    if (biased == 0 && mant == fmt_hidden_bit(f)) {
      biased = 1;  /* a denormal rounded up to the smallest normal */
    } else if (mant == (fmt_hidden_bit(f) << 1)) {
      mant >>= 1;
      biased++;
    }
  }

  if (fmt_alt_half(f, env)) {
    /* The alternative format has no infinity: past its largest exponent
     * the result saturates and the operation is invalid, not inexact. */
    if (biased > fmt_exp_max_field(f)) {
      env->flags |= A64_FPSR_IOC;
      return fp_pack(f, sign, (uint64_t)fmt_exp_max_field(f), fmt_frac_mask(f));
    }
    if (inexact) env->flags |= A64_FPSR_IXC;
    return fp_pack(f, sign, (uint64_t)biased, mant & fmt_frac_mask(f));
  }
  if (biased >= fmt_exp_max_field(f)) {
    const uint32_t mode = rounding;
    const bool to_infinity = mode == A64_FP_RMODE_NEAREST || mode == A64_FP_ROUND_TIES_AWAY ||
                             (mode == A64_FP_RMODE_PLUS_INF && !sign) ||
                             (mode == A64_FP_RMODE_MINUS_INF && sign);
    env->flags |= A64_FPSR_OFC | A64_FPSR_IXC;
    return to_infinity ? fp_infinity(f, sign) : fp_max_normal(f, sign);
  }
  if (inexact) env->flags |= A64_FPSR_IXC;
  return fp_pack(f, sign, (uint64_t)biased, mant & fmt_frac_mask(f));
}

/* FPRound with FPCR's rounding mode. */
static uint64_t fp_round(const Fp_Format *f, bool sign, int32_t exp, U128 sig, A64_FP_Env *env) {
  return fp_round_with(f, sign, exp, sig, fpcr_rmode(env), env);
}

/* An exact zero result of a sum: +0, or -0 when rounding toward minus
 * infinity (FPAdd, FPMulAdd). */
static uint64_t fp_exact_zero_sum(const Fp_Format *f, const A64_FP_Env *env) {
  return fp_zero(f, fpcr_rmode(env) == A64_FP_RMODE_MINUS_INF);
}

/* ------------------------------------------------------------------ */
/* Exact sums of two finite terms.                                     */
/* ------------------------------------------------------------------ */

/* Terms are normalized with their leading bit here, leaving two bits of
 * headroom for the carry of a sum. */
#define FP_SUM_LEAD_BIT 125u

typedef struct Fp_Term {
  bool sign;
  int32_t exp;  /* the term is sig * 2^exp */
  U128 sig;     /* zero for a zero term */
} Fp_Term;

static Fp_Term fp_term_normalize(Fp_Term t) {
  if (u128_is_zero(t.sig)) return t;
  const uint32_t shift = FP_SUM_LEAD_BIT - u128_msb(t.sig);
  t.sig = u128_shl(t.sig, shift);
  t.exp -= (int32_t)shift;
  return t;
}

/* a + b rounded once. At least one term is nonzero. Both terms carry at
 * most 106 significant bits, so normalizing loses nothing; an aligned term
 * shifted right by two or more keeps its lost bits in a sticky bit, and the
 * sum then still has its leading bit at 124 or above. */
static uint64_t fp_sum(const Fp_Format *f, Fp_Term a, Fp_Term b, A64_FP_Env *env) {
  a = fp_term_normalize(a);
  b = fp_term_normalize(b);
  if (u128_is_zero(a.sig)) return fp_round(f, b.sign, b.exp, b.sig, env);
  if (u128_is_zero(b.sig)) return fp_round(f, a.sign, a.exp, a.sig, env);
  if (a.exp < b.exp) {
    const Fp_Term t = a;
    a = b;
    b = t;
  }
  b.sig = u128_shr_jam(b.sig, (uint32_t)(a.exp - b.exp));
  if (a.sign == b.sign) return fp_round(f, a.sign, a.exp, u128_add(a.sig, b.sig), env);
  const int order = u128_cmp(a.sig, b.sig);
  if (order == 0) return fp_exact_zero_sum(f, env);
  return order > 0 ? fp_round(f, a.sign, a.exp, u128_sub(a.sig, b.sig), env)
                   : fp_round(f, b.sign, a.exp, u128_sub(b.sig, a.sig), env);
}

static Fp_Term fp_term(const Fp_Value *v, bool sign) {
  return (Fp_Term){sign, v->exp, u128_from(v->type == FP_FINITE ? v->sig : 0)};
}

/* ------------------------------------------------------------------ */
/* Operations.                                                         */
/* ------------------------------------------------------------------ */

/* FPAdd; FPSub is FPAdd with op2's sign inverted after NaN processing. */
static uint64_t fp_add(const Fp_Format *f, uint64_t op1, uint64_t op2, bool subtract,
                       A64_FP_Env *env) {
  const Fp_Value v[2] = {fp_unpack(f, op1, env), fp_unpack(f, op2, env)};
  const uint64_t bits[2] = {op1, op2};
  uint64_t result;
  if (fp_process_nans(f, v, bits, 2, &result, env)) return result;

  const bool sign1 = v[0].sign, sign2 = v[1].sign != subtract;
  const bool inf1 = v[0].type == FP_INFINITY, inf2 = v[1].type == FP_INFINITY;
  const bool zero1 = v[0].type == FP_ZERO, zero2 = v[1].type == FP_ZERO;
  if (inf1 && inf2 && sign1 != sign2) return fp_invalid(f, env);
  if ((inf1 && !sign1) || (inf2 && !sign2)) return fp_infinity(f, false);
  if ((inf1 && sign1) || (inf2 && sign2)) return fp_infinity(f, true);
  if (zero1 && zero2 && sign1 == sign2) return fp_zero(f, sign1);
  if (zero1 && zero2) return fp_exact_zero_sum(f, env);
  return fp_sum(f, fp_term(&v[0], sign1), fp_term(&v[1], sign2), env);
}

/* FPMul. */
static uint64_t fp_mul(const Fp_Format *f, uint64_t op1, uint64_t op2, A64_FP_Env *env) {
  const Fp_Value v[2] = {fp_unpack(f, op1, env), fp_unpack(f, op2, env)};
  const uint64_t bits[2] = {op1, op2};
  uint64_t result;
  if (fp_process_nans(f, v, bits, 2, &result, env)) return result;

  const bool sign = v[0].sign != v[1].sign;
  const bool inf1 = v[0].type == FP_INFINITY, inf2 = v[1].type == FP_INFINITY;
  const bool zero1 = v[0].type == FP_ZERO, zero2 = v[1].type == FP_ZERO;
  if ((inf1 && zero2) || (zero1 && inf2)) return fp_invalid(f, env);
  if (inf1 || inf2) return fp_infinity(f, sign);
  if (zero1 || zero2) return fp_zero(f, sign);
  return fp_round(f, sign, v[0].exp + v[1].exp, u128_mul64(v[0].sig, v[1].sig), env);
}

/* 2.0 and 1.5 with the given sign (FPTwo, FPOnePointFive). */
static uint64_t fp_two(const Fp_Format *f, bool sign) { return fp_pack(f, sign, (uint64_t)fmt_bias(f) + 1u, 0); }
static uint64_t fp_one_point_five(const Fp_Format *f, bool sign) {
  return fp_pack(f, sign, (uint64_t)fmt_bias(f), fmt_quiet_bit(f));
}

/* FPMulX: FPMul, except that 0 * infinity is 2.0 with the product's sign
 * instead of an invalid operation. */
static uint64_t fp_mulx(const Fp_Format *f, uint64_t op1, uint64_t op2, A64_FP_Env *env) {
  const Fp_Value v[2] = {fp_unpack(f, op1, env), fp_unpack(f, op2, env)};
  const uint64_t bits[2] = {op1, op2};
  uint64_t result;
  if (fp_process_nans(f, v, bits, 2, &result, env)) return result;
  const bool sign = v[0].sign != v[1].sign;
  const bool inf1 = v[0].type == FP_INFINITY, inf2 = v[1].type == FP_INFINITY;
  const bool zero1 = v[0].type == FP_ZERO, zero2 = v[1].type == FP_ZERO;
  if ((inf1 && zero2) || (zero1 && inf2)) return fp_two(f, sign);
  return fp_mul(f, op1, op2, env);
}

/* FPRecipStepFused (2 - op1 * op2) and FPRSqrtStepFused ((3 - op1 * op2) / 2),
 * each rounded once. op1 is negated before anything else, so a NaN op1
 * comes back with its sign inverted. 0 * infinity gives 2.0 or 1.5. */
#define FP_RSQRT_STEP_SIG 3u    /* 1.5 = 3 * 2^-1 */
#define FP_RSQRT_STEP_EXP (-1)
#define FP_RECIP_STEP_SIG 1u    /* 2.0 = 1 * 2^1 */
#define FP_RECIP_STEP_EXP 1

static uint64_t fp_step_fused(const Fp_Format *f, uint64_t op1, uint64_t op2, bool rsqrt, A64_FP_Env *env) {
  op1 ^= (uint64_t)1 << fmt_sign_shift(f);  /* FPNeg */
  const Fp_Value v[2] = {fp_unpack(f, op1, env), fp_unpack(f, op2, env)};
  const uint64_t bits[2] = {op1, op2};
  uint64_t result;
  if (fp_process_nans(f, v, bits, 2, &result, env)) return result;
  const bool inf1 = v[0].type == FP_INFINITY, inf2 = v[1].type == FP_INFINITY;
  const bool zero1 = v[0].type == FP_ZERO, zero2 = v[1].type == FP_ZERO;
  if ((inf1 && zero2) || (zero1 && inf2)) return rsqrt ? fp_one_point_five(f, false) : fp_two(f, false);
  if (inf1 || inf2) return fp_infinity(f, v[0].sign != v[1].sign);
  /* The halving of the rsqrt step is exact: it lowers both exponents. */
  const int32_t halve = rsqrt ? -1 : 0;
  const Fp_Term constant = {false, rsqrt ? FP_RSQRT_STEP_EXP : FP_RECIP_STEP_EXP,
                            u128_from(rsqrt ? FP_RSQRT_STEP_SIG : FP_RECIP_STEP_SIG)};
  const bool zero_p = zero1 || zero2;
  const Fp_Term product = {v[0].sign != v[1].sign, v[0].exp + v[1].exp + halve,
                           zero_p ? u128_from(0) : u128_mul64(v[0].sig, v[1].sig)};
  return fp_sum(f, constant, product, env);
}

/* FPMulAdd: addend + op1 * op2, NaNs in the order addend, op1, op2. */
static uint64_t fp_muladd(const Fp_Format *f, uint64_t addend, uint64_t op1, uint64_t op2,
                          A64_FP_Env *env) {
  const Fp_Value v[3] = {fp_unpack(f, addend, env), fp_unpack(f, op1, env), fp_unpack(f, op2, env)};
  const uint64_t bits[3] = {addend, op1, op2};
  const bool inf1 = v[1].type == FP_INFINITY, inf2 = v[2].type == FP_INFINITY;
  const bool zero1 = v[1].type == FP_ZERO, zero2 = v[2].type == FP_ZERO;
  const bool product_invalid = (inf1 && zero2) || (zero1 && inf2);

  uint64_t result;
  const bool done = fp_process_nans(f, v, bits, 3, &result, env);
  /* A quiet-NaN addend does not hide an invalid 0 * infinity. */
  if (v[0].type == FP_QNAN && product_invalid) return fp_invalid(f, env);
  if (done) return result;

  const bool sign_a = v[0].sign, sign_p = v[1].sign != v[2].sign;
  const bool inf_a = v[0].type == FP_INFINITY, zero_a = v[0].type == FP_ZERO;
  const bool inf_p = inf1 || inf2, zero_p = zero1 || zero2;
  if (product_invalid || (inf_a && inf_p && sign_a != sign_p)) return fp_invalid(f, env);
  if ((inf_a && !sign_a) || (inf_p && !sign_p)) return fp_infinity(f, false);
  if ((inf_a && sign_a) || (inf_p && sign_p)) return fp_infinity(f, true);
  if (zero_a && zero_p && sign_a == sign_p) return fp_zero(f, sign_a);
  if (zero_a && zero_p) return fp_exact_zero_sum(f, env);

  const Fp_Term product = {sign_p, v[1].exp + v[2].exp,
                           zero_p ? u128_from(0) : u128_mul64(v[1].sig, v[2].sig)};
  return fp_sum(f, fp_term(&v[0], sign_a), product, env);
}

/* FPDiv. The dividend is placed at the top of 128 bits, so the quotient of
 * a divisor of at most 53 bits keeps at least 75 bits; a nonzero remainder
 * becomes the sticky bit. */
#define FP_DIV_DIVIDEND_LEAD_BIT 127u

static U128 u128_div64(U128 n, uint64_t d, bool *remainder_nonzero) {
  U128 q = {0, 0};
  uint64_t rem = 0;
  for (uint32_t i = U128_BITS; i-- > 0;) {
    rem = (rem << 1) | (uint64_t)u128_bit(n, i);
    q = u128_shl(q, 1);
    if (rem >= d) {
      rem -= d;
      q.lo |= 1u;
    }
  }
  *remainder_nonzero = rem != 0;
  return q;
}

static uint64_t fp_div(const Fp_Format *f, uint64_t op1, uint64_t op2, A64_FP_Env *env) {
  const Fp_Value v[2] = {fp_unpack(f, op1, env), fp_unpack(f, op2, env)};
  const uint64_t bits[2] = {op1, op2};
  uint64_t result;
  if (fp_process_nans(f, v, bits, 2, &result, env)) return result;

  const bool sign = v[0].sign != v[1].sign;
  const bool inf1 = v[0].type == FP_INFINITY, inf2 = v[1].type == FP_INFINITY;
  const bool zero1 = v[0].type == FP_ZERO, zero2 = v[1].type == FP_ZERO;
  if ((inf1 && inf2) || (zero1 && zero2)) return fp_invalid(f, env);
  if (inf1 || zero2) {
    if (!inf1) env->flags |= A64_FPSR_DZC;
    return fp_infinity(f, sign);
  }
  if (zero1 || inf2) return fp_zero(f, sign);

  const uint32_t shift = FP_DIV_DIVIDEND_LEAD_BIT - u64_msb(v[0].sig);
  bool remainder_nonzero;
  U128 q = u128_div64(u128_shl(u128_from(v[0].sig), shift), v[1].sig, &remainder_nonzero);
  q.lo |= (uint64_t)remainder_nonzero;
  return fp_round(f, sign, v[0].exp - (int32_t)shift - v[1].exp, q, env);
}

/* FPSqrt. The radicand is placed at bit 126 or 127 so its exponent is even;
 * the integer square root then has 64 bits and an inexact root a sticky
 * bit. */
#define FP_SQRT_RADICAND_LEAD_BIT 126u
#define FP_SQRT_ROOT_BITS 64u

static uint64_t fp_sqrt(const Fp_Format *f, uint64_t op, A64_FP_Env *env) {
  const Fp_Value v = fp_unpack(f, op, env);
  if (fp_is_nan(v.type)) return fp_process_nan(f, v.type, op, env);
  if (v.type == FP_ZERO) return fp_zero(f, v.sign);
  if (v.type == FP_INFINITY && !v.sign) return fp_infinity(f, false);
  if (v.sign) return fp_invalid(f, env);

  uint32_t shift = FP_SQRT_RADICAND_LEAD_BIT - u64_msb(v.sig);
  int32_t exp = v.exp - (int32_t)shift;
  if (exp & 1) {
    shift++;
    exp--;
  }
  const U128 radicand = u128_shl(u128_from(v.sig), shift);
  uint64_t root = 0;
  for (uint32_t i = FP_SQRT_ROOT_BITS; i-- > 0;) {
    const uint64_t candidate = root | ((uint64_t)1 << i);
    if (u128_cmp(u128_mul64(candidate, candidate), radicand) <= 0) root = candidate;
  }
  const bool exact = u128_cmp(u128_mul64(root, root), radicand) == 0;
  return fp_round(f, false, exp / 2, u128_from(root | (uint64_t)!exact), env);
}

/* Orders two non-NaN unpacked values: <0, 0 or >0 as op1 <, = or > op2.
 * A flushed denormal compares as zero. */
static int fp_order(const Fp_Format *f, const Fp_Value *a, uint64_t a_bits, const Fp_Value *b,
                    uint64_t b_bits) {
  const uint64_t magnitude_mask = ((uint64_t)1 << fmt_sign_shift(f)) - 1u;
  const uint64_t ma = a->type == FP_ZERO ? 0 : (a_bits & magnitude_mask);
  const uint64_t mb = b->type == FP_ZERO ? 0 : (b_bits & magnitude_mask);
  if (ma == 0 && mb == 0) return 0;
  if (a->sign != b->sign) return a->sign ? -1 : 1;
  if (ma == mb) return 0;
  const int by_magnitude = ma > mb ? 1 : -1;
  return a->sign ? -by_magnitude : by_magnitude;
}

/* FPMax and FPMin. The chosen operand is returned as is: a finite value
 * rounds to itself, and a flushed denormal has become a zero. */
static uint64_t fp_minmax(const Fp_Format *f, uint64_t op1, uint64_t op2, bool is_max,
                          A64_FP_Env *env) {
  const Fp_Value v[2] = {fp_unpack(f, op1, env), fp_unpack(f, op2, env)};
  const uint64_t bits[2] = {op1, op2};
  uint64_t result;
  if (fp_process_nans(f, v, bits, 2, &result, env)) return result;

  const int order = fp_order(f, &v[0], op1, &v[1], op2);
  const bool pick1 = is_max ? order > 0 : order < 0;
  const Fp_Value *chosen = pick1 ? &v[0] : &v[1];
  if (chosen->type == FP_ZERO) {
    /* Max of zeros is -0 only if both are -0; min is -0 if either is. */
    const bool sign = is_max ? (v[0].sign && v[1].sign) : (v[0].sign || v[1].sign);
    return fp_zero(f, sign);
  }
  return pick1 ? op1 : op2;
}

/* FPMaxNum and FPMinNum: one quiet NaN loses to any number (it stands in as
 * -infinity for max, +infinity for min). */
static uint64_t fp_minmax_num(const Fp_Format *f, uint64_t op1, uint64_t op2, bool is_max,
                              A64_FP_Env *env) {
  const Fp_Type t1 = fp_unpack(f, op1, env).type, t2 = fp_unpack(f, op2, env).type;
  if (t1 == FP_QNAN && t2 != FP_QNAN) {
    op1 = fp_infinity(f, is_max);
  } else if (t1 != FP_QNAN && t2 == FP_QNAN) {
    op2 = fp_infinity(f, is_max);
  }
  return fp_minmax(f, op1, op2, is_max, env);
}

/* FPCompare. */
static uint32_t fp_compare(const Fp_Format *f, uint64_t op1, uint64_t op2, bool signal_all_nans,
                           A64_FP_Env *env) {
  const Fp_Value a = fp_unpack(f, op1, env), b = fp_unpack(f, op2, env);
  uint32_t nzcv;
  if (fp_is_nan(a.type) || fp_is_nan(b.type)) {
    nzcv = A64_FP_NZCV_UNORDERED;
    if (a.type == FP_SNAN || b.type == FP_SNAN || signal_all_nans) env->flags |= A64_FPSR_IOC;
  } else {
    const int order = fp_order(f, &a, op1, &b, op2);
    nzcv = order == 0 ? A64_FP_NZCV_EQUAL : (order < 0 ? A64_FP_NZCV_LESS : A64_FP_NZCV_GREATER);
  }
  return nzcv << A64_FP_NZCV_SHIFT;
}

/* ------------------------------------------------------------------ */
/* Estimates (SIMD-2): FRECPE, FRSQRTE, FRECPX, URECPE, URSQRTE.        */
/* ------------------------------------------------------------------ */

/* The estimates work on the 52-bit fraction of the pseudocode whatever the
 * format: single precision's 23 bits are left-aligned in it. */
#define FP_EST_FRAC_BITS 52u
#define FP_EST_FRAC_MASK ((UINT64_C(1) << FP_EST_FRAC_BITS) - 1u)
#define FP_EST_FRAC_TOP (FP_EST_FRAC_BITS - 1u)
#define FP_EST_INDEX_SHIFT 44u   /* fraction<51:44>: the table index */
#define FP_EST_LEAD 0x100u       /* the implicit 1 of a 9-bit index */
#define FP_EST_RSQRT_LOW_LEAD 0x80u
#define FP_EST_BYTE_MASK 0xFFu
#define FP_EST_RECIP_NUMERATOR (UINT32_C(1) << 19)
#define FP_EST_RSQRT_START 512u
#define FP_EST_RSQRT_LIMIT (UINT64_C(1) << 28)
#define FP_EST_INPUT_LIMIT 512u

/* RecipEstimate: a in [256, 512) is 0.5 <= x < 1 in steps of 1/512; the
 * result in [256, 512) is 1/x in steps of 1/256, rounded to nearest. */
static uint32_t recip_estimate(uint32_t a) {
  SWITCH_ASSERT(a >= FP_EST_LEAD && a < FP_EST_INPUT_LIMIT, "recip_estimate: input range");
  a = a * 2u + 1u;
  const uint32_t b = FP_EST_RECIP_NUMERATOR / a;
  return (b + 1u) / 2u;
}

/* RecipSqrtEstimate: a in [128, 512) is 0.25 <= x < 1; the result in
 * [256, 512) is 1/sqrt(x) in steps of 1/256. */
static uint32_t rsqrt_estimate(uint32_t a) {
  SWITCH_ASSERT(a >= FP_EST_RSQRT_LOW_LEAD && a < FP_EST_INPUT_LIMIT, "rsqrt_estimate: input range");
  if (a < FP_EST_LEAD) {
    a = a * 2u + 1u;          /* in units of 1/512, rounded to nearest */
  } else {
    a = (a >> 1) << 1;        /* drop the bottom bit */
    a = (a + 1u) * 2u;        /* in units of 1/256, rounded to nearest */
  }
  uint64_t b = FP_EST_RSQRT_START;
  while ((uint64_t)a * (b + 1u) * (b + 1u) < FP_EST_RSQRT_LIMIT) b++;
  return (uint32_t)((b + 1u) / 2u);
}

static uint64_t fp_est_fraction(const Fp_Format *f, uint64_t op) {
  return (op & fmt_frac_mask(f)) << (FP_EST_FRAC_BITS - f->frac_bits);
}

static uint64_t fp_est_pack(const Fp_Format *f, bool sign, int32_t exp, uint64_t fraction) {
  return fp_pack(f, sign, (uint64_t)exp, fraction >> (FP_EST_FRAC_BITS - f->frac_bits));
}

/* FPRecipEstimate. */
static uint64_t fp_recip_estimate(const Fp_Format *f, uint64_t op, A64_FP_Env *env) {
  const Fp_Value v = fp_unpack(f, op, env);
  if (fp_is_nan(v.type)) return fp_process_nan(f, v.type, op, env);
  if (v.type == FP_INFINITY) return fp_zero(f, v.sign);
  if (v.type == FP_ZERO) {
    env->flags |= A64_FPSR_DZC;
    return fp_infinity(f, v.sign);
  }
  const int32_t lead = v.exp + (int32_t)u64_msb(v.sig);  /* |value| in [2^lead, 2^(lead+1)) */
  if (lead < -(fmt_bias(f) + 1)) {
    /* The reciprocal overflows. */
    const uint32_t mode = fpcr_rmode(env);
    const bool to_infinity = mode == A64_FP_RMODE_NEAREST || (mode == A64_FP_RMODE_PLUS_INF && !v.sign) ||
                             (mode == A64_FP_RMODE_MINUS_INF && v.sign);
    env->flags |= A64_FPSR_OFC | A64_FPSR_IXC;
    return to_infinity ? fp_infinity(f, v.sign) : fp_max_normal(f, v.sign);
  }
  if ((env->fpcr & A64_FPCR_FZ) && lead >= fmt_bias(f) - 1) {
    /* The reciprocal would be a denormal: flushed. */
    env->flags |= A64_FPSR_UFC;
    return fp_zero(f, v.sign);
  }
  uint64_t fraction = fp_est_fraction(f, op);
  int32_t exp = (int32_t)((op >> f->frac_bits) & (uint64_t)fmt_exp_max_field(f));
  if (exp == 0) {
    if (((fraction >> FP_EST_FRAC_TOP) & 1u) == 0) {
      exp = -1;
      fraction = (fraction << 2) & FP_EST_FRAC_MASK;
    } else {
      fraction = (fraction << 1) & FP_EST_FRAC_MASK;
    }
  }
  const uint32_t scaled = FP_EST_LEAD | (uint32_t)(fraction >> FP_EST_INDEX_SHIFT);
  int32_t result_exp = 2 * fmt_bias(f) - 1 - exp;
  const uint32_t estimate = recip_estimate(scaled);
  fraction = (uint64_t)(estimate & FP_EST_BYTE_MASK) << FP_EST_INDEX_SHIFT;
  if (result_exp == 0) {
    fraction = (UINT64_C(1) << FP_EST_FRAC_TOP) | (fraction >> 1);
  } else if (result_exp == -1) {
    fraction = (UINT64_C(1) << (FP_EST_FRAC_TOP - 1u)) | (fraction >> 2);
    result_exp = 0;
  }
  return fp_est_pack(f, v.sign, result_exp, fraction);
}

/* FPRSqrtEstimate. */
static uint64_t fp_rsqrt_estimate(const Fp_Format *f, uint64_t op, A64_FP_Env *env) {
  const Fp_Value v = fp_unpack(f, op, env);
  if (fp_is_nan(v.type)) return fp_process_nan(f, v.type, op, env);
  if (v.type == FP_ZERO) {
    env->flags |= A64_FPSR_DZC;
    return fp_infinity(f, v.sign);
  }
  if (v.sign) return fp_invalid(f, env);
  if (v.type == FP_INFINITY) return fp_zero(f, false);
  uint64_t fraction = fp_est_fraction(f, op);
  int32_t exp = (int32_t)((op >> f->frac_bits) & (uint64_t)fmt_exp_max_field(f));
  if (exp == 0) {
    /* A denormal: normalize, counting the exponent down. */
    while (((fraction >> FP_EST_FRAC_TOP) & 1u) == 0) {
      fraction = (fraction << 1) & FP_EST_FRAC_MASK;
      exp--;
    }
    fraction = (fraction << 1) & FP_EST_FRAC_MASK;
  }
  const uint32_t scaled = ((uint32_t)exp & 1u) == 0
                              ? FP_EST_LEAD | (uint32_t)(fraction >> FP_EST_INDEX_SHIFT)
                              : FP_EST_RSQRT_LOW_LEAD | (uint32_t)(fraction >> (FP_EST_INDEX_SHIFT + 1u));
  const int32_t result_exp = (3 * fmt_bias(f) - 1 - exp) / 2;  /* the numerator is positive */
  const uint32_t estimate = rsqrt_estimate(scaled);
  return fp_est_pack(f, false, result_exp, (uint64_t)(estimate & FP_EST_BYTE_MASK) << FP_EST_INDEX_SHIFT);
}

/* FPRecpX: the exponent field inverted (a zero or denormal gives the
 * largest finite exponent), with a zero fraction. */
static uint64_t fp_recpx(const Fp_Format *f, uint64_t op, A64_FP_Env *env) {
  const Fp_Value v = fp_unpack(f, op, env);
  if (fp_is_nan(v.type)) return fp_process_nan(f, v.type, op, env);
  const uint64_t max_field = (uint64_t)fmt_exp_max_field(f);
  const uint64_t exp = (op >> f->frac_bits) & max_field;
  return fp_pack(f, v.sign, exp == 0 ? max_field - 1u : (~exp & max_field), 0);
}

/* ------------------------------------------------------------------ */
/* Conversions (FP-3).                                                 */
/* ------------------------------------------------------------------ */

/* FPConvertNaN: quiet, with the payload below the quiet bit kept left-
 * aligned (truncated when narrowing, zero-filled when widening). */
static uint64_t fp_convert_nan(const Fp_Format *to, const Fp_Format *from, uint64_t bits) {
  const bool sign = ((bits >> fmt_sign_shift(from)) & 1u) != 0;
  uint64_t payload = bits & (fmt_quiet_bit(from) - 1u);
  if (to->frac_bits > from->frac_bits) {
    payload <<= to->frac_bits - from->frac_bits;
  } else {
    payload >>= from->frac_bits - to->frac_bits;
  }
  return fp_pack(to, sign, (uint64_t)fmt_exp_max_field(to), fmt_quiet_bit(to) | payload);
}

/* FPConvert, rounding as `rounding` says. */
static uint64_t fp_convert_with(const Fp_Format *to, const Fp_Format *from, uint64_t op, uint32_t rounding,
                                A64_FP_Env *env) {
  const Fp_Value v = fp_unpack(from, op, env);
  const bool alt = fmt_alt_half(to, env);
  if (fp_is_nan(v.type)) {
    if (v.type == FP_SNAN || alt) env->flags |= A64_FPSR_IOC;
    if (alt) return fp_zero(to, v.sign);
    return (env->fpcr & A64_FPCR_DN) ? fp_default_nan(to) : fp_convert_nan(to, from, op);
  }
  if (v.type == FP_INFINITY) {
    if (!alt) return fp_infinity(to, v.sign);
    env->flags |= A64_FPSR_IOC;
    return fp_pack(to, v.sign, (uint64_t)fmt_exp_max_field(to), fmt_frac_mask(to));
  }
  if (v.type == FP_ZERO) return fp_zero(to, v.sign);
  return fp_round_with(to, v.sign, v.exp, u128_from(v.sig), rounding, env);
}

/* FPConvert, rounding with FPCR. */
static uint64_t fp_convert(const Fp_Format *to, const Fp_Format *from, uint64_t op, A64_FP_Env *env) {
  return fp_convert_with(to, from, op, fpcr_rmode(env), env);
}

/* The magnitude of a finite value rounded to an integer, by a rounding of
 * the signed value (FPRoundInt, FPToFixed: RoundDown, then an increment).
 * `scale` multiplies by 2^scale first. *inexact reports a discarded
 * fraction; *overflow a magnitude of 2^64 or more. */
#define FP_INT_MAGNITUDE_BITS 64

static uint64_t fp_round_magnitude(const Fp_Value *v, int32_t scale, uint32_t rounding, bool *inexact,
                                   bool *overflow) {
  *inexact = false;
  *overflow = false;
  if (v->type != FP_FINITE) return 0;
  const int32_t exp = v->exp + scale;
  if (exp >= 0) {
    if (exp + (int32_t)u64_msb(v->sig) >= FP_INT_MAGNITUDE_BITS) {
      *overflow = true;
      return 0;
    }
    return v->sig << exp;
  }
  const U128 sig = u128_from(v->sig);
  const uint32_t drop = (uint32_t)-exp;
  uint64_t magnitude = u128_shr(sig, drop).lo;
  const bool half = u128_bit(sig, drop - 1u);
  const bool rest = u128_low_bits_nonzero(sig, drop - 1u);
  *inexact = half || rest;
  bool round_up = false;
  switch (rounding) {
    case A64_FP_RMODE_NEAREST: round_up = half && (rest || (magnitude & 1u)); break;
    case A64_FP_ROUND_TIES_AWAY: round_up = half; break;
    case A64_FP_RMODE_PLUS_INF: round_up = *inexact && !v->sign; break;
    case A64_FP_RMODE_MINUS_INF: round_up = *inexact && v->sign; break;
    default: break;  /* toward zero */
  }
  if (round_up) {
    magnitude++;
    if (magnitude == 0) *overflow = true;
  }
  return magnitude;
}

/* FPRoundInt. A zero result keeps the operand's sign. */
static uint64_t fp_round_int(const Fp_Format *f, uint64_t op, uint32_t rounding, bool exact,
                             A64_FP_Env *env) {
  const Fp_Value v = fp_unpack(f, op, env);
  if (fp_is_nan(v.type)) return fp_process_nan(f, v.type, op, env);
  if (v.type == FP_INFINITY) return fp_infinity(f, v.sign);
  if (v.type == FP_ZERO) return fp_zero(f, v.sign);
  if (v.exp >= 0) return op;  /* already an integer */
  bool inexact, overflow;
  const uint64_t magnitude = fp_round_magnitude(&v, 0, rounding, &inexact, &overflow);
  if (inexact && exact) env->flags |= A64_FPSR_IXC;
  if (magnitude == 0) return fp_zero(f, v.sign);
  A64_FP_Env exact_env = {env->fpcr, 0};  /* an integer this small is exact */
  return fp_round_with(f, v.sign, 0, u128_from(magnitude), A64_FP_RMODE_ZERO, &exact_env);
}

/* FPToFixed: saturating; NaN converts to 0. Overflow raises IOC instead of
 * IXC. The result is the int_bits-wide two's complement pattern. */
static uint64_t fp_to_fixed(const Fp_Format *f, uint64_t op, uint32_t fbits, uint32_t int_bits,
                            bool is_unsigned, uint32_t rounding, A64_FP_Env *env) {
  const Fp_Value v = fp_unpack(f, op, env);
  const uint64_t width_mask = int_bits >= U64_BITS ? ~(uint64_t)0 : (((uint64_t)1 << int_bits) - 1u);
  if (fp_is_nan(v.type)) {
    env->flags |= A64_FPSR_IOC;
    return 0;
  }
  bool inexact, overflow;
  uint64_t magnitude = fp_round_magnitude(&v, (int32_t)fbits, rounding, &inexact, &overflow);
  if (v.type == FP_INFINITY) overflow = true;

  /* Saturation bounds as magnitudes: unsigned [0, 2^N - 1], signed
   * [-2^(N-1), 2^(N-1) - 1]. */
  const uint64_t positive_limit = is_unsigned ? width_mask : (width_mask >> 1);
  const uint64_t negative_limit = is_unsigned ? 0 : (width_mask >> 1) + 1u;
  uint64_t result;
  if (!v.sign) {
    if (overflow || magnitude > positive_limit) {
      overflow = true;
      magnitude = positive_limit;
    }
    result = magnitude;
  } else {
    if (overflow || magnitude > negative_limit) {
      overflow = true;
      magnitude = negative_limit;
    }
    result = (uint64_t)0 - magnitude;
  }
  if (overflow) {
    env->flags |= A64_FPSR_IOC;
  } else if (inexact) {
    env->flags |= A64_FPSR_IXC;
  }
  return result & width_mask;
}

/* FixedToFP, rounding with FPCR. A zero converts to +0. */
static uint64_t fp_from_fixed(const Fp_Format *f, uint64_t value, uint32_t fbits, uint32_t int_bits,
                              bool is_unsigned, A64_FP_Env *env) {
  const uint64_t width_mask = int_bits >= U64_BITS ? ~(uint64_t)0 : (((uint64_t)1 << int_bits) - 1u);
  value &= width_mask;
  const bool sign = !is_unsigned && ((value >> (int_bits - 1u)) & 1u) != 0;
  const uint64_t magnitude = sign ? (((uint64_t)0 - value) & width_mask) : value;
  if (magnitude == 0) return fp_zero(f, false);
  return fp_round(f, sign, -(int32_t)fbits, u128_from(magnitude), env);
}

/* ------------------------------------------------------------------ */
/* Public entry points.                                                */
/* ------------------------------------------------------------------ */

uint32_t a64_fp32_add(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_add(&FP32, a, b, false, env); }
uint32_t a64_fp32_sub(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_add(&FP32, a, b, true, env); }
uint32_t a64_fp32_mul(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_mul(&FP32, a, b, env); }
uint32_t a64_fp32_div(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_div(&FP32, a, b, env); }
uint32_t a64_fp32_max(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_minmax(&FP32, a, b, true, env); }
uint32_t a64_fp32_min(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_minmax(&FP32, a, b, false, env); }
uint32_t a64_fp32_maxnum(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_minmax_num(&FP32, a, b, true, env); }
uint32_t a64_fp32_minnum(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_minmax_num(&FP32, a, b, false, env); }
uint32_t a64_fp32_sqrt(uint32_t a, A64_FP_Env *env) { return (uint32_t)fp_sqrt(&FP32, a, env); }
uint32_t a64_fp32_muladd(uint32_t addend, uint32_t a, uint32_t b, A64_FP_Env *env) {
  return (uint32_t)fp_muladd(&FP32, addend, a, b, env);
}
uint32_t a64_fp32_compare(uint32_t a, uint32_t b, bool signal_all_nans, A64_FP_Env *env) {
  return fp_compare(&FP32, a, b, signal_all_nans, env);
}

uint64_t a64_fp64_add(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_add(&FP64, a, b, false, env); }
uint64_t a64_fp64_sub(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_add(&FP64, a, b, true, env); }
uint64_t a64_fp64_mul(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_mul(&FP64, a, b, env); }
uint64_t a64_fp64_div(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_div(&FP64, a, b, env); }
uint64_t a64_fp64_max(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_minmax(&FP64, a, b, true, env); }
uint64_t a64_fp64_min(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_minmax(&FP64, a, b, false, env); }
uint64_t a64_fp64_maxnum(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_minmax_num(&FP64, a, b, true, env); }
uint64_t a64_fp64_minnum(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_minmax_num(&FP64, a, b, false, env); }
uint64_t a64_fp64_sqrt(uint64_t a, A64_FP_Env *env) { return fp_sqrt(&FP64, a, env); }
uint64_t a64_fp64_muladd(uint64_t addend, uint64_t a, uint64_t b, A64_FP_Env *env) {
  return fp_muladd(&FP64, addend, a, b, env);
}
uint32_t a64_fp64_compare(uint64_t a, uint64_t b, bool signal_all_nans, A64_FP_Env *env) {
  return fp_compare(&FP64, a, b, signal_all_nans, env);
}

uint32_t a64_fp16_to_fp32(uint16_t a, A64_FP_Env *env) { return (uint32_t)fp_convert(&FP32, &FP16, a, env); }
uint64_t a64_fp16_to_fp64(uint16_t a, A64_FP_Env *env) { return fp_convert(&FP64, &FP16, a, env); }
uint16_t a64_fp32_to_fp16(uint32_t a, A64_FP_Env *env) { return (uint16_t)fp_convert(&FP16, &FP32, a, env); }
uint64_t a64_fp32_to_fp64(uint32_t a, A64_FP_Env *env) { return fp_convert(&FP64, &FP32, a, env); }
uint16_t a64_fp64_to_fp16(uint64_t a, A64_FP_Env *env) { return (uint16_t)fp_convert(&FP16, &FP64, a, env); }
uint32_t a64_fp64_to_fp32(uint64_t a, A64_FP_Env *env) { return (uint32_t)fp_convert(&FP32, &FP64, a, env); }

uint32_t a64_fp32_round_int(uint32_t a, uint32_t rounding, bool exact, A64_FP_Env *env) {
  return (uint32_t)fp_round_int(&FP32, a, rounding, exact, env);
}
uint64_t a64_fp64_round_int(uint64_t a, uint32_t rounding, bool exact, A64_FP_Env *env) {
  return fp_round_int(&FP64, a, rounding, exact, env);
}

uint64_t a64_fp32_to_fixed(uint32_t a, uint32_t fbits, uint32_t int_bits, bool is_unsigned,
                           uint32_t rounding, A64_FP_Env *env) {
  return fp_to_fixed(&FP32, a, fbits, int_bits, is_unsigned, rounding, env);
}
uint64_t a64_fp64_to_fixed(uint64_t a, uint32_t fbits, uint32_t int_bits, bool is_unsigned,
                           uint32_t rounding, A64_FP_Env *env) {
  return fp_to_fixed(&FP64, a, fbits, int_bits, is_unsigned, rounding, env);
}

uint32_t a64_fixed_to_fp32(uint64_t value, uint32_t fbits, uint32_t int_bits, bool is_unsigned,
                           A64_FP_Env *env) {
  return (uint32_t)fp_from_fixed(&FP32, value, fbits, int_bits, is_unsigned, env);
}
uint64_t a64_fixed_to_fp64(uint64_t value, uint32_t fbits, uint32_t int_bits, bool is_unsigned,
                           A64_FP_Env *env) {
  return fp_from_fixed(&FP64, value, fbits, int_bits, is_unsigned, env);
}

/* SIMD-2. */
uint32_t a64_fp32_mulx(uint32_t a, uint32_t b, A64_FP_Env *env) { return (uint32_t)fp_mulx(&FP32, a, b, env); }
uint64_t a64_fp64_mulx(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_mulx(&FP64, a, b, env); }
uint32_t a64_fp32_recip_step(uint32_t a, uint32_t b, A64_FP_Env *env) {
  return (uint32_t)fp_step_fused(&FP32, a, b, false, env);
}
uint64_t a64_fp64_recip_step(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_step_fused(&FP64, a, b, false, env); }
uint32_t a64_fp32_rsqrt_step(uint32_t a, uint32_t b, A64_FP_Env *env) {
  return (uint32_t)fp_step_fused(&FP32, a, b, true, env);
}
uint64_t a64_fp64_rsqrt_step(uint64_t a, uint64_t b, A64_FP_Env *env) { return fp_step_fused(&FP64, a, b, true, env); }
uint32_t a64_fp32_recip_estimate(uint32_t a, A64_FP_Env *env) { return (uint32_t)fp_recip_estimate(&FP32, a, env); }
uint64_t a64_fp64_recip_estimate(uint64_t a, A64_FP_Env *env) { return fp_recip_estimate(&FP64, a, env); }
uint32_t a64_fp32_rsqrt_estimate(uint32_t a, A64_FP_Env *env) { return (uint32_t)fp_rsqrt_estimate(&FP32, a, env); }
uint64_t a64_fp64_rsqrt_estimate(uint64_t a, A64_FP_Env *env) { return fp_rsqrt_estimate(&FP64, a, env); }
uint32_t a64_fp32_recpx(uint32_t a, A64_FP_Env *env) { return (uint32_t)fp_recpx(&FP32, a, env); }
uint64_t a64_fp64_recpx(uint64_t a, A64_FP_Env *env) { return fp_recpx(&FP64, a, env); }
uint32_t a64_fp64_to_fp32_round_odd(uint64_t a, A64_FP_Env *env) {
  return (uint32_t)fp_convert_with(&FP32, &FP64, a, FP_ROUND_ODD, env);
}

#define URECIP_SIGN_POS 31u
#define URSQRT_TOP2_POS 30u
#define UEST_INDEX_POS 23u
#define UEST_INDEX_MASK 0x1FFu
#define UEST_ALL_ONES 0xFFFFFFFFu

uint32_t a64_unsigned_recip_estimate(uint32_t a) {
  if ((a >> URECIP_SIGN_POS) == 0) return UEST_ALL_ONES;
  return recip_estimate((a >> UEST_INDEX_POS) & UEST_INDEX_MASK) << UEST_INDEX_POS;
}

uint32_t a64_unsigned_rsqrt_estimate(uint32_t a) {
  if ((a >> URSQRT_TOP2_POS) == 0) return UEST_ALL_ONES;
  return rsqrt_estimate((a >> UEST_INDEX_POS) & UEST_INDEX_MASK) << UEST_INDEX_POS;
}
