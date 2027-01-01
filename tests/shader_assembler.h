/**
 * Maxwell instructions and programs for tests. The words are put together
 * from envytools' table (envydis/gm107.c), not from decompiler.c's names:
 * each macro has the opcode as in the table's row and its fields' positions.
 */
#ifndef VOLAND_TESTS_SHADER_ASSEMBLER_H
#define VOLAND_TESTS_SHADER_ASSEMBLER_H

#include <stdint.h>
#include <string.h>

#define SA_RZ 255u
#define SA_AT(value, bit) ((uint64_t)(value) << (bit))
#define SA_PT SA_AT(7, 16)
#define SA_NEVER SA_AT(15, 16)
#define SA_R0(r) SA_AT(r, 0)
#define SA_R8(r) SA_AT(r, 8)
#define SA_R20(r) SA_AT(r, 20)
#define SA_R39(r) SA_AT(r, 39)
/* c<buffer>[offset], for arithmetic; the 20-bit immediates; the 32-bit one */
#define SA_C(buffer, offset) (SA_AT(buffer, 34) | SA_AT((offset) / 4, 20))
#define SA_I20(value) (SA_AT((uint32_t)(value) & 0x7FFFFu, 20) | SA_AT((uint32_t)(value) >> 31, 56))
#define SA_F20(bits) (SA_AT((uint32_t)(bits) >> 12 & 0x7FFFFu, 20) | SA_AT((uint32_t)(bits) >> 31, 56))
#define SA_I32(value) SA_AT((uint32_t)(value), 20)

#define SA_OP(high, low) (SA_AT(high, 48) | SA_PT | (low))
#define SA_MOV(d, a) SA_OP(0x5C98, SA_R0(d) | SA_R20(a) | SA_AT(15, 39))
#define SA_MOV_C(d, c) SA_OP(0x4C98, SA_R0(d) | (c) | SA_AT(15, 39))
#define SA_MOV_I(d, i) SA_OP(0x3898, SA_R0(d) | SA_I20(i) | SA_AT(15, 39))
#define SA_MOV32I(d, i) SA_OP(0x0100, SA_R0(d) | SA_I32(i) | SA_AT(15, 12))
#define SA_FADD(d, a, b) SA_OP(0x5C58, SA_R0(d) | SA_R8(a) | SA_R20(b))
#define SA_FADD_C(d, a, c) SA_OP(0x4C58, SA_R0(d) | SA_R8(a) | (c))
#define SA_FADD_I(d, a, f) SA_OP(0x3858, SA_R0(d) | SA_R8(a) | SA_F20(f))
#define SA_FADD32I(d, a, f) SA_OP(0x0800, SA_R0(d) | SA_R8(a) | SA_I32(f))
#define SA_FMUL(d, a, b) SA_OP(0x5C68, SA_R0(d) | SA_R8(a) | SA_R20(b))
/* The product times 1/2, 1/4, 1/8, 8, 4 or 2; not in the 32I form. */
#define SA_FMUL_SCALE(n) SA_AT(n, 41)
#define SA_FMUL_C(d, a, c) SA_OP(0x4C68, SA_R0(d) | SA_R8(a) | (c))
#define SA_FMUL_I(d, a, f) SA_OP(0x3868, SA_R0(d) | SA_R8(a) | SA_F20(f))
#define SA_FMUL32I(d, a, f) SA_OP(0x1E00, SA_R0(d) | SA_R8(a) | SA_I32(f))
#define SA_FFMA(d, a, b, c) SA_OP(0x5980, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_R39(c))
#define SA_FFMA_RC(d, a, b, c) SA_OP(0x5180, SA_R0(d) | SA_R8(a) | SA_R39(b) | (c))
#define SA_FFMA_CR(d, a, b, c) SA_OP(0x4980, SA_R0(d) | SA_R8(a) | (b) | SA_R39(c))
#define SA_FFMA_I(d, a, f, c) SA_OP(0x3280, SA_R0(d) | SA_R8(a) | SA_F20(f) | SA_R39(c))
#define SA_FFMA32I(d, a, f) SA_OP(0x0C00, SA_R0(d) | SA_R8(a) | SA_I32(f))
#define SA_RCP(d, a) SA_OP(0x5080, SA_R0(d) | SA_R8(a) | SA_AT(4, 20))
#define SA_RSQ(d, a) SA_OP(0x5080, SA_R0(d) | SA_R8(a) | SA_AT(5, 20))
#define SA_IADD(d, a, b) SA_OP(0x5C10, SA_R0(d) | SA_R8(a) | SA_R20(b))
#define SA_IADD_C(d, a, c) SA_OP(0x4C10, SA_R0(d) | SA_R8(a) | (c))
#define SA_IADD_I(d, a, i) SA_OP(0x3810, SA_R0(d) | SA_R8(a) | SA_I20(i))
#define SA_IADD32I(d, a, i) SA_OP(0x1C00, SA_R0(d) | SA_R8(a) | SA_I32(i))
#define SA_ISCADD(d, a, b, s) SA_OP(0x5C18, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_AT(s, 39))
#define SA_ISCADD_I(d, a, i, s) SA_OP(0x3818, SA_R0(d) | SA_R8(a) | SA_I20(i) | SA_AT(s, 39))
#define SA_ISCADD32I(d, a, i, s) SA_OP(0x1400, SA_R0(d) | SA_R8(a) | SA_I32(i) | SA_AT(s, 53))
#define SA_SHL(d, a, b) SA_OP(0x5C48, SA_R0(d) | SA_R8(a) | SA_R20(b))
#define SA_SHL_I(d, a, i) SA_OP(0x3848, SA_R0(d) | SA_R8(a) | SA_I20(i))
#define SA_SHR(d, a, b) SA_OP(0x5C28, SA_R0(d) | SA_R8(a) | SA_R20(b))
#define SA_SHR_I(d, a, i) SA_OP(0x3828, SA_R0(d) | SA_R8(a) | SA_I20(i))
#define SA_SHIFT_WRAP SA_AT(1, 39)
#define SA_SHR_SIGNED SA_AT(1, 48)
/* Modifiers of FADD's register, constant and short forms, and saturation. */
#define SA_NEGATE_A SA_AT(1, 48)
#define SA_ABSOLUTE_A SA_AT(1, 46)
#define SA_NEGATE_B SA_AT(1, 45)
#define SA_ABSOLUTE_B SA_AT(1, 49)
#define SA_SATURATE SA_AT(1, 50)
/* ld b32/b64 d, c<buffer>[a + offset] */
#define SA_LDC(d, buffer, a, offset) \
  SA_OP(0xEF90, SA_AT(4, 48) | SA_R0(d) | SA_R8(a) | SA_AT((uint32_t)(offset) & 0xFFFFu, 20) | SA_AT(buffer, 36))
