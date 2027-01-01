/**
 * core/gpu/shader unit test, data-driven: one instruction in, one operation
 * out; headers; what is refused, and where; the exact WGSL of deko3d's two
 * examples; and random programs, which may do nothing worse than be refused.
 * That WebGPU takes the WGSL, and what it computes, is shader_wgsl_test's.
 */
#define CHECK_NAME "shader_test"
#include "check.h"

#include "gpu/shader/backends/wgsl.h"
#include "gpu/shader/decompiler.h"
#include "shader_assembler.h"

#include <string.h>

#define RANDOM_PROGRAMS 100000u
#define ONE 0x3F800000u
#define INFINITY_BITS 0x7F800000u

static Shader_Program g_program; /* too large for a stack */
static char g_text[WGSL_MAX_BYTES];

#define REG(r) {.kind = SHADER_OPERAND_REGISTER, .value = (r)}
#define IMM(v) {.kind = SHADER_OPERAND_IMMEDIATE, .value = (v)}
#define CBUF(b, o) {.kind = SHADER_OPERAND_CONSTANT, .buffer = (b), .value = (o)}
#define NEG(r) {.kind = SHADER_OPERAND_REGISTER, .value = (r), .negate = true}
#define ABS(r) {.kind = SHADER_OPERAND_REGISTER, .value = (r), .absolute = true}

typedef struct Vector {
  const char *name;
  Shader_Stage stage;
  uint64_t word;
  Shader_Operation expected;
} Vector;

#define V SHADER_STAGE_VERTEX
#define F SHADER_STAGE_FRAGMENT
/* What an operation without predicates says about them. */
#define NO_PREDICATE {.number = SHADER_PREDICATE_TRUE}
#define PLAIN                                                         \
  .only_if = NO_PREDICATE, .predicate_destination = SHADER_PREDICATE_TRUE, \
  .predicate_destination_not = SHADER_PREDICATE_TRUE,                 \
  .predicates = {NO_PREDICATE, NO_PREDICATE, NO_PREDICATE}
#define OPERATION(o, d, ...) {.op = SHADER_OP_##o, .destination = (d), .count = 1, PLAIN, __VA_ARGS__}
/* p, q = a comparison and with predicate c. */
#define SETS(o, how, p, q, c, ...)                                                      \
  {.op = SHADER_OP_##o, .destination = 255, .count = 1, .only_if = NO_PREDICATE,         \
   .compare = (how), .predicate_destination = (p), .predicate_destination_not = (q),     \
   .predicates = {NO_PREDICATE, NO_PREDICATE, c}, __VA_ARGS__}
#define P(n) {.number = (n)}
#define NOT(n) {.number = (n), .negate = true}

static const Vector VECTORS[] = {
    {"mov", V, SA_MOV(1, 2), OPERATION(MOVE, 1, .sources = {REG(2)})},
    {"mov c", V, SA_MOV_C(1, SA_C(17, 0xFFFC)), OPERATION(MOVE, 1, .sources = {CBUF(17, 0xFFFC)})},
    {"mov i", V, SA_MOV_I(1, 0x7FFFF), OPERATION(MOVE, 1, .sources = {IMM(0x7FFFF)})},
    {"mov -i", V, SA_MOV_I(1, -2), OPERATION(MOVE, 1, .sources = {IMM(0xFFFFFFFE)})},
    {"mov32i", V, SA_MOV32I(254, 0x89ABCDEF), OPERATION(MOVE, 254, .sources = {IMM(0x89ABCDEF)})},
    {"fadd", V, SA_FADD(1, 2, 3), OPERATION(FLOAT_ADD, 1, .sources = {REG(2), REG(3)})},
    {"fadd ftz", V, SA_FADD(1, 2, 3) | SA_AT(1, 44), OPERATION(FLOAT_ADD, 1, .sources = {REG(2), REG(3)})},
    {"fadd -a |b| sat", V, SA_FADD(1, 2, 3) | SA_NEGATE_A | SA_ABSOLUTE_B | SA_SATURATE,
     OPERATION(FLOAT_ADD, 1, .saturate = true, .sources = {NEG(2), ABS(3)})},
    {"fadd |a| -b", V, SA_FADD(1, 2, 3) | SA_ABSOLUTE_A | SA_NEGATE_B,
     OPERATION(FLOAT_ADD, 1, .sources = {ABS(2), NEG(3)})},
    {"fadd c", V, SA_FADD_C(1, 2, SA_C(3, 0x10)), OPERATION(FLOAT_ADD, 1, .sources = {REG(2), CBUF(3, 0x10)})},
    {"fadd i", V, SA_FADD_I(1, 2, 0xBFC00000), OPERATION(FLOAT_ADD, 1, .sources = {REG(2), IMM(0xBFC00000)})},
    {"fadd -|i|", V, SA_FADD_I(1, 2, 0xBFC00000) | SA_ABSOLUTE_B, OPERATION(FLOAT_ADD, 1, .sources = {REG(2), IMM(0x3FC00000)})},
    {"fadd -i", V, SA_FADD_I(1, 2, 0x3FC00000) | SA_NEGATE_B, OPERATION(FLOAT_ADD, 1, .sources = {REG(2), IMM(0xBFC00000)})},
    {"fadd32i", V, SA_FADD32I(1, 2, 0x3F9D70A4), OPERATION(FLOAT_ADD, 1, .sources = {REG(2), IMM(0x3F9D70A4)})},
    {"fadd32i -a", V, SA_FADD32I(1, 2, ONE) | SA_AT(1, 56), OPERATION(FLOAT_ADD, 1, .sources = {NEG(2), IMM(ONE)})},
    {"fadd32i |a|", V, SA_FADD32I(1, 2, ONE) | SA_AT(1, 54), OPERATION(FLOAT_ADD, 1, .sources = {ABS(2), IMM(ONE)})},
    {"fadd32i -i", V, SA_FADD32I(1, 2, ONE) | SA_AT(1, 53), OPERATION(FLOAT_ADD, 1, .sources = {REG(2), IMM(0xBF800000)})},
    {"fadd32i |i|", V, SA_FADD32I(1, 2, 0xBF800000) | SA_AT(1, 57), OPERATION(FLOAT_ADD, 1, .sources = {REG(2), IMM(ONE)})},
    {"fmul", V, SA_FMUL(1, 2, 3), OPERATION(FLOAT_MULTIPLY, 1, .sources = {REG(2), REG(3)})},
    {"fmul -b sat", V, SA_FMUL(1, 2, 3) | SA_AT(1, 48) | SA_SATURATE,
     OPERATION(FLOAT_MULTIPLY, 1, .saturate = true, .sources = {REG(2), NEG(3)})},
    {"fmul c", V, SA_FMUL_C(1, 2, SA_C(0, 4)), OPERATION(FLOAT_MULTIPLY, 1, .sources = {REG(2), CBUF(0, 4)})},
    {"fmul i", V, SA_FMUL_I(1, 2, 0xC0000000), OPERATION(FLOAT_MULTIPLY, 1, .sources = {REG(2), IMM(0xC0000000)})},
    {"fmul32i sat", V, SA_FMUL32I(1, 2, 0x3EAAAAAB) | SA_AT(1, 55),
     OPERATION(FLOAT_MULTIPLY, 1, .saturate = true, .sources = {REG(2), IMM(0x3EAAAAAB)})},
    {"ffma", V, SA_FFMA(1, 2, 3, 4), OPERATION(FLOAT_FUSED, 1, .sources = {REG(2), REG(3), REG(4)})},
    {"ffma -b -c sat", V, SA_FFMA(1, 2, 3, 4) | SA_AT(7, 48),
     OPERATION(FLOAT_FUSED, 1, .saturate = true, .sources = {REG(2), NEG(3), NEG(4)})},
    {"ffma rc", V, SA_FFMA_RC(1, 2, 3, SA_C(1, 8)), OPERATION(FLOAT_FUSED, 1, .sources = {REG(2), REG(3), CBUF(1, 8)})},
    {"ffma rc -b", V, SA_FFMA_RC(1, 2, 3, SA_C(1, 8)) | SA_AT(1, 48),
     OPERATION(FLOAT_FUSED, 1, .sources = {REG(2), NEG(3), CBUF(1, 8)})},
    {"ffma cr", V, SA_FFMA_CR(1, 2, SA_C(1, 8), 4), OPERATION(FLOAT_FUSED, 1, .sources = {REG(2), CBUF(1, 8), REG(4)})},
    {"ffma i", V, SA_FFMA_I(1, 2, 0x40000000, 4), OPERATION(FLOAT_FUSED, 1, .sources = {REG(2), IMM(0x40000000), REG(4)})},
    {"ffma32i", V, SA_FFMA32I(1, 2, ONE), OPERATION(FLOAT_FUSED, 1, .sources = {REG(2), IMM(ONE), REG(1)})},
    {"ffma32i -a -d sat", V, SA_FFMA32I(1, 2, ONE) | SA_AT(7, 55),
     OPERATION(FLOAT_FUSED, 1, .saturate = true, .sources = {NEG(2), IMM(ONE), NEG(1)})},
    {"ffma -c", V, SA_FFMA(1, 2, 3, 4) | SA_AT(1, 49), OPERATION(FLOAT_FUSED, 1, .sources = {REG(2), REG(3), NEG(4)})},
    {"ffma32i -a", V, SA_FFMA32I(1, 2, ONE) | SA_AT(1, 56), OPERATION(FLOAT_FUSED, 1, .sources = {NEG(2), IMM(ONE), REG(1)})},
    {"rcp -|a| sat", V, SA_RCP(1, 2) | SA_NEGATE_A | SA_ABSOLUTE_A | SA_SATURATE,
     OPERATION(FLOAT_RECIPROCAL, 1, .saturate = true,
               .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .absolute = true, .negate = true}})},
    {"rsq", V, SA_RSQ(1, 2), OPERATION(FLOAT_INVERSE_ROOT, 1, .sources = {REG(2)})},
    {"iadd", V, SA_IADD(1, 2, 3), OPERATION(INTEGER_ADD, 1, .sources = {REG(2), REG(3)})},
    {"iadd -a", V, SA_IADD(1, 2, 3) | SA_AT(1, 49), OPERATION(INTEGER_ADD, 1, .sources = {NEG(2), REG(3)})},
    {"iadd -b", V, SA_IADD(1, 2, 3) | SA_AT(1, 48), OPERATION(INTEGER_ADD, 1, .sources = {REG(2), NEG(3)})},
    {"iadd c", V, SA_IADD_C(1, 2, SA_C(2, 0)), OPERATION(INTEGER_ADD, 1, .sources = {REG(2), CBUF(2, 0)})},
    {"iadd -i", V, SA_IADD_I(1, 2, 5) | SA_AT(1, 48), OPERATION(INTEGER_ADD, 1, .sources = {REG(2), IMM(0xFFFFFFFB)})},
    {"iadd32i", V, SA_IADD32I(1, 2, 0x12345678) | SA_AT(1, 56), OPERATION(INTEGER_ADD, 1, .sources = {NEG(2), IMM(0x12345678)})},
    {"iscadd", V, SA_ISCADD(1, 2, 3, 31), OPERATION(INTEGER_SHIFT_ADD, 1, .shift = 31, .sources = {REG(2), REG(3)})},
    {"iscadd 0", V, SA_ISCADD(1, 2, 3, 0), OPERATION(INTEGER_ADD, 1, .sources = {REG(2), REG(3)})},
    {"iscadd i", V, SA_ISCADD_I(1, 2, 64, 4), OPERATION(INTEGER_SHIFT_ADD, 1, .shift = 4, .sources = {REG(2), IMM(64)})},
    {"iscadd32i", V, SA_ISCADD32I(1, 2, 0x80000000, 5), OPERATION(INTEGER_SHIFT_ADD, 1, .shift = 5, .sources = {REG(2), IMM(0x80000000)})},
    {"iscadd32i 31", V, SA_ISCADD32I(1, 2, 3, 31), OPERATION(INTEGER_SHIFT_ADD, 1, .shift = 31, .sources = {REG(2), IMM(3)})},
    {"shl", V, SA_SHL(1, 2, 3), OPERATION(SHIFT_LEFT, 1, .sources = {REG(2), REG(3)})},
    {"shl w i", V, SA_SHL_I(1, 2, 4) | SA_SHIFT_WRAP, OPERATION(SHIFT_LEFT, 1, .wrap = true, .sources = {REG(2), IMM(4)})},
    {"shr", V, SA_SHR(1, 2, 3), OPERATION(SHIFT_RIGHT, 1, .sources = {REG(2), REG(3)})},
    {"shr s i", V, SA_SHR_I(1, 2, 4) | SA_SHR_SIGNED, OPERATION(SHIFT_RIGHT_SIGNED, 1, .sources = {REG(2), IMM(4)})},
    {"ldc", V, SA_LDC(1, 5, SA_RZ, 0xFFFC), OPERATION(LOAD_CONSTANT, 1, .buffer = 5, .offset = 0xFFFC, .sources = {REG(255)})},
    {"ldc r", V, SA_LDC(1, 5, 2, -16), OPERATION(LOAD_CONSTANT, 1, .buffer = 5, .offset = 0xFFFFFFF0, .sources = {REG(2)})},
    {"ldc b64", V, SA_LDC64(253, 5, 2, 8), {PLAIN, .op = SHADER_OP_LOAD_CONSTANT, .destination = 253, .count = 2, .buffer = 5, .offset = 8, .sources = {REG(2)}}},
    {"ald", V, SA_ALD(1, SA_GENERIC(31), 4), {PLAIN, .op = SHADER_OP_LOAD_ATTRIBUTE, .destination = 1, .count = 4, .offset = 0x270}},
    {"ald indices", V, SA_ALD(1, SA_INSTANCE_INDEX, 2), {PLAIN, .op = SHADER_OP_LOAD_ATTRIBUTE, .destination = 1, .count = 2, .offset = 0x2F8}},
    {"ast", V, SA_AST(SA_POSITION, 1, 4), {PLAIN, .op = SHADER_OP_STORE_ATTRIBUTE, .destination = 1, .count = 4, .offset = 0x70}},
    {"ast rz", V, SA_AST(SA_GENERIC(2) + 4, SA_RZ, 3), {PLAIN, .op = SHADER_OP_STORE_ATTRIBUTE, .destination = 255, .count = 3, .offset = 0xA4}},
    {"ipa pass", F, SA_IPA_PASS(1, SA_GENERIC(0) + 4), OPERATION(INTERPOLATE, 1, .offset = 0x84)},
    {"ipa mul sat", F, SA_IPA_MULTIPLY(1, SA_GENERIC(0), 9) | SA_AT(1, 51), OPERATION(INTERPOLATE, 1, .saturate = true, .offset = 0x80, .sources = {REG(9)})},
    {"ipa centroid", F, SA_IPA_PASS(1, SA_GENERIC(1)) | SA_AT(1, 52), OPERATION(INTERPOLATE, 1, .offset = 0x90)},
    {"ipa flat", F, SA_IPA_CONSTANT(1, SA_GENERIC(2) + 12), OPERATION(INTERPOLATE, 1, .offset = 0xAC)},
    {"ipa a31.w", F, SA_IPA_PASS(1, SA_GENERIC(31) + 12), OPERATION(INTERPOLATE, 1, .offset = 0x27C)},
    {"ipa w", F, SA_IPA_PASS(1, SA_POSITION + 12), OPERATION(INTERPOLATE, 1, .offset = 0x7C)},
    {"fsetp", V, SA_FSETP(1, 2, 3, SA_LT, 4), SETS(FLOAT_COMPARE, 1, 1, 2, P(7), .sources = {REG(3), REG(4)})},
    {"fsetp ftz", V, SA_FSETP(1, 7, 3, 15, 4) | SA_AT(1, 47), SETS(FLOAT_COMPARE, 15, 1, 7, P(7), .sources = {REG(3), REG(4)})},
    {"fsetp -a |b|", V, SA_FSETP(7, 7, 3, 8, 4) | SA_AT(1, 43) | SA_AT(1, 44), SETS(FLOAT_COMPARE, 8, 7, 7, P(7), .sources = {NEG(3), ABS(4)})},
    {"fsetp |a| -b", V, SA_FSETP(6, 0, 3, 0, 4) | SA_AT(1, 7) | SA_AT(1, 6), SETS(FLOAT_COMPARE, 0, 6, 0, P(7), .sources = {ABS(3), NEG(4)})},
    {"fsetp c or !p5", V, (SA_FSETP_C(1, 7, 3, SA_GE, SA_C(2, 8)) ^ SA_WITH(SA_NOT(5))) | SA_AT(1, 45),
     SETS(FLOAT_COMPARE, 6, 1, 7, NOT(5), .logic = SHADER_LOGIC_OR, .sources = {REG(3), CBUF(2, 8)})},
    {"fsetp i xor p5", V, (SA_FSETP_I(1, 7, 3, SA_NE, 0xBF000000) ^ SA_WITH(5)) | SA_AT(2, 45),
     SETS(FLOAT_COMPARE, 5, 1, 7, P(5), .logic = SHADER_LOGIC_XOR, .sources = {REG(3), IMM(0xBF000000)})},
    {"isetp", V, SA_ISETP(1, 2, 3, SA_LE, 4), SETS(INTEGER_COMPARE, 3, 1, 2, P(7), .sources = {REG(3), REG(4)})},
    {"isetp s32 c", V, SA_ISETP_C(1, 7, 3, SA_GT, SA_C(2, 8)) | SA_ISETP_SIGNED,
     SETS(INTEGER_COMPARE_SIGNED, 4, 1, 7, P(7), .sources = {REG(3), CBUF(2, 8)})},
    {"isetp s32 i and p0", V, (SA_ISETP_I(1, 7, 3, 7, -5) | SA_ISETP_SIGNED) ^ SA_WITH(0),
     SETS(INTEGER_COMPARE_SIGNED, 7, 1, 7, P(0), .sources = {REG(3), IMM(0xFFFFFFFB)})},
    {"psetp", V, SA_PSETP(1, 2, 3, SA_NOT(4)) | SA_AT(1, 24),
     {.op = SHADER_OP_PREDICATE_LOGIC, .destination = 255, .count = 1, .only_if = NO_PREDICATE,
      .logic_first = SHADER_LOGIC_OR, .predicate_destination = 1, .predicate_destination_not = 2,
      .predicates = {P(3), NOT(4), P(7)}}},
    {"psetp xor and or", V, (SA_PSETP(1, 7, SA_NOT(0), 7) ^ SA_WITH(6)) | SA_AT(2, 24) | SA_AT(1, 45),
     {.op = SHADER_OP_PREDICATE_LOGIC, .destination = 255, .count = 1, .only_if = NO_PREDICATE,
      .logic_first = SHADER_LOGIC_XOR, .logic = SHADER_LOGIC_OR, .predicate_destination = 1,
      .predicate_destination_not = 7, .predicates = {NOT(0), P(7), P(6)}}},
