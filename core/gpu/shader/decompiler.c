#include "gpu/shader/decompiler.h"

#include <string.h>

/* The program header, by bit (cla097sph.h). */
#define HEADER_TYPE_BIT 0u
#define HEADER_TYPE_BITS 5u
#define HEADER_TYPE_VERTEX 1u
#define HEADER_TYPE_PIXEL 2u
#define HEADER_VERSION_BIT 5u
#define HEADER_VERSION_BITS 5u
#define HEADER_VERSION 3u
#define HEADER_STAGE_BIT 10u
#define HEADER_STAGE_BITS 4u
#define HEADER_STAGE_VERTEX 1u
#define HEADER_STAGE_PIXEL 5u
#define HEADER_PIXEL_DISCARDS_BIT 15u /* it has a KIL */
#define HEADER_PIXEL_INPUTS_BIT 192u /* 2 bits per component */
#define HEADER_PIXEL_INPUT_BITS 2u
#define HEADER_PIXEL_COLORS_BIT 576u /* 4 per target */
#define HEADER_PIXEL_COLORS_BITS 4u
#define HEADER_PIXEL_MASK_AND_DEPTH_BIT 608u
#define HEADER_PIXEL_MASK_AND_DEPTH_BITS 2u
#define ALL_COMPONENTS 0xFu
#define COMPONENTS 4u

#define WORD_BYTES 8u
/* One word of scheduling hints in front of three instructions. */
#define GROUP_WORDS 4u

/* Fields that many instructions share. */
#define DESTINATION_BIT 0u
#define SOURCE_A_BIT 8u
#define SOURCE_B_BIT 20u
#define SOURCE_C_BIT 39u
#define REGISTER_BITS 8u
#define PREDICATE_BIT 16u /* and whether it is negated */
#define PREDICATE_BITS 4u
#define PREDICATE_NOT 0x8u
#define PREDICATE_ALWAYS 0x7u
#define PREDICATE_NEVER 0xFu
#define CONSTANT_OFFSET_BIT 20u /* in words */
#define CONSTANT_OFFSET_BITS 14u
#define CONSTANT_BUFFER_BIT 34u
#define CONSTANT_BUFFER_BITS 5u
#define IMMEDIATE_BIT 20u
#define IMMEDIATE_BITS 19u
#define IMMEDIATE_SIGN_BIT 56u
#define IMMEDIATE_FLOAT_SHIFT 12u
#define LONG_IMMEDIATE_BITS 32u
#define PREDICATE_SOURCE_BIT 39u
#define CONDITION_ALWAYS 0xFu
#define TEXTURE_BIT 36u /* where its handle is, in words */
#define TEXTURE_BITS 13u

#define FLOAT_SIGN 0x80000000u
#define FLOAT_ONE 0x3F800000u
#define BIT(n) (1ull << (n))

#define ATTRIBUTE_GENERIC_END (SHADER_ATTRIBUTE_GENERIC + SHADER_GENERIC_COUNT * 16u)

/* How an instruction names its last source. */
typedef enum Form {
  FORM_REGISTER,
  FORM_CONSTANT,
  FORM_SHORT,        /* 20 bits, signed */
  FORM_SHORT_FLOAT,  /* the top 20 bits of a float */
  FORM_LONG,         /* 32 bits */
  FORM_CONSTANT_ADD, /* of three sources, the constant is the last */
} Form;

typedef struct Decoder {
  Shader_Program *program;
  uint64_t word;
  Form form;
  bool may_discard; /* the header says so */
  bool is_full;     /* an operation was one too many; it is in `spare` */
  Shader_Operation spare;
} Decoder;

static uint32_t field(uint64_t word, uint32_t bit, uint32_t bits) {
  return (uint32_t)(word >> bit & ((1ull << bits) - 1));
}

static bool has(const Decoder *decoder, uint32_t bit) { return (decoder->word >> bit & 1u) != 0; }

static uint64_t load_word(const uint8_t *bytes) {
  uint64_t word = 0;
  for (uint32_t i = 0; i < WORD_BYTES; i++) word |= (uint64_t)bytes[i] << (8 * i);
  return word;
}

static uint32_t header_field(const uint8_t *header, uint32_t bit, uint32_t bits) {
  uint32_t value = 0;
  for (uint32_t i = 0; i < bits; i++) {
    value |= (uint32_t)(header[(bit + i) / 8] >> ((bit + i) % 8) & 1u) << i;
  }
  return value;
}

/* The next operation, already counted. Its room was checked before the
 * instruction was looked at; no instruction makes two. */
static Shader_Operation *append(Decoder *decoder, Shader_Op op) {
  Shader_Operation *operation = &decoder->spare;
  if (decoder->program->operation_count < SHADER_MAX_OPERATIONS) {
    operation = &decoder->program->operations[decoder->program->operation_count++];
  } else {
    decoder->is_full = true;
  }
  memset(operation, 0, sizeof(*operation));
  operation->op = (uint8_t)op;
  operation->destination = (uint8_t)field(decoder->word, DESTINATION_BIT, REGISTER_BITS);
  operation->count = 1;
  const Shader_Predicate always = {.number = SHADER_PREDICATE_TRUE};
  operation->only_if = always;
  for (uint32_t i = 0; i < 3; i++) operation->predicates[i] = always;
  operation->predicate_destination = SHADER_PREDICATE_TRUE;
  operation->predicate_destination_not = SHADER_PREDICATE_TRUE;
  return operation;
}

/* An operation whose results are not in registers. */
static Shader_Operation *append_without_register(Decoder *decoder, Shader_Op op) {
  Shader_Operation *operation = append(decoder, op);
  operation->destination = SHADER_REGISTER_ZERO;
  return operation;
}

/* A predicate to read, with its negation three bits above its number. */
static Shader_Predicate predicate_at(const Decoder *decoder, uint32_t bit) {
  const uint32_t bits = field(decoder->word, bit, PREDICATE_BITS);
  return (Shader_Predicate){.number = (uint8_t)(bits & PREDICATE_ALWAYS),
                            .negate = (bits & PREDICATE_NOT) != 0};
}

static Shader_Operand register_operand(const Decoder *decoder, uint32_t bit) {
  return (Shader_Operand){.kind = SHADER_OPERAND_REGISTER,
                          .value = field(decoder->word, bit, REGISTER_BITS)};
}

/* Notes that `bytes` from the start of a constant buffer are read. */
static bool use_constants(Shader_Program *program, uint32_t buffer, uint32_t bytes) {
  if (buffer >= SHADER_CONSTANT_BUFFER_COUNT) return false;
  program->constant_buffers |= 1u << buffer;
  if (bytes > SHADER_CONSTANT_BUFFER_MAX_BYTES) bytes = SHADER_CONSTANT_BUFFER_MAX_BYTES;
  if (bytes > program->constant_bytes[buffer]) program->constant_bytes[buffer] = bytes;
  return true;
}

/* The source that can be a register, a constant or an immediate. */
static bool flexible_operand(Decoder *decoder, Shader_Operand *out) {
  const uint64_t word = decoder->word;
  switch (decoder->form) {
    case FORM_REGISTER:
      *out = register_operand(decoder, SOURCE_B_BIT);
      return true;
    case FORM_CONSTANT:
    case FORM_CONSTANT_ADD: {
      const uint32_t buffer = field(word, CONSTANT_BUFFER_BIT, CONSTANT_BUFFER_BITS);
      const uint32_t offset =
          field(word, CONSTANT_OFFSET_BIT, CONSTANT_OFFSET_BITS) * (uint32_t)sizeof(uint32_t);
      *out = (Shader_Operand){
          .kind = SHADER_OPERAND_CONSTANT, .buffer = (uint8_t)buffer, .value = offset};
      return use_constants(decoder->program, buffer, offset + (uint32_t)sizeof(uint32_t));
    }
    case FORM_SHORT:
    case FORM_SHORT_FLOAT: {
      uint32_t value = field(word, IMMEDIATE_BIT, IMMEDIATE_BITS);
      const bool sign = has(decoder, IMMEDIATE_SIGN_BIT);
      if (decoder->form == FORM_SHORT) {
        if (sign) value |= UINT32_MAX << IMMEDIATE_BITS;
      } else {
        value = value << IMMEDIATE_FLOAT_SHIFT | (sign ? FLOAT_SIGN : 0);
      }
      *out = (Shader_Operand){.kind = SHADER_OPERAND_IMMEDIATE, .value = value};
      return true;
    }
    case FORM_LONG:
      *out = (Shader_Operand){.kind = SHADER_OPERAND_IMMEDIATE,
                              .value = field(word, IMMEDIATE_BIT, LONG_IMMEDIATE_BITS)};
      return true;
  }
  return false;
}

static void modify_float(Shader_Operand *operand, bool absolute, bool negate) {
  if (operand->kind == SHADER_OPERAND_IMMEDIATE) {
    if (absolute) operand->value &= ~FLOAT_SIGN;
    if (negate) operand->value ^= FLOAT_SIGN;
    return;
  }
  operand->absolute = absolute;
  operand->negate = negate;
}

static void modify_integer(Shader_Operand *operand, bool negate) {
  if (operand->kind == SHADER_OPERAND_IMMEDIATE) {
    if (negate) operand->value = 0u - operand->value;
    return;
  }
  operand->negate = negate;
}

static void invert_bits(Shader_Operand *operand, bool invert) {
  if (operand->kind == SHADER_OPERAND_IMMEDIATE) {
    if (invert) operand->value = ~operand->value;
    return;
  }
  operand->invert = invert;
}