#define SA_LDC64(d, buffer, a, offset) (SA_LDC(d, buffer, a, offset) ^ SA_AT(1, 48))
/* ld/st a[offset], `words` registers */
#define SA_ALD(d, offset, words) \
  SA_OP(0xEFD8, SA_R0(d) | SA_R8(SA_RZ) | SA_AT(offset, 20) | SA_R39(SA_RZ) | SA_AT((words)-1, 47))
#define SA_AST(offset, s, words) \
  SA_OP(0xEFF0, SA_R0(s) | SA_R8(SA_RZ) | SA_AT(offset, 20) | SA_R39(SA_RZ) | SA_AT((words)-1, 47))
#define SA_IPA(d, offset, mode, factor)                                                        \
  SA_OP(0xE000, SA_R0(d) | SA_R8(SA_RZ) | SA_R20(factor) | SA_AT(offset, 28) | SA_R39(SA_RZ) | \
                    SA_AT(7, 47) | SA_AT(mode, 54))
#define SA_IPA_PASS(d, offset) SA_IPA(d, offset, 0, SA_RZ)
#define SA_IPA_MULTIPLY(d, offset, factor) SA_IPA(d, offset, 1, factor)
#define SA_IPA_CONSTANT(d, offset) SA_IPA(d, offset, 2, SA_RZ)
/* tex d, 2D, the coordinates in a and a + 1, the bias or level in b; the
 * handle at a word of the handles' buffer; results as `mask` says */
#define SA_TEX(d, a, b, word, mask) \
  SA_OP(0xC038, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_AT(1, 29) | SA_AT(mask, 31) | SA_AT(word, 36))
