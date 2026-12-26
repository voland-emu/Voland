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
#define OPERATION(o, d, ...) {.op = SHADER_OP_##o, .destination = (d), .count = 1, __VA_ARGS__}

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
    {"ldc b64", V, SA_LDC64(253, 5, 2, 8), {.op = SHADER_OP_LOAD_CONSTANT, .destination = 253, .count = 2, .buffer = 5, .offset = 8, .sources = {REG(2)}}},
    {"ald", V, SA_ALD(1, SA_GENERIC(31), 4), {.op = SHADER_OP_LOAD_ATTRIBUTE, .destination = 1, .count = 4, .offset = 0x270}},
    {"ald indices", V, SA_ALD(1, SA_INSTANCE_INDEX, 2), {.op = SHADER_OP_LOAD_ATTRIBUTE, .destination = 1, .count = 2, .offset = 0x2F8}},
    {"ast", V, SA_AST(SA_POSITION, 1, 4), {.op = SHADER_OP_STORE_ATTRIBUTE, .destination = 1, .count = 4, .offset = 0x70}},
    {"ast rz", V, SA_AST(SA_GENERIC(2) + 4, SA_RZ, 3), {.op = SHADER_OP_STORE_ATTRIBUTE, .destination = 255, .count = 3, .offset = 0xA4}},
    {"ipa pass", F, SA_IPA_PASS(1, SA_GENERIC(0) + 4), OPERATION(INTERPOLATE, 1, .offset = 0x84)},
    {"ipa mul sat", F, SA_IPA_MULTIPLY(1, SA_GENERIC(0), 9) | SA_AT(1, 51), OPERATION(INTERPOLATE, 1, .saturate = true, .offset = 0x80, .sources = {REG(9)})},
    {"ipa centroid", F, SA_IPA_PASS(1, SA_GENERIC(1)) | SA_AT(1, 52), OPERATION(INTERPOLATE, 1, .offset = 0x90)},
    {"ipa flat", F, SA_IPA_CONSTANT(1, SA_GENERIC(2) + 12), OPERATION(INTERPOLATE, 1, .offset = 0xAC)},
    {"ipa a31.w", F, SA_IPA_PASS(1, SA_GENERIC(31) + 12), OPERATION(INTERPOLATE, 1, .offset = 0x27C)},
    {"ipa w", F, SA_IPA_PASS(1, SA_POSITION + 12), OPERATION(INTERPOLATE, 1, .offset = 0x7C)},
};

/* Sampling at registers (2, 3), or as the case says. */
#define SAMPLE(d, high, mask, n, how, ...)                                               \
  {.op = SHADER_OP_SAMPLE, .destination = (d), .destination_high = (high), .count = (n), \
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
}

static Error decompile(Shader_Stage stage, const Assembled *program) {
  return shader_decompile(stage, program->bytes, program->size, &g_program);
}

static bool same_operand(const Shader_Operand *a, const Shader_Operand *b) {
  return a->kind == b->kind && a->buffer == b->buffer && a->absolute == b->absolute &&
         a->negate == b->negate && a->value == b->value;
}