#define SELECTS(d, c, ...)                                                                   \
  {.op = SHADER_OP_SELECT, .destination = (d), .count = 1, .only_if = NO_PREDICATE,          \
   .predicate_destination = 7, .predicate_destination_not = 7, .predicates = {P(7), P(7), c}, \
   .sources = {__VA_ARGS__}}
    {"sel", V, SA_SEL(1, 2, 3, 4), SELECTS(1, P(4), REG(2), REG(3))},
    {"sel c !p", V, SA_SEL_C(1, 2, SA_C(3, 4), SA_NOT(0)), SELECTS(1, NOT(0), REG(2), CBUF(3, 4))},
    {"sel i", V, SA_SEL_I(1, 2, -1, 6), SELECTS(1, P(6), REG(2), IMM(0xFFFFFFFF))},
    {"kil", F, SA_KIL, OPERATION(DISCARD, 255, .offset = 0)},
#define HALF(r, h) {.kind = SHADER_OPERAND_REGISTER, .value = (r), .half = SHADER_HALF_##h}
    {"cos", V, SA_MUFU(1, SA_COSINE, 2),
     OPERATION(FLOAT_COSINE, 1, .sources = {REG(2)})},
    {"cos -|a| sat", V, SA_MUFU(1, SA_COSINE, 2) | SA_NEGATE_A | SA_ABSOLUTE_A | SA_SATURATE,
     OPERATION(FLOAT_COSINE, 1, .saturate = true, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .absolute = true, .negate = true}})},
    {"sin", V, SA_MUFU(1, SA_SINE, 2),
     OPERATION(FLOAT_SINE, 1, .sources = {REG(2)})},
    {"sin -|a| sat", V, SA_MUFU(1, SA_SINE, 2) | SA_NEGATE_A | SA_ABSOLUTE_A | SA_SATURATE,
     OPERATION(FLOAT_SINE, 1, .saturate = true, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .absolute = true, .negate = true}})},
    {"ex2", V, SA_MUFU(1, SA_EXPONENT, 2),
     OPERATION(FLOAT_EXPONENT, 1, .sources = {REG(2)})},
    {"ex2 -|a| sat", V, SA_MUFU(1, SA_EXPONENT, 2) | SA_NEGATE_A | SA_ABSOLUTE_A | SA_SATURATE,
     OPERATION(FLOAT_EXPONENT, 1, .saturate = true, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .absolute = true, .negate = true}})},
    {"lg2", V, SA_MUFU(1, SA_LOGARITHM, 2),
     OPERATION(FLOAT_LOGARITHM, 1, .sources = {REG(2)})},
    {"lg2 -|a| sat", V, SA_MUFU(1, SA_LOGARITHM, 2) | SA_NEGATE_A | SA_ABSOLUTE_A | SA_SATURATE,
     OPERATION(FLOAT_LOGARITHM, 1, .saturate = true, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .absolute = true, .negate = true}})},
    {"sqrt", V, SA_MUFU(1, SA_ROOT, 2),
     OPERATION(FLOAT_SQUARE_ROOT, 1, .sources = {REG(2)})},
    {"sqrt -|a| sat", V, SA_MUFU(1, SA_ROOT, 2) | SA_NEGATE_A | SA_ABSOLUTE_A | SA_SATURATE,
     OPERATION(FLOAT_SQUARE_ROOT, 1, .saturate = true, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .absolute = true, .negate = true}})},
    {"rro", V, SA_RRO(1, 2),
     OPERATION(MOVE, 1, .sources = {REG(2)})},
    {"rro ex2 -|a|", V, SA_RRO(1, 2) | SA_RRO_EXPONENT | SA_NEGATE_B | SA_ABSOLUTE_B,
     OPERATION(MOVE, 1, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .absolute = true, .negate = true}})},
    {"rro c", V, SA_RRO_C(1, SA_C(3, 8)),
     OPERATION(MOVE, 1, .sources = {CBUF(3, 8)})},
    {"rro -i", V, SA_RRO_I(1, 0x3FC00000) | SA_NEGATE_B,
     OPERATION(MOVE, 1, .sources = {IMM(0xBFC00000)})},
    {"xmad", V, SA_XMAD(1, 2, 3, 4),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .sources = {HALF(2, LOW), HALF(3, LOW), REG(4)})},
    {"xmad h1 a, s16 b, clo", V, SA_XMAD(1, 2, 3, 4) | SA_XMAD_A_HIGH | SA_XMAD_B_SIGNED | SA_XMAD_C(1),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .sources = {HALF(2, HIGH), HALF(3, LOW_SIGNED), HALF(4, LOW)})},
    {"xmad s16 a, h1 b, chi, psl", V, SA_XMAD(1, 2, 3, 4) | SA_XMAD_A_SIGNED | SA_XMAD_B_HIGH | SA_XMAD_C(2) | SA_XMAD_SHIFT,
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .shift = 16, .sources = {HALF(2, LOW_SIGNED), HALF(3, HIGH), HALF(4, HIGH)})},
    {"xmad s16 h1 both, cbcc", V, SA_XMAD(1, 2, 3, 4) | SA_XMAD_A_HIGH | SA_XMAD_B_HIGH | SA_XMAD_A_SIGNED | SA_XMAD_B_SIGNED | SA_XMAD_C(4),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .merge = SHADER_MERGE_ADD, .sources = {HALF(2, HIGH_SIGNED), HALF(3, HIGH_SIGNED), REG(4)})},
    {"xmad mrg", V, SA_XMAD(1, 2, 3, 4) | SA_XMAD_MERGE,
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .merge = SHADER_MERGE_INSERT, .sources = {HALF(2, LOW), HALF(3, LOW), REG(4)})},
    {"xmad mrg cbcc", V, SA_XMAD(1, 2, 3, 4) | SA_XMAD_MERGE | SA_XMAD_C(4),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .merge = SHADER_MERGE_INSERT, .sources = {HALF(2, LOW), HALF(3, LOW), REG(4)})},
    {"xmad i", V, SA_XMAD_I(1, 2, 0xFEDC, 4),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .sources = {HALF(2, LOW), {.kind = SHADER_OPERAND_IMMEDIATE, .value = 0xFEDC, .half = SHADER_HALF_LOW}, REG(4)})},
    {"xmad s16 i psl mrg chi", V, SA_XMAD_I(1, 2, 0xFEDC, 4) | SA_XMAD_A_HIGH | SA_XMAD_B_SIGNED | SA_XMAD_SHIFT | SA_XMAD_MERGE | SA_XMAD_C(2),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .shift = 16, .merge = SHADER_MERGE_INSERT, .sources = {HALF(2, HIGH), {.kind = SHADER_OPERAND_IMMEDIATE, .value = 0xFEDC, .half = SHADER_HALF_LOW_SIGNED}, HALF(4, HIGH)})},
    {"xmad cr", V, SA_XMAD_CR(1, 2, SA_C(3, 8), 4),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .sources = {HALF(2, LOW), {.kind = SHADER_OPERAND_CONSTANT, .buffer = 3, .value = 8, .half = SHADER_HALF_LOW}, REG(4)})},
    {"xmad cr psl mrg h1 clo", V, SA_XMAD_CR(1, 2, SA_C(3, 8), 4) | SA_XMAD_SHIFT_C | SA_XMAD_MERGE_C | SA_XMAD_A_HIGH | SA_XMAD_B_HIGH_C | SA_XMAD_C(1),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .shift = 16, .merge = SHADER_MERGE_INSERT, .sources = {HALF(2, HIGH), {.kind = SHADER_OPERAND_CONSTANT, .buffer = 3, .value = 8, .half = SHADER_HALF_HIGH}, HALF(4, LOW)})},
    {"xmad rc", V, SA_XMAD_RC(1, 2, 3, SA_C(3, 8)),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .sources = {HALF(2, LOW), HALF(3, LOW), CBUF(3, 8)})},
    {"xmad rc h1 s16 chi", V, SA_XMAD_RC(1, 2, 3, SA_C(3, 8)) | SA_XMAD_A_SIGNED | SA_XMAD_B_SIGNED | SA_XMAD_B_HIGH_C | SA_XMAD_C(2),
     OPERATION(INTEGER_HALF_MULTIPLY_ADD, 1, .sources = {HALF(2, LOW_SIGNED), HALF(3, HIGH_SIGNED), {.kind = SHADER_OPERAND_CONSTANT, .buffer = 3, .value = 8, .half = SHADER_HALF_HIGH}})},