#define SA_TEX_LZ SA_AT(1, 55)
#define SA_TEX_LB SA_AT(2, 55)
#define SA_TEX_LL SA_AT(3, 55)
/* texs f32: `kind` 1 2D, 2 2D lz, 3 2D ll; results in the pairs d and high */
#define SA_TEXS(d, high, a, b, word, kind, components)                                        \
  SA_OP(0xD800, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_AT(high, 28) | SA_AT(word, 36) | \
                    SA_AT(components, 50) | SA_AT(kind, 53))
/* An instruction under predicate `p` instead of always; SA_NOT(p) for !p. */
#define SA_IF(p, word) (((word) & ~SA_AT(15, 16)) | SA_AT(p, 16))
#define SA_NOT(p) ((p) | 8u)
/* fsetp/isetp p, q, a <compare> b, and pt; psetp p, q, a and b and pt. The
 * other ways to combine: SA_AT(1 or 2, 45), and for psetp's first SA_AT(.., 24). */
#define SA_SET(p, q) (SA_AT(p, 3) | SA_AT(q, 0) | SA_AT(7, 39))
#define SA_WITH(c) (SA_AT(7, 39) ^ SA_AT(c, 39)) /* xor it in: and c instead of pt */
#define SA_FSETP(p, q, a, compare, b) \
  SA_OP(0x5BB0, SA_SET(p, q) | SA_R8(a) | SA_AT(compare, 48) | SA_R20(b))
#define SA_FSETP_C(p, q, a, compare, c) \
  SA_OP(0x4BB0, SA_SET(p, q) | SA_R8(a) | SA_AT(compare, 48) | (c))
#define SA_FSETP_I(p, q, a, compare, f) \
  SA_OP(0x36B0, SA_SET(p, q) | SA_R8(a) | SA_AT(compare, 48) | SA_F20(f))
#define SA_ISETP(p, q, a, compare, b) \
  SA_OP(0x5B60, SA_SET(p, q) | SA_R8(a) | SA_AT(compare, 49) | SA_R20(b))
#define SA_ISETP_C(p, q, a, compare, c) \
  SA_OP(0x4B60, SA_SET(p, q) | SA_R8(a) | SA_AT(compare, 49) | (c))
#define SA_ISETP_I(p, q, a, compare, i) \
  SA_OP(0x3660, SA_SET(p, q) | SA_R8(a) | SA_AT(compare, 49) | SA_I20(i))