/* The instructions. Each returns false for what is not supported; bits that
 * rule an instruction out by themselves are in the table below. */

static bool decode_move(Decoder *decoder) {
  const uint32_t lanes_bit = decoder->form == FORM_LONG ? 12u : 39u;
  Shader_Operand source;
  if (field(decoder->word, lanes_bit, 4) != ALL_COMPONENTS) return false; /* bytes written */
  if (!flexible_operand(decoder, &source)) return false;
  append(decoder, SHADER_OP_MOVE)->sources[0] = source;
  return true;
}

static bool decode_float_add(Decoder *decoder) {
  const bool is_long = decoder->form == FORM_LONG;
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT), b;
  if (!flexible_operand(decoder, &b)) return false;
  modify_float(&a, has(decoder, is_long ? 54 : 46), has(decoder, is_long ? 56 : 48));
  modify_float(&b, has(decoder, is_long ? 57 : 49), has(decoder, is_long ? 53 : 45));
  Shader_Operation *operation = append(decoder, SHADER_OP_FLOAT_ADD);
  operation->saturate = !is_long && has(decoder, 50);
  operation->sources[0] = a;
  operation->sources[1] = b;
  return true;
}

/* FMUL can scale its product. That is an operation of its own here, which
 * differs from the hardware only where the product alone is out of range. */
static bool decode_float_multiply(Decoder *decoder) {
  enum { SCALE_BIT = 41, SCALE_BITS = 3 };
  static const uint32_t k_scales[1u << SCALE_BITS] = {
      [1] = 0x3F000000, /* 1/2 */
      [2] = 0x3E800000, /* 1/4 */
      [3] = 0x3E000000, /* 1/8 */
      [4] = 0x41000000, /* 8 */
      [5] = 0x40800000, /* 4 */
      [6] = 0x40000000, /* 2 */
  };
  const bool is_long = decoder->form == FORM_LONG;
  const uint32_t scale = is_long ? 0 : field(decoder->word, SCALE_BIT, SCALE_BITS);
  if (scale != 0 && k_scales[scale] == 0) return false;
  Shader_Operand b;
  if (!flexible_operand(decoder, &b)) return false;
  modify_float(&b, false, !is_long && has(decoder, 48));
  Shader_Operation *operation = append(decoder, SHADER_OP_FLOAT_MULTIPLY);
  operation->sources[0] = register_operand(decoder, SOURCE_A_BIT);
  operation->sources[1] = b;
  if (scale != 0) {
    operation = append(decoder, SHADER_OP_FLOAT_MULTIPLY);
    operation->sources[0] = register_operand(decoder, DESTINATION_BIT);
    operation->sources[1] =
        (Shader_Operand){.kind = SHADER_OPERAND_IMMEDIATE, .value = k_scales[scale]};
  }
  operation->saturate = has(decoder, is_long ? 55 : 50);
  return true;
}

static bool decode_float_fused(Decoder *decoder) {
  const bool is_long = decoder->form == FORM_LONG;
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT), b, c;
  if (!flexible_operand(decoder, &b)) return false;
  /* The long form adds what is in the destination. */
  c = register_operand(decoder, is_long ? DESTINATION_BIT : SOURCE_C_BIT);
  if (decoder->form == FORM_CONSTANT_ADD) {
    const Shader_Operand constant = b;
    b = c;
    c = constant;
  }
  if (is_long) {
    modify_float(&a, false, has(decoder, 56));
    modify_float(&c, false, has(decoder, 57));
  } else {
    modify_float(&b, false, has(decoder, 48));
    modify_float(&c, false, has(decoder, 49));
  }
  Shader_Operation *operation = append(decoder, SHADER_OP_FLOAT_FUSED);
  operation->saturate = has(decoder, is_long ? 55 : 50);
  operation->sources[0] = a;
  operation->sources[1] = b;
  operation->sources[2] = c;
  return true;
}

static bool decode_float_function(Decoder *decoder) {
  enum { NOT_TAKEN = SHADER_OP_MOVE }; /* 6 and 7 are halves of 64-bit ones */
  static const uint8_t k_functions[16] = {
      SHADER_OP_FLOAT_COSINE,     SHADER_OP_FLOAT_SINE,         SHADER_OP_FLOAT_EXPONENT,
      SHADER_OP_FLOAT_LOGARITHM,  SHADER_OP_FLOAT_RECIPROCAL,   SHADER_OP_FLOAT_INVERSE_ROOT,
      NOT_TAKEN,                  NOT_TAKEN,                    SHADER_OP_FLOAT_SQUARE_ROOT};
  const uint8_t op = k_functions[field(decoder->word, 20, 4)];
  if (op == NOT_TAKEN) return false;
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT);
  modify_float(&a, has(decoder, 46), has(decoder, 48));
  Shader_Operation *operation = append(decoder, (Shader_Op)op);
  operation->saturate = has(decoder, 50);
  operation->sources[0] = a;
  return true;
}

/* RRO: see the header. Bit 39 says for which function. */
static bool decode_range_reduction(Decoder *decoder) {
  Shader_Operand a;
  if (!flexible_operand(decoder, &a)) return false;
  modify_float(&a, has(decoder, 49), has(decoder, 45));
  append(decoder, SHADER_OP_MOVE)->sources[0] = a;
  return true;
}

static uint8_t half_of(bool is_high, bool is_signed) {
  if (is_signed) return is_high ? SHADER_HALF_HIGH_SIGNED : SHADER_HALF_LOW_SIGNED;
  return is_high ? SHADER_HALF_HIGH : SHADER_HALF_LOW;
}

/* XMAD. The forms with a constant have most fields elsewhere, and fewer. */
static bool decode_half_multiply_add(Decoder *decoder) {
  enum { C_WHOLE = 0, C_LOW, C_HIGH, C_SIGNED_CORRECTION, C_ADD_B, HALF_IMMEDIATE_BITS = 16 };
  const bool is_constant = decoder->form == FORM_CONSTANT || decoder->form == FORM_CONSTANT_ADD;
  const uint32_t mode = field(decoder->word, 50, is_constant ? 2 : 3);
  if (mode > C_ADD_B || mode == C_SIGNED_CORRECTION) return false;
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT);
  Shader_Operand b, c = register_operand(decoder, SOURCE_C_BIT);
  bool b_high = false, shifts = false, inserts = false;
  if (decoder->form == FORM_SHORT) {
    b = (Shader_Operand){.kind = SHADER_OPERAND_IMMEDIATE,
                         .value = field(decoder->word, IMMEDIATE_BIT, HALF_IMMEDIATE_BITS)};
  } else {
    if (!flexible_operand(decoder, &b)) return false;
    b_high = has(decoder, is_constant ? 52 : 35);
  }
  if (decoder->form == FORM_CONSTANT_ADD) {
    const Shader_Operand constant = b;
    b = c;
    c = constant;
  } else {
    shifts = has(decoder, is_constant ? 55 : 36);
    inserts = has(decoder, is_constant ? 56 : 37);
  }
  a.half = half_of(has(decoder, 53), has(decoder, 48));
  b.half = half_of(b_high, has(decoder, 49));
  if (mode == C_LOW || mode == C_HIGH) c.half = half_of(mode == C_HIGH, false);
  Shader_Operation *operation = append(decoder, SHADER_OP_INTEGER_HALF_MULTIPLY_ADD);
  operation->shift = shifts ? 16 : 0;
  /* The insertion replaces the half that the addition changes. */
  operation->merge = inserts          ? SHADER_MERGE_INSERT
                     : mode == C_ADD_B ? SHADER_MERGE_ADD
                                       : SHADER_MERGE_NONE;
  operation->sources[0] = a;
  operation->sources[1] = b;
  operation->sources[2] = c;
  return true;
}

/* An integer sum, with the first operand shifted or not. */
static bool integer_sum(Decoder *decoder, bool negate_a, bool negate_b, uint32_t shift) {
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT), b;
  if (negate_a && negate_b) return false; /* means a + b + 1 */
  if (!flexible_operand(decoder, &b)) return false;
  modify_integer(&a, negate_a);
  modify_integer(&b, negate_b);
  Shader_Operation *operation =
      append(decoder, shift != 0 ? SHADER_OP_INTEGER_SHIFT_ADD : SHADER_OP_INTEGER_ADD);
  operation->shift = (uint8_t)shift;
  operation->sources[0] = a;
  operation->sources[1] = b;
  return true;
}

static bool decode_integer_add(Decoder *decoder) {
  if (decoder->form == FORM_LONG) return integer_sum(decoder, has(decoder, 56), false, 0);
  return integer_sum(decoder, has(decoder, 49), has(decoder, 48), 0);
}

static bool decode_integer_shift_add(Decoder *decoder) {
  if (decoder->form == FORM_LONG) {
    return integer_sum(decoder, false, false, field(decoder->word, 53, 5));
  }
  return integer_sum(decoder, has(decoder, 49), has(decoder, 48), field(decoder->word, 39, 5));
}

static bool shift_by(Decoder *decoder, Shader_Op op) {
  Shader_Operand amount;
  if (!flexible_operand(decoder, &amount)) return false;
  Shader_Operation *operation = append(decoder, op);
  operation->wrap = has(decoder, 39);
  operation->sources[0] = register_operand(decoder, SOURCE_A_BIT);
  operation->sources[1] = amount;
  return true;
}

static bool decode_shift_left(Decoder *decoder) { return shift_by(decoder, SHADER_OP_SHIFT_LEFT); }

static bool decode_shift_right(Decoder *decoder) {
  return shift_by(decoder,
                  has(decoder, 48) ? SHADER_OP_SHIFT_RIGHT_SIGNED : SHADER_OP_SHIFT_RIGHT);
}