#define PICKS(o, d, c, ...)                                                              \
  {.op = SHADER_OP_##o, .destination = (d), .count = 1, .only_if = NO_PREDICATE,         \
   .predicate_destination = 7, .predicate_destination_not = 7, .predicates = {P(7), P(7), c}, \
   __VA_ARGS__}
    {"fmnmx", V, SA_FMNMX(1, 2, 3, 7),
     PICKS(FLOAT_MIN_MAX, 1, P(7), .sources = {REG(2), REG(3)})},
    {"fmnmx ftz !p2", V, SA_FMNMX(1, 2, 3, SA_NOT(2)) | SA_AT(1, 44),
     PICKS(FLOAT_MIN_MAX, 1, NOT(2), .sources = {REG(2), REG(3)})},
    {"fmnmx -a |b|", V, SA_FMNMX(1, 2, 3, 7) | SA_NEGATE_A | SA_ABSOLUTE_B,
     PICKS(FLOAT_MIN_MAX, 1, P(7), .sources = {NEG(2), ABS(3)})},
    {"fmnmx |a| -c", V, SA_FMNMX_C(1, 2, SA_C(3, 8), 0) | SA_ABSOLUTE_A | SA_NEGATE_B,
     PICKS(FLOAT_MIN_MAX, 1, P(0), .sources = {ABS(2), {.kind = SHADER_OPERAND_CONSTANT, .buffer = 3, .value = 8, .negate = true}})},
    {"fmnmx i", V, SA_FMNMX_I(1, 2, 0xBF800000, 15),
     PICKS(FLOAT_MIN_MAX, 1, NOT(7), .sources = {REG(2), IMM(0xBF800000)})},
    {"imnmx", V, SA_IMNMX(1, 2, 3, 7),
     PICKS(INTEGER_MIN_MAX, 1, P(7), .sources = {REG(2), REG(3)})},
    {"imnmx s32 c", V, SA_IMNMX_C(1, 2, SA_C(3, 8), 15) | SA_SIGNED,
     PICKS(INTEGER_MIN_MAX_SIGNED, 1, NOT(7), .sources = {REG(2), CBUF(3, 8)})},
    {"imnmx i p1", V, SA_IMNMX_I(1, 2, -3, 1),
     PICKS(INTEGER_MIN_MAX, 1, P(1), .sources = {REG(2), IMM(0xFFFFFFFD)})},
    {"lop and", V, SA_LOP(1, 2, SA_AND, 3),
     OPERATION(BIT_LOGIC, 1, .logic = SHADER_LOGIC_AND, .sources = {REG(2), REG(3)})},
    {"lop or ~a c", V, SA_LOP_C(1, 2, SA_OR, SA_C(3, 8)) | SA_LOP_INVERT_A,
     OPERATION(BIT_LOGIC, 1, .logic = SHADER_LOGIC_OR, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .invert = true}, CBUF(3, 8)})},
    {"lop xor ~b", V, SA_LOP(1, 2, SA_XOR, 3) | SA_LOP_INVERT_B,
     OPERATION(BIT_LOGIC, 1, .logic = SHADER_LOGIC_XOR, .sources = {REG(2), {.kind = SHADER_OPERAND_REGISTER, .value = 3, .invert = true}})},
    {"lop ~i", V, SA_LOP_I(1, 2, SA_AND, 0xF) | SA_LOP_INVERT_B,
     OPERATION(BIT_LOGIC, 1, .logic = SHADER_LOGIC_AND, .sources = {REG(2), IMM(0xFFFFFFF0)})},
    {"lop pass b", V, SA_LOP(1, 2, SA_PASS_B, 3) | SA_LOP_INVERT_A | SA_LOP_INVERT_B,
     OPERATION(BIT_LOGIC, 1, .logic = SHADER_LOGIC_OR, .sources = {REG(255), {.kind = SHADER_OPERAND_REGISTER, .value = 3, .invert = true}})},
    {"lop p0 never", V, SA_LOP(1, 2, SA_AND, 3) ^ SA_LOP_TEST(0, 0),
     {.op = SHADER_OP_BIT_LOGIC, .destination = 1, .count = 1, .only_if = NO_PREDICATE, .compare = 0,
      .predicate_destination = 0, .predicate_destination_not = 7, .predicates = {P(7), P(7), P(7)}, .sources = {REG(2), REG(3)}}},
    {"lop p1 always", V, SA_LOP(1, 2, SA_AND, 3) ^ SA_LOP_TEST(1, 1),
     {.op = SHADER_OP_BIT_LOGIC, .destination = 1, .count = 1, .only_if = NO_PREDICATE, .compare = 7,
      .predicate_destination = 1, .predicate_destination_not = 7, .predicates = {P(7), P(7), P(7)}, .sources = {REG(2), REG(3)}}},
    {"lop p2 zero", V, SA_LOP(1, 2, SA_AND, 3) ^ SA_LOP_TEST(2, 2),
     {.op = SHADER_OP_BIT_LOGIC, .destination = 1, .count = 1, .only_if = NO_PREDICATE, .compare = SHADER_COMPARE_EQUAL,
      .predicate_destination = 2, .predicate_destination_not = 7, .predicates = {P(7), P(7), P(7)}, .sources = {REG(2), REG(3)}}},
    {"lop p3 not zero", V, SA_LOP(1, 2, SA_AND, 3) ^ SA_LOP_TEST(3, 3),
     {.op = SHADER_OP_BIT_LOGIC, .destination = 1, .count = 1, .only_if = NO_PREDICATE, .compare = SHADER_COMPARE_GREATER,
      .predicate_destination = 3, .predicate_destination_not = 7, .predicates = {P(7), P(7), P(7)}, .sources = {REG(2), REG(3)}}},
    {"lop32i", V, SA_LOP32I(1, 2, SA_XOR, 0x12345678),
     OPERATION(BIT_LOGIC, 1, .logic = SHADER_LOGIC_XOR, .sources = {REG(2), IMM(0x12345678)})},
    {"lop32i ~a ~i", V, SA_LOP32I(1, 2, SA_OR, 0x0000FFFF) | SA_AT(3, 55),
     OPERATION(BIT_LOGIC, 1, .logic = SHADER_LOGIC_OR, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 2, .invert = true}, IMM(0xFFFF0000)})},
    {"f2i u32", V, SA_F2I(1, 3),
     OPERATION(FLOAT_TO_INTEGER, 1, .sources = {REG(3)})},
    {"f2i s32 floor -|a|", V, SA_F2I(1, 3) | SA_F2I_SIGNED | SA_AT(1, 39) | SA_NEGATE_B | SA_ABSOLUTE_B,
     OPERATION(FLOAT_TO_INTEGER_SIGNED, 1, .rounding = SHADER_ROUNDING_DOWN, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 3, .absolute = true, .negate = true}})},
    {"f2i ceil c", V, SA_F2I_C(1, SA_C(3, 8)) | SA_AT(2, 39) | SA_AT(1, 44),
     OPERATION(FLOAT_TO_INTEGER, 1, .rounding = SHADER_ROUNDING_UP, .sources = {CBUF(3, 8)})},
    {"f2i s32 trunc i", V, SA_F2I_I(1, 0xC0200000) | SA_F2I_SIGNED | SA_AT(3, 39),
     OPERATION(FLOAT_TO_INTEGER_SIGNED, 1, .rounding = SHADER_ROUNDING_TO_ZERO, .sources = {IMM(0xC0200000)})},
    {"i2f u32", V, SA_I2F(1, 3),
     OPERATION(INTEGER_TO_FLOAT, 1, .sources = {REG(3)})},
    {"i2f s32 -c", V, SA_I2F_C(1, SA_C(3, 8)) | SA_I2F_SIGNED | SA_NEGATE_B,
     OPERATION(INTEGER_TO_FLOAT_SIGNED, 1, .sources = {{.kind = SHADER_OPERAND_CONSTANT, .buffer = 3, .value = 8, .negate = true}})},
    {"i2f s32 i", V, SA_I2F_I(1, -7) | SA_I2F_SIGNED,
     OPERATION(INTEGER_TO_FLOAT_SIGNED, 1, .sources = {IMM(0xFFFFFFF9)})},
    {"f2f", V, SA_F2F(1, 3),
     OPERATION(MOVE, 1, .sources = {REG(3)})},
    {"f2f pass -|a| sat", V, SA_F2F(1, 3) | SA_AT(3, 39) | SA_NEGATE_B | SA_ABSOLUTE_B | SA_SATURATE,
     OPERATION(MOVE, 1, .saturate = true, .sources = {{.kind = SHADER_OPERAND_REGISTER, .value = 3, .absolute = true, .negate = true}})},
    {"f2f round", V, SA_F2F(1, 3) | SA_F2F_WHOLE | SA_AT(0, 39),
     OPERATION(FLOAT_ROUND, 1, .rounding = SHADER_ROUNDING_NEAREST, .sources = {REG(3)})},
    {"f2f floor", V, SA_F2F_C(1, SA_C(3, 8)) | SA_F2F_WHOLE | SA_AT(1, 39),
     OPERATION(FLOAT_ROUND, 1, .rounding = SHADER_ROUNDING_DOWN, .sources = {CBUF(3, 8)})},
    {"f2f ceil", V, SA_F2F_I(1, 0x3FC00000) | SA_F2F_WHOLE | SA_AT(2, 39),
     OPERATION(FLOAT_ROUND, 1, .rounding = SHADER_ROUNDING_UP, .sources = {IMM(0x3FC00000)})},
    {"f2f trunc", V, SA_F2F(1, 3) | SA_F2F_WHOLE | SA_AT(3, 39),
     OPERATION(FLOAT_ROUND, 1, .rounding = SHADER_ROUNDING_TO_ZERO, .sources = {REG(3)})},
    {"fset", V, SA_FSET(1, 2, SA_LT, 3),
     PICKS(FLOAT_COMPARE, 1, P(7), .compare = 1, .true_value = UINT32_MAX, .sources = {REG(2), REG(3)})},
    {"fset bf ftz -a |b|", V, SA_FSET(1, 2, 9, 3) | SA_FSET_ONE | SA_AT(1, 55) | SA_AT(3, 43),
     PICKS(FLOAT_COMPARE, 1, P(7), .compare = 9, .true_value = ONE, .sources = {NEG(2), ABS(3)})},
    {"fset |a| -b or p3", V, (SA_FSET(1, 2, SA_GE, 3) ^ SA_WITH(3)) | SA_AT(1, 45) | SA_AT(3, 53),
     PICKS(FLOAT_COMPARE, 1, P(3), .compare = 6, .true_value = UINT32_MAX, .logic = SHADER_LOGIC_OR, .sources = {ABS(2), NEG(3)})},
    {"fset c", V, SA_FSET_C(1, 2, SA_EQ, SA_C(3, 8)),
     PICKS(FLOAT_COMPARE, 1, P(7), .compare = 2, .true_value = UINT32_MAX, .sources = {REG(2), CBUF(3, 8)})},
    {"fset i xor !p1", V, (SA_FSET_I(1, 2, 15, 0xBF800000) ^ SA_WITH(SA_NOT(1))) | SA_AT(2, 45) | SA_FSET_ONE,
     PICKS(FLOAT_COMPARE, 1, NOT(1), .compare = 15, .true_value = ONE, .logic = SHADER_LOGIC_XOR, .sources = {REG(2), IMM(0xBF800000)})},
    {"iset", V, SA_ISET(1, 2, SA_LE, 3),
     PICKS(INTEGER_COMPARE, 1, P(7), .compare = 3, .true_value = UINT32_MAX, .sources = {REG(2), REG(3)})},
    {"iset s32 bf c", V, SA_ISET_C(1, 2, SA_NE, SA_C(3, 8)) | SA_SIGNED | SA_ISET_ONE,
     PICKS(INTEGER_COMPARE_SIGNED, 1, P(7), .compare = 5, .true_value = ONE, .sources = {REG(2), CBUF(3, 8)})},
    {"iset i or !p0", V, (SA_ISET_I(1, 2, 7, -1) ^ SA_WITH(SA_NOT(0))) | SA_AT(1, 45),
     PICKS(INTEGER_COMPARE, 1, NOT(0), .compare = 7, .true_value = UINT32_MAX, .logic = SHADER_LOGIC_OR, .sources = {REG(2), IMM(0xFFFFFFFF)})},
    {"fcmp", V, SA_FCMP(1, 2, 3, SA_LT, 4),
     OPERATION(FLOAT_CHOOSE, 1, .compare = 1, .sources = {REG(2), REG(3), REG(4)})},
    {"fcmp ftz cr", V, SA_FCMP_CR(1, 2, SA_C(3, 8), 15, 4) | SA_AT(1, 47),
     OPERATION(FLOAT_CHOOSE, 1, .compare = 15, .sources = {REG(2), CBUF(3, 8), REG(4)})},
    {"fcmp rc", V, SA_FCMP_RC(1, 2, 3, 8, SA_C(3, 8)),
     OPERATION(FLOAT_CHOOSE, 1, .compare = 8, .sources = {REG(2), REG(3), CBUF(3, 8)})},
    {"fcmp i", V, SA_FCMP_I(1, 2, 0xBF800000, SA_GE, 4),
     OPERATION(FLOAT_CHOOSE, 1, .compare = 6, .sources = {REG(2), IMM(0xBF800000), REG(4)})},
    {"icmp", V, SA_ICMP(1, 2, 3, SA_EQ, 4),
     OPERATION(INTEGER_CHOOSE, 1, .compare = 2, .sources = {REG(2), REG(3), REG(4)})},
    {"icmp s32 cr", V, SA_ICMP_CR(1, 2, SA_C(3, 8), SA_LT, 4) | SA_SIGNED,
     OPERATION(INTEGER_CHOOSE_SIGNED, 1, .compare = 1, .sources = {REG(2), CBUF(3, 8), REG(4)})},
    {"icmp rc", V, SA_ICMP_RC(1, 2, 3, 7, SA_C(3, 8)),
     OPERATION(INTEGER_CHOOSE, 1, .compare = 7, .sources = {REG(2), REG(3), CBUF(3, 8)})},
    {"icmp s32 i", V, SA_ICMP_I(1, 2, -2, SA_GT, 4) | SA_SIGNED,
     OPERATION(INTEGER_CHOOSE_SIGNED, 1, .compare = 4, .sources = {REG(2), IMM(0xFFFFFFFE), REG(4)})},
};