#define SA_ISETP_SIGNED SA_AT(1, 48)
#define SA_PSETP(p, q, a, b) SA_OP(0x5090, SA_SET(p, q) | SA_AT(a, 12) | SA_AT(b, 29))
#define SA_SEL(d, a, b, p) SA_OP(0x5CA0, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_AT(p, 39))
#define SA_SEL_C(d, a, c, p) SA_OP(0x4CA0, SA_R0(d) | SA_R8(a) | (c) | SA_AT(p, 39))
#define SA_SEL_I(d, a, i, p) SA_OP(0x38A0, SA_R0(d) | SA_R8(a) | SA_I20(i) | SA_AT(p, 39))
/* d = p ? min(a, b) : max(a, b) */
#define SA_FMNMX(d, a, b, p) SA_OP(0x5C60, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_AT(p, 39))
#define SA_FMNMX_C(d, a, c, p) SA_OP(0x4C60, SA_R0(d) | SA_R8(a) | (c) | SA_AT(p, 39))
#define SA_FMNMX_I(d, a, f, p) SA_OP(0x3860, SA_R0(d) | SA_R8(a) | SA_F20(f) | SA_AT(p, 39))
#define SA_IMNMX(d, a, b, p) SA_OP(0x5C20, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_AT(p, 39))
#define SA_IMNMX_C(d, a, c, p) SA_OP(0x4C20, SA_R0(d) | SA_R8(a) | (c) | SA_AT(p, 39))
#define SA_IMNMX_I(d, a, i, p) SA_OP(0x3820, SA_R0(d) | SA_R8(a) | SA_I20(i) | SA_AT(p, 39))
#define SA_SIGNED SA_AT(1, 48) /* imnmx, iset, icmp */
/* d = a <how> b; the result's predicate goes nowhere, or to SA_LOP_TEST. */
#define SA_AND 0u
#define SA_OR 1u
#define SA_XOR 2u
#define SA_PASS_B 3u
#define SA_LOP(d, a, how, b) SA_OP(0x5C47, SA_R0(d) | SA_R8(a) | SA_AT(how, 41) | SA_R20(b))
#define SA_LOP_C(d, a, how, c) SA_OP(0x4C47, SA_R0(d) | SA_R8(a) | SA_AT(how, 41) | (c))
#define SA_LOP_I(d, a, how, i) SA_OP(0x3847, SA_R0(d) | SA_R8(a) | SA_AT(how, 41) | SA_I20(i))
#define SA_LOP32I(d, a, how, i) SA_OP(0x0400, SA_R0(d) | SA_R8(a) | SA_AT(how, 53) | SA_I32(i))
#define SA_LOP_INVERT_A SA_AT(1, 39)
#define SA_LOP_INVERT_B SA_AT(1, 40)
/* xor it in: p is never, always, whether it is zero, or not (0 to 3) */
#define SA_LOP_TEST(p, test) (SA_AT(7, 48) ^ SA_AT(p, 48) ^ SA_AT(test, 44))
/* Conversions, 32 bits both; the rounding is SA_AT(0 to 3, 39). */
#define SA_WORDS (SA_AT(2, 8) | SA_AT(2, 10))
#define SA_F2I(d, b) SA_OP(0x5CB0, SA_R0(d) | SA_WORDS | SA_R20(b))
#define SA_F2I_C(d, c) SA_OP(0x4CB0, SA_R0(d) | SA_WORDS | (c))
#define SA_F2I_I(d, f) SA_OP(0x38B0, SA_R0(d) | SA_WORDS | SA_F20(f))
#define SA_F2I_SIGNED SA_AT(1, 12)
#define SA_I2F(d, b) SA_OP(0x5CB8, SA_R0(d) | SA_WORDS | SA_R20(b))
#define SA_I2F_C(d, c) SA_OP(0x4CB8, SA_R0(d) | SA_WORDS | (c))
#define SA_I2F_I(d, i) SA_OP(0x38B8, SA_R0(d) | SA_WORDS | SA_I20(i))
#define SA_I2F_SIGNED SA_AT(1, 13)
#define SA_F2F(d, b) SA_OP(0x5CA8, SA_R0(d) | SA_WORDS | SA_R20(b))
#define SA_F2F_C(d, c) SA_OP(0x4CA8, SA_R0(d) | SA_WORDS | (c))
#define SA_F2F_I(d, f) SA_OP(0x38A8, SA_R0(d) | SA_WORDS | SA_F20(f))
#define SA_F2F_WHOLE SA_AT(1, 42)
/* d = a <compare> b and pt: all ones, or 1.0 */
#define SA_FSET(d, a, compare, b) \
  SA_OP(0x5800, SA_R0(d) | SA_R8(a) | SA_AT(compare, 48) | SA_R20(b) | SA_AT(7, 39))
#define SA_FSET_C(d, a, compare, c) \
  SA_OP(0x4800, SA_R0(d) | SA_R8(a) | SA_AT(compare, 48) | (c) | SA_AT(7, 39))
#define SA_FSET_I(d, a, compare, f) \
  SA_OP(0x3000, SA_R0(d) | SA_R8(a) | SA_AT(compare, 48) | SA_F20(f) | SA_AT(7, 39))
#define SA_FSET_ONE SA_AT(1, 52)
#define SA_ISET(d, a, compare, b) \
  SA_OP(0x5B50, SA_R0(d) | SA_R8(a) | SA_AT(compare, 49) | SA_R20(b) | SA_AT(7, 39))
#define SA_ISET_C(d, a, compare, c) \
  SA_OP(0x4B50, SA_R0(d) | SA_R8(a) | SA_AT(compare, 49) | (c) | SA_AT(7, 39))
#define SA_ISET_I(d, a, compare, i) \
  SA_OP(0x3650, SA_R0(d) | SA_R8(a) | SA_AT(compare, 49) | SA_I20(i) | SA_AT(7, 39))