static bool decode_float_min_max(Decoder *decoder) {
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT), b;
  if (!flexible_operand(decoder, &b)) return false;
  modify_float(&a, has(decoder, 46), has(decoder, 48));
  modify_float(&b, has(decoder, 49), has(decoder, 45));
  Shader_Operation *operation = append(decoder, SHADER_OP_FLOAT_MIN_MAX);
  operation->predicates[2] = predicate_at(decoder, PREDICATE_SOURCE_BIT);
  operation->sources[0] = a;
  operation->sources[1] = b;
  return true;
}

static bool decode_integer_min_max(Decoder *decoder) {
  Shader_Operand b;
  if (!flexible_operand(decoder, &b)) return false;
  Shader_Operation *operation =
      append(decoder, has(decoder, 48) ? SHADER_OP_INTEGER_MIN_MAX_SIGNED : SHADER_OP_INTEGER_MIN_MAX);
  operation->predicates[2] = predicate_at(decoder, PREDICATE_SOURCE_BIT);
  operation->sources[0] = register_operand(decoder, SOURCE_A_BIT);
  operation->sources[1] = b;
  return true;
}

static bool decode_bit_logic(Decoder *decoder) {
  enum { PASS_B = SHADER_LOGIC_COUNT };
  /* What the result's predicate says: nothing, anything, zero, not zero. */
  static const uint8_t k_tests[4] = {
      0, SHADER_COMPARE_LESS | SHADER_COMPARE_EQUAL | SHADER_COMPARE_GREATER, SHADER_COMPARE_EQUAL,
      SHADER_COMPARE_GREATER};
  const bool is_long = decoder->form == FORM_LONG;
  const uint32_t logic = field(decoder->word, is_long ? 53 : 41, 2);
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT), b;
  if (!flexible_operand(decoder, &b)) return false;
  invert_bits(&a, has(decoder, is_long ? 55 : 39));
  invert_bits(&b, has(decoder, is_long ? 56 : 40));
  if (logic == PASS_B) { /* zero or b */
    a = (Shader_Operand){.kind = SHADER_OPERAND_REGISTER, .value = SHADER_REGISTER_ZERO};
  }
  Shader_Operation *operation = append(decoder, SHADER_OP_BIT_LOGIC);
  operation->logic = (uint8_t)(logic == PASS_B ? SHADER_LOGIC_OR : logic);
  if (!is_long) {
    operation->predicate_destination = (uint8_t)field(decoder->word, 48, 3);
    operation->compare = k_tests[field(decoder->word, 44, 2)];
  }
  operation->sources[0] = a;
  operation->sources[1] = b;
  return true;
}

/* Conversions: log2 of the result's and the source's bytes, 32 bits both. */
static bool converts_words(const Decoder *decoder) {
  enum { SIZE_32 = 2 };
  return field(decoder->word, 8, 2) == SIZE_32 && field(decoder->word, 10, 2) == SIZE_32;
}

static bool decode_float_to_integer(Decoder *decoder) {
  Shader_Operand a;
  if (!converts_words(decoder) || !flexible_operand(decoder, &a)) return false;
  modify_float(&a, has(decoder, 49), has(decoder, 45));
  Shader_Operation *operation = append(
      decoder, has(decoder, 12) ? SHADER_OP_FLOAT_TO_INTEGER_SIGNED : SHADER_OP_FLOAT_TO_INTEGER);
  operation->rounding = (uint8_t)field(decoder->word, 39, 2);
  operation->sources[0] = a;
  return true;
}

static bool decode_integer_to_float(Decoder *decoder) {
  Shader_Operand a;
  if (!converts_words(decoder) || !flexible_operand(decoder, &a)) return false;
  modify_integer(&a, has(decoder, 45));
  append(decoder, has(decoder, 13) ? SHADER_OP_INTEGER_TO_FLOAT_SIGNED : SHADER_OP_INTEGER_TO_FLOAT)
      ->sources[0] = a;
  return true;
}

/* A float to a float: rounded to a whole number, or only its modifiers. */
static bool decode_float_to_float(Decoder *decoder) {
  const uint32_t rounding = field(decoder->word, 39, 2);
  const bool is_whole = has(decoder, 42);
  Shader_Operand a;
  if (!converts_words(decoder) || !flexible_operand(decoder, &a)) return false;
  if (!is_whole && rounding != SHADER_ROUNDING_NEAREST && rounding != SHADER_ROUNDING_TO_ZERO) {
    return false;
  }
  modify_float(&a, has(decoder, 49), has(decoder, 45));
  Shader_Operation *operation =
      append(decoder, is_whole ? SHADER_OP_FLOAT_ROUND : SHADER_OP_MOVE);
  if (is_whole) operation->rounding = (uint8_t)rounding;
  operation->saturate = has(decoder, 50);
  operation->sources[0] = a;
  return true;
}

/* Whether registers from `first` on exist. Register 255 stands for itself
 * alone: nothing is written, or zeros are read. */
static bool registers_exist(uint32_t first, uint32_t count) {
  return first == SHADER_REGISTER_ZERO || first + count <= SHADER_REGISTER_ZERO;
}

static bool decode_load_constant(Decoder *decoder) {
  enum { SIZE_32 = 4, SIZE_64 = 5 };
  const uint32_t size = field(decoder->word, 48, 3);
  const uint32_t buffer = field(decoder->word, 36, 5);
  const Shader_Operand base = register_operand(decoder, SOURCE_A_BIT);
  uint32_t offset = field(decoder->word, 20, 16);
  if (size != SIZE_32 && size != SIZE_64) return false;
  const uint32_t count = size == SIZE_64 ? 2 : 1;
  if (!registers_exist(field(decoder->word, DESTINATION_BIT, REGISTER_BITS), count)) return false;
  const bool fixed = base.value == SHADER_REGISTER_ZERO;
  const uint32_t end = offset + count * (uint32_t)sizeof(uint32_t);
  if (!use_constants(decoder->program, buffer, fixed ? end : SHADER_CONSTANT_BUFFER_MAX_BYTES)) {
    return false;
  }
  /* Next to a register the offset is signed. */
  if (!fixed && offset > INT16_MAX) offset |= UINT32_MAX << 16;
  Shader_Operation *operation = append(decoder, SHADER_OP_LOAD_CONSTANT);
  operation->buffer = (uint8_t)buffer;
  operation->offset = offset;
  operation->count = (uint8_t)count;
  operation->sources[0] = base;
  return true;
}

/* An attribute access of `count` words that no register takes part in. */
static bool attribute_range(const Decoder *decoder, uint32_t *offset, uint32_t *count) {
  *offset = field(decoder->word, 20, 10);
  *count = field(decoder->word, 47, 2) + 1;
  return field(decoder->word, SOURCE_A_BIT, REGISTER_BITS) == SHADER_REGISTER_ZERO &&
         field(decoder->word, SOURCE_C_BIT, REGISTER_BITS) == SHADER_REGISTER_ZERO &&
         *offset % sizeof(uint32_t) == 0 &&
         registers_exist(field(decoder->word, DESTINATION_BIT, REGISTER_BITS), *count);
}

static bool is_generic(uint32_t address) {
  return address >= SHADER_ATTRIBUTE_GENERIC && address < ATTRIBUTE_GENERIC_END;
}

static void mark_component(uint8_t *masks, uint32_t address) {
  const uint32_t component = (address - SHADER_ATTRIBUTE_GENERIC) / (uint32_t)sizeof(uint32_t);
  masks[component / COMPONENTS] |= (uint8_t)(1u << component % COMPONENTS);
}

static bool decode_load_attribute(Decoder *decoder) {
  Shader_Program *program = decoder->program;
  uint32_t offset, count;
  if (program->stage != SHADER_STAGE_VERTEX || !attribute_range(decoder, &offset, &count)) {
    return false;
  }
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t address = offset + i * (uint32_t)sizeof(uint32_t);
    if (is_generic(address)) {
      mark_component(program->generic_inputs, address);
    } else if (address == SHADER_ATTRIBUTE_VERTEX_INDEX) {
      program->reads_vertex_index = true;
    } else if (address == SHADER_ATTRIBUTE_INSTANCE_INDEX) {
      program->reads_instance_index = true;
    } else {
      return false;
    }
  }
  Shader_Operation *operation = append(decoder, SHADER_OP_LOAD_ATTRIBUTE);
  operation->offset = offset;
  operation->count = (uint8_t)count;
  return true;
}

static bool decode_store_attribute(Decoder *decoder) {
  Shader_Program *program = decoder->program;
  uint32_t offset, count;
  if (program->stage != SHADER_STAGE_VERTEX || !attribute_range(decoder, &offset, &count)) {
    return false;
  }
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t address = offset + i * (uint32_t)sizeof(uint32_t);
    if (is_generic(address)) {
      mark_component(program->generic_outputs, address);
    } else if (address < SHADER_ATTRIBUTE_POSITION || address >= SHADER_ATTRIBUTE_GENERIC) {
      return false;
    }
  }
  Shader_Operation *operation = append(decoder, SHADER_OP_STORE_ATTRIBUTE);
  operation->offset = offset;
  operation->count = (uint8_t)count;
  return true;
}