/* Sampling at registers (2, 3), or as the case says. */
#define SAMPLE(d, high, mask, n, how, ...)                                               \
  {PLAIN, .op = SHADER_OP_SAMPLE, .destination = (d), .destination_high = (high), .count = (n), \
   .components = (mask), .detail = SHADER_DETAIL_##how, .sources = {__VA_ARGS__}}

/* Attributes 0, 1, 2, 3, 31 of a fragment program: perspective, linear,
 * flat, x flat with the rest perspective, linear. */
static void begin(Assembled *program, Shader_Stage stage) {
  if (stage == SHADER_STAGE_VERTEX) {
    sa_begin_vertex(program);
    return;
  }
  sa_begin_fragment(program);
  sa_interpolate(program, 0, 2);
  sa_interpolate(program, 1, 3);
  sa_interpolate(program, 2, 1);
  sa_interpolate(program, 3, 2);
  sa_interpolate(program, 31, 3);
  sa_header_bits(program, 192 + 3 * 8, 2, 1);
  sa_may_discard(program);
}

static Error decompile(Shader_Stage stage, const Assembled *program) {
  return shader_decompile(stage, program->bytes, program->size, &g_program);
}

static bool same_operand(const Shader_Operand *a, const Shader_Operand *b) {
  return a->kind == b->kind && a->buffer == b->buffer && a->absolute == b->absolute &&
         a->negate == b->negate && a->invert == b->invert && a->value == b->value &&
         a->half == b->half;
}

static bool same_predicate(const Shader_Predicate *a, const Shader_Predicate *b) {
  return a->number == b->number && a->negate == b->negate;
}

static bool same_operation(const Shader_Operation *a, const Shader_Operation *b) {
  return a->op == b->op && a->destination == b->destination && a->saturate == b->saturate &&
         a->wrap == b->wrap && a->count == b->count && a->buffer == b->buffer &&
         a->shift == b->shift && a->components == b->components &&
         a->destination_high == b->destination_high && a->detail == b->detail && a->offset == b->offset &&
         same_predicate(&a->only_if, &b->only_if) && a->compare == b->compare &&
         a->true_value == b->true_value && a->rounding == b->rounding && a->merge == b->merge &&
         a->logic_first == b->logic_first && a->logic == b->logic &&
         a->predicate_destination == b->predicate_destination &&
         a->predicate_destination_not == b->predicate_destination_not &&
         same_predicate(&a->predicates[0], &b->predicates[0]) &&
         same_predicate(&a->predicates[1], &b->predicates[1]) &&
         same_predicate(&a->predicates[2], &b->predicates[2]) &&
         same_operand(&a->sources[0], &b->sources[0]) &&
         same_operand(&a->sources[1], &b->sources[1]) &&
         same_operand(&a->sources[2], &b->sources[2]);
}

static void test_vectors(void) {
  Assembled program;
  for (size_t i = 0; i < sizeof VECTORS / sizeof VECTORS[0]; i++) {
    const Vector *vector = &VECTORS[i];
    begin(&program, vector->stage);
    sa_op(&program, vector->word);
    sa_op(&program, SA_EXIT);
    const Error error = decompile(vector->stage, &program);
    if (error.code != RESULT_OK || g_program.operation_count != 2 ||
        !same_operation(&g_program.operations[0], &vector->expected)) {
      fprintf(stderr, "vector \"%s\": %s\n", vector->name, error.message ? error.message : "differs");
      CHECK(false);
    }
    CHECK(g_program.operations[1].op == SHADER_OP_JUMP && g_program.operations[1].offset == 1);
    CHECK(g_program.block_count == 1 && !g_program.blocks[0].guarded && g_program.loop_count == 0);
    CHECK(g_program.bytes == program.size);

    /* The same word that never runs does nothing; under a real predicate it
     * is the same operation, with that. */
    begin(&program, vector->stage);
    sa_op(&program, vector->word | SA_NEVER);
    sa_op(&program, SA_EXIT);
    CHECK_OK(decompile(vector->stage, &program));
    CHECK(g_program.operation_count == 1);
    for (uint32_t predicate = 0; predicate < 15; predicate++) {
      Shader_Operation expected = vector->expected;
      expected.only_if = (Shader_Predicate){.number = predicate & 7u, .negate = predicate > 7u};
      begin(&program, vector->stage);
      sa_op(&program, SA_IF(predicate, vector->word));
      sa_op(&program, SA_EXIT);
      CHECK_OK(decompile(vector->stage, &program));
      CHECK(g_program.operation_count == 2);
      CHECK(same_operation(&g_program.operations[0], &expected));
      CHECK(g_program.operations[1].only_if.number == SHADER_PREDICATE_TRUE);
    }
  }
}

typedef struct Sample_Vector {
  const char *name;
  uint64_t word;
  Shader_Operation expected;
} Sample_Vector;
#define NO_REG REG(255)

static const Sample_Vector SAMPLES[] = {
    {"tex", SA_TEX(4, 2, 9, 0, 15), SAMPLE(4, 6, 15, 4, AUTOMATIC, REG(2), REG(3))},
    {"tex lz", SA_TEX(4, 2, 9, 0, 15) | SA_TEX_LZ, SAMPLE(4, 6, 15, 4, ZERO, REG(2), REG(3))},
    {"tex lb", SA_TEX(4, 2, 9, 0, 15) | SA_TEX_LB, SAMPLE(4, 6, 15, 4, BIAS, REG(2), REG(3), REG(9))},
    {"tex ll", SA_TEX(4, 2, 9, 0, 15) | SA_TEX_LL, SAMPLE(4, 6, 15, 4, LEVEL, REG(2), REG(3), REG(9))},
    {"tex ll rz", SA_TEX(4, 2, 255, 0, 15) | SA_TEX_LL, SAMPLE(4, 6, 15, 4, LEVEL, REG(2), REG(3), NO_REG)},
    {"tex nodep", SA_TEX(4, 2, 9, 0, 15) | SA_AT(1, 49), SAMPLE(4, 6, 15, 4, AUTOMATIC, REG(2), REG(3))},
    {"tex rz", SA_TEX(4, 255, 9, 0, 15), SAMPLE(4, 6, 15, 4, AUTOMATIC, NO_REG, NO_REG)},
    {"tex into itself", SA_TEX(2, 2, 3, 0, 15) | SA_TEX_LB, SAMPLE(2, 4, 15, 4, BIAS, REG(2), REG(3), REG(3))},
    {"tex to r254", SA_TEX(251, 2, 9, 0, 15), SAMPLE(251, 253, 15, 4, AUTOMATIC, REG(2), REG(3))},
    {"tex x to r254", SA_TEX(254, 2, 9, 0, 1), SAMPLE(254, 255, 1, 1, AUTOMATIC, REG(2), REG(3))},
    {"texs", SA_TEXS(1, 7, 2, 9, 0, 1, 4), SAMPLE(1, 7, 15, 4, AUTOMATIC, REG(2), REG(9))},
    {"texs lz", SA_TEXS(1, 7, 2, 9, 0, 2, 4), SAMPLE(1, 7, 15, 4, ZERO, REG(2), REG(9))},
    {"texs ll", SA_TEXS(1, 7, 2, 9, 0, 3, 4), SAMPLE(1, 7, 15, 4, LEVEL, REG(2), REG(3), REG(9))},
    {"texs nodep", SA_TEXS(1, 7, 2, 9, 0, 1, 4) | SA_AT(1, 49), SAMPLE(1, 7, 15, 4, AUTOMATIC, REG(2), REG(9))},
    {"texs rgb", SA_TEXS(1, 254, 2, 9, 0, 1, 0), SAMPLE(1, 254, 7, 3, AUTOMATIC, REG(2), REG(9))},
    {"texs rga", SA_TEXS(1, 7, 2, 9, 0, 1, 1), SAMPLE(1, 7, 11, 3, AUTOMATIC, REG(2), REG(9))},
    {"texs rba", SA_TEXS(1, 7, 2, 9, 0, 1, 2), SAMPLE(1, 7, 13, 3, AUTOMATIC, REG(2), REG(9))},
    {"texs gba", SA_TEXS(1, 7, 2, 9, 0, 1, 3), SAMPLE(1, 7, 14, 3, AUTOMATIC, REG(2), REG(9))},
    {"texs high only", SA_TEXS(255, 7, 2, 9, 0, 1, 4), SAMPLE(255, 7, 15, 4, AUTOMATIC, REG(2), REG(9))},
    {"texs r", SA_TEXS(254, 255, 2, 9, 0, 1, 0), SAMPLE(254, 255, 1, 1, AUTOMATIC, REG(2), REG(9))},
    {"texs g", SA_TEXS(1, 255, 2, 9, 0, 1, 1), SAMPLE(1, 255, 2, 1, AUTOMATIC, REG(2), REG(9))},
    {"texs b", SA_TEXS(1, 255, 2, 9, 0, 1, 2), SAMPLE(1, 255, 4, 1, AUTOMATIC, REG(2), REG(9))},
    {"texs a", SA_TEXS(1, 255, 2, 9, 0, 1, 3), SAMPLE(1, 255, 8, 1, AUTOMATIC, REG(2), REG(9))},
    {"texs rg", SA_TEXS(1, 255, 2, 9, 0, 1, 4), SAMPLE(1, 255, 3, 2, AUTOMATIC, REG(2), REG(9))},
    {"texs ra", SA_TEXS(1, 255, 2, 9, 0, 1, 5), SAMPLE(1, 255, 9, 2, AUTOMATIC, REG(2), REG(9))},
    {"texs ga", SA_TEXS(1, 255, 2, 9, 0, 1, 6), SAMPLE(1, 255, 10, 2, AUTOMATIC, REG(2), REG(9))},
    {"texs ba", SA_TEXS(1, 255, 2, 9, 0, 1, 7), SAMPLE(1, 255, 12, 2, AUTOMATIC, REG(2), REG(9))},
};

static void check_sample(const char *name, Shader_Stage stage, uint64_t word,
                         const Shader_Operation *expected) {
  Assembled program;
  begin(&program, stage);
  sa_op(&program, word);
  sa_op(&program, SA_EXIT);
  const Error error = decompile(stage, &program);
  const uint32_t operations = expected ? 2 : 1;
  if (!error_is_ok(error) || g_program.operation_count != operations ||
      (expected && !same_operation(&g_program.operations[0], expected))) {
    fprintf(stderr, "sample \"%s\": %s\n", name, error.message ? error.message : "differs");
    CHECK(false);
  }
  CHECK(g_program.texture_count == operations - 1);
}

static void test_samples(void) {
  Assembled program;
  for (size_t i = 0; i < sizeof SAMPLES / sizeof SAMPLES[0]; i++) {
    check_sample(SAMPLES[i].name, F, SAMPLES[i].word, &SAMPLES[i].expected);
    check_sample(SAMPLES[i].name, V, SAMPLES[i].word, &SAMPLES[i].expected);
    check_sample("never", F, SAMPLES[i].word | SA_NEVER, NULL);
    begin(&program, F);
    sa_op(&program, SA_IF(SA_NOT(2), SAMPLES[i].word));
    sa_op(&program, SA_EXIT);
    CHECK_OK(decompile(F, &program));
    CHECK(g_program.operations[0].only_if.number == 2 && g_program.operations[0].only_if.negate);
  }
  for (uint32_t mask = 0; mask < 16; mask++) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < 4; i++) count += mask >> i & 1u;
    const Shader_Operation expected = {
        PLAIN, .op = SHADER_OP_SAMPLE, .destination = 20, .destination_high = count > 2 ? 22 : 255,
        .count = (uint8_t)count, .components = (uint8_t)mask, .sources = {REG(2), REG(3)}};
    check_sample("mask", F, SA_TEX(20, 2, 9, 0, mask), mask ? &expected : NULL);
    check_sample("dropped", F, SA_TEX(255, 2, 9, 0, mask), NULL);
  }
  check_sample("dropped", F, SA_TEXS(255, 255, 2, 9, 0, 1, 4), NULL);

  /* Handles: each once, in order, from either instruction; at most 16. */
  begin(&program, F);
  sa_op(&program, SA_TEX(4, 2, 9, 0x1FFF, 15));
  sa_op(&program, SA_TEXS(4, 6, 2, 9, 3, 1, 4));
  sa_op(&program, SA_TEX(4, 2, 9, 3, 15));
  sa_op(&program, SA_TEX(4, 2, 9, 0x1FFF, 1));
  for (uint32_t i = 0; i < 14; i++) sa_op(&program, SA_TEX(4, 2, 9, 100 + i, 15));
  Assembled more = program;
  sa_op(&program, SA_EXIT);
  CHECK_OK(decompile(F, &program));
  CHECK(g_program.texture_count == 16 && g_program.textures[0] == 0x7FFC &&
        g_program.textures[1] == 12 && g_program.textures[2] == 400 &&
        g_program.textures[15] == 452);
  static const uint8_t k_numbers[] = {0, 1, 1, 0, 2, 3};
  for (uint32_t i = 0; i < 6; i++) CHECK(g_program.operations[i].buffer == k_numbers[i]);
  CHECK(g_program.constant_buffers == 0); /* which buffer it is, the channel says */
  sa_op(&more, SA_TEX(4, 2, 9, 99, 15));
  sa_op(&more, SA_EXIT);
  CHECK_CODE(decompile(F, &more), RESULT_NOT_IMPLEMENTED);
  CHECK(g_program.failed_word == SA_TEX(4, 2, 9, 99, 15));
}

typedef struct Refused {
  const char *name;
  Shader_Stage stage;
  uint64_t word;
} Refused;