#define SA_ISET_ONE SA_AT(1, 44)
/* d = c <compare> 0 ? a : b; _CR has b in a constant, _RC has c there */
#define SA_FCMP(d, a, b, compare, c) \
  SA_OP(0x5BA0, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_AT(compare, 48) | SA_R39(c))
#define SA_FCMP_CR(d, a, cb, compare, c) \
  SA_OP(0x4BA0, SA_R0(d) | SA_R8(a) | (cb) | SA_AT(compare, 48) | SA_R39(c))
#define SA_FCMP_RC(d, a, b, compare, cb) \
  SA_OP(0x53A0, SA_R0(d) | SA_R8(a) | SA_R39(b) | SA_AT(compare, 48) | (cb))
#define SA_FCMP_I(d, a, f, compare, c) \
  SA_OP(0x36A0, SA_R0(d) | SA_R8(a) | SA_F20(f) | SA_AT(compare, 48) | SA_R39(c))
#define SA_ICMP(d, a, b, compare, c) \
  SA_OP(0x5B40, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_AT(compare, 49) | SA_R39(c))
#define SA_ICMP_CR(d, a, cb, compare, c) \
  SA_OP(0x4B40, SA_R0(d) | SA_R8(a) | (cb) | SA_AT(compare, 49) | SA_R39(c))
#define SA_ICMP_RC(d, a, b, compare, cb) \
  SA_OP(0x5340, SA_R0(d) | SA_R8(a) | SA_R39(b) | SA_AT(compare, 49) | (cb))
#define SA_ICMP_I(d, a, i, compare, c) \
  SA_OP(0x3640, SA_R0(d) | SA_R8(a) | SA_I20(i) | SA_AT(compare, 49) | SA_R39(c))
/* Functions of a float. RRO comes before sine, cosine and exponent. */
#define SA_MUFU(d, function, a) SA_OP(0x5080, SA_R0(d) | SA_R8(a) | SA_AT(function, 20))
#define SA_COSINE 0u
#define SA_SINE 1u
#define SA_EXPONENT 2u
#define SA_LOGARITHM 3u
#define SA_INVERSE_ROOT 5u
#define SA_ROOT 8u
#define SA_RRO(d, b) SA_OP(0x5C90, SA_R0(d) | SA_R20(b))
#define SA_RRO_C(d, c) SA_OP(0x4C90, SA_R0(d) | (c))
#define SA_RRO_I(d, f) SA_OP(0x3890, SA_R0(d) | SA_F20(f))
#define SA_RRO_EXPONENT SA_AT(1, 39)
/* d = a.half * b.half + c; _I has 16 bits for b, _CR b in a constant, _RC c.
 * The last two have most of the options elsewhere. */
#define SA_XMAD(d, a, b, c) SA_OP(0x5B00, SA_R0(d) | SA_R8(a) | SA_R20(b) | SA_R39(c))
#define SA_XMAD_I(d, a, i, c) SA_OP(0x3600, SA_R0(d) | SA_R8(a) | SA_AT(i, 20) | SA_R39(c))
#define SA_XMAD_CR(d, a, cb, c) SA_OP(0x4E00, SA_R0(d) | SA_R8(a) | (cb) | SA_R39(c))
#define SA_XMAD_RC(d, a, b, cb) SA_OP(0x5100, SA_R0(d) | SA_R8(a) | SA_R39(b) | (cb))
#define SA_XMAD_A_HIGH SA_AT(1, 53)
#define SA_XMAD_B_HIGH SA_AT(1, 35)
#define SA_XMAD_B_HIGH_C SA_AT(1, 52)
#define SA_XMAD_A_SIGNED SA_AT(1, 48)
#define SA_XMAD_B_SIGNED SA_AT(1, 49)
#define SA_XMAD_SHIFT SA_AT(1, 36)
#define SA_XMAD_SHIFT_C SA_AT(1, 55)
#define SA_XMAD_MERGE SA_AT(1, 37)
#define SA_XMAD_MERGE_C SA_AT(1, 56)
#define SA_XMAD_C(mode) SA_AT(mode, 50) /* whole, low, high, (none), and b << 16 */
#define SA_LT 1u
#define SA_EQ 2u
#define SA_LE 3u
#define SA_GT 4u
#define SA_NE 5u
#define SA_GE 6u
#define SA_KIL SA_OP(0xE330, 15)
/* Jumps; or in sa_to(program, n) for those that say where to. */
#define SA_BRA SA_OP(0xE240, 15)
#define SA_SSY SA_AT(0xE290, 48) /* these three have no predicate */
#define SA_PBK SA_AT(0xE2A0, 48)
#define SA_PCNT SA_AT(0xE2B0, 48)
#define SA_SYNC SA_OP(0xF0F8, 15)
#define SA_BRK SA_OP(0xE340, 15)
#define SA_CONT SA_OP(0xE350, 15)
#define SA_NOP SA_OP(0x50B0, SA_AT(15, 8))
#define SA_DEPBAR SA_OP(0xF0F0, 0)
#define SA_EXIT SA_OP(0xE300, 15)