static bool decode_interpolate(Decoder *decoder) {
  enum { MODE_PASS = 0, MODE_MULTIPLY = 1, MODE_CONSTANT = 2 };
  enum { SAMPLE_OFFSET = 2 };
  Shader_Program *program = decoder->program;
  const uint32_t address = field(decoder->word, 28, 10);
  const uint32_t mode = field(decoder->word, 54, 2);
  if (program->stage != SHADER_STAGE_FRAGMENT || address % sizeof(uint32_t) != 0) return false;
  if (mode > MODE_CONSTANT || field(decoder->word, 52, 2) >= SAMPLE_OFFSET) return false;
  if (field(decoder->word, 47, 4) != PREDICATE_ALWAYS) return false;
  if (is_generic(address)) {
    const uint32_t component = (address - SHADER_ATTRIBUTE_GENERIC) / (uint32_t)sizeof(uint32_t);
    const uint32_t vector = component / COMPONENTS;
    /* `interpolation` has the header's numbers for the whole vector, or
     * NONE if its components differ. */
    const uint8_t interpolation = program->interpolation[vector];
    if (interpolation == SHADER_INTERPOLATION_NONE) return false;
    if ((interpolation == SHADER_INTERPOLATION_FLAT) != (mode == MODE_CONSTANT)) return false;
    program->generic_inputs[vector] |= (uint8_t)(1u << component % COMPONENTS);
  } else if (address >= SHADER_ATTRIBUTE_POSITION && address < SHADER_ATTRIBUTE_GENERIC &&
             mode != MODE_CONSTANT) {
    program->reads_position = true;
  } else {
    return false;
  }
  Shader_Operation *operation = append(decoder, SHADER_OP_INTERPOLATE);
  operation->offset = address;
  operation->saturate = has(decoder, 51);
  if (mode == MODE_MULTIPLY) operation->sources[0] = register_operand(decoder, SOURCE_B_BIT);
  return true;
}

/* The texture whose handle is at a word of the handles' buffer, by its number
 * in `textures`. False if there are too many. */
static bool texture_number(Shader_Program *program, uint32_t word, uint8_t *out) {
  const uint32_t offset = word * (uint32_t)sizeof(uint32_t);
  uint32_t i = 0;
  while (i < program->texture_count && program->textures[i] != offset) i++;
  if (i == SHADER_TEXTURE_COUNT) return false;
  if (i == program->texture_count) program->textures[program->texture_count++] = offset;
  *out = (uint8_t)i;
  return true;
}

/* What a sampling instruction says, however it is encoded. */
typedef struct Sample {
  uint32_t components; /* bit per component */
  uint32_t destination, destination_high;
  Shader_Operand u, v, amount; /* `amount`: the bias or the level */
  Shader_Detail detail;
} Sample;

static uint32_t count_bits(uint32_t value) {
  uint32_t count = 0;
  for (; value != 0; value &= value - 1) count++;
  return count;
}

static bool append_sample(Decoder *decoder, const Sample *sample) {
  const uint32_t count = count_bits(sample->components);
  const uint32_t low = count < 2 ? count : 2;
  /* A register and the one after it: 255 is alone only as a whole pair. */
  if (!registers_exist(sample->destination, low) ||
      (count > low && !registers_exist(sample->destination_high, count - low))) {
    return false;
  }
  const bool dropped = (low == 0 || sample->destination == SHADER_REGISTER_ZERO) &&
                       (count == low || sample->destination_high == SHADER_REGISTER_ZERO);
  if (dropped) return true;
  uint8_t number;
  if (!texture_number(decoder->program,
                      field(decoder->word, TEXTURE_BIT, TEXTURE_BITS), &number)) {
    return false;
  }
  Shader_Operation *operation = append(decoder, SHADER_OP_SAMPLE);
  operation->count = (uint8_t)count;
  operation->components = (uint8_t)sample->components;
  operation->destination = (uint8_t)sample->destination;
  operation->destination_high =
      count > low ? (uint8_t)sample->destination_high : (uint8_t)SHADER_REGISTER_ZERO;
  operation->buffer = number;
  operation->detail = (uint8_t)sample->detail;
  operation->sources[0] = sample->u;
  operation->sources[1] = sample->v;
  if (sample->detail == SHADER_DETAIL_BIAS || sample->detail == SHADER_DETAIL_LEVEL) {
    operation->sources[2] = sample->amount;
  }
  return true;
}

/* The coordinates' second register, behind the first. False: there is none. */
static bool next_register(const Shader_Operand *first, Shader_Operand *out) {
  *out = *first;
  if (first->value != SHADER_REGISTER_ZERO) out->value++;
  return registers_exist(first->value, 2);
}

/* Every form, with fields for all there is. */
static bool decode_sample(Decoder *decoder) {
  enum { DIMENSION_2D = 1 };
  static const Shader_Detail k_details[] = {SHADER_DETAIL_AUTOMATIC, SHADER_DETAIL_ZERO,
                                            SHADER_DETAIL_BIAS, SHADER_DETAIL_LEVEL};
  const uint32_t detail = field(decoder->word, 55, 3);
  if (detail >= sizeof(k_details) / sizeof(k_details[0]) ||
      field(decoder->word, 29, 2) != DIMENSION_2D) {
    return false;
  }
  Sample sample = {.components = field(decoder->word, 31, COMPONENTS),
                   .destination = field(decoder->word, DESTINATION_BIT, REGISTER_BITS),
                   .u = register_operand(decoder, SOURCE_A_BIT),
                   .amount = register_operand(decoder, SOURCE_B_BIT),
                   .detail = k_details[detail]};
  if (!next_register(&sample.u, &sample.v)) return false;
  /* All results behind one another. */
  if (!registers_exist(sample.destination, count_bits(sample.components))) return false;
  sample.destination_high = sample.destination == SHADER_REGISTER_ZERO ? SHADER_REGISTER_ZERO
                                                                       : sample.destination + 2;
  return append_sample(decoder, &sample);
}

/* The short form: common cases, and results in two pairs of registers. */
static bool decode_sample_short(Decoder *decoder) {
  enum { KIND_2D = 1, KIND_2D_ZERO = 2, KIND_2D_LEVEL = 3 };
  /* By a field of three bits: with one pair of results, and with two. */
  static const uint8_t k_one_pair[] = {0x1, 0x2, 0x4, 0x8, 0x3, 0x9, 0xA, 0xC};
  static const uint8_t k_two_pairs[] = {0x7, 0xB, 0xD, 0xE, 0xF};
  if (!has(decoder, 59)) return false; /* 16-bit results */
  Sample sample = {.destination = field(decoder->word, DESTINATION_BIT, REGISTER_BITS),
                   .destination_high = field(decoder->word, 28, REGISTER_BITS),
                   .u = register_operand(decoder, SOURCE_A_BIT)};
  const uint32_t components = field(decoder->word, 50, 3);
  if (sample.destination_high == SHADER_REGISTER_ZERO) {
    sample.components = k_one_pair[components];
  } else if (components < sizeof(k_two_pairs)) {
    sample.components = k_two_pairs[components];
  } else {
    return false;
  }
  switch (field(decoder->word, 53, 4)) {
    case KIND_2D:
      sample.detail = SHADER_DETAIL_AUTOMATIC;
      sample.v = register_operand(decoder, SOURCE_B_BIT);
      break;
    case KIND_2D_ZERO:
      sample.detail = SHADER_DETAIL_ZERO;
      sample.v = register_operand(decoder, SOURCE_B_BIT);
      break;
    case KIND_2D_LEVEL:
      sample.detail = SHADER_DETAIL_LEVEL;
      if (!next_register(&sample.u, &sample.v)) return false;
      sample.amount = register_operand(decoder, SOURCE_B_BIT);
      break;
    default: return false;
  }
  return append_sample(decoder, &sample);
}

/* What the instructions that set predicates share: how the result goes
 * together with another predicate, and the two that are written. */
static bool predicate_results(Decoder *decoder, Shader_Op op, Shader_Operation **out) {
  const uint32_t logic = field(decoder->word, 45, 2);
  const uint32_t to = field(decoder->word, 3, 3), to_not = field(decoder->word, 0, 3);
  if (logic >= SHADER_LOGIC_COUNT) return false;
  if (to == to_not && to != SHADER_PREDICATE_TRUE) return false; /* which one stays? */
  Shader_Operation *operation = append_without_register(decoder, op);
  operation->logic = (uint8_t)logic;
  operation->predicate_destination = (uint8_t)to;
  operation->predicate_destination_not = (uint8_t)to_not;
  operation->predicates[2] = predicate_at(decoder, PREDICATE_SOURCE_BIT);
  *out = operation;
  return true;
}

/* The same for those that set a register, to 1.0 or to all ones. */
static bool register_result(Decoder *decoder, Shader_Op op, bool is_float, Shader_Operation **out) {
  const uint32_t logic = field(decoder->word, 45, 2);
  if (logic >= SHADER_LOGIC_COUNT) return false;
  Shader_Operation *operation = append(decoder, op);
  operation->logic = (uint8_t)logic;
  operation->predicates[2] = predicate_at(decoder, PREDICATE_SOURCE_BIT);
  operation->true_value = is_float ? FLOAT_ONE : UINT32_MAX;
  *out = operation;
  return true;
}

static bool decode_float_set(Decoder *decoder) {
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT), b;
  Shader_Operation *operation;
  if (!flexible_operand(decoder, &b)) return false;
  modify_float(&a, has(decoder, 54), has(decoder, 43));
  modify_float(&b, has(decoder, 44), has(decoder, 53));
  if (!register_result(decoder, SHADER_OP_FLOAT_COMPARE, has(decoder, 52), &operation)) return false;
  operation->compare = (uint8_t)field(decoder->word, 48, 4);
  operation->sources[0] = a;
  operation->sources[1] = b;
  return true;
}