static const Refused REFUSED[] = {
    {"mov lanes", V, SA_MOV(1, 2) ^ SA_AT(1, 40)},
    {"mov32i lanes", V, SA_MOV32I(1, 2) ^ SA_AT(1, 13)},
    {"fadd cc", V, SA_FADD(1, 2, 3) | SA_AT(1, 47)},
    {"fadd rounds down", V, SA_FADD(1, 2, 3) | SA_AT(1, 39)},
    {"fadd rounds up", V, SA_FADD(1, 2, 3) | SA_AT(2, 39)},
    {"fadd32i cc", V, SA_FADD32I(1, 2, 3) | SA_AT(1, 52)},
    {"fmul fmz", V, SA_FMUL(1, 2, 3) | SA_AT(2, 44)},
    {"fmul scale 7", V, SA_FMUL(1, 2, 3) | SA_FMUL_SCALE(7)},
    {"fmul32i fmz", V, SA_FMUL32I(1, 2, 3) | SA_AT(2, 53)},
    {"ffma fmz", V, SA_FFMA(1, 2, 3, 4) | SA_AT(2, 53)},
    {"ffma rounds down", V, SA_FFMA(1, 2, 3, 4) | SA_AT(1, 51)},
    {"ffma rounds up", V, SA_FFMA(1, 2, 3, 4) | SA_AT(2, 51)},
    {"ffma cc", V, SA_FFMA(1, 2, 3, 4) | SA_AT(1, 47)},
    {"function 12", V, SA_RCP(1, 2) | SA_AT(8, 20)},
    {"rcp64h", V, SA_RCP(1, 2) | SA_AT(2, 20)},
    {"iadd po", V, SA_IADD(1, 2, 3) | SA_AT(3, 48)},
    {"iadd x", V, SA_IADD(1, 2, 3) | SA_AT(1, 43)},
    {"iadd sat", V, SA_IADD(1, 2, 3) | SA_AT(1, 50)},
    {"iadd32i x", V, SA_IADD32I(1, 2, 3) | SA_AT(1, 53)},
    {"iadd32i cc", V, SA_IADD32I(1, 2, 3) | SA_AT(1, 52)},
    {"iadd32i sat", V, SA_IADD32I(1, 2, 3) | SA_AT(1, 54)},
    {"iadd32i po", V, SA_IADD32I(1, 2, 3) | SA_AT(3, 55)},
    {"iscadd po", V, SA_ISCADD(1, 2, 3, 1) | SA_AT(3, 48)},
    {"shl x", V, SA_SHL(1, 2, 3) | SA_AT(1, 43)},
    {"shr x", V, SA_SHR(1, 2, 3) | SA_AT(1, 44)},
    {"shr brev", V, SA_SHR(1, 2, 3) | SA_AT(1, 40)},
    {"c18", V, SA_MOV_C(1, SA_C(18, 0))},
    {"ldc c18", V, SA_LDC(1, 18, SA_RZ, 0)},
    {"ldc u8", V, SA_LDC(1, 1, SA_RZ, 0) ^ SA_AT(4, 48)},
    {"ldc il", V, SA_LDC(1, 1, SA_RZ, 0) | SA_AT(1, 44)},
    {"ldc is", V, SA_LDC(1, 1, SA_RZ, 0) | SA_AT(2, 44)},
    {"ldc b64 past r254", V, SA_LDC64(254, 1, SA_RZ, 0)},
    {"ald past r254", V, SA_ALD(252, SA_GENERIC(0), 4)},
    {"ald unaligned", V, SA_ALD(1, SA_GENERIC(0) + 2, 1)},
    {"ald indexed", V, SA_ALD(1, SA_GENERIC(0), 1) & ~SA_R8(0xFF)},
    {"ald per vertex", V, SA_ALD(1, SA_GENERIC(0), 1) & ~SA_R39(0xFF)},
    {"ald patch", V, SA_ALD(1, SA_GENERIC(0), 1) | SA_AT(1, 31)},
    {"ald output", V, SA_ALD(1, SA_GENERIC(0), 1) | SA_AT(1, 32)},
    {"ald position", V, SA_ALD(1, SA_POSITION, 1)},
    {"ald past a31", V, SA_ALD(1, SA_GENERIC(31) + 12, 2)},
    {"ald in fragment", F, SA_ALD(1, SA_GENERIC(0), 1)},
    {"ast point size", V, SA_AST(SA_POSITION - 4, 1, 1)},
    {"ast past a31", V, SA_AST(SA_GENERIC(31) + 12, 1, 2)},
    {"ast in fragment", F, SA_AST(SA_GENERIC(0), 1, 1)},
    {"ipa in vertex", V, SA_IPA_PASS(1, SA_GENERIC(0))},
    {"ipa unaligned", F, SA_IPA_PASS(1, SA_GENERIC(0) + 2)},
    {"ipa sc", F, SA_IPA(1, SA_GENERIC(0), 3, SA_RZ)},
    {"ipa offset", F, SA_IPA_PASS(1, SA_GENERIC(0)) | SA_AT(2, 52)},
    {"ipa predicate", F, SA_IPA_PASS(1, SA_GENERIC(0)) ^ SA_AT(1, 47)},
    {"ipa not predicate", F, SA_IPA_PASS(1, SA_GENERIC(0)) | SA_AT(1, 50)},
    {"ipa indexed", F, SA_IPA_PASS(1, SA_GENERIC(0)) | SA_AT(1, 38)},
    {"ipa undeclared", F, SA_IPA_PASS(1, SA_GENERIC(4))},
    {"ipa mixed", F, SA_IPA_PASS(1, SA_GENERIC(3) + 4)},
    {"ipa flat as float", F, SA_IPA_PASS(1, SA_GENERIC(2))},
    {"ipa float as flat", F, SA_IPA_CONSTANT(1, SA_GENERIC(0))},
    {"ipa front facing", F, SA_IPA_CONSTANT(1, 0x3FC)},
    {"exit if", F, SA_EXIT ^ 1},
    {"exit if rgt", F, SA_EXIT | 0x10},
    {"kil in vertex", V, SA_KIL},
    {"kil if", F, SA_KIL ^ 1},
    {"fsetp logic 3", V, SA_FSETP(1, 7, 3, 1, 4) | SA_AT(3, 45)},
    {"fsetp twice p1", V, SA_FSETP(1, 1, 3, 1, 4)},
    {"fsetp c18", V, SA_FSETP_C(1, 7, 3, 1, SA_C(18, 0))},
    {"isetp x", V, SA_ISETP(1, 7, 3, 1, 4) | SA_AT(1, 43)},
    {"isetp logic 3", V, SA_ISETP(1, 7, 3, 1, 4) | SA_AT(3, 45)},
    {"isetp twice p0", V, SA_ISETP(0, 0, 3, 1, 4)},
    {"psetp logic 3", V, SA_PSETP(1, 7, 2, 3) | SA_AT(3, 45)},
    {"psetp first logic 3", V, SA_PSETP(1, 7, 2, 3) | SA_AT(3, 24)},
    {"fmnmx cc", V, SA_FMNMX(1, 2, 3, 7) | SA_AT(1, 47)},
    {"fmnmx c18", V, SA_FMNMX_C(1, 2, SA_C(18, 0), 7)},
    {"imnmx xlo", V, SA_IMNMX(1, 2, 3, 7) | SA_AT(1, 43)},
    {"imnmx xmed", V, SA_IMNMX(1, 2, 3, 7) | SA_AT(2, 43)},
    {"imnmx xhi", V, SA_IMNMX(1, 2, 3, 7) | SA_AT(3, 43)},
    {"imnmx cc", V, SA_IMNMX(1, 2, 3, 7) | SA_AT(1, 47)},
    {"lop x", V, SA_LOP(1, 2, SA_AND, 3) | SA_AT(1, 43)},
    {"lop cc", V, SA_LOP(1, 2, SA_AND, 3) | SA_AT(1, 47)},
    {"lop32i x", V, SA_LOP32I(1, 2, SA_AND, 3) | SA_AT(1, 57)},
    {"lop32i cc", V, SA_LOP32I(1, 2, SA_AND, 3) | SA_AT(1, 52)},
    {"f2i to 8 bits", V, SA_F2I(1, 3) ^ SA_AT(2, 8)},
    {"f2i to 16 bits", V, SA_F2I(1, 3) ^ SA_AT(3, 8)},
    {"f2i to 64 bits", V, SA_F2I(1, 3) ^ SA_AT(1, 8)},
    {"f2i from 8 bits", V, SA_F2I(1, 3) ^ SA_AT(2, 10)},
    {"f2i from 16 bits", V, SA_F2I(1, 3) ^ SA_AT(3, 10)},
    {"f2i from 64 bits", V, SA_F2I(1, 3) ^ SA_AT(1, 10)},
    {"f2i cc", V, SA_F2I(1, 3) | SA_AT(1, 47)},
    {"f2i upper half", V, SA_F2I(1, 3) | SA_AT(1, 41)},
    {"i2f to 8 bits", V, SA_I2F(1, 3) ^ SA_AT(2, 8)},
    {"i2f to 16 bits", V, SA_I2F(1, 3) ^ SA_AT(3, 8)},
    {"i2f to 64 bits", V, SA_I2F(1, 3) ^ SA_AT(1, 8)},
    {"i2f from 8 bits", V, SA_I2F(1, 3) ^ SA_AT(2, 10)},
    {"i2f from 16 bits", V, SA_I2F(1, 3) ^ SA_AT(3, 10)},
    {"i2f from 64 bits", V, SA_I2F(1, 3) ^ SA_AT(1, 10)},
    {"i2f cc", V, SA_I2F(1, 3) | SA_AT(1, 47)},
    {"i2f upper half", V, SA_I2F(1, 3) | SA_AT(1, 41)},
    {"f2f to 8 bits", V, SA_F2F(1, 3) ^ SA_AT(2, 8)},
    {"f2f to 16 bits", V, SA_F2F(1, 3) ^ SA_AT(3, 8)},
    {"f2f to 64 bits", V, SA_F2F(1, 3) ^ SA_AT(1, 8)},
    {"f2f from 8 bits", V, SA_F2F(1, 3) ^ SA_AT(2, 10)},
    {"f2f from 16 bits", V, SA_F2F(1, 3) ^ SA_AT(3, 10)},
    {"f2f from 64 bits", V, SA_F2F(1, 3) ^ SA_AT(1, 10)},
    {"f2f cc", V, SA_F2F(1, 3) | SA_AT(1, 47)},
    {"f2f upper half", V, SA_F2F(1, 3) | SA_AT(1, 41)},
    {"i2f byte 2", V, SA_I2F(1, 3) | SA_AT(2, 41)},
    {"i2f |a|", V, SA_I2F(1, 3) | SA_ABSOLUTE_B},
    {"i2f rounding 1", V, SA_I2F(1, 3) | SA_AT(1, 39)},
    {"i2f rounding 2", V, SA_I2F(1, 3) | SA_AT(2, 39)},
    {"i2f rounding 3", V, SA_I2F(1, 3) | SA_AT(3, 39)},
    {"f2f rounds down", V, SA_F2F(1, 3) | SA_AT(1, 39)},
    {"f2f rounds up", V, SA_F2F(1, 3) | SA_AT(2, 39)},
    {"fset logic 3", V, SA_FSET(1, 2, 1, 3) | SA_AT(3, 45)},
    {"fset cc", V, SA_FSET(1, 2, 1, 3) | SA_AT(1, 47)},
    {"iset x", V, SA_ISET(1, 2, 1, 3) | SA_AT(1, 43)},
    {"iset cc", V, SA_ISET(1, 2, 1, 3) | SA_AT(1, 47)},
    {"iset logic 3", V, SA_ISET(1, 2, 1, 3) | SA_AT(3, 45)},
    {"fcmp c18", V, SA_FCMP_RC(1, 2, 3, 1, SA_C(18, 0))},
    {"icmp c18", V, SA_ICMP_CR(1, 2, SA_C(18, 0), 1, 3)},
    {"lop3", V, SA_OP(0x5BE0, 0)},
    {"mufu 64-bit root", V, SA_MUFU(1, 7, 2)},
    {"mufu 9", V, SA_MUFU(1, 9, 2)},
    {"mufu 15", V, SA_MUFU(1, 15, 2)},
    {"rro cc", V, SA_RRO(1, 2) | SA_AT(1, 47)},
    {"xmad csfu", V, SA_XMAD(1, 2, 3, 4) | SA_XMAD_C(3)},
    {"xmad mode 5", V, SA_XMAD(1, 2, 3, 4) | SA_XMAD_C(5)},
    {"xmad mode 7", V, SA_XMAD(1, 2, 3, 4) | SA_XMAD_C(7)},
    {"xmad x", V, SA_XMAD(1, 2, 3, 4) | SA_AT(1, 38)},
    {"xmad cc", V, SA_XMAD(1, 2, 3, 4) | SA_AT(1, 47)},
    {"xmad i csfu", V, SA_XMAD_I(1, 2, 3, 4) | SA_XMAD_C(3)},
    {"xmad i x", V, SA_XMAD_I(1, 2, 3, 4) | SA_AT(1, 38)},
    {"xmad i bit 56", V, SA_XMAD_I(1, 2, 3, 4) | SA_AT(1, 56)},
    {"xmad cr csfu", V, SA_XMAD_CR(1, 2, SA_C(3, 8), 4) | SA_XMAD_C(3)},
    {"xmad cr x", V, SA_XMAD_CR(1, 2, SA_C(3, 8), 4) | SA_AT(1, 54)},
    {"xmad cr cc", V, SA_XMAD_CR(1, 2, SA_C(3, 8), 4) | SA_AT(1, 47)},
    {"xmad c18", V, SA_XMAD_CR(1, 2, SA_C(18, 0), 4)},
    {"xmad rc csfu", V, SA_XMAD_RC(1, 2, 3, SA_C(3, 8)) | SA_XMAD_C(3)},
    {"xmad rc x", V, SA_XMAD_RC(1, 2, 3, SA_C(3, 8)) | SA_AT(1, 54)},
    {"bfe", V, SA_OP(0x5C00, 0)},
    {"bfi", V, SA_OP(0x5BF0, 0)},
    {"shf", V, SA_OP(0x5CF8, 0)},
    {"flo", V, SA_OP(0x5C30, 0)},
    {"popc", V, SA_OP(0x5C08, 0)},
    {"lea", V, SA_OP(0x5BD0, 0)},
    {"i2i", V, SA_OP(0x5CE0, 0)},
    {"sel c18", V, SA_SEL_C(1, 2, SA_C(18, 0), 1)},
    {"bra if", V, SA_BRA ^ 1},
    {"bra c", V, SA_BRA | SA_AT(1, 5)},
    {"ssy c", V, SA_SSY | SA_AT(1, 5)},
    {"ssy under a predicate", V, SA_SSY | SA_AT(1, 16)},
    {"sync alone", V, SA_SYNC},
    {"sync if", V, SA_SYNC ^ 2},
    {"brk alone", V, SA_BRK},
    {"cont alone", V, SA_CONT},
    {"brx", V, SA_OP(0xE250, 15)},
    {"jmp", V, SA_OP(0xE210, 15)},
    {"jmx", V, SA_OP(0xE200, 15)},
    {"jcal", V, SA_OP(0xE220, 0)},
    {"pexit", V, SA_OP(0xE230, 0)},
    {"cal", V, SA_AT(0xE260, 48)},
    {"pret", V, SA_AT(0xE270, 48)},
    {"ret", V, SA_OP(0xE320, 15)},
    {"longjmp", V, SA_OP(0xE310, 15)},
    {"bra into itself", V, SA_BRA | SA_AT(0xFFFFF8, 20)},
    {"bra to half an instruction", V, SA_BRA | SA_AT(4, 20)},
    {"bra into a word", V, SA_BRA | SA_AT(0xFFFFEC, 20)},
    {"bra to the header", V, SA_BRA | SA_AT(0xFFFF80, 20)},
    {"tex 1d", F, SA_OP(0xC038, 0)},
    {"tex 3d", F, SA_TEX(1, 2, 3, 0, 15) ^ SA_AT(3, 29)},
    {"tex cube", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(2, 29)},
    {"tex array", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(1, 28)},
    {"tex ndv", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(1, 35)},
    {"tex dc", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(1, 50)},
    {"tex aoffi", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(1, 54)},
    {"tex lod 4", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(4, 55)},
    {"tex lod 5", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(5, 55)},
    {"tex lba", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(6, 55)},
    {"tex lla", F, SA_TEX(1, 2, 3, 0, 15) | SA_AT(7, 55)},
    {"tex past r254", F, SA_TEX(252, 2, 3, 0, 15)},
    {"tex past r254, two", F, SA_TEX(254, 2, 3, 0, 5)},
    {"tex from past r254", F, SA_TEX(1, 254, 3, 0, 15)},
    {"texs f16", F, SA_TEXS(1, 3, 2, 5, 0, 1, 4) ^ SA_AT(1, 59)},
    {"texs 1d", F, SA_TEXS(1, 3, 2, 5, 0, 0, 4)},
    {"texs 2d dc", F, SA_TEXS(1, 3, 2, 5, 0, 4, 4)},
    {"texs 2d array", F, SA_TEXS(1, 3, 2, 5, 0, 7, 4)},
    {"texs 3d", F, SA_TEXS(1, 3, 2, 5, 0, 10, 4)},
    {"texs cube", F, SA_TEXS(1, 3, 2, 5, 0, 12, 4)},
    {"texs components 5", F, SA_TEXS(1, 3, 2, 5, 0, 1, 5)},
    {"texs components 6", F, SA_TEXS(1, 3, 2, 5, 0, 1, 6)},
    {"texs components 7", F, SA_TEXS(1, 3, 2, 5, 0, 1, 7)},
    {"texs past r254", F, SA_TEXS(254, 3, 2, 5, 0, 1, 4)},
    {"texs past r254, high", F, SA_TEXS(1, 254, 2, 5, 0, 1, 4)},
    {"texs ll from past r254", F, SA_TEXS(1, 3, 254, 5, 0, 3, 4)},
    {"tex b", F, SA_TEX(1, 2, 3, 0, 15) ^ SA_AT(0x1E80, 48)}, /* a handle from a register */
    {"tlds", F, SA_TEXS(1, 3, 2, 5, 0, 1, 4) ^ SA_AT(1, 57)}, /* a texel fetch */
    {"zero", V, 0},
    {"ones", V, UINT64_MAX},
};