#define SA_POSITION 0x70u
#define SA_GENERIC(n) (0x80u + 16u * (n))
#define SA_INSTANCE_INDEX 0x2F8u
#define SA_VERTEX_INDEX 0x2FCu

#define SA_HEADER_BYTES 80u
#define SA_MAX_PROGRAM_BYTES 8192u

typedef struct Assembled {
  uint8_t bytes[SA_MAX_PROGRAM_BYTES];
  uint32_t size;
  uint32_t instructions;
} Assembled;

static inline void sa_header_bits(Assembled *program, uint32_t bit, uint32_t bits, uint32_t value) {
  for (uint32_t i = 0; i < bits; i++) {
    uint8_t *byte = &program->bytes[(bit + i) / 8];
    *byte = (uint8_t)((*byte & ~(1u << (bit + i) % 8)) | (value >> i & 1u) << (bit + i) % 8);
  }
}

static inline void sa_word(Assembled *program, uint64_t word) {
  for (uint32_t i = 0; i < 8; i++) program->bytes[program->size + i] = (uint8_t)(word >> (8 * i));
  program->size += 8;
}

static inline void sa_begin_vertex(Assembled *program) {
  memset(program, 0, sizeof *program);
  program->size = SA_HEADER_BYTES;
  sa_header_bits(program, 0, 5, 1);  /* SphType: VTG */
  sa_header_bits(program, 5, 5, 3);  /* Version */
  sa_header_bits(program, 10, 4, 1); /* ShaderType: vertex */
}

/* Writes one whole color, from registers 0 to 3. */
static inline void sa_begin_fragment(Assembled *program) {
  memset(program, 0, sizeof *program);
  program->size = SA_HEADER_BYTES;
  sa_header_bits(program, 0, 5, 2); /* SphType: PS */
  sa_header_bits(program, 5, 5, 3);
  sa_header_bits(program, 10, 4, 5);    /* ShaderType: pixel */
  sa_header_bits(program, 576, 4, 0xF); /* OmapTarget[0] */
}

/* ImapGenericVector[n] of a pixel program: 1 flat, 2 perspective, 3 linear */
static inline void sa_interpolate(Assembled *program, uint32_t n, uint32_t mode) {
  for (uint32_t i = 0; i < 4; i++) sa_header_bits(program, 192 + n * 8 + i * 2, 2, mode);
}

/* KillsPixels of a pixel program: without it there may be no KIL. */
static inline void sa_may_discard(Assembled *program) { sa_header_bits(program, 15, 1, 1); }

static inline void sa_op(Assembled *program, uint64_t word) {
  if (program->instructions++ % 3 == 0) sa_word(program, 0x001F8000FC0007E0ull); /* hints */
  sa_word(program, word);
}

/* Instruction n's place, in words from the first hints on. */
static inline int32_t sa_place(uint32_t n) { return (int32_t)(1 + n + n / 3); }

/* The target field of a jump that is added next: instruction n. */
static inline uint64_t sa_to(const Assembled *program, uint32_t n) {
  const int32_t distance = (sa_place(n) - sa_place(program->instructions) - 1) * 8;
  return SA_AT((uint32_t)distance & 0xFFFFFFu, 20);
}