static bool decode_integer_set(Decoder *decoder) {
  Shader_Operand b;
  Shader_Operation *operation;
  if (!flexible_operand(decoder, &b)) return false;
  if (!register_result(decoder,
                       has(decoder, 48) ? SHADER_OP_INTEGER_COMPARE_SIGNED
                                        : SHADER_OP_INTEGER_COMPARE,
                       has(decoder, 44), &operation)) {
    return false;
  }
  operation->compare = (uint8_t)field(decoder->word, 49, 3);
  operation->sources[0] = register_operand(decoder, SOURCE_A_BIT);
  operation->sources[1] = b;
  return true;
}

/* One of two, by comparing a third with 0. */
static bool choose(Decoder *decoder, Shader_Op op, uint32_t compare) {
  Shader_Operand b, c = register_operand(decoder, SOURCE_C_BIT);
  if (!flexible_operand(decoder, &b)) return false;
  if (decoder->form == FORM_CONSTANT_ADD) {
    const Shader_Operand constant = b;
    b = c;
    c = constant;
  }
  Shader_Operation *operation = append(decoder, op);
  operation->compare = (uint8_t)compare;
  operation->sources[0] = register_operand(decoder, SOURCE_A_BIT);
  operation->sources[1] = b;
  operation->sources[2] = c;
  return true;
}

static bool decode_float_choose(Decoder *decoder) {
  return choose(decoder, SHADER_OP_FLOAT_CHOOSE, field(decoder->word, 48, 4));
}

static bool decode_integer_choose(Decoder *decoder) {
  return choose(decoder,
                has(decoder, 48) ? SHADER_OP_INTEGER_CHOOSE_SIGNED : SHADER_OP_INTEGER_CHOOSE,
                field(decoder->word, 49, 3));
}

static bool decode_float_compare(Decoder *decoder) {
  Shader_Operand a = register_operand(decoder, SOURCE_A_BIT), b;
  Shader_Operation *operation;
  if (!flexible_operand(decoder, &b)) return false;
  modify_float(&a, has(decoder, 7), has(decoder, 43));
  modify_float(&b, has(decoder, 44), has(decoder, 6));
  if (!predicate_results(decoder, SHADER_OP_FLOAT_COMPARE, &operation)) return false;
  operation->compare = (uint8_t)field(decoder->word, 48, 4);
  operation->sources[0] = a;
  operation->sources[1] = b;
  return true;
}

static bool decode_integer_compare(Decoder *decoder) {
  Shader_Operand b;
  Shader_Operation *operation;
  if (!flexible_operand(decoder, &b)) return false;
  if (!predicate_results(decoder,
                         has(decoder, 48) ? SHADER_OP_INTEGER_COMPARE_SIGNED
                                          : SHADER_OP_INTEGER_COMPARE,
                         &operation)) {
    return false;
  }
  operation->compare = (uint8_t)field(decoder->word, 49, 3);
  operation->sources[0] = register_operand(decoder, SOURCE_A_BIT);
  operation->sources[1] = b;
  return true;
}

static bool decode_predicate_logic(Decoder *decoder) {
  const uint32_t first = field(decoder->word, 24, 2);
  Shader_Operation *operation;
  if (first >= SHADER_LOGIC_COUNT ||
      !predicate_results(decoder, SHADER_OP_PREDICATE_LOGIC, &operation)) {
    return false;
  }
  operation->logic_first = (uint8_t)first;
  operation->predicates[0] = predicate_at(decoder, 12);
  operation->predicates[1] = predicate_at(decoder, 29);
  return true;
}

static bool decode_select(Decoder *decoder) {
  Shader_Operand b;
  if (!flexible_operand(decoder, &b)) return false;
  Shader_Operation *operation = append(decoder, SHADER_OP_SELECT);
  operation->predicates[2] = predicate_at(decoder, PREDICATE_SOURCE_BIT);
  operation->sources[0] = register_operand(decoder, SOURCE_A_BIT);
  operation->sources[1] = b;
  return true;
}

static bool decode_discard(Decoder *decoder) {
  if (!decoder->may_discard || field(decoder->word, 0, 5) != CONDITION_ALWAYS) return false;
  append_without_register(decoder, SHADER_OP_DISCARD);
  return true;
}

static bool decode_nothing(Decoder *decoder) {
  (void)decoder;
  return true;
}

typedef struct Instruction {
  uint64_t match, mask;
  uint64_t refused; /* not supported if any of these bits is set */
  Form form;
  bool (*decode)(Decoder *decoder);
} Instruction;

/* Bits that rule a form out: writing or reading condition codes, rounding
 * other than to nearest, 0 * x = 0 for any x. */
#define ADD_REFUSED (BIT(39) | BIT(40) | BIT(47))
#define MULTIPLY_REFUSED (ADD_REFUSED | BIT(45))
#define FUSED_REFUSED (BIT(47) | BIT(51) | BIT(52) | BIT(54))
#define INTEGER_ADD_REFUSED (BIT(43) | BIT(47) | BIT(50))
#define INTEGER_COMPARE_REFUSED BIT(43) /* the upper half of 64 bits */
#define SHIFT_LEFT_REFUSED (BIT(43) | BIT(47))
#define SHIFT_RIGHT_REFUSED (BIT(40) | BIT(44) | BIT(47))
#define INTEGER_MIN_MAX_REFUSED (BIT(43) | BIT(44) | BIT(47)) /* parts of 64 bits */
#define BIT_LOGIC_REFUSED (BIT(43) | BIT(47))
/* Half of a 64-bit or 16-bit source, or one byte of it. */
#define FLOAT_TO_INTEGER_REFUSED (BIT(41) | BIT(47))
#define FLOAT_TO_FLOAT_REFUSED (BIT(41) | BIT(47))
#define INTEGER_TO_FLOAT_REFUSED (BIT(39) | BIT(40) | BIT(41) | BIT(42) | BIT(47) | BIT(49))
#define HALF_MULTIPLY_REFUSED (BIT(38) | BIT(47))
#define HALF_MULTIPLY_CONSTANT_REFUSED (BIT(47) | BIT(54))
#define INTEGER_SET_REFUSED (BIT(43) | BIT(47))
#define ATTRIBUTE_REFUSED (BIT(31) | BIT(32)) /* per patch; an output read back */
/* An array, derivatives of a whole quad, a depth to compare with, offsets. */
#define SAMPLE_REFUSED (BIT(28) | BIT(35) | BIT(50) | BIT(54))

#define THREE_FORMS(opcode, refused, immediate, decode)                             \
  {0x5C00000000000000u | (opcode), 0xFFF8000000000000u, refused, FORM_REGISTER, decode}, \
  {0x4C00000000000000u | (opcode), 0xFFF8000000000000u, refused, FORM_CONSTANT, decode}, \
  {0x3800000000000000u | (opcode), 0xFEF8000000000000u, refused, immediate, decode}