/* FMUL's scale is a second product, of the first one's register. */
static void test_scaled_multiply(void) {
  static const uint32_t SCALES[7] = {0, 0x3F000000, 0x3E800000, 0x3E000000, 0x41000000, 0x40800000, 0x40000000};
  Assembled program;
  /* As uam compiles NanoVG's vertex program: r2 = r1 * r2 * 2, denormals as 0. */
  CHECK((SA_FMUL(2, 1, 2) | SA_FMUL_SCALE(6) | SA_AT(1, 44)) == 0x5C681C0000270102ull);
  for (uint32_t scale = 1; scale < 7; scale++) {
    begin(&program, V);
    sa_op(&program, SA_IF(SA_NOT(3), SA_FMUL(2, 1, 4) | SA_FMUL_SCALE(scale) | SA_SATURATE | SA_AT(1, 48)));
    sa_op(&program, SA_EXIT);
    CHECK_OK(decompile(V, &program));
    CHECK(g_program.operation_count == 3 && g_program.block_count == 1);
    const Shader_Operation *first = &g_program.operations[0], *second = &g_program.operations[1];
    for (uint32_t i = 0; i < 2; i++) {
      const Shader_Operation *operation = &g_program.operations[i];
      CHECK(operation->op == SHADER_OP_FLOAT_MULTIPLY && operation->destination == 2);
      CHECK(operation->only_if.number == 3 && operation->only_if.negate);
    }
    CHECK(!first->saturate && second->saturate); /* only what comes out in the end */
    CHECK(first->sources[0].value == 1 && first->sources[1].value == 4 && first->sources[1].negate);
    CHECK(second->sources[0].kind == SHADER_OPERAND_REGISTER && second->sources[0].value == 2);
    CHECK(!second->sources[0].negate && !second->sources[0].absolute);
    CHECK(second->sources[1].kind == SHADER_OPERAND_IMMEDIATE && second->sources[1].value == SCALES[scale]);
  }
}

static void test_refused(void) {
  Assembled program;
  for (size_t i = 0; i < sizeof REFUSED / sizeof REFUSED[0]; i++) {
    begin(&program, REFUSED[i].stage);
    for (int k = 0; k < 4; k++) sa_op(&program, SA_NOP);
    sa_op(&program, REFUSED[i].word);
    sa_op(&program, SA_EXIT);
    const Error error = decompile(REFUSED[i].stage, &program);
    if (error.code != RESULT_NOT_IMPLEMENTED) fprintf(stderr, "refused \"%s\"\n", REFUSED[i].name);
    CHECK(error.code == RESULT_NOT_IMPLEMENTED);
    CHECK(g_program.failed_word == REFUSED[i].word);
    /* The second word of the second group of four. */
    CHECK(g_program.failed_offset == SHADER_HEADER_BYTES + 6 * 8);
  }
}

/* Control flow, drawn: a program as letters, and its blocks. */
typedef struct Flow_Case {
  const char *name;
  const char *code;
  const char *blocks;
} Flow_Case;

/* Code, one word each: `.` a move; jumps b (BRA), s y (SSY, SYNC), k r (PBK,
 * BRK), c t (PCNT, CONT), x (EXIT); `?` or `!` behind one: under p0, or if not;
 * then the instruction it goes to. A number stands alone.
 * Blocks: how many moves, `*` guarded, `>n` a jump to block n, `?` and `!` as
 * above; a loop in parentheses. */
static const Flow_Case FLOWS[] = {
    {"straight", ". . x", "2>1"},
    {"exit early", ". x? . x", "1?>2 1*>2"},
    {"if", "b? 3 . . . x", "0?>2 2* 1>3"}, /* b is 0, moves 1 to 3 */
    {"if, else", "b! 3 . b 4 . . x", "0!>2 1*>3 1* 1>4"},
    {"if, else, met by sync", "s 6 b? 4 . y . y . x", "0?>2 1*>3 1*>3 1>4"},
    {"if with an early sync", "s 5 . y? . y . x", "1?>2 1*>2 1>3"},
    {"nested if", "s 9 b? 8 s 7 b? 6 . y y . y . x", "0?>5 0*?>3 1*>4 0*>4 1* 0>6 1>7"},
    {"do, while", ". . b? 1 . x", "1 (1?>1) 1>3"},
    {"while", ". b? 5 . b 1 x . x", "1 (0?>3 1*>1) 1>4"},
    {"a loop by pbk", "k 5 . r? . b 1 . x", "0 (1?>3 1*>1) 1>4"},
    {"pbk and pcnt", "k 9 c 6 . t? . t . r? b 1 . x", "0 (1?>3 1*>3 1?>5 0*>1) 1>6"},
    {"brk out of an if", "k 7 s 5 r? . y . b 1 . x", "0 (0?>4 1*>3 1*>1) 1>5"},
    {"exit in a loop", ". x? . b 0 x", "(1?>2 1*>0)"},
    {"nested loops", ". . . b? 2 . b? 1 . x", "1 (1 (1?>2) 1?>1) 1>5"},
    {"loops with one end", ". . . b? 2 b? 1 . x", "1 (1 (1?>2) 0?>1) 1>5"},
    {"into a loop", "b? 2 . . b? 1 . x", "0?>2 (1* 1?>1) 1>4"},
    {"crossing loops", ". . b? 0 . b? 1 . x", "(1 (1?>0 1*?>1)) 1>4"},
    {"unreachable code", ". b 3 0 . x 0 b 7", "1>1 1>2"},
    {"a branch to the next one", ". b 2 . x", "1>1 1>2"},
    {"never", ". b% 9 . x% . x", "3>1"},
};

static uint64_t flow_letter(char letter) {
  switch (letter) {
    case 'b': return SA_BRA;
    case 's': return SA_SSY;
    case 'y': return SA_SYNC;
    case 'k': return SA_PBK;
    case 'r': return SA_BRK;
    case 'c': return SA_PCNT;
    case 't': return SA_CONT;
    case 'x': return SA_EXIT;
    case '0': return 0; /* no instruction */
    default: return SA_MOV(1, 2);
  }
}

static void assemble_flow(Assembled *program, const char *code) {
  begin(program, V);
  for (const char *at = code; *at != '\0';) {
    const char letter = *at++;
    uint64_t word = flow_letter(letter);
    if (*at == '?') word = SA_IF(0, word);
    if (*at == '!') word = SA_IF(SA_NOT(0), word);
    if (*at == '%') word |= SA_NEVER;
    if (*at != ' ' && *at != '\0') at++;
    if (strchr("bskc", letter) != NULL) {
      word |= sa_to(program, (uint32_t)(*++at - '0'));
      at++;
    }
    while (*at == ' ') at++;
    sa_op(program, word);
  }
}

static void describe_blocks(char *out, size_t size) {
  size_t at = 0;
  for (uint32_t i = 0; i < g_program.block_count; i++) {
    const Shader_Block *block = &g_program.blocks[i];
    uint32_t moves = block->operation_count;
    const Shader_Operation *last = moves ? &g_program.operations[block->first_operation + moves - 1] : NULL;
    if (last != NULL && last->op != SHADER_OP_JUMP) last = NULL;
    if (last != NULL) moves--;
    if (i > 0) at += (size_t)snprintf(out + at, size - at, " ");
    for (uint32_t k = 0; k < g_program.loop_count; k++) {
      if (g_program.loops[k].first == i) at += (size_t)snprintf(out + at, size - at, "(");
    }
    at += (size_t)snprintf(out + at, size - at, "%u%s", moves, block->guarded ? "*" : "");
    if (last != NULL) {
      const char *how = last->only_if.number == SHADER_PREDICATE_TRUE ? "" : last->only_if.negate ? "!" : "?";
      at += (size_t)snprintf(out + at, size - at, "%s>%u", how, last->offset);
    }
    for (uint32_t k = 0; k < g_program.loop_count; k++) {
      if (g_program.loops[k].last == i) at += (size_t)snprintf(out + at, size - at, ")");
    }
  }
}

static void test_flow(void) {
  Assembled program;
  char blocks[256];
  bool all = true;
  for (size_t i = 0; i < sizeof FLOWS / sizeof FLOWS[0]; i++) {
    assemble_flow(&program, FLOWS[i].code);
    const Error error = decompile(V, &program);
    describe_blocks(blocks, sizeof blocks);
    if (error_is_ok(error) && strcmp(blocks, FLOWS[i].blocks) == 0) continue;
    fprintf(stderr, "flow \"%s\": %s, %s\n", FLOWS[i].name, error_is_ok(error) ? "ok" : error.message, blocks);
    all = false;
  }
  CHECK(all);

  /* uam's way to write a jump: 3 is behind the hints at 0x70, 0 behind the
   * header. Where there is no instruction behind them, the code is cut off. */
  for (uint32_t to = 0; to < 9; to += 3) {
    begin(&program, V);
    for (uint32_t i = 0; i < 4; i++) sa_op(&program, SA_MOV(1, 2));
    sa_op(&program, SA_IF(0, SA_BRA | sa_to_hints(&program, to)));
    sa_op(&program, SA_EXIT);
    CHECK(sa_to_hints(&program, to) != sa_to(&program, to));
    CHECK_CODE(decompile(V, &program), to < 6 ? RESULT_OK : RESULT_INVALID_ARGUMENT);
    if (to < 6) CHECK(g_program.loop_count == 1 && g_program.loops[0].first == (to == 0 ? 0 : 1));
  }

  static const char *const REFUSED_FLOWS[] = {
      "b 1 . b 1",             /* no way out */
      ". b? 3 x . b 3",        /* the same behind a branch */
      "s 2 y? y . x",          /* the second sync has nothing left */
      "b? 2 s 4 . x . x",      /* with and without an address on the stack */
      "s 3 b 0 x x",           /* one more each round */
      "k 3 y . x",             /* sync does not take a pbk's address */
      "c 3 k 4 t . x",         /* nor does cont go past one */
      "c 2 r . x",             /* no pbk below */
  };
  for (size_t i = 0; i < sizeof REFUSED_FLOWS / sizeof REFUSED_FLOWS[0]; i++) {
    assemble_flow(&program, REFUSED_FLOWS[i]);
    const Error error = decompile(V, &program);
    if (error.code != RESULT_NOT_IMPLEMENTED) fprintf(stderr, "flow \"%s\"\n", REFUSED_FLOWS[i]);
    CHECK(error.code == RESULT_NOT_IMPLEMENTED && g_program.failed_offset != 0);
    CHECK(g_program.bytes > g_program.failed_offset && g_program.bytes <= program.size);
  }
  /* Past the end of what is there: it may be cut off. */
  assemble_flow(&program, ". b? 9 x");
  CHECK_CODE(decompile(V, &program), RESULT_INVALID_ARGUMENT);
  assemble_flow(&program, "s 9 x");
  CHECK_CODE(decompile(V, &program), RESULT_INVALID_ARGUMENT);
  /* What fails far behind something that is not supported counts as well. */
  assemble_flow(&program, "b? 3 0 x . x");
  CHECK_CODE(decompile(V, &program), RESULT_NOT_IMPLEMENTED);
  CHECK(g_program.failed_word == 0 && g_program.bytes == program.size);
}

/* As many blocks, loops and pushed addresses as there may be, and one more. */
static void test_flow_limits(void) {
  static Assembled program;
  for (uint32_t more = 0; more < 2; more++) {
    const Result expected = more ? RESULT_OUT_OF_MEMORY : RESULT_OK;
    begin(&program, V); /* a predicated exit ends a block */
    for (uint32_t i = 0; i < SHADER_MAX_BLOCKS - 1 + more; i++) sa_op(&program, SA_IF(0, SA_EXIT));
    sa_op(&program, SA_EXIT);
    CHECK_CODE(decompile(V, &program), expected);
    CHECK(more || g_program.block_count == SHADER_MAX_BLOCKS);
    begin(&program, V);
    for (uint32_t i = 0; i < SHADER_MAX_LOOPS + more; i++) {
      sa_op(&program, SA_IF(0, SA_BRA | sa_to(&program, program.instructions)));
    }
    sa_op(&program, SA_EXIT);
    CHECK_CODE(decompile(V, &program), expected);
    CHECK(more || g_program.loop_count == SHADER_MAX_LOOPS);
    begin(&program, V);
    for (uint32_t i = 0; i < 254 + more; i++) sa_op(&program, SA_SSY | sa_to(&program, 300));
    while (program.instructions <= 300) sa_op(&program, SA_EXIT);
    CHECK_CODE(decompile(V, &program), expected);
  }
}

static void test_usage(void) {
  Assembled program;
  sa_table_vertex_program(&program);
  CHECK_OK(decompile(V, &program));
  CHECK(g_program.reads_vertex_index && !g_program.reads_instance_index);
  CHECK(g_program.constant_buffers == 1u << 1);
  CHECK(g_program.constant_bytes[1] == SHADER_CONSTANT_BUFFER_MAX_BYTES);
  CHECK(g_program.generic_outputs[0] == 0xF && g_program.generic_outputs[1] == 0);
  CHECK(g_program.generic_inputs[0] == 0);

  sa_buffer_vertex_program(&program);
  CHECK_OK(decompile(V, &program));
  CHECK(!g_program.reads_vertex_index && g_program.constant_buffers == 0);
  CHECK(g_program.generic_inputs[0] == 7 && g_program.generic_inputs[1] == 7);

  sa_color_fragment_program(&program);
  sa_interpolate(&program, 5, 3); /* declared, not read */
  CHECK_OK(decompile(F, &program));
  CHECK(g_program.reads_position && g_program.color_outputs == 0xF);
  CHECK(g_program.generic_inputs[0] == 0xF);
  CHECK(g_program.interpolation[0] == SHADER_INTERPOLATION_PERSPECTIVE);
  CHECK(g_program.interpolation[5] == SHADER_INTERPOLATION_NONE);

  begin(&program, F);
  sa_op(&program, SA_IPA_PASS(0, SA_GENERIC(1) + 8));
  sa_op(&program, SA_IPA_CONSTANT(1, SA_GENERIC(2)));
  sa_op(&program, SA_MOV_C(2, SA_C(3, 0x20)));
  sa_op(&program, SA_LDC64(2, 3, SA_RZ, 0x24));
  sa_op(&program, SA_MOV_C(2, SA_C(3, 0)));
  sa_op(&program, SA_LDC(2, 4, SA_RZ, 0xFFFE)); /* part of it is past the end */
  sa_op(&program, SA_DEPBAR);
  sa_op(&program, SA_EXIT);
  CHECK_OK(decompile(F, &program));
  CHECK(!g_program.reads_position && g_program.generic_inputs[1] == 4);
  CHECK(g_program.interpolation[0] == SHADER_INTERPOLATION_NONE);
  CHECK(g_program.interpolation[1] == SHADER_INTERPOLATION_LINEAR);
  CHECK(g_program.interpolation[2] == SHADER_INTERPOLATION_FLAT);
  CHECK(g_program.constant_buffers == (1u << 3 | 1u << 4));
  CHECK(g_program.constant_bytes[3] == 0x2C);
  CHECK(g_program.constant_bytes[4] == SHADER_CONSTANT_BUFFER_MAX_BYTES);
}