/* The same as compilers write it: the hints in front, if n starts a group. */
static inline uint64_t sa_to_hints(const Assembled *program, uint32_t n) {
  const int32_t distance = (sa_place(n) - (n % 3 == 0) - sa_place(program->instructions) - 1) * 8;
  return SA_AT((uint32_t)distance & 0xFFFFFFu, 20);
}

/* deko3d's first example: positions and colors, vec4[3] each, are in c1 and
 * the vertex number picks them. Color is attribute 0. */
static inline void sa_table_vertex_program(Assembled *program) {
  sa_begin_vertex(program);
  sa_op(program, SA_ALD(0, SA_VERTEX_INDEX, 1));
  sa_op(program, SA_SHL_I(8, 0, 4));
  sa_op(program, SA_LDC64(0, 1, 8, 0x00));
  sa_op(program, SA_LDC64(2, 1, 8, 0x08));
  sa_op(program, SA_LDC64(4, 1, 8, 0x30));
  sa_op(program, SA_LDC64(6, 1, 8, 0x38));
  sa_op(program, SA_AST(SA_POSITION, 0, 4));
  sa_op(program, SA_AST(SA_GENERIC(0), 4, 4));
  sa_op(program, SA_EXIT);
}

/* Its second example: attribute 0 is the position, 1 the color, vec3 both. */
static inline void sa_buffer_vertex_program(Assembled *program) {
  sa_begin_vertex(program);
  sa_op(program, SA_ALD(0, SA_GENERIC(0), 3));
  sa_op(program, SA_ALD(4, SA_GENERIC(1), 3));
  sa_op(program, SA_MOV32I(3, 0x3F800000));
  sa_op(program, SA_MOV(7, 3));
  sa_op(program, SA_AST(SA_POSITION, 0, 4));
  sa_op(program, SA_AST(SA_GENERIC(0), 4, 4));
  sa_op(program, SA_EXIT);
}

/* Both examples' fragment program: attribute 0 is the color. */
static inline void sa_color_fragment_program(Assembled *program) {
  sa_begin_fragment(program);
  sa_interpolate(program, 0, 2);
  sa_op(program, SA_IPA_PASS(4, SA_POSITION + 12));
  sa_op(program, SA_RCP(4, 4));
  sa_op(program, SA_IPA_MULTIPLY(0, SA_GENERIC(0) + 0, 4));
  sa_op(program, SA_IPA_MULTIPLY(1, SA_GENERIC(0) + 4, 4));
  sa_op(program, SA_IPA_MULTIPLY(2, SA_GENERIC(0) + 8, 4));
  sa_op(program, SA_IPA_MULTIPLY(3, SA_GENERIC(0) + 12, 4));
  sa_op(program, SA_EXIT);
}