static const Instruction INSTRUCTIONS[] = {
    THREE_FORMS(0x0098000000000000u, 0, FORM_SHORT, decode_move),
    THREE_FORMS(0x0058000000000000u, ADD_REFUSED, FORM_SHORT_FLOAT, decode_float_add),
    THREE_FORMS(0x0068000000000000u, MULTIPLY_REFUSED, FORM_SHORT_FLOAT, decode_float_multiply),
    THREE_FORMS(0x0010000000000000u, INTEGER_ADD_REFUSED, FORM_SHORT, decode_integer_add),
    THREE_FORMS(0x0018000000000000u, BIT(47), FORM_SHORT, decode_integer_shift_add),
    THREE_FORMS(0x0048000000000000u, SHIFT_LEFT_REFUSED, FORM_SHORT, decode_shift_left),
    THREE_FORMS(0x0028000000000000u, SHIFT_RIGHT_REFUSED, FORM_SHORT, decode_shift_right),
    THREE_FORMS(0x00A0000000000000u, 0, FORM_SHORT, decode_select),
    THREE_FORMS(0x0060000000000000u, BIT(47), FORM_SHORT_FLOAT, decode_float_min_max),
    THREE_FORMS(0x0020000000000000u, INTEGER_MIN_MAX_REFUSED, FORM_SHORT, decode_integer_min_max),
    THREE_FORMS(0x0040000000000000u, BIT_LOGIC_REFUSED, FORM_SHORT, decode_bit_logic),
    {0x0400000000000000u, 0xFC00000000000000u, BIT(52) | BIT(57), FORM_LONG, decode_bit_logic},
    THREE_FORMS(0x00B0000000000000u, FLOAT_TO_INTEGER_REFUSED, FORM_SHORT_FLOAT, decode_float_to_integer),
    THREE_FORMS(0x00B8000000000000u, INTEGER_TO_FLOAT_REFUSED, FORM_SHORT, decode_integer_to_float),
    THREE_FORMS(0x00A8000000000000u, FLOAT_TO_FLOAT_REFUSED, FORM_SHORT_FLOAT, decode_float_to_float),
    {0x5800000000000000u, 0xFF00000000000000u, BIT(47), FORM_REGISTER, decode_float_set},
    {0x4800000000000000u, 0xFF00000000000000u, BIT(47), FORM_CONSTANT, decode_float_set},
    {0x3000000000000000u, 0xFE00000000000000u, BIT(47), FORM_SHORT_FLOAT, decode_float_set},
    {0x5B50000000000000u, 0xFFF0000000000000u, INTEGER_SET_REFUSED, FORM_REGISTER, decode_integer_set},
    {0x4B50000000000000u, 0xFFF0000000000000u, INTEGER_SET_REFUSED, FORM_CONSTANT, decode_integer_set},
    {0x3650000000000000u, 0xFEF0000000000000u, INTEGER_SET_REFUSED, FORM_SHORT, decode_integer_set},
    {0x5BA0000000000000u, 0xFFF0000000000000u, 0, FORM_REGISTER, decode_float_choose},
    {0x4BA0000000000000u, 0xFFF0000000000000u, 0, FORM_CONSTANT, decode_float_choose},
    {0x53A0000000000000u, 0xFFF0000000000000u, 0, FORM_CONSTANT_ADD, decode_float_choose},
    {0x36A0000000000000u, 0xFEF0000000000000u, 0, FORM_SHORT_FLOAT, decode_float_choose},
    {0x5B40000000000000u, 0xFFF0000000000000u, 0, FORM_REGISTER, decode_integer_choose},
    {0x4B40000000000000u, 0xFFF0000000000000u, 0, FORM_CONSTANT, decode_integer_choose},
    {0x5340000000000000u, 0xFFF0000000000000u, 0, FORM_CONSTANT_ADD, decode_integer_choose},
    {0x3640000000000000u, 0xFEF0000000000000u, 0, FORM_SHORT, decode_integer_choose},
    {0x5BB0000000000000u, 0xFFF0000000000000u, 0, FORM_REGISTER, decode_float_compare},
    {0x4BB0000000000000u, 0xFFF0000000000000u, 0, FORM_CONSTANT, decode_float_compare},
    {0x36B0000000000000u, 0xFEF0000000000000u, 0, FORM_SHORT_FLOAT, decode_float_compare},
    {0x5B60000000000000u, 0xFFF0000000000000u, INTEGER_COMPARE_REFUSED, FORM_REGISTER, decode_integer_compare},
    {0x4B60000000000000u, 0xFFF0000000000000u, INTEGER_COMPARE_REFUSED, FORM_CONSTANT, decode_integer_compare},
    {0x3660000000000000u, 0xFEF0000000000000u, INTEGER_COMPARE_REFUSED, FORM_SHORT, decode_integer_compare},
    {0x5090000000000000u, 0xFFF8000000000000u, 0, FORM_REGISTER, decode_predicate_logic},
    {0x5980000000000000u, 0xFF80000000000000u, FUSED_REFUSED, FORM_REGISTER, decode_float_fused},
    {0x4980000000000000u, 0xFF80000000000000u, FUSED_REFUSED, FORM_CONSTANT, decode_float_fused},
    {0x5180000000000000u, 0xFF80000000000000u, FUSED_REFUSED, FORM_CONSTANT_ADD, decode_float_fused},
    {0x3280000000000000u, 0xFE80000000000000u, FUSED_REFUSED, FORM_SHORT_FLOAT, decode_float_fused},
    {0x0C00000000000000u, 0xFC00000000000000u, BIT(52) | BIT(54), FORM_LONG, decode_float_fused},
    {0x0800000000000000u, 0xFC00000000000000u, BIT(52), FORM_LONG, decode_float_add},
    {0x1E00000000000000u, 0xFF00000000000000u, BIT(52) | BIT(54), FORM_LONG, decode_float_multiply},
    {0x1C00000000000000u, 0xFE80000000000000u, BIT(52) | BIT(53) | BIT(54), FORM_LONG, decode_integer_add},
    {0x1400000000000000u, 0xFC00000000000000u, BIT(52), FORM_LONG, decode_integer_shift_add},
    {0x0100000000000000u, 0xFFF0000000000000u, 0, FORM_LONG, decode_move},
    {0x5080000000000000u, 0xFFF8000000000000u, 0, FORM_REGISTER, decode_float_function},
    THREE_FORMS(0x0090000000000000u, BIT(47), FORM_SHORT_FLOAT, decode_range_reduction),
    {0x5B00000000000000u, 0xFFC0000000000000u, HALF_MULTIPLY_REFUSED, FORM_REGISTER, decode_half_multiply_add},
    {0x3600000000000000u, 0xFEC0000000000000u, HALF_MULTIPLY_REFUSED | BIT(56), FORM_SHORT, decode_half_multiply_add},
    {0x4E00000000000000u, 0xFE00000000000000u, HALF_MULTIPLY_CONSTANT_REFUSED, FORM_CONSTANT, decode_half_multiply_add},
    {0x5100000000000000u, 0xFF80000000000000u, HALF_MULTIPLY_CONSTANT_REFUSED, FORM_CONSTANT_ADD, decode_half_multiply_add},
    /* Bits 44 and 45: other ways to put the address together. */
    {0xEF90000000000000u, 0xFFF8000000000000u, BIT(44) | BIT(45), FORM_REGISTER, decode_load_constant},
    {0xEFD8000000000000u, 0xFFF8000000000000u, ATTRIBUTE_REFUSED, FORM_REGISTER, decode_load_attribute},
    {0xEFF0000000000000u, 0xFFF8000000000000u, BIT(31), FORM_REGISTER, decode_store_attribute},
    {0xE00000000000FF00u, 0xFF0000400000FF00u, 0, FORM_REGISTER, decode_interpolate},
    {0xC038000000000000u, 0xFC38000000000000u, SAMPLE_REFUSED, FORM_REGISTER, decode_sample},
    {0xD000000000000000u, 0xF600000000000000u, 0, FORM_REGISTER, decode_sample_short},
    /* No operation, and waiting for earlier results. */
    {0x50B0000000000000u, 0xFFF8000000000000u, 0, FORM_REGISTER, decode_nothing},
    {0xF0F0000000000000u, 0xFFF8000000000000u, 0, FORM_REGISTER, decode_nothing},
    {0xE330000000000000u, 0xFFF0000000000000u, 0, FORM_REGISTER, decode_discard},
};
#define INSTRUCTION_COUNT (sizeof(INSTRUCTIONS) / sizeof(INSTRUCTIONS[0]))

static bool decode_instruction(Decoder *decoder) {
  const uint32_t predicate = field(decoder->word, PREDICATE_BIT, PREDICATE_BITS);
  for (uint32_t i = 0; i < INSTRUCTION_COUNT; i++) {
    const Instruction *instruction = &INSTRUCTIONS[i];
    if ((decoder->word & instruction->mask) != instruction->match) continue;
    if (predicate == PREDICATE_NEVER) return true;
    if ((decoder->word & instruction->refused) != 0) return false;
    decoder->form = instruction->form;
    const uint32_t count = decoder->program->operation_count;
    if (!instruction->decode(decoder)) return false;
    for (uint32_t k = count; k < decoder->program->operation_count; k++) {
      decoder->program->operations[k].only_if = predicate_at(decoder, PREDICATE_BIT);
    }
    return true;
  }
  return false;
}

/* ------------------------------------------------------------------ */
/* Control flow.                                                        */
/* ------------------------------------------------------------------ */

/* Instructions are counted in words from the header on, hints included. */
#define MAX_WORDS ((SHADER_MAX_BYTES - SHADER_HEADER_BYTES) / WORD_BYTES)
#define PROGRAM_END UINT16_MAX /* a jump's target; no word has this number */
#define JUMP_OFFSET_BIT 20u    /* from the next word, in bytes, signed */
#define JUMP_OFFSET_BITS 24u
#define JUMP_CONSTANT_BIT 5u /* the offset is in a constant buffer */
/* The stack of addresses, as a number: how it was at an instruction. */
#define STACK_UNKNOWN 0u /* not reached */
#define STACK_EMPTY 1u
#define STACK_FIRST 2u /* that many below an entry's number */
#define STACK_MAX_ENTRIES (UINT8_MAX + 1u - STACK_FIRST)

typedef enum Flow_Kind {
  FLOW_NONE,  /* not about control flow */
  FLOW_NEVER, /* a jump that never runs */
  FLOW_BRANCH,
  FLOW_EXIT,
  FLOW_PUSH_SYNC, /* SSY, PBK, PCNT; in the order of those that pop */
  FLOW_PUSH_BREAK,
  FLOW_PUSH_CONTINUE,
  FLOW_SYNC,
  FLOW_BREAK,
  FLOW_CONTINUE,
  FLOW_UNSUPPORTED,
} Flow_Kind;

/* An address on the stack. Every one is on top of the same others, so that
 * equal numbers are equal stacks. */
typedef struct Stack_Entry {
  uint8_t kind; /* Flow_Kind: the push */
  uint8_t below;
  uint16_t target;
} Stack_Entry;

typedef struct Flow {
  const uint8_t *bytes;
  uint32_t word_count;
  uint32_t looked_at; /* words up to the last one that was looked at */
  uint32_t entry_count;
  Stack_Entry entries[STACK_MAX_ENTRIES];
  uint8_t stacks[MAX_WORDS]; /* before each instruction */
  uint8_t starts[MAX_WORDS / 8 + 1]; /* bit per word: a block starts there */
  uint32_t pending_count;
  uint16_t pending[SHADER_MAX_BLOCKS]; /* reached, not looked at */
  uint16_t block_words[SHADER_MAX_BLOCKS];
} Flow;

static bool is_jump(Flow_Kind kind) {
  return kind == FLOW_BRANCH || kind == FLOW_EXIT || kind == FLOW_SYNC || kind == FLOW_BREAK ||
         kind == FLOW_CONTINUE;
}

static uint64_t flow_word(const Flow *flow, uint32_t at) {
  return load_word(flow->bytes + SHADER_HEADER_BYTES + at * WORD_BYTES);
}

static uint32_t after_word(uint32_t at) { return (at + 1) % GROUP_WORDS == 0 ? at + 2 : at + 1; }

static bool starts_block(const Flow *flow, uint32_t at) {
  return (flow->starts[at / 8] >> at % 8 & 1u) != 0;
}

