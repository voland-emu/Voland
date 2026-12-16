/**
 * Helpers the generated decoder (gen/a64_decode.c) and the instruction
 * semantics call. Everything here is a pure function of its arguments, so
 * the interpreter and `wasm_jit` can share it (J3).
 */
#ifndef SWITCH_CPU_A64_DECODE_SUPPORT_H
#define SWITCH_CPU_A64_DECODE_SUPPORT_H

#include <stdbool.h>
#include <stdint.h>

#include "cpu/a64/decoder.h"
#include "cpu/a64/fp.h" /* rounding codes named by the FP-3 forms */

/* Sign-extends the low `bits` bits of `value` to 64 bits. */
#define A64_SEXT(value, bits)                                              \
  ((((uint64_t)(value)) ^ ((uint64_t)1 << ((bits) - 1))) - ((uint64_t)1 << ((bits) - 1)))

/* Instruction bits [20:5], unshifted: the CPU_SYSREG_ENCODE layout (cpu.h). */
#define A64_SYSREG_FIELD_MASK 0x001FFFE0u
#define A64_SYSREG_ENCODING(word) ((word) & A64_SYSREG_FIELD_MASK)

/* op1:CRn:CRm:op2, instruction bits [18:5] shifted down: the SYS operand. */
#define A64_SYS_OPERAND_SHIFT 5u
#define A64_SYS_OPERAND_MASK 0x3FFFu
#define A64_SYS_OPERAND(word) (((word) >> A64_SYS_OPERAND_SHIFT) & A64_SYS_OPERAND_MASK)

/* Packs a SYS operand from its four fields, for tests and the cache
 * maintenance decode. */
#define A64_SYS_OPERAND_PACK(op1, crn, crm, op2) \
  ((((uint32_t)(op1)) << 11) | (((uint32_t)(crn)) << 7) | (((uint32_t)(crm)) << 3) | ((uint32_t)(op2)))

#define A64_BITMASK_INVALID 0u

static inline uint32_t a64_highest_set_bit(uint32_t value) {
  uint32_t position = 0;
  while (value >>= 1) position++;
  return position;
}

/* Bit position of the lowest set bit; 32 for zero. */
#define A64_NO_SET_BIT 32u
static inline uint32_t a64_lowest_set_bit(uint32_t value) {
  if (value == 0) return A64_NO_SET_BIT;
  uint32_t position = 0;
  while (!(value & 1u)) {
    value >>= 1;
    position++;
  }
  return position;
}

static inline uint64_t a64_replicate(uint64_t element, uint32_t element_bits,
                                     uint32_t total_bits) {
  uint64_t result = 0;
  for (uint32_t shift = 0; shift < total_bits; shift += element_bits) result |= element << shift;
  return result;
}

static inline uint64_t a64_ones(uint32_t count) {
  return count >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << count) - 1);
}

static inline uint64_t a64_ror(uint64_t value, uint32_t amount, uint32_t bits) {
  amount %= bits;
  if (amount == 0) return value;
  const uint64_t mask = a64_ones(bits);
  return ((value >> amount) | (value << (bits - amount))) & mask;
}

/* The architecture's bitmask-immediate expansion (logical immediate). Returns
 * A64_BITMASK_INVALID (0) for a reserved encoding; valid immediates are never
 * all-zero or all-ones, so 0 is unambiguous. */
static inline uint64_t a64_decode_bitmask(uint32_t n, uint32_t imms, uint32_t immr,
                                          uint32_t datasize) {
  const uint32_t combined = (n << 6) | (~imms & 0x3Fu);
  if (combined == 0) return A64_BITMASK_INVALID;
  const uint32_t len = a64_highest_set_bit(combined);
  if (len < 1) return A64_BITMASK_INVALID;
  const uint32_t esize = 1u << len;
  if (esize > datasize) return A64_BITMASK_INVALID;
  const uint32_t levels = esize - 1;
  if ((imms & levels) == levels) return A64_BITMASK_INVALID;
  const uint32_t s = imms & levels;
  const uint32_t r = immr & levels;
  const uint64_t element = a64_ones(s + 1);
  return a64_replicate(a64_ror(element, r, esize), esize, datasize);
}