static void test_headers(void) {
  static uint8_t large[SHADER_MAX_BYTES + 64];
  Assembled program;
  begin(&program, V);
  sa_op(&program, SA_EXIT);
  CHECK_OK(decompile(V, &program));
  CHECK_CODE(decompile(F, &program), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(shader_decompile(SHADER_STAGE_COUNT, program.bytes, program.size, &g_program), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(shader_decompile(V, NULL, 0, &g_program), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(shader_decompile(V, program.bytes, program.size, NULL), RESULT_INVALID_ARGUMENT);
  for (uint32_t size = 0; size < program.size; size++) {
    CHECK_CODE(shader_decompile(V, program.bytes, size, &g_program), RESULT_INVALID_ARGUMENT);
  }
  memcpy(large, program.bytes, program.size); /* what follows the end does not matter */
  memset(large + program.size, 0xFF, sizeof large - program.size);
  CHECK_OK(shader_decompile(V, large, sizeof large, &g_program));
  CHECK(g_program.bytes == program.size);

  static const struct { uint32_t bit, bits, value; } BAD[] = {{0, 5, 2}, {5, 5, 2}, {10, 4, 2}};
  for (size_t i = 0; i < 3; i++) {
    begin(&program, V);
    sa_header_bits(&program, BAD[i].bit, BAD[i].bits, BAD[i].value);
    sa_op(&program, SA_EXIT);
    CHECK_CODE(decompile(V, &program), RESULT_INVALID_ARGUMENT);
  }

  begin(&program, F);
  sa_op(&program, SA_EXIT);
  sa_header_bits(&program, 576, 4, 0);
  CHECK_OK(decompile(F, &program));
  CHECK(g_program.color_outputs == 0);
  sa_header_bits(&program, 576, 4, 7);
  CHECK_CODE(decompile(F, &program), RESULT_NOT_IMPLEMENTED);
  sa_header_bits(&program, 576, 8, 0xFF); /* a second color, for a target that is not there */
  CHECK_OK(decompile(F, &program));
  sa_header_bits(&program, 608, 1, 1); /* sample mask */
  CHECK_CODE(decompile(F, &program), RESULT_NOT_IMPLEMENTED);
  sa_header_bits(&program, 608, 2, 2); /* depth */
  CHECK_CODE(decompile(F, &program), RESULT_NOT_IMPLEMENTED);

  /* A discard that the header does not announce. */
  sa_begin_fragment(&program);
  sa_op(&program, SA_KIL);
  sa_op(&program, SA_EXIT);
  CHECK_CODE(decompile(F, &program), RESULT_NOT_IMPLEMENTED);
  CHECK(g_program.failed_word == SA_KIL);
  sa_may_discard(&program);
  CHECK_OK(decompile(F, &program));

  /* Too long, with room for exactly the end and without; and no end. */
  for (uint32_t moves = SHADER_MAX_OPERATIONS - 1; moves <= SHADER_MAX_OPERATIONS; moves++) {
    begin(&program, V);
    memcpy(large, program.bytes, SHADER_HEADER_BYTES);
    uint32_t at = SHADER_HEADER_BYTES;
    for (uint32_t i = 0; i <= moves; i++) {
      Assembled one = {.size = 0};
      sa_word(&one, i == moves ? SA_EXIT : SA_MOV(1, 2));
      if (i % 3 == 0) at += 8;
      memcpy(large + at, one.bytes, 8);
      at += 8;
    }
    CHECK_CODE(shader_decompile(V, large, at, &g_program),
               moves < SHADER_MAX_OPERATIONS ? RESULT_OK : RESULT_OUT_OF_MEMORY);
    /* The last one before the end becomes two operations. */
    Assembled two = {.size = 0};
    sa_word(&two, SA_FMUL(1, 2, 3) | SA_FMUL_SCALE(6));
    memcpy(large + at - ((moves - 1) % 3 == 2 ? 24 : 16), two.bytes, 8);
    CHECK_CODE(shader_decompile(V, large, at, &g_program), RESULT_OUT_OF_MEMORY);
  }
  begin(&program, V);
  memcpy(large, program.bytes, SHADER_HEADER_BYTES);
  for (uint32_t at = SHADER_HEADER_BYTES; at + 8 <= sizeof large; at += 8) {
    Assembled one = {.size = 0};
    sa_word(&one, SA_NOP);
    memcpy(large + at, one.bytes, 8);
  }
  CHECK_CODE(shader_decompile(V, large, sizeof large, &g_program), RESULT_INVALID_ARGUMENT);
}

static const char TABLE_VERTEX_WGSL[] =
#include "shader_table_vertex.inc"
    ;
static const char COLOR_FRAGMENT_WGSL[] =
#include "shader_color_fragment.inc"
    ;

static void expect_text(const Wgsl_Interface *shape, const char *expected) {
  uint32_t bytes = 0;
  CHECK_OK(wgsl_write(&g_program, shape, g_text, sizeof g_text, &bytes));
  if (strcmp(g_text, expected) != 0) fprintf(stderr, "wrote:\n%s\n", g_text);
  CHECK(strcmp(g_text, expected) == 0);
  CHECK(bytes == strlen(expected));
  /* It fits exactly, and not one byte less. */
  uint32_t again = 0;
  CHECK_OK(wgsl_write(&g_program, shape, g_text, bytes + 1, &again));
  CHECK(again == bytes);
  for (uint32_t capacity = 1; capacity <= bytes; capacity += 1 + capacity / 8) {
    CHECK_CODE(wgsl_write(&g_program, shape, g_text, capacity, &again), RESULT_OUT_OF_MEMORY);
  }
  CHECK_CODE(wgsl_write(&g_program, shape, g_text, bytes, &again), RESULT_OUT_OF_MEMORY);
}

static void test_text(void) {
  Assembled program;
  Wgsl_Interface shape = {.varyings = {SHADER_INTERPOLATION_PERSPECTIVE}, .constant_bytes = {[1] = 96}};
  sa_table_vertex_program(&program);
  CHECK_OK(decompile(V, &program));
  expect_text(&shape, TABLE_VERTEX_WGSL);
  sa_color_fragment_program(&program);
  CHECK_OK(decompile(F, &program));
  expect_text(&shape, COLOR_FRAGMENT_WGSL);

  uint32_t bytes = 0;
  shape.varyings[0] = SHADER_INTERPOLATION_NONE; /* but the program reads it */
  CHECK_CODE(wgsl_write(&g_program, &shape, g_text, sizeof g_text, &bytes), RESULT_INVALID_ARGUMENT);
  sa_buffer_vertex_program(&program);
  CHECK_OK(decompile(V, &program));
  const Wgsl_Interface most = {.inputs = 0xFFFF0000u};
  CHECK_OK(wgsl_write(&g_program, &most, g_text, sizeof g_text, &bytes));
  CHECK(strstr(g_text, "@location(15) a31: vec4<f32>") != NULL);
  const Wgsl_Interface too_many = {.inputs = 0x1FFFFu};
  CHECK_CODE(wgsl_write(&g_program, &too_many, g_text, sizeof g_text, &bytes), RESULT_NOT_IMPLEMENTED);

  begin(&program, V); /* attributes that nothing supplies, and the indices */
  sa_op(&program, SA_ALD(1, SA_GENERIC(5) + 8, 2));
  sa_op(&program, SA_ALD(3, SA_INSTANCE_INDEX, 2));
  sa_op(&program, SA_EXIT);
  CHECK_OK(decompile(V, &program));
  CHECK_OK(wgsl_write(&g_program, &most, g_text, sizeof g_text, &bytes));
  CHECK(strstr(g_text, "  r1 = 0u;\n  r2 = 0x3f800000u;\n  r3 = in.instance_index;\n  r4 = in.vertex_index;\n"));
  Wgsl_Interface varyings = {0};
  memset(varyings.varyings, SHADER_INTERPOLATION_LINEAR, WGSL_MAX_LOCATIONS);
  CHECK_OK(wgsl_write(&g_program, &varyings, g_text, sizeof g_text, &bytes));
  varyings.varyings[31] = SHADER_INTERPOLATION_FLAT;
  CHECK_CODE(wgsl_write(&g_program, &varyings, g_text, sizeof g_text, &bytes), RESULT_NOT_IMPLEMENTED);
  const Wgsl_Interface bad[] = {{.input_types = {3}}, {.varyings = {4}}, {.constant_bytes = {8}},
                                {.constant_bytes = {SHADER_CONSTANT_BUFFER_MAX_BYTES + 16}}};
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    CHECK_CODE(wgsl_write(&g_program, &bad[i], g_text, sizeof g_text, &bytes), RESULT_INVALID_ARGUMENT);
  }
  CHECK_CODE(wgsl_write(NULL, &most, g_text, sizeof g_text, &bytes), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(wgsl_write(&g_program, NULL, g_text, sizeof g_text, &bytes), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(wgsl_write(&g_program, &most, NULL, 1, &bytes), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(wgsl_write(&g_program, &most, g_text, 0, &bytes), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(wgsl_write(&g_program, &most, g_text, 1, NULL), RESULT_INVALID_ARGUMENT);
}

/* The lines that sampling makes, and the declarations. */
static void expect_sample(Shader_Stage stage, const Wgsl_Interface *shape, uint64_t word,
                          const char *lines) {
  Assembled program;
  uint32_t bytes = 0;
  begin(&program, stage);
  sa_op(&program, word);
  sa_op(&program, SA_EXIT);
  CHECK_OK(decompile(stage, &program));
  CHECK_OK(wgsl_write(&g_program, shape, g_text, sizeof g_text, &bytes));
  if (!strstr(g_text, lines)) fprintf(stderr, "no:\n%swrote:\n%s\n", lines, g_text);
  CHECK(strstr(g_text, lines) != NULL);
  CHECK(strstr(g_text, stage == V ? "@group(3) @binding(0) var t0: texture_2d<f32>;\n"
                                    "@group(3) @binding(1) var s0: sampler;\n"
                                  : "@group(3) @binding(32) var t0: texture_2d<f32>;\n"
                                    "@group(3) @binding(33) var s0: sampler;\n"));
}

static void test_sample_text(void) {
#define RGBA {TEXTURE_SWIZZLE_RED, TEXTURE_SWIZZLE_GREEN, TEXTURE_SWIZZLE_BLUE, TEXTURE_SWIZZLE_ALPHA}
#define AT(u, v) "vec2<f32>(bitcast<f32>(" u "), bitcast<f32>(" v "))"
  const Wgsl_Interface plain = {.textures = {{.swizzle = RGBA}}};
  const Wgsl_Interface biased = {.textures = {{.swizzle = RGBA, .lod_bias = -384}}};
  const Wgsl_Interface swizzled = {
      .textures = {{.swizzle = {TEXTURE_SWIZZLE_ALPHA, TEXTURE_SWIZZLE_ZERO, TEXTURE_SWIZZLE_ONE,
                                TEXTURE_SWIZZLE_RED}}}};
  expect_sample(F, &plain, SA_TEX(2, 2, 3, 5, 15),
                "  texel = textureSample(t0, s0, " AT("r2", "r3") ");\n"
                "  r2 = bitcast<u32>(texel.x);\n  r3 = bitcast<u32>(texel.y);\n"
                "  r4 = bitcast<u32>(texel.z);\n  r5 = bitcast<u32>(texel.w);\n");
  expect_sample(F, &swizzled, SA_TEXS(1, 7, 2, 9, 0, 1, 4),
                "  texel = textureSample(t0, s0, " AT("r2", "r9") ");\n"
                "  r1 = bitcast<u32>(texel.w);\n  r2 = 0u;\n"
                "  r7 = 0x3f800000u;\n  r8 = bitcast<u32>(texel.x);\n");
  expect_sample(F, &plain, SA_TEXS(255, 7, 2, 9, 0, 2, 3),
                "  texel = textureSampleLevel(t0, s0, " AT("r2", "r9") ", 0.00000000);\n"
                "  r7 = bitcast<u32>(texel.w);\n");
  expect_sample(F, &biased, SA_TEX(1, 2, 9, 0, 1),
                "  texel = textureSampleBias(t0, s0, " AT("r2", "r3")
                ", clamp(-1.50000000, -16.0, 15.99));\n  r1 =");
  expect_sample(F, &plain, SA_TEX(1, 2, 9, 0, 1) | SA_TEX_LB,
                "  texel = textureSampleBias(t0, s0, " AT("r2", "r3")
                ", clamp(bitcast<f32>(r9), -16.0, 15.99));\n");
  expect_sample(F, &biased, SA_TEX(1, 2, 9, 0, 1) | SA_TEX_LB,
                "  texel = textureSampleBias(t0, s0, " AT("r2", "r3")
                ", clamp(bitcast<f32>(r9) + -1.50000000, -16.0, 15.99));\n");
  expect_sample(F, &biased, SA_TEX(1, 2, 9, 0, 1) | SA_TEX_LL,
                "  texel = textureSampleLevel(t0, s0, " AT("r2", "r3")
                ", bitcast<f32>(r9) + -1.50000000);\n");
  expect_sample(F, &biased, SA_TEX(1, 255, 9, 0, 1) | SA_TEX_LZ,
                "  texel = textureSampleLevel(t0, s0, " AT("rz", "rz") ", -1.50000000);\n");
  /* No neighbors, no automatic level. */
  expect_sample(V, &plain, SA_TEX(1, 2, 9, 0, 1),
                "  texel = textureSampleLevel(t0, s0, " AT("r2", "r3") ", 0.00000000);\n");
  expect_sample(V, &plain, SA_TEX(1, 2, 9, 0, 1) | SA_TEX_LB,
                "  texel = textureSampleLevel(t0, s0, " AT("r2", "r3") ", bitcast<f32>(r9));\n");

  /* Bindings: every one of both stages has its own. */
  uint64_t taken = 0;
  for (uint32_t i = 0; i < 2 * SHADER_TEXTURE_COUNT; i++) {
    const uint32_t stage = i / SHADER_TEXTURE_COUNT, n = i % SHADER_TEXTURE_COUNT;
    CHECK((taken >> WGSL_TEXTURE_BINDING(stage, n) & 1u) == 0);
    taken |= 1ull << WGSL_TEXTURE_BINDING(stage, n);
    CHECK((taken >> WGSL_SAMPLER_BINDING(stage, n) & 1u) == 0);
    taken |= 1ull << WGSL_SAMPLER_BINDING(stage, n);
  }
  const Wgsl_Interface bad[] = {{.textures = {[15] = {.swizzle = {0, 0, 0, 6}}}},
                                {.textures = {{.lod_bias = 32 * 256 + 1}}},
                                {.textures = {{.lod_bias = -32 * 256 - 1}}}};
  uint32_t bytes;
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    CHECK_CODE(wgsl_write(&g_program, &bad[i], g_text, sizeof g_text, &bytes), RESULT_INVALID_ARGUMENT);
  }
}

/* The lines that a few instructions make. */
static void expect_lines(const uint64_t *words, uint32_t count, const char *lines) {
  const Wgsl_Interface shape = {.textures = {{.swizzle = RGBA}}};
  Assembled program;
  uint32_t bytes = 0;
  begin(&program, F);
  for (uint32_t i = 0; i < count; i++) sa_op(&program, words[i]);
  sa_op(&program, SA_EXIT);
  CHECK_OK(decompile(F, &program));
  CHECK_OK(wgsl_write(&g_program, &shape, g_text, sizeof g_text, &bytes));
  if (!strstr(g_text, lines)) fprintf(stderr, "no:\n%swrote:\n%s\n", lines, g_text);
  CHECK(strstr(g_text, lines) != NULL);
}
#define LINES(text, ...) \
  expect_lines((const uint64_t[]){__VA_ARGS__}, sizeof((uint64_t[]){__VA_ARGS__}) / 8, text)

static void test_predicate_text(void) {
  static const char k_directive[] = "diagnostic(off, derivative_uniformity);\n";
  LINES("  test = !(is_nan(r3) || is_nan(r4)) && (bitcast<f32>(r3) < bitcast<f32>(r4));\n"
        "  p1 = test;\n  p2 = !test;\n",
        SA_FSETP(1, 2, 3, SA_LT, 4));
  LINES("  test = is_nan(r3) || is_nan(r4) || (-bitcast<f32>(r3) >= bitcast<f32>(r4));\n  p1 = test;\n",
        SA_FSETP(1, 7, 3, 14, 4) | SA_AT(1, 43));
  LINES("  test = is_nan(r3) || is_nan(r4);\n", SA_FSETP(1, 7, 3, 8, 4));
  LINES("  test = !(is_nan(r3) || is_nan(r4));\n", SA_FSETP(1, 7, 3, 7, 4));
  LINES("  test = false;\n", SA_FSETP(1, 7, 3, 0, 4));
  LINES("  test = true;\n", SA_ISETP(1, 7, 3, 7, 4));
  /* Both results come from p1 as it was. */
  LINES("  test = r3 != r4;\n  other = !p1;\n  p1 = test || other;\n  p2 = !test || other;\n",
        (SA_ISETP(1, 2, 3, SA_NE, 4) ^ SA_WITH(SA_NOT(1))) | SA_AT(1, 45));
  LINES("  test = bitcast<i32>(r3) <= bitcast<i32>(0xfffffffbu);\n",
        SA_ISETP_I(1, 7, 3, SA_LE, -5) | SA_ISETP_SIGNED);
  LINES("  test = p0 != !p3;\n", SA_PSETP(1, 7, 0, SA_NOT(3)) | SA_AT(2, 24));
  LINES("  r1 = select(r3, r2, !p4);\n", SA_SEL(1, 2, 3, SA_NOT(4)));
  LINES("  test = r2 < r3;\n  other = p3;\n  r1 = select(0u, 0xffffffffu, test || other);\n",
        (SA_ISET(1, 2, SA_LT, 3) ^ SA_WITH(3)) | SA_AT(1, 45));
  LINES("  test = r2 == r3;\n  r1 = select(0u, 0x3f800000u, test);\n", SA_ISET(1, 2, SA_EQ, 3) | SA_ISET_ONE);
  LINES("  r1 = select(r3, r2, bitcast<i32>(r4) >= bitcast<i32>(rz));\n", SA_ICMP(1, 2, 3, SA_GE, 4) | SA_SIGNED);
  LINES("  r1 = min_max_u32(!p4, r2, 0xfu);\n", SA_IMNMX_I(1, 2, 15, SA_NOT(4)));
  LINES("  r1 = min_max_i32(true, bitcast<i32>(r2), bitcast<i32>(r3));\n", SA_IMNMX(1, 2, 3, 7) | SA_SIGNED);
  /* The predicate comes from the operands, which the result may replace. */
  LINES("  p0 = (r2 & 0x1u) > 0u;\n  r2 = r2 & 0x1u;\n", SA_LOP_I(2, 2, SA_AND, 1) ^ SA_LOP_TEST(0, 3));
  LINES("  p1 = (~r2 ^ r3) == 0u;\n", (SA_LOP(255, 2, SA_XOR, 3) | SA_LOP_INVERT_A) ^ SA_LOP_TEST(1, 2));
  LINES("  r1 = rz | ~r3;\n", SA_LOP(1, 2, SA_PASS_B, 3) | SA_LOP_INVERT_B);
  LINES("  r1 = bitcast<u32>(f32(bitcast<i32>((0u - r3))));\n", SA_I2F(1, 3) | SA_I2F_SIGNED | SA_NEGATE_B);
  LINES("  r1 = bitcast<u32>(saturate(floor(bitcast<f32>(r3))));\n",
        SA_F2F(1, 3) | SA_F2F_WHOLE | SA_AT(1, 39) | SA_SATURATE);
  LINES("  r1 = r3;\n", SA_F2F(1, 3));
  LINES("  r1 = bitcast<u32>(-bitcast<f32>(r3));\n", SA_F2F(1, 3) | SA_NEGATE_B);
  LINES("  r1 = bitcast<u32>(saturate(sine(r2, -bitcast<f32>(r2))));\n", SA_MUFU(1, SA_SINE, 2) | SA_NEGATE_A | SA_SATURATE);
  LINES("  r1 = bitcast<u32>(exponent(r2, bitcast<f32>(r2)));\n", SA_MUFU(1, SA_EXPONENT, 2));
  LINES("  r1 = bitcast<u32>(abs(bitcast<f32>(r2)));\n", SA_RRO(1, 2) | SA_ABSOLUTE_B);
  LINES("  r1 = (r2 & 0xffffu) * (r3 >> 16u) + r4;\n", SA_XMAD(1, 2, 3, 4) | SA_XMAD_B_HIGH);
  LINES("  r1 = ((half_i32(r2) * half_i32(0xfedcu << 16u)) << 16u) + (r4 >> 16u);\n", SA_XMAD_I(1, 2, 0xFEDC, 4) | SA_XMAD_C(2) | SA_XMAD_SHIFT | SA_XMAD_A_SIGNED | SA_XMAD_B_SIGNED | SA_XMAD_A_HIGH);
  LINES("  r1 = (((r1 & 0xffffu) * (r3 & 0xffffu) + rz) & 0xffffu) | (r3 << 16u);\n", SA_XMAD(1, 1, 3, 255) | SA_XMAD_MERGE);
  CHECK(strstr(g_text, "is_nan") == NULL);
  LINES("  r1 = bitcast<u32>(logarithm(r2, abs(bitcast<f32>(r2))));\n", SA_MUFU(1, SA_LOGARITHM, 2) | SA_ABSOLUTE_A);
  CHECK(strstr(g_text, "fn is_nan") != NULL && strstr(g_text, "fn root") == NULL);
  LINES("  r1 = to_i32(r3, trunc(-bitcast<f32>(r3)));\n",
        SA_F2I(1, 3) | SA_F2I_SIGNED | SA_AT(3, 39) | SA_NEGATE_B);
  CHECK(strstr(g_text, "fn is_nan") != NULL && strstr(g_text, "fn to_i32") != NULL &&
        strstr(g_text, "fn to_u32") == NULL);
  LINES("  r1 = min_max(p2, r2, 0x7f800000u, bitcast<f32>(r2), bitcast<f32>(rz | 0x7f800000u));\n",
        SA_FMNMX_I(1, 2, 0x7F800000, 2));
  LINES("  if (!p6) {\n  discard;\n  }\n", SA_IF(SA_NOT(6), SA_KIL));
  LINES("  if (p2) {\n  r1 = r2;\n  }\n  r3 = r1;\n", SA_IF(2, SA_MOV(1, 2)), SA_MOV(3, 1));
  CHECK(strstr(g_text, "is_nan") == NULL && strstr(g_text, k_directive) == NULL);
  /* Only what depends on neighbors needs the directive, and only apart from them. */
  LINES(k_directive, SA_IF(2, SA_TEX(1, 2, 9, 0, 1)));
  CHECK(strncmp(g_text, k_directive, strlen(k_directive)) == 0);
  LINES(k_directive, SA_IF(2, SA_TEX(1, 2, 9, 0, 1) | SA_TEX_LB));
  LINES("  next = 0x2u;\n", SA_IF(2, SA_EXIT), SA_TEX(1, 2, 9, 0, 1)); /* passed by a jump */
  CHECK(strstr(g_text, k_directive) != NULL);
  LINES("  loop {\n  texel", SA_TEX(1, 2, 9, 0, 1), SA_IF(2, SA_BRA | SA_AT(0xFFFFF0, 20)));
  CHECK(strstr(g_text, k_directive) != NULL);
  LINES("  if (next <= 1u) {\n  r1 = r2;\n  }\n  texel", SA_IF(2, SA_BRA | SA_AT(8, 20)),
        SA_MOV(1, 2), SA_TEX(1, 2, 9, 0, 1)); /* all have met again */
  CHECK(strstr(g_text, k_directive) == NULL);
  LINES("  var next = 0u;\n"
        "  loop {\n"
        "  r1 = r1 + 0x1u;\n"
        "  if (p2) {\n  next = 0x2u;\n  }\n"
        "  if (next <= 1u) {\n  next = 0x80000000u;\n  }\n"
        "  if (next != 0x80000000u) { break; }\n  next = 0u;\n  }\n"
        "  r3 = r1;\n",
        SA_IADD_I(1, 1, 1), SA_IF(2, SA_BRA | SA_AT(16, 20)), SA_BRA | SA_AT(0xFFFFE8, 20), SA_MOV(3, 1));
  LINES("  r1 =", SA_IF(2, SA_TEX(1, 2, 9, 0, 1) | SA_TEX_LL), SA_TEX(1, 2, 9, 0, 1));
  CHECK(strstr(g_text, k_directive) == NULL);
}

/* The longest program there can be still fits WGSL_MAX_BYTES, also with as many
 * loops and blocks as possible. */
static void test_longest(bool with_jumps, uint64_t word) {
  static uint8_t bytes[SHADER_MAX_BYTES];
  Assembled program;
  begin(&program, V);
  memcpy(bytes, program.bytes, SHADER_HEADER_BYTES);
  uint32_t at = SHADER_HEADER_BYTES;
  for (uint32_t i = 0; i < SHADER_MAX_OPERATIONS; i++) {
    Assembled one = {.size = 0};
    const uint32_t back = (uint32_t)(sa_place(i - 3) - sa_place(i) - 1) * 8;
    const uint32_t jumps = i / 4; /* first those that go round, then all to the end */
    if (with_jumps && i % 4 == 3 && jumps < SHADER_MAX_BLOCKS - 1) {
      sa_word(&one, SA_IF(SA_NOT(5), jumps < SHADER_MAX_LOOPS ? SA_BRA | SA_AT(back & 0xFFFFFFu, 20) : SA_EXIT));
    } else sa_word(&one, i + 1 == SHADER_MAX_OPERATIONS
                      ? SA_EXIT
                      : SA_IF(SA_NOT(5), word));
    if (i % 3 == 0) at += 8;
    memcpy(bytes + at, one.bytes, 8);
    at += 8;
  }
  CHECK_OK(shader_decompile(V, bytes, at, &g_program));
  CHECK(g_program.operation_count == SHADER_MAX_OPERATIONS);
  CHECK(!with_jumps || (g_program.block_count > SHADER_MAX_BLOCKS - 8 && g_program.loop_count == SHADER_MAX_LOOPS));
  const Wgsl_Interface shape = {.constant_bytes = {[17] = SHADER_CONSTANT_BUFFER_MAX_BYTES}};
  uint32_t length = 0;
  CHECK_OK(wgsl_write(&g_program, &shape, g_text, sizeof g_text, &length));
}

static void test_random(void) {
  Assembled program;
  uint64_t state = 0x9E3779B97F4A7C15ull;
  uint32_t accepted = 0, with_jumps = 0;
  for (uint32_t i = 0; i < RANDOM_PROGRAMS; i++) {
    const Shader_Stage stage = i % 2 ? F : V;
    begin(&program, stage);
    if (i % 5 == 0) { /* the header as well */
      for (uint32_t k = 8; k < SHADER_HEADER_BYTES; k++) program.bytes[k] = (uint8_t)sa_random(&state);
    }
    for (uint32_t k = 0; k < 1 + i % 8; k++) {
      const uint32_t what = (uint32_t)(sa_random(&state) % 8);
      static const uint64_t k_jumps[] = {SA_BRA, SA_SSY, SA_PBK, SA_PCNT};
      if (what < 2) {
        const uint64_t jump = k_jumps[what == 0 ? 0 : sa_random(&state) % 4];
        sa_op(&program, (jump == SA_BRA ? SA_IF(sa_random(&state) % 16, jump) : jump) |
                            sa_to(&program, (uint32_t)(sa_random(&state) % (3 + i % 8))));
        continue;
      }
      sa_op(&program, i % 3 == 0 ? sa_random(&state) : sa_random_instruction(&state));
    }
    sa_op(&program, SA_EXIT);
    const Error error = decompile(stage, &program);
    CHECK(error.code == RESULT_OK || error.code == RESULT_NOT_IMPLEMENTED ||
          error.code == RESULT_INVALID_ARGUMENT); /* a jump behind the end */
    if (!error_is_ok(error)) continue;
    with_jumps += g_program.block_count > 1;
    accepted++;
    Wgsl_Interface shape = {0};
    memcpy(shape.varyings, g_program.interpolation, sizeof shape.varyings);
    for (uint32_t k = 0; k < SHADER_CONSTANT_BUFFER_COUNT; k++) shape.constant_bytes[k] = 16 * (k % 3);
    uint32_t bytes = 0;
    CHECK_OK(wgsl_write(&g_program, &shape, g_text, sizeof g_text, &bytes));
  }
  printf("[" CHECK_NAME "] %u of %u random programs accepted, %u with jumps\n", accepted, RANDOM_PROGRAMS, with_jumps);
  CHECK(with_jumps > RANDOM_PROGRAMS / 50);
  CHECK(accepted > RANDOM_PROGRAMS / 20);
}

int main(void) {
  test_vectors();
  test_samples();
  test_scaled_multiply();
  test_refused();
  test_flow();
  test_flow_limits();
  test_usage();
  test_headers();
  const uint64_t compares = (SA_FSETP_C(1, 2, 200, 14, SA_C(17, 0xFFFC)) ^ SA_WITH(SA_NOT(6))) |
                            SA_AT(1, 45) | SA_AT(3, 43) | SA_AT(3, 6);
  test_longest(false, compares);
  test_longest(true, compares);
  test_longest(true, SA_FMNMX_C(200, 200, SA_C(17, 0xFFFC), SA_NOT(6)) | SA_AT(3, 45) | SA_AT(3, 48));
  test_longest(true, SA_XMAD_CR(200, 200, SA_C(17, 0xFFFC), 200) | SA_XMAD_A_HIGH | SA_XMAD_B_HIGH_C |
                         SA_XMAD_A_SIGNED | SA_XMAD_B_SIGNED | SA_XMAD_SHIFT_C | SA_XMAD_MERGE_C | SA_XMAD_C(2));
  test_random();
  test_text();
  test_sample_text();
  test_predicate_text();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