/* What gives accepted instructions: opcodes, for programs made at random. */
static const uint64_t SA_OPCODES[] = {
    SA_MOV(0, 0),        SA_MOV_C(0, 0),       SA_MOV_I(0, 0),         SA_MOV32I(0, 0),
    SA_FADD(0, 0, 0),    SA_FADD_C(0, 0, 0),   SA_FADD_I(0, 0, 0),     SA_FADD32I(0, 0, 0),
    SA_FMUL(0, 0, 0),    SA_FMUL_C(0, 0, 0),   SA_FMUL_I(0, 0, 0),     SA_FMUL32I(0, 0, 0),
    SA_FFMA(0, 0, 0, 0), SA_FFMA_RC(0, 0, 0, 0), SA_FFMA_CR(0, 0, 0, 0), SA_FFMA_I(0, 0, 0, 0),
    SA_FFMA32I(0, 0, 0), SA_RCP(0, 0),         SA_RSQ(0, 0),           SA_IADD(0, 0, 0),
    SA_IADD_C(0, 0, 0),  SA_IADD_I(0, 0, 0),   SA_IADD32I(0, 0, 0),    SA_ISCADD(0, 0, 0, 0),
    SA_ISCADD_I(0, 0, 0, 0), SA_ISCADD32I(0, 0, 0, 0), SA_SHL(0, 0, 0), SA_SHL_I(0, 0, 0),
    SA_SHR(0, 0, 0),     SA_SHR_I(0, 0, 0),    SA_LDC(0, 0, 0, 0),     SA_LDC64(0, 0, 0, 0),
    SA_NOP,              SA_TEX(0, 0, 0, 0, 0), SA_TEX(0, 0, 0, 0, 0) | SA_TEX_LL,
    SA_TEXS(0, 0, 0, 0, 0, 1, 0), SA_TEXS(0, 0, 0, 0, 0, 3, 0),
    SA_FSETP(0, 0, 0, 0, 0), SA_FSETP_C(0, 0, 0, 0, 0), SA_FSETP_I(0, 0, 0, 0, 0),
    SA_ISETP(0, 0, 0, 0, 0), SA_ISETP_C(0, 0, 0, 0, 0), SA_ISETP_I(0, 0, 0, 0, 0),
    SA_PSETP(0, 0, 0, 0), SA_SEL(0, 0, 0, 0), SA_SEL_C(0, 0, 0, 0), SA_SEL_I(0, 0, 0, 0),
    SA_KIL, SA_SYNC, SA_BRK, SA_CONT, SA_EXIT,
    SA_FMNMX(0, 0, 0, 0), SA_FMNMX_C(0, 0, 0, 0), SA_FMNMX_I(0, 0, 0, 0),
    SA_IMNMX(0, 0, 0, 0), SA_IMNMX_C(0, 0, 0, 0), SA_IMNMX_I(0, 0, 0, 0),
    SA_LOP(0, 0, 0, 0), SA_LOP_C(0, 0, 0, 0), SA_LOP_I(0, 0, 0, 0), SA_LOP32I(0, 0, 0, 0),
    SA_F2I(0, 0), SA_F2I_C(0, 0), SA_F2I_I(0, 0), SA_I2F(0, 0), SA_I2F_C(0, 0), SA_I2F_I(0, 0),
    SA_F2F(0, 0), SA_F2F_C(0, 0), SA_F2F_I(0, 0) | SA_F2F_WHOLE,
    SA_FSET(0, 0, 0, 0), SA_FSET_C(0, 0, 0, 0), SA_FSET_I(0, 0, 0, 0),
    SA_ISET(0, 0, 0, 0), SA_ISET_C(0, 0, 0, 0), SA_ISET_I(0, 0, 0, 0),
    SA_FCMP(0, 0, 0, 0, 0), SA_FCMP_CR(0, 0, 0, 0, 0), SA_FCMP_RC(0, 0, 0, 0, 0), SA_FCMP_I(0, 0, 0, 0, 0),
    SA_ICMP(0, 0, 0, 0, 0), SA_ICMP_CR(0, 0, 0, 0, 0), SA_ICMP_RC(0, 0, 0, 0, 0), SA_ICMP_I(0, 0, 0, 0, 0),
    SA_MUFU(0, SA_COSINE, 0), SA_MUFU(0, SA_SINE, 0), SA_MUFU(0, SA_EXPONENT, 0),
    SA_MUFU(0, SA_LOGARITHM, 0), SA_MUFU(0, SA_ROOT, 0), SA_RRO(0, 0), SA_RRO_C(0, 0), SA_RRO_I(0, 0),
    SA_XMAD(0, 0, 0, 0), SA_XMAD_I(0, 0, 0, 0), SA_XMAD_CR(0, 0, 0, 0), SA_XMAD_RC(0, 0, 0, 0),
};

static inline uint64_t sa_random(uint64_t *state) {
  *state ^= *state << 13;
  *state ^= *state >> 7;
  *state ^= *state << 17;
  return *state;
}

/* A random instruction: a known opcode with random fields. Most get only
 * registers and an offset, so that a good part of them is accepted. */
static inline uint64_t sa_random_instruction(uint64_t *state) {
  const uint64_t opcode = SA_OPCODES[sa_random(state) % (sizeof SA_OPCODES / sizeof SA_OPCODES[0])];
  uint64_t fields = SA_R0(0xFF) | SA_R8(0xFF) | SA_AT(0x3FFF, 20);
  if (sa_random(state) % 4 == 0) fields |= SA_AT(0x3FFFFF, 34);
  const uint64_t word = opcode | (sa_random(state) & fields);
  if (sa_random(state) % 4 != 0) return word;
  return SA_IF(sa_random(state) % 15, word); /* 15 would be never */
}

#endif /* VOLAND_TESTS_SHADER_ASSEMBLER_H */