/* The bitfield-move masks (SBFM/BFM/UBFM). wmask selects the bits moved in,
 * tmask the bits of the result that are written. Valid for every encoding the
 * decoder accepts (N == sf, 32-bit fields below 32). */
static inline void a64_decode_bitfield_masks(uint32_t n, uint32_t imms, uint32_t immr,
                                             uint32_t datasize, uint64_t *wmask,
                                             uint64_t *tmask) {
  const uint32_t len = a64_highest_set_bit((n << 6) | (~imms & 0x3Fu));
  const uint32_t esize = 1u << len;
  const uint32_t levels = esize - 1;
  const uint32_t s = imms & levels;
  const uint32_t r = immr & levels;
  const uint32_t diff = (s - r) & levels;
  *wmask = a64_replicate(a64_ror(a64_ones(s + 1), r, esize), esize, datasize);
  *tmask = a64_replicate(a64_ones(diff + 1), esize, datasize);
}

/* VFPExpandImm: the 8-bit immediate of FMOV (immediate) as the IEEE bit
 * pattern of a `datasize`-bit (32 or 64) value, in the low bits of the
 * result. imm8 is a:b:cdefgh; the value is (-1)^a * (16 + efgh) / 16 *
 * 2^(NOT(b):c:d - 3), so the exponent field is NOT(b), b replicated, c:d. */
#define A64_FP_IMM8_SIGN_BIT 7u
#define A64_FP_IMM8_B_BIT 6u
#define A64_FP_IMM8_EXP_LOW_MASK 0x3u  /* c:d, bits 5:4 */
#define A64_FP_IMM8_EXP_LOW_POS 4u
#define A64_FP_IMM8_FRAC_MASK 0xFu     /* efgh, bits 3:0 */
#define A64_FP_IMM8_FRAC_BITS 4u
#define A64_FP32_EXP_BITS 8u
#define A64_FP32_FRAC_BITS 23u
#define A64_FP64_EXP_BITS 11u
#define A64_FP64_FRAC_BITS 52u

static inline uint64_t a64_vfp_expand_imm(uint32_t imm8, uint32_t datasize) {
  const uint32_t exp_bits = datasize == 64u ? A64_FP64_EXP_BITS : A64_FP32_EXP_BITS;
  const uint32_t frac_bits = datasize == 64u ? A64_FP64_FRAC_BITS : A64_FP32_FRAC_BITS;
  const uint64_t sign = (imm8 >> A64_FP_IMM8_SIGN_BIT) & 1u;
  const uint64_t b = (imm8 >> A64_FP_IMM8_B_BIT) & 1u;
  const uint32_t replicated = exp_bits - 3u; /* exponent = NOT(b) : Replicate(b, E-3) : c:d */
  const uint64_t exponent = ((b ^ 1u) << (exp_bits - 1u)) | ((b ? a64_ones(replicated) : 0u) << 2u) |
                            ((imm8 >> A64_FP_IMM8_EXP_LOW_POS) & A64_FP_IMM8_EXP_LOW_MASK);
  const uint64_t fraction = (uint64_t)(imm8 & A64_FP_IMM8_FRAC_MASK) << (frac_bits - A64_FP_IMM8_FRAC_BITS);
  return (sign << (exp_bits + frac_bits)) | (exponent << frac_bits) | fraction;
}

/* AdvSIMDExpandImm (Arm ARM): the 64-bit pattern a modified-immediate
 * instruction (MOVI, MVNI, ORR, BIC, FMOV vector) builds from op, cmode and
 * imm8. MVNI and BIC invert it; a 128-bit operation repeats it. */
