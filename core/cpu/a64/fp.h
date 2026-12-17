/**
 * Voland's soft-float library: the A64 scalar floating-point operations,
 * bit-exact to the Arm ARM pseudocode (FPAdd, FPMul, FPMulAdd, FPDiv,
 * FPSqrt, FPMax, FPMin, FPMaxNum, FPMinNum, FPCompare, FPRound,
 * FPProcessNaNs; Armv8.0 without FP16).
 *
 * Integer arithmetic only, no host floating point, so the result is the same
 * on every host and in WebAssembly, which has neither rounding modes nor
 * exception flags (WASM_JIT.md J7.8). The interpreter uses it for every FP
 * arithmetic instruction, and `wasm_jit` for its f64 fused multiply-add
 * helper (J7.9) and for any rounding mode other than round-to-nearest.
 *
 * Values are raw IEEE 754 bit patterns: binary32 in a uint32_t, binary64 in
 * a uint64_t. Each operation reads FPCR's RMode, FZ and DN from env->fpcr
 * and ORs the cumulative exception bits it raises into env->flags, in their
 * FPSR positions. The library always computes the flags; whether a backend
 * copies them into FPSR is its decision (DESIGN.md section 9: neither does).
 */
#ifndef SWITCH_CPU_A64_FP_H
#define SWITCH_CPU_A64_FP_H

#include <stdbool.h>
#include <stdint.h>

typedef struct A64_FP_Env {
  uint32_t fpcr;   /* in: RMode, FZ and DN are read; other bits are ignored */
  uint32_t flags;  /* out: A64_FPSR_* cumulative bits are ORed in, never cleared */
} A64_FP_Env;

/* FPSR cumulative exception bits. */
#define A64_FPSR_IOC 0x01u  /* invalid operation */
#define A64_FPSR_DZC 0x02u  /* division by zero */
#define A64_FPSR_OFC 0x04u  /* overflow */
#define A64_FPSR_UFC 0x08u  /* underflow */
#define A64_FPSR_IXC 0x10u  /* inexact */
#define A64_FPSR_IDC 0x80u  /* input denormal (flushed to zero by FZ) */
#define A64_FPSR_CUMULATIVE_MASK \
  (A64_FPSR_IOC | A64_FPSR_DZC | A64_FPSR_OFC | A64_FPSR_UFC | A64_FPSR_IXC | A64_FPSR_IDC)
#define A64_FPSR_QC 0x08000000u  /* cumulative saturation (SIMD) */

/* FPCR fields. */
#define A64_FPCR_RMODE_SHIFT 22u
#define A64_FPCR_RMODE_MASK 0x3u
#define A64_FPCR_FZ 0x01000000u   /* flush denormal inputs and outputs to zero */
#define A64_FPCR_DN 0x02000000u   /* every NaN result is the default NaN */
#define A64_FPCR_AHP 0x04000000u  /* alternative half precision (FP-3) */

#define A64_FP_RMODE_NEAREST 0u   /* round to nearest, ties to even */
#define A64_FP_RMODE_PLUS_INF 1u
#define A64_FP_RMODE_MINUS_INF 2u
#define A64_FP_RMODE_ZERO 3u
/* Round to nearest, ties away from zero: FRINTA and FCVTA* only (FP-3);
 * it is not an FPCR mode. */
#define A64_FP_ROUND_TIES_AWAY 4u

/* The bits MSR FPCR and MSR FPSR keep on the Cortex-A57; the others read as
 * zero. FPCR: AHP, DN, FZ, RMode, Stride, Len (Stride and Len only matter to
 * AArch32). The trap enables (IOE..IXE, IDE) and FZ16 are not implemented.
 * FPSR: N, Z, C, V (AArch32), QC and the cumulative exception bits. */
#define A64_FPCR_WRITE_MASK 0x07F70000u
#define A64_FPSR_WRITE_MASK 0xF800009Fu

/* FPCompare's NZCV results, in bits [31:28] of the returned word (the
 * layout of NZCV as a system register). */
#define A64_FP_NZCV_SHIFT 28u
#define A64_FP_NZCV_EQUAL 0x6u      /* Z C */
#define A64_FP_NZCV_LESS 0x8u       /* N */
#define A64_FP_NZCV_GREATER 0x2u    /* C */
#define A64_FP_NZCV_UNORDERED 0x3u  /* C V */