static bool same_operation(const Shader_Operation *a, const Shader_Operation *b) {
  return a->op == b->op && a->destination == b->destination && a->saturate == b->saturate &&
         a->wrap == b->wrap && a->count == b->count && a->buffer == b->buffer &&
         a->shift == b->shift && a->components == b->components &&
         a->destination_high == b->destination_high && a->detail == b->detail && a->offset == b->offset &&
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
    CHECK(g_program.operations[1].op == SHADER_OP_EXIT);
    CHECK(g_program.bytes == program.size);

    /* The same word that never runs does nothing; under a real predicate it
     * is refused. */
    begin(&program, vector->stage);
    sa_op(&program, vector->word | SA_NEVER);
    sa_op(&program, SA_EXIT);
    CHECK_OK(decompile(vector->stage, &program));
    CHECK(g_program.operation_count == 1);
    begin(&program, vector->stage);
    sa_op(&program, vector->word & ~SA_AT(1, 16));
    sa_op(&program, SA_EXIT);
    CHECK_CODE(decompile(vector->stage, &program), RESULT_NOT_IMPLEMENTED);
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
    sa_op(&program, SAMPLES[i].word & ~SA_AT(1, 16));
    sa_op(&program, SA_EXIT);
    CHECK_CODE(decompile(F, &program), RESULT_NOT_IMPLEMENTED);
  }
  for (uint32_t mask = 0; mask < 16; mask++) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < 4; i++) count += mask >> i & 1u;
    const Shader_Operation expected = {
        .op = SHADER_OP_SAMPLE, .destination = 20, .destination_high = count > 2 ? 22 : 255,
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
    {"fmul d2", V, SA_FMUL(1, 2, 3) | SA_AT(1, 41)},
    {"fmul d4", V, SA_FMUL(1, 2, 3) | SA_AT(2, 41)},
    {"fmul m8", V, SA_FMUL(1, 2, 3) | SA_AT(4, 41)},
    {"fmul32i fmz", V, SA_FMUL32I(1, 2, 3) | SA_AT(2, 53)},
    {"ffma fmz", V, SA_FFMA(1, 2, 3, 4) | SA_AT(2, 53)},
    {"ffma rounds down", V, SA_FFMA(1, 2, 3, 4) | SA_AT(1, 51)},
    {"ffma rounds up", V, SA_FFMA(1, 2, 3, 4) | SA_AT(2, 51)},
    {"ffma cc", V, SA_FFMA(1, 2, 3, 4) | SA_AT(1, 47)},
    {"cos", V, SA_RCP(1, 2) ^ SA_AT(4, 20)},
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
    {"kil", F, SA_OP(0xE330, 15)},
    {"bra", V, SA_OP(0xE240, 15)},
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

/* The longest program there can be still fits WGSL_MAX_BYTES. */
static void test_longest(void) {
  static uint8_t bytes[SHADER_MAX_BYTES];
  Assembled program;
  begin(&program, V);
  memcpy(bytes, program.bytes, SHADER_HEADER_BYTES);
  uint32_t at = SHADER_HEADER_BYTES;
  for (uint32_t i = 0; i < SHADER_MAX_OPERATIONS; i++) {
    Assembled one = {.size = 0};
    sa_word(&one, i + 1 == SHADER_MAX_OPERATIONS
                      ? SA_EXIT
                      : SA_FADD_C(100 + i % 100, 200, SA_C(17, 0xFFFC)) | SA_AT(0x3B, 45));
    if (i % 3 == 0) at += 8;
    memcpy(bytes + at, one.bytes, 8);
    at += 8;
  }
  CHECK_OK(shader_decompile(V, bytes, at, &g_program));
  CHECK(g_program.operation_count == SHADER_MAX_OPERATIONS);
  const Wgsl_Interface shape = {.constant_bytes = {[17] = SHADER_CONSTANT_BUFFER_MAX_BYTES}};
  uint32_t length = 0;
  CHECK_OK(wgsl_write(&g_program, &shape, g_text, sizeof g_text, &length));
}

static void test_random(void) {
  Assembled program;
  uint64_t state = 0x9E3779B97F4A7C15ull;
  uint32_t accepted = 0;
  for (uint32_t i = 0; i < RANDOM_PROGRAMS; i++) {
    const Shader_Stage stage = i % 2 ? F : V;
    begin(&program, stage);
    if (i % 5 == 0) { /* the header as well */
      for (uint32_t k = 8; k < SHADER_HEADER_BYTES; k++) program.bytes[k] = (uint8_t)sa_random(&state);
    }
    for (uint32_t k = 0; k < 1 + i % 8; k++) {
      sa_op(&program, i % 3 == 0 ? sa_random(&state) : sa_random_instruction(&state));
    }
    sa_op(&program, SA_EXIT);
    const Error error = decompile(stage, &program);
    CHECK(error.code == RESULT_OK || error.code == RESULT_NOT_IMPLEMENTED);
    if (!error_is_ok(error)) continue;
    accepted++;
    Wgsl_Interface shape = {0};
    memcpy(shape.varyings, g_program.interpolation, sizeof shape.varyings);
    for (uint32_t k = 0; k < SHADER_CONSTANT_BUFFER_COUNT; k++) shape.constant_bytes[k] = 16 * (k % 3);
    uint32_t bytes = 0;
    CHECK_OK(wgsl_write(&g_program, &shape, g_text, sizeof g_text, &bytes));
  }
  printf("[" CHECK_NAME "] %u of %u random programs accepted\n", accepted, RANDOM_PROGRAMS);
  CHECK(accepted > RANDOM_PROGRAMS / 20);
}

int main(void) {
  test_vectors();
  test_samples();
  test_refused();
  test_usage();
  test_headers();
  test_longest();
  test_random();
  test_text();
  test_sample_text();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