#define A64_SIMD_IMM_CMODE_KIND_SHIFT 1u  /* cmode<3:1> selects the shape */
#define A64_SIMD_IMM_SHIFT_BYTES_MASK 0x3u /* cmode<2:1>: the byte the imm8 lands in */
#define A64_SIMD_IMM_KIND32_LIMIT 4u      /* cmode 0xx: 32-bit lanes, LSL 0/8/16/24;
                                           * cmode 10x: 16-bit lanes, LSL 0/8 */
#define A64_SIMD_IMM_KIND_MSL 0x6u        /* cmode 110: 32-bit lanes, shifted ones in */
                                          /* cmode 111: bytes, the 64-bit byte mask, FP */
#define A64_SIMD_IMM_16_SHIFT_MASK 0x1u
#define A64_SIMD_IMM_BYTE_BITS 8u
#define A64_SIMD_IMM_BYTE_MASK 0xFFu
#define A64_SIMD_IMM_HALF_BITS 16u
#define A64_SIMD_IMM_WORD_BITS 32u
#define A64_SIMD_IMM_DOUBLE_BITS 64u
#define A64_SIMD_IMM_INVERT (~(uint64_t)0) /* MVNI and BIC: XOR the pattern with this */

static inline uint64_t a64_advsimd_expand_imm(uint32_t op, uint32_t cmode, uint32_t imm8) {
  const uint32_t kind = cmode >> A64_SIMD_IMM_CMODE_KIND_SHIFT;
  const uint64_t byte = imm8 & A64_SIMD_IMM_BYTE_MASK;
  if (kind < A64_SIMD_IMM_KIND32_LIMIT) {
    const uint32_t shift = (kind & A64_SIMD_IMM_SHIFT_BYTES_MASK) * A64_SIMD_IMM_BYTE_BITS;
    return a64_replicate(byte << shift, A64_SIMD_IMM_WORD_BITS, A64_SIMD_IMM_DOUBLE_BITS);
  }
  if (kind < A64_SIMD_IMM_KIND_MSL) {
    const uint32_t shift = (kind & A64_SIMD_IMM_16_SHIFT_MASK) * A64_SIMD_IMM_BYTE_BITS;
    return a64_replicate(byte << shift, A64_SIMD_IMM_HALF_BITS, A64_SIMD_IMM_DOUBLE_BITS);
  }
  if (kind == A64_SIMD_IMM_KIND_MSL) {
    /* MSL #8 (cmode<0> = 0) or #16: the vacated low bits fill with ones. */
    const uint32_t shift = (cmode & 1u) ? 2u * A64_SIMD_IMM_BYTE_BITS : A64_SIMD_IMM_BYTE_BITS;
    return a64_replicate((byte << shift) | a64_ones(shift), A64_SIMD_IMM_WORD_BITS, A64_SIMD_IMM_DOUBLE_BITS);
  }
  if (!(cmode & 1u)) {
    if (!op) return a64_replicate(byte, A64_SIMD_IMM_BYTE_BITS, A64_SIMD_IMM_DOUBLE_BITS);
    uint64_t mask = 0; /* op = 1: each imm8 bit becomes a byte of ones */
    for (uint32_t bit = 0; bit < A64_SIMD_IMM_BYTE_BITS; bit++) {
      if ((imm8 >> bit) & 1u) mask |= (uint64_t)A64_SIMD_IMM_BYTE_MASK << (bit * A64_SIMD_IMM_BYTE_BITS);
    }
    return mask;
  }
  if (!op) {
    return a64_replicate(a64_vfp_expand_imm(imm8, A64_SIMD_IMM_WORD_BITS), A64_SIMD_IMM_WORD_BITS,
                         A64_SIMD_IMM_DOUBLE_BITS);
  }
  return a64_vfp_expand_imm(imm8, A64_SIMD_IMM_DOUBLE_BITS);
}

#endif /* SWITCH_CPU_A64_DECODE_SUPPORT_H */