/* The default NaN (FPCR.DN = 1, and invalid operations). */
#define A64_FP32_DEFAULT_NAN 0x7FC00000u
#define A64_FP64_DEFAULT_NAN UINT64_C(0x7FF8000000000000)
#define A64_FP16_DEFAULT_NAN 0x7E00u

/* Single precision. */
uint32_t a64_fp32_add(uint32_t a, uint32_t b, A64_FP_Env *env);
uint32_t a64_fp32_sub(uint32_t a, uint32_t b, A64_FP_Env *env);
uint32_t a64_fp32_mul(uint32_t a, uint32_t b, A64_FP_Env *env);
uint32_t a64_fp32_div(uint32_t a, uint32_t b, A64_FP_Env *env);
uint32_t a64_fp32_max(uint32_t a, uint32_t b, A64_FP_Env *env);
uint32_t a64_fp32_min(uint32_t a, uint32_t b, A64_FP_Env *env);
uint32_t a64_fp32_maxnum(uint32_t a, uint32_t b, A64_FP_Env *env);
uint32_t a64_fp32_minnum(uint32_t a, uint32_t b, A64_FP_Env *env);
uint32_t a64_fp32_sqrt(uint32_t a, A64_FP_Env *env);
/* addend + a * b with a single rounding (FPMulAdd; NaN order addend, a, b). */
uint32_t a64_fp32_muladd(uint32_t addend, uint32_t a, uint32_t b, A64_FP_Env *env);
/* NZCV in bits [31:28]. signal_all_nans: FCMPE (a quiet NaN raises IOC too). */
uint32_t a64_fp32_compare(uint32_t a, uint32_t b, bool signal_all_nans, A64_FP_Env *env);

/* Double precision. */
uint64_t a64_fp64_add(uint64_t a, uint64_t b, A64_FP_Env *env);
uint64_t a64_fp64_sub(uint64_t a, uint64_t b, A64_FP_Env *env);
uint64_t a64_fp64_mul(uint64_t a, uint64_t b, A64_FP_Env *env);
uint64_t a64_fp64_div(uint64_t a, uint64_t b, A64_FP_Env *env);
uint64_t a64_fp64_max(uint64_t a, uint64_t b, A64_FP_Env *env);
uint64_t a64_fp64_min(uint64_t a, uint64_t b, A64_FP_Env *env);
uint64_t a64_fp64_maxnum(uint64_t a, uint64_t b, A64_FP_Env *env);
uint64_t a64_fp64_minnum(uint64_t a, uint64_t b, A64_FP_Env *env);
uint64_t a64_fp64_sqrt(uint64_t a, A64_FP_Env *env);
uint64_t a64_fp64_muladd(uint64_t addend, uint64_t a, uint64_t b, A64_FP_Env *env);
uint32_t a64_fp64_compare(uint64_t a, uint64_t b, bool signal_all_nans, A64_FP_Env *env);

/* Precision conversions (FPConvert; FP-3), rounding with FPCR. Half
 * precision follows FPCR.AHP: the alternative format has no infinities or
 * NaNs, so converting an infinity to it gives the largest value and a NaN
 * gives zero, each raising IOC. FZ does not apply to half precision in
 * Armv8.0. A NaN keeps its sign and the top of its payload, and is quieted;
 * DN gives the default NaN. */
uint32_t a64_fp16_to_fp32(uint16_t a, A64_FP_Env *env);
uint64_t a64_fp16_to_fp64(uint16_t a, A64_FP_Env *env);
uint16_t a64_fp32_to_fp16(uint32_t a, A64_FP_Env *env);
uint64_t a64_fp32_to_fp64(uint32_t a, A64_FP_Env *env);
uint16_t a64_fp64_to_fp16(uint64_t a, A64_FP_Env *env);
uint32_t a64_fp64_to_fp32(uint64_t a, A64_FP_Env *env);

/* FPRoundInt: rounding is an A64_FP_RMODE_* or A64_FP_ROUND_TIES_AWAY.
 * exact (FRINTX) raises IXC when the result differs from the operand. A
 * zero result keeps the operand's sign. */
uint32_t a64_fp32_round_int(uint32_t a, uint32_t rounding, bool exact, A64_FP_Env *env);
uint64_t a64_fp64_round_int(uint64_t a, uint32_t rounding, bool exact, A64_FP_Env *env);