static Error flow_refused(const Flow *flow, Shader_Program *program, uint32_t at,
                          const char *message) {
  program->failed_offset = SHADER_HEADER_BYTES + at * WORD_BYTES;
  program->failed_word = flow_word(flow, at);
  return ERR(RESULT_NOT_IMPLEMENTED, message);
}

static bool runs_always(uint64_t word) {
  return field(word, PREDICATE_BIT, PREDICATE_BITS) == PREDICATE_ALWAYS;
}

static Flow_Kind flow_kind(uint64_t word) {
  const uint32_t opcode = (uint32_t)(word >> 52);
  const uint32_t predicate = field(word, PREDICATE_BIT, PREDICATE_BITS);
  Flow_Kind kind;
  switch (opcode) {
    /* These have no predicate, and compilers leave 0 or 7 there. */
    case 0xE29: kind = FLOW_PUSH_SYNC; break;
    case 0xE2A: kind = FLOW_PUSH_BREAK; break;
    case 0xE2B: kind = FLOW_PUSH_CONTINUE; break;
    case 0xE24: kind = FLOW_BRANCH; break;
    case 0xE30: kind = FLOW_EXIT; break;
    case 0xE34: kind = FLOW_BREAK; break;
    case 0xE35: kind = FLOW_CONTINUE; break;
    case 0xE33: return FLOW_NONE; /* KIL runs on */
    default:
      if (word >> 51 == 0xF0F8u >> 3) {
        kind = FLOW_SYNC;
        break;
      }
      /* Calls, returns and other jumps. */
      return opcode >> 4 == 0xE2 || opcode >> 4 == 0xE3 ? FLOW_UNSUPPORTED : FLOW_NONE;
  }
  if (kind >= FLOW_PUSH_SYNC && kind <= FLOW_PUSH_CONTINUE) {
    const bool plain = predicate == 0 || predicate == PREDICATE_ALWAYS;
    return plain && (word >> JUMP_CONSTANT_BIT & 1u) == 0 ? kind : FLOW_UNSUPPORTED;
  }
  if (predicate == PREDICATE_NEVER) return FLOW_NEVER;
  if (field(word, 0, 5) != CONDITION_ALWAYS) return FLOW_UNSUPPORTED;
  if (kind == FLOW_BRANCH && (word >> JUMP_CONSTANT_BIT & 1u) != 0) return FLOW_UNSUPPORTED;
  return kind;
}

/* Where a BRA goes, or what a push pushes. Compilers name a group by its
 * hints, which stand for the first instruction behind them. */
static Error jump_target(const Flow *flow, Shader_Program *program, uint32_t at, uint16_t *out) {
  uint32_t distance = field(flow_word(flow, at), JUMP_OFFSET_BIT, JUMP_OFFSET_BITS);
  if ((distance >> (JUMP_OFFSET_BITS - 1) & 1u) != 0) distance |= UINT32_MAX << JUMP_OFFSET_BITS;
  int64_t target = ((int64_t)at + 1) * (int64_t)WORD_BYTES + (int32_t)distance;
  if (target < 0 || target % (int64_t)WORD_BYTES != 0) {
    return flow_refused(flow, program, at, "a shader jump to something else than an instruction");
  }
  if (target / (int64_t)WORD_BYTES % (int64_t)GROUP_WORDS == 0) target += WORD_BYTES;
  if (target / (int64_t)WORD_BYTES >= flow->word_count) {
    return ERR(RESULT_INVALID_ARGUMENT, "the shader program does not end");
  }
  *out = (uint16_t)(target / (int64_t)WORD_BYTES);
  return OK;
}

/* The number of the stack with one more address. False: there are too many. */
static bool push_address(Flow *flow, uint8_t stack, Flow_Kind kind, uint16_t target, uint8_t *out) {
  uint32_t i = 0;
  for (; i < flow->entry_count; i++) {
    const Stack_Entry *entry = &flow->entries[i];
    if (entry->kind == kind && entry->below == stack && entry->target == target) break;
  }
  if (i == STACK_MAX_ENTRIES) return false;
  if (i == flow->entry_count) {
    flow->entries[flow->entry_count++] =
        (Stack_Entry){.kind = (uint8_t)kind, .below = stack, .target = target};
  }
  *out = (uint8_t)(i + STACK_FIRST);
  return true;
}

/* Finds the address that SYNC, BRK or CONT goes to, and what is below it. */
static bool pop_address(const Flow *flow, Flow_Kind pop, uint8_t stack, uint16_t *target,
                        uint8_t *below) {
  const uint32_t wanted = (uint32_t)pop - FLOW_SYNC + FLOW_PUSH_SYNC;
  while (stack >= STACK_FIRST) {
    const Stack_Entry *entry = &flow->entries[stack - STACK_FIRST];
    if (entry->kind == wanted) {
      *target = entry->target;
      *below = entry->below;
      return true;
    }
    const bool dropped = (pop != FLOW_SYNC && entry->kind == FLOW_PUSH_SYNC) ||
                         (pop == FLOW_BREAK && entry->kind == FLOW_PUSH_CONTINUE);
    if (!dropped) return false;
    stack = entry->below;
  }
  return false;
}

/* Where the jump at a word goes, and the stack there. */
static Error resolve_jump(const Flow *flow, Shader_Program *program, uint32_t at, Flow_Kind kind,
                          uint16_t *target, uint8_t *stack) {
  *stack = flow->stacks[at];
  if (kind == FLOW_BRANCH) return jump_target(flow, program, at, target);
  if (kind == FLOW_EXIT) {
    *target = PROGRAM_END;
    return OK;
  }
  if (!pop_address(flow, kind, *stack, target, stack)) {
    return flow_refused(flow, program, at, "a shader jump to an address that nothing pushed");
  }
  return OK;
}

/* Notes that the instruction at `to` can come after the one at `from`. */
static Error reach(Flow *flow, Shader_Program *program, uint32_t from, uint32_t to, uint8_t stack,
                   bool *is_new) {
  *is_new = flow->stacks[to] == STACK_UNKNOWN;
  if (!*is_new && flow->stacks[to] != stack) {
    return flow_refused(flow, program, from, "shader paths that meet with different stacks");
  }
  flow->stacks[to] = stack;
  return OK;
}

static Error reach_by_jump(Flow *flow, Shader_Program *program, uint32_t from, uint16_t to,
                           uint8_t stack) {
  bool is_new = false;
  if (to == PROGRAM_END) return OK;
  flow->starts[to / 8] |= (uint8_t)(1u << to % 8);
  const Error error = reach(flow, program, from, to, stack, &is_new);
  if (!error_is_ok(error) || !is_new) return error;
  if (flow->pending_count == SHADER_MAX_BLOCKS) {
    return ERR(RESULT_OUT_OF_MEMORY, "the shader program has too many blocks");
  }
  flow->pending[flow->pending_count++] = to;
  return OK;
}

/* Follows the instructions from `at` on, up to a jump that is always taken or
 * to where somebody else was or will be. */
static Error follow(Flow *flow, Shader_Program *program, uint32_t at) {
  for (;;) {
    const uint64_t word = flow_word(flow, at);
    const Flow_Kind kind = flow_kind(word);
    uint8_t stack = flow->stacks[at];
    if (at >= flow->looked_at) flow->looked_at = at + 1;
    if (kind == FLOW_UNSUPPORTED) {
      return flow_refused(flow, program, at, "a shader jump that is not supported");
    }
    if (is_jump(kind)) {
      uint16_t target;
      uint8_t stack_there;
      Error error = resolve_jump(flow, program, at, kind, &target, &stack_there);
      if (error_is_ok(error)) error = reach_by_jump(flow, program, at, target, stack_there);
      if (!error_is_ok(error)) return error;
      if (runs_always(word)) return OK;
    } else if (kind != FLOW_NONE && kind != FLOW_NEVER) {
      uint16_t target;
      const Error error = jump_target(flow, program, at, &target);
      if (!error_is_ok(error)) return error;
      if (!push_address(flow, stack, kind, target, &stack)) {
        return ERR(RESULT_OUT_OF_MEMORY, "the shader program pushes too many addresses");
      }
    }
    const uint32_t next = after_word(at);
    if (next >= flow->word_count) {
      return ERR(RESULT_INVALID_ARGUMENT, "the shader program does not end");
    }
    if (is_jump(kind)) flow->starts[next / 8] |= (uint8_t)(1u << next % 8);
    bool is_new = false;
    const Error error = reach(flow, program, at, next, stack, &is_new);
    if (!error_is_ok(error) || !is_new) return error;
    at = next;
  }
}

/* Finds out which instructions can run, and with which stack. */
static Error find_code(Flow *flow, Shader_Program *program) {
  enum { FIRST = 1 }; /* behind the first hints */
  if (flow->word_count <= FIRST) {
    return ERR(RESULT_INVALID_ARGUMENT, "the shader program does not end");
  }
  flow->stacks[FIRST] = STACK_EMPTY;
  flow->starts[FIRST / 8] |= 1u << FIRST % 8;
  flow->pending[flow->pending_count++] = FIRST;
  while (flow->pending_count > 0) {
    const Error error = follow(flow, program, flow->pending[--flow->pending_count]);
    if (!error_is_ok(error)) return error;
  }
  return OK;
}

/* The block that starts at a word. */
static uint32_t block_at(const Flow *flow, const Shader_Program *program, uint32_t at) {
  uint32_t low = 0, high = program->block_count;
  while (low < high) {
    const uint32_t middle = (low + high) / 2;
    if (flow->block_words[middle] < at) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  return low; /* past them all for PROGRAM_END */
}

/* The JUMP at a block's end, if it has one. */
static Shader_Operation *block_jump(Shader_Program *program, uint32_t block) {
  const Shader_Block *at = &program->blocks[block];
  if (at->operation_count == 0) return NULL;
  Shader_Operation *last = &program->operations[at->first_operation + at->operation_count - 1u];
  return last->op == SHADER_OP_JUMP ? last : NULL;
}

/* Everything that can run, in the order of its addresses. */
static Error decode_code(Flow *flow, Decoder *decoder) {
  Shader_Program *program = decoder->program;
  for (uint32_t at = 0; at < flow->looked_at; at++) {
    if (flow->stacks[at] == STACK_UNKNOWN) continue;
    if (starts_block(flow, at)) {
      if (program->block_count == SHADER_MAX_BLOCKS) {
        return ERR(RESULT_OUT_OF_MEMORY, "the shader program has too many blocks");
      }
      flow->block_words[program->block_count] = (uint16_t)at;
      program->blocks[program->block_count++].first_operation = (uint16_t)program->operation_count;
    }
    decoder->word = flow_word(flow, at);
    const uint32_t count = program->operation_count;
    const Flow_Kind kind = flow_kind(decoder->word);
    if (is_jump(kind)) {
      uint16_t target;
      uint8_t stack;
      const Error error = resolve_jump(flow, program, at, kind, &target, &stack);
      if (!error_is_ok(error)) return error;
      Shader_Operation *jump = append_without_register(decoder, SHADER_OP_JUMP);
      jump->only_if = predicate_at(decoder, PREDICATE_BIT);
      jump->offset = target; /* a word, until all blocks are known */
    } else if (kind == FLOW_NONE && !decode_instruction(decoder)) {
      return flow_refused(flow, program, at, "a shader instruction that is not supported");
    }
    if (decoder->is_full) return ERR(RESULT_OUT_OF_MEMORY, "the shader program is too long");
    program->blocks[program->block_count - 1].operation_count +=
        (uint16_t)(program->operation_count - count);
  }
  for (uint32_t i = 0; i < program->block_count; i++) {
    Shader_Operation *jump = block_jump(program, i);
    if (jump != NULL) jump->offset = block_at(flow, program, jump->offset);
  }
  return OK;
}

/* Whether from every block there is a way out of the program. If not, the last
 * one without: those before it may only lead there. */
static bool every_block_leaves(Shader_Program *program, uint32_t *stuck) {
  bool leaves[SHADER_MAX_BLOCKS + 1] = {false};
  leaves[program->block_count] = true;
  bool changed = true;
  while (changed) {
    changed = false;
    for (uint32_t i = program->block_count; i-- > 0;) {
      if (leaves[i]) continue;
      const Shader_Operation *jump = block_jump(program, i);
      const bool falls = jump == NULL || jump->only_if.number != SHADER_PREDICATE_TRUE;
      leaves[i] = (falls && leaves[i + 1]) || (jump != NULL && leaves[jump->offset]);
      changed |= leaves[i];
    }
  }
  for (*stuck = program->block_count; (*stuck)-- > 0;) {
    if (!leaves[*stuck]) return false;
  }
  return true;
}

/* A loop for every block that is jumped back to. */
static Error find_loops(const Flow *flow, Shader_Program *program) {
  uint32_t stuck;
  if (!every_block_leaves(program, &stuck)) {
    return flow_refused(flow, program, flow->block_words[stuck], "a shader loop without an end");
  }
  for (uint32_t i = 0; i < program->block_count; i++) {
    const Shader_Operation *jump = block_jump(program, i);
    if (jump == NULL || jump->offset > i) continue;
    uint32_t at = 0;
    while (at < program->loop_count && program->loops[at].first < jump->offset) at++;
    if (at == program->loop_count || program->loops[at].first != jump->offset) {
      if (program->loop_count == SHADER_MAX_LOOPS) {
        return ERR(RESULT_OUT_OF_MEMORY, "the shader program has too many loops");
      }
      memmove(&program->loops[at + 1], &program->loops[at],
              (program->loop_count - at) * sizeof(program->loops[0]));
      program->loop_count++;
      program->loops[at].first = (uint16_t)jump->offset;
    }
    program->loops[at].last = (uint16_t)i; /* they come in order */
  }
  /* Of two that cross, the outer one grows. What it takes in runs once more
   * only if a jump goes there. */
  bool changed = true;
  while (changed) {
    changed = false;
    for (uint32_t outer = 0; outer < program->loop_count; outer++) {
      for (uint32_t inner = outer + 1; inner < program->loop_count; inner++) {
        Shader_Loop *a = &program->loops[outer];
        const Shader_Loop *b = &program->loops[inner];
        if (b->first > a->last || b->last <= a->last) continue;
        a->last = b->last;
        changed = true;
      }
    }
  }
  return OK;
}

static void mark_guarded(Shader_Program *program) {
  for (uint32_t i = 0; i < program->block_count; i++) {
    const Shader_Operation *jump = block_jump(program, i);
    if (jump == NULL) continue;
    uint32_t end = jump->offset;
    for (uint32_t k = 0; end <= i && k < program->loop_count; k++) {
      if (program->loops[k].first == end) end = program->loops[k].last + 1u;
    }
    for (uint32_t k = i + 1; k < end; k++) program->blocks[k].guarded = true;
  }
}

/* What the header says: false if it is not one of `stage`. */
static bool read_header(Shader_Stage stage, const uint8_t *header) {
  const bool vertex = stage == SHADER_STAGE_VERTEX;
  return header_field(header, HEADER_TYPE_BIT, HEADER_TYPE_BITS) ==
             (vertex ? HEADER_TYPE_VERTEX : HEADER_TYPE_PIXEL) &&
         header_field(header, HEADER_VERSION_BIT, HEADER_VERSION_BITS) == HEADER_VERSION &&
         header_field(header, HEADER_STAGE_BIT, HEADER_STAGE_BITS) ==
             (vertex ? HEADER_STAGE_VERTEX : HEADER_STAGE_PIXEL);
}

static bool read_pixel_header(const uint8_t *header, Shader_Program *program) {
  _Static_assert(SHADER_INTERPOLATION_FLAT == 1 && SHADER_INTERPOLATION_PERSPECTIVE == 2 &&
                     SHADER_INTERPOLATION_LINEAR == 3,
                 "the header's numbers");
  for (uint32_t vector = 0; vector < SHADER_GENERIC_COUNT; vector++) {
    uint8_t common = SHADER_INTERPOLATION_NONE;
    bool mixed = false;
    for (uint32_t i = 0; i < COMPONENTS; i++) {
      const uint8_t mode = (uint8_t)header_field(
          header,
          HEADER_PIXEL_INPUTS_BIT + (vector * COMPONENTS + i) * HEADER_PIXEL_INPUT_BITS,
          HEADER_PIXEL_INPUT_BITS);
      if (mode == SHADER_INTERPOLATION_NONE) continue;
      if (common != SHADER_INTERPOLATION_NONE && mode != common) mixed = true;
      common = mode;
    }
    program->interpolation[vector] = mixed ? SHADER_INTERPOLATION_NONE : common;
  }
  program->color_outputs =
      (uint8_t)header_field(header, HEADER_PIXEL_COLORS_BIT, HEADER_PIXEL_COLORS_BITS);
  /* Colors are in registers 0 to 3. Which ones if some are missing is not
   * documented, and depth and sample mask would come behind them. */
  return (program->color_outputs == 0 || program->color_outputs == ALL_COMPONENTS) &&
         header_field(header, HEADER_PIXEL_MASK_AND_DEPTH_BIT, HEADER_PIXEL_MASK_AND_DEPTH_BITS) ==
             0;
}

/* `interpolation` is for the inputs that are read. */
static void forget_unread_inputs(Shader_Program *program) {
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    if (program->generic_inputs[i] == 0) program->interpolation[i] = SHADER_INTERPOLATION_NONE;
  }
}

Error shader_decompile(Shader_Stage stage, const uint8_t *bytes, uint32_t size,
                       Shader_Program *out) {
  if (bytes == NULL || out == NULL || stage >= SHADER_STAGE_COUNT) {
    return ERR(RESULT_INVALID_ARGUMENT, "no shader program");
  }
  memset(out, 0, sizeof(*out));
  out->stage = (uint32_t)stage;
  if (size < SHADER_HEADER_BYTES || !read_header(stage, bytes)) {
    return ERR(RESULT_INVALID_ARGUMENT, "not a shader program header");
  }
  if (size > SHADER_MAX_BYTES) size = SHADER_MAX_BYTES;
  out->bytes = SHADER_HEADER_BYTES;
  if (stage == SHADER_STAGE_FRAGMENT && !read_pixel_header(bytes, out)) {
    return ERR(RESULT_NOT_IMPLEMENTED, "fragment outputs other than one whole color");
  }

  Flow flow = {.bytes = bytes, .word_count = (size - SHADER_HEADER_BYTES) / WORD_BYTES};
  Decoder decoder = {
      .program = out,
      .may_discard = stage == SHADER_STAGE_FRAGMENT &&
                     header_field(bytes, HEADER_PIXEL_DISCARDS_BIT, 1) != 0};
  Error error = find_code(&flow, out);
  out->bytes = SHADER_HEADER_BYTES + flow.looked_at * WORD_BYTES;
  if (!error_is_ok(error)) return error;
  error = decode_code(&flow, &decoder);
  if (!error_is_ok(error)) return error;
  error = find_loops(&flow, out);
  if (!error_is_ok(error)) return error;
  mark_guarded(out);
  forget_unread_inputs(out);
  return OK;
}