/* FPToFixed: a * 2^fbits rounded as `rounding` says and saturated to an
 * int_bits-wide (32 or 64) signed or unsigned integer, returned zero-
 * extended. A NaN gives 0. NaN or saturation raises IOC; otherwise an
 * inexact result raises IXC. fbits 0 is the plain integer conversion. */
uint64_t a64_fp32_to_fixed(uint32_t a, uint32_t fbits, uint32_t int_bits, bool is_unsigned,
                           uint32_t rounding, A64_FP_Env *env);
uint64_t a64_fp64_to_fixed(uint64_t a, uint32_t fbits, uint32_t int_bits, bool is_unsigned,
                           uint32_t rounding, A64_FP_Env *env);

/* FixedToFP: the low int_bits of value, signed or unsigned, divided by
 * 2^fbits, rounded with FPCR. Zero converts to +0. */
uint32_t a64_fixed_to_fp32(uint64_t value, uint32_t fbits, uint32_t int_bits, bool is_unsigned,
                           A64_FP_Env *env);
uint64_t a64_fixed_to_fp64(uint64_t value, uint32_t fbits, uint32_t int_bits, bool is_unsigned,
                           A64_FP_Env *env);

/* Advanced SIMD (SIMD-2). */

/* FPMulX (FMULX): FPMul, except that 0 * infinity is 2.0 with the sign of
 * the product, and not an invalid operation. */
uint32_t a64_fp32_mulx(uint32_t a, uint32_t b, A64_FP_Env *env);
uint64_t a64_fp64_mulx(uint64_t a, uint64_t b, A64_FP_Env *env);

/* FPRecipStepFused (FRECPS): 2 - a*b; FPRSqrtStepFused (FRSQRTS):
 * (3 - a*b) / 2; each fused, rounded once. a is negated before NaN
 * processing, so a NaN in a returns with its sign inverted. 0 * infinity
 * gives +2.0 and +1.5. */
uint32_t a64_fp32_recip_step(uint32_t a, uint32_t b, A64_FP_Env *env);
uint64_t a64_fp64_recip_step(uint64_t a, uint64_t b, A64_FP_Env *env);
uint32_t a64_fp32_rsqrt_step(uint32_t a, uint32_t b, A64_FP_Env *env);
uint64_t a64_fp64_rsqrt_step(uint64_t a, uint64_t b, A64_FP_Env *env);

/* FPRecipEstimate (FRECPE) and FPRSqrtEstimate (FRSQRTE): 8-bit estimates
 * from Arm's RecipEstimate and RecipSqrtEstimate. FRECPE of a value whose
 * reciprocal overflows gives infinity or the largest finite value by the
 * rounding mode (OFC, IXC); under FZ a reciprocal that would be a denormal
 * is flushed to zero (UFC). FRSQRTE of a negative value is invalid. */
uint32_t a64_fp32_recip_estimate(uint32_t a, A64_FP_Env *env);
uint64_t a64_fp64_recip_estimate(uint64_t a, A64_FP_Env *env);
uint32_t a64_fp32_rsqrt_estimate(uint32_t a, A64_FP_Env *env);
uint64_t a64_fp64_rsqrt_estimate(uint64_t a, A64_FP_Env *env);

/* FPRecpX (FRECPX): the exponent field inverted, the fraction zero; a zero
 * or denormal gives the largest finite exponent. */
uint32_t a64_fp32_recpx(uint32_t a, A64_FP_Env *env);
uint64_t a64_fp64_recpx(uint64_t a, A64_FP_Env *env);

/* FPConvert from double to single, rounding to odd (FCVTXN): truncate,
 * and set the lowest bit if anything was discarded. An overflow gives the
 * largest finite value. */
uint32_t a64_fp64_to_fp32_round_odd(uint64_t a, A64_FP_Env *env);

/* UnsignedRecipEstimate (URECPE) and UnsignedRSqrtEstimate (URSQRTE) of a
 * 32-bit fixed-point value with the binary point above bit 31. */
uint32_t a64_unsigned_recip_estimate(uint32_t a);
uint32_t a64_unsigned_rsqrt_estimate(uint32_t a);

#endif /* SWITCH_CPU_A64_FP_H */
