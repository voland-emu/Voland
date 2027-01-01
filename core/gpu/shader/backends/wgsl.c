#include "gpu/shader/backends/wgsl.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define REGISTER_COUNT 256u
#define COMPONENTS 4u
#define VECTOR_BYTES 16u
#define FLOAT_EXPONENT 0x7F800000u
#define SHIFT_LIMIT 32u
/* The longest operand: "-abs(bitcast<f32>(c17[4095].w))", with room. */
#define OPERAND_BYTES 64u
/* With a loop's first block in `next`: go round. Above every block's number. */
#define AGAIN 0x80000000u
#define PREDICATE_BYTES 8u /* "false" */
#define LOD_UNITS 256.0        /* in one level */
#define MAX_LOD_BIAS (32 * 256) /* a texture's and a sampler's together */

static const char COMPONENT_NAMES[COMPONENTS + 1] = "xyzw";

typedef struct Writer {
  const Shader_Program *program;
  const Wgsl_Interface *shape;
  char *out;
  uint32_t capacity, bytes;
  uint32_t block; /* that is being written */
  bool full, invalid;
} Writer;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void put(Writer *writer, const char *format, ...) {
  if (writer->full) return;
  const uint32_t room = writer->capacity - writer->bytes;
  va_list arguments;
  va_start(arguments, format);
  const int length = vsnprintf(writer->out + writer->bytes, room, format, arguments);
  va_end(arguments);
  if (length < 0 || (uint32_t)length >= room) {
    writer->full = true;
    return;
  }
  writer->bytes += (uint32_t)length;
}

typedef struct Operand_Text {
  char text[OPERAND_BYTES];
} Operand_Text;

/* A word of a constant buffer at a fixed offset; 0 past what is bound. */
static Operand_Text constant_text(const Writer *writer, uint32_t buffer, uint32_t offset) {
  Operand_Text result;
  if (offset >= writer->shape->constant_bytes[buffer]) {
    snprintf(result.text, sizeof(result.text), "rz");
  } else {
    snprintf(result.text, sizeof(result.text), "c%u[%u].%c", buffer, offset / VECTOR_BYTES,
             COMPONENT_NAMES[offset / sizeof(uint32_t) % COMPONENTS]);
  }
  return result;
}

/* An operand's bits. "rz" is a variable that holds 0, not a literal: WGSL
 * refuses constant expressions that overflow or divide by zero. */
static Operand_Text bits_text(const Writer *writer, const Shader_Operand *operand) {
  Operand_Text result;
  switch ((Shader_Operand_Kind)operand->kind) {
    case SHADER_OPERAND_REGISTER:
      if (operand->value == SHADER_REGISTER_ZERO) break;
      snprintf(result.text, sizeof(result.text), "r%u", operand->value);
      return result;
    case SHADER_OPERAND_IMMEDIATE:
      snprintf(result.text, sizeof(result.text), "0x%xu", operand->value);
      return result;
    case SHADER_OPERAND_CONSTANT:
      return constant_text(writer, operand->buffer, operand->value);
    case SHADER_OPERAND_NONE:
      break;
  }
  snprintf(result.text, sizeof(result.text), "rz");
  return result;
}

static Operand_Text float_text(const Writer *writer, const Shader_Operand *operand) {
  const Operand_Text bits = bits_text(writer, operand);
  /* A literal infinity or NaN is an error too. */
  const bool special = operand->kind == SHADER_OPERAND_IMMEDIATE &&
                       (operand->value & FLOAT_EXPONENT) == FLOAT_EXPONENT;
  Operand_Text result;
  snprintf(result.text, sizeof(result.text), "%s%sbitcast<f32>(%s%.40s)%s",
           operand->negate ? "-" : "", operand->absolute ? "abs(" : "", special ? "rz | " : "",
           bits.text, operand->absolute ? ")" : "");
  return result;
}

static Operand_Text integer_text(const Writer *writer, const Shader_Operand *operand) {
  const Operand_Text bits = bits_text(writer, operand);
  if (!operand->negate) return bits;
  Operand_Text result;
  snprintf(result.text, sizeof(result.text), "(0u - %.40s)", bits.text);
  return result;
}

static void put_float_result(Writer *writer, const Shader_Operation *operation, const char *format,
                             const char *a, const char *b, const char *c) {
  put(writer, "  r%u = bitcast<u32>(%s", operation->destination,
      operation->saturate ? "saturate(" : "");
  for (const char *at = format; *at != '\0'; at++) {
    if (*at == 'A') {
      put(writer, "%s", a);
    } else if (*at == 'B') {
      put(writer, "%s", b);
    } else if (*at == 'C') {
      put(writer, "%s", c);
    } else {
      put(writer, "%c", *at);
    }
  }
  put(writer, "%s);\n", operation->saturate ? ")" : "");
}

static void put_float_operation(Writer *writer, const Shader_Operation *operation,
                                const char *format) {
  const Operand_Text a = float_text(writer, &operation->sources[0]);
  const Operand_Text b = float_text(writer, &operation->sources[1]);
  const Operand_Text c = float_text(writer, &operation->sources[2]);
  put_float_result(writer, operation, format, a.text, b.text, c.text);
}

static void put_shift(Writer *writer, const Shader_Operation *operation) {
  const Shader_Operand *amount = &operation->sources[1];
  const Operand_Text a = bits_text(writer, &operation->sources[0]);
  const Operand_Text b = bits_text(writer, amount);
  const bool is_signed = operation->op == SHADER_OP_SHIFT_RIGHT_SIGNED;
  const char *arrow = operation->op == SHADER_OP_SHIFT_LEFT ? "<<" : ">>";
  put(writer, "  r%u = ", operation->destination);
  if (is_signed) {
    put(writer, operation->wrap ? "bitcast<u32>(bitcast<i32>(%s) >> (%s & 31u));\n"
                                : "bitcast<u32>(bitcast<i32>(%s) >> min(%s, 31u));\n",
        a.text, b.text);
  } else if (operation->wrap) {
    put(writer, "%s %s (%s & 31u);\n", a.text, arrow, b.text);
  } else if (amount->kind == SHADER_OPERAND_IMMEDIATE) {
    if (amount->value >= SHIFT_LIMIT) {
      put(writer, "0u;\n");
    } else {
      put(writer, "%s %s %s;\n", a.text, arrow, b.text);
    }
  } else {
    put(writer, "select(%s %s (%s & 31u), 0u, %s > 31u);\n", a.text, arrow, b.text, b.text);
  }
}

static void put_load_constant(Writer *writer, const Shader_Operation *operation) {
  const uint32_t base = operation->sources[0].value;
  const uint32_t buffer = operation->buffer;
  if (base == SHADER_REGISTER_ZERO) {
    for (uint32_t i = 0; i < operation->count; i++) {
      const Operand_Text word =
          constant_text(writer, buffer, operation->offset + i * (uint32_t)sizeof(uint32_t));
      put(writer, "  r%u = %s;\n", operation->destination + i, word.text);
    }
    return;
  }
  if (writer->shape->constant_bytes[buffer] == 0) {
    for (uint32_t i = 0; i < operation->count; i++) {
      put(writer, "  r%u = 0u;\n", operation->destination + i);
    }
    return;
  }
  /* The address may be in a register that the first word overwrites. */
  put(writer, "  at = r%u + 0x%xu;\n", base, operation->offset);
  for (uint32_t i = 0; i < operation->count; i++) {
    put(writer, "  r%u = read_c%u(at + %uu);\n", operation->destination + i, buffer,
        i * (uint32_t)sizeof(uint32_t));
  }
}

static void put_load_attribute(Writer *writer, const Shader_Operation *operation) {
  for (uint32_t i = 0; i < operation->count; i++) {
    const uint32_t address = operation->offset + i * (uint32_t)sizeof(uint32_t);
    put(writer, "  r%u = ", operation->destination + i);
    if (address == SHADER_ATTRIBUTE_VERTEX_INDEX) {
      put(writer, "in.vertex_index;\n");
      continue;
    }
    if (address == SHADER_ATTRIBUTE_INSTANCE_INDEX) {
      put(writer, "in.instance_index;\n");
      continue;
    }
    const uint32_t vector = (address - SHADER_ATTRIBUTE_GENERIC) / VECTOR_BYTES;
    const uint32_t component = address / (uint32_t)sizeof(uint32_t) % COMPONENTS;
    if ((writer->shape->inputs >> vector & 1u) == 0) {
      put(writer, component == COMPONENTS - 1 ? "0x3f800000u;\n" : "0u;\n");
    } else {
      put(writer, "bitcast<u32>(in.a%u.%c);\n", vector, COMPONENT_NAMES[component]);
    }
  }
}

static void put_store_attribute(Writer *writer, const Shader_Operation *operation) {
  for (uint32_t i = 0; i < operation->count; i++) {
    const uint32_t address = operation->offset + i * (uint32_t)sizeof(uint32_t);
    const char component = COMPONENT_NAMES[address / sizeof(uint32_t) % COMPONENTS];
    /* All registers from 255 on are 255: they read as 0. */
    const Shader_Operand source = {
        .kind = SHADER_OPERAND_REGISTER,
        .value = operation->destination == SHADER_REGISTER_ZERO ? SHADER_REGISTER_ZERO
                                                                : operation->destination + i};
    const Operand_Text value = bits_text(writer, &source);
    if (address < SHADER_ATTRIBUTE_GENERIC) {
      put(writer, "  position.%c = %s;\n", component, value.text);
      continue;
    }
    const uint32_t vector = (address - SHADER_ATTRIBUTE_GENERIC) / VECTOR_BYTES;
    if (writer->shape->varyings[vector] == SHADER_INTERPOLATION_NONE) continue; /* unread */
    put(writer, "  o%u.%c = %s;\n", vector, component, value.text);
  }
}

static void put_interpolate(Writer *writer, const Shader_Operation *operation) {
  const uint32_t address = operation->offset;
  const char component = COMPONENT_NAMES[address / sizeof(uint32_t) % COMPONENTS];
  const Operand_Text factor = float_text(writer, &operation->sources[0]);
  const bool multiplied = operation->sources[0].kind != SHADER_OPERAND_NONE;
  char input[OPERAND_BYTES];
  if (address < SHADER_ATTRIBUTE_GENERIC) {
    /* WGSL's position has 1 / w in w, as the hardware does. */
    snprintf(input, sizeof(input), "in.position.%c", component);
  } else {
    const uint32_t vector = (address - SHADER_ATTRIBUTE_GENERIC) / VECTOR_BYTES;
    const uint8_t interpolation = writer->shape->varyings[vector];
    if (interpolation == SHADER_INTERPOLATION_NONE) writer->invalid = true;
    if (interpolation == SHADER_INTERPOLATION_FLAT) {
      snprintf(input, sizeof(input), "bitcast<f32>(in.v%u.%c)", vector, component);
      if (!operation->saturate) { /* any 32 bits, not only a float */
        put(writer, "  r%u = in.v%u.%c;\n", operation->destination, vector, component);
        return;
      }
    } else {
      /* The hardware gives v / w, and programs multiply by w themselves. */
      snprintf(input, sizeof(input), "in.v%u.%c%s", vector, component,
               interpolation == SHADER_INTERPOLATION_PERSPECTIVE ? " * in.position.w" : "");
    }
  }
  put_float_result(writer, operation, multiplied ? "A * B" : "A", input, factor.text, "");
}

/* The register that the i-th component of a sample goes to. */
static uint32_t sample_register(const Shader_Operation *operation, uint32_t i) {
  const uint32_t first = i < 2 ? operation->destination : operation->destination_high;
  return first == SHADER_REGISTER_ZERO ? first : first + i % 2;
}

static void put_sample(Writer *writer, const Shader_Operation *operation) {
  const uint32_t texture = operation->buffer;
  const uint8_t *swizzle = writer->shape->textures[texture].swizzle;
  const double bias = writer->shape->textures[texture].lod_bias / LOD_UNITS;
  const Operand_Text u = float_text(writer, &operation->sources[0]);
  const Operand_Text v = float_text(writer, &operation->sources[1]);
  const Operand_Text amount = float_text(writer, &operation->sources[2]);
  Shader_Detail detail = (Shader_Detail)operation->detail;
  /* Only fragments have neighbors to find a level with. */
  const bool automatic = writer->program->stage == SHADER_STAGE_FRAGMENT;
  if (!automatic && detail == SHADER_DETAIL_AUTOMATIC) detail = SHADER_DETAIL_ZERO;
  if (!automatic && detail == SHADER_DETAIL_BIAS) detail = SHADER_DETAIL_LEVEL;
  if (detail == SHADER_DETAIL_AUTOMATIC && bias != 0) detail = SHADER_DETAIL_BIAS;

  put(writer, "  texel = textureSample%s(t%u, s%u, vec2<f32>(%s, %s)",
      detail == SHADER_DETAIL_AUTOMATIC ? ""
      : detail == SHADER_DETAIL_BIAS    ? "Bias"
                                        : "Level",
      texture, texture, u.text, v.text);
  const bool has_amount = operation->sources[2].kind != SHADER_OPERAND_NONE;
  if (detail != SHADER_DETAIL_AUTOMATIC) {
    /* WebGPU's bias ends at these numbers; a level it clamps by itself. */
    put(writer, detail == SHADER_DETAIL_BIAS ? ", clamp(" : ", ");
    if (has_amount) put(writer, "%s", amount.text);
    if (has_amount && bias != 0) put(writer, " + ");
    if (!has_amount || bias != 0) put(writer, "%.8f", bias); /* exact */
    if (detail == SHADER_DETAIL_BIAS) put(writer, ", -16.0, 15.99)");
  }
  put(writer, ");\n");

  uint32_t done = 0;
  for (uint32_t component = 0; component < COMPONENTS; component++) {
    if ((operation->components >> component & 1u) == 0) continue;
    const uint32_t to = sample_register(operation, done++);
    if (to == SHADER_REGISTER_ZERO) continue;
    switch ((Texture_Swizzle)swizzle[component]) {
      case TEXTURE_SWIZZLE_ZERO: put(writer, "  r%u = 0u;\n", to); break;
      case TEXTURE_SWIZZLE_ONE: put(writer, "  r%u = 0x3f800000u;\n", to); break;
      default:
        put(writer, "  r%u = bitcast<u32>(texel.%c);\n", to,
            COMPONENT_NAMES[swizzle[component]]);
        break;
    }
  }
}

typedef struct Predicate_Text {
  char text[PREDICATE_BYTES];
} Predicate_Text;

static bool is_always(Shader_Predicate predicate) {
  return predicate.number == SHADER_PREDICATE_TRUE && !predicate.negate;
}

static Predicate_Text predicate_text(Shader_Predicate predicate) {
  Predicate_Text result;
  if (predicate.number == SHADER_PREDICATE_TRUE) {
    snprintf(result.text, sizeof(result.text), "%s", predicate.negate ? "false" : "true");
  } else {
    snprintf(result.text, sizeof(result.text), "%sp%u", predicate.negate ? "!" : "",
             predicate.number);
  }
  return result;
}

static const char *logic_text(uint8_t logic) {
  switch ((Shader_Logic)logic) {
    case SHADER_LOGIC_OR: return "||";
    case SHADER_LOGIC_XOR: return "!=";
    default: return "&&";
  }
}

/* By a comparison's three ordered bits, without never and always. */
static const char *const COMPARE_TEXT[] = {
    [SHADER_COMPARE_LESS] = "<",
    [SHADER_COMPARE_EQUAL] = "==",
    [SHADER_COMPARE_LESS | SHADER_COMPARE_EQUAL] = "<=",
    [SHADER_COMPARE_GREATER] = ">",
    [SHADER_COMPARE_LESS | SHADER_COMPARE_GREATER] = "!=",
    [SHADER_COMPARE_EQUAL | SHADER_COMPARE_GREATER] = ">=",
};
#define COMPARE_ORDERED (SHADER_COMPARE_LESS | SHADER_COMPARE_EQUAL | SHADER_COMPARE_GREATER)

static void put_float_compare(Writer *writer, uint32_t compare, const Shader_Operand *left,
                              const Shader_Operand *right) {
  const uint32_t ordered = compare & COMPARE_ORDERED;
  const bool or_unordered = (compare & SHADER_COMPARE_UNORDERED) != 0;
  if (ordered == (or_unordered ? COMPARE_ORDERED : 0u)) {
    put(writer, "%s", or_unordered ? "true" : "false");
    return;
  }
  /* A sign makes no difference to what is NaN. */
  const Operand_Text a_bits = bits_text(writer, left), b_bits = bits_text(writer, right);
  put(writer, or_unordered ? "is_nan(%s) || is_nan(%s)" : "!(is_nan(%s) || is_nan(%s))",
      a_bits.text, b_bits.text);
  if (ordered == 0 || ordered == COMPARE_ORDERED) return;
  const Operand_Text a = float_text(writer, left), b = float_text(writer, right);
  put(writer, " %s (%s %s %s)", or_unordered ? "||" : "&&", a.text, COMPARE_TEXT[ordered], b.text);
}

static void put_integer_compare(Writer *writer, uint32_t compare, bool is_signed,
                                const Shader_Operand *left, const Shader_Operand *right) {
  const uint32_t ordered = compare & COMPARE_ORDERED;
  if (ordered == 0 || ordered == COMPARE_ORDERED) {
    put(writer, "%s", ordered == 0 ? "false" : "true");
    return;
  }
  const Operand_Text a = bits_text(writer, left), b = bits_text(writer, right);
  put(writer, is_signed ? "bitcast<i32>(%s) %s bitcast<i32>(%s)" : "%s %s %s", a.text,
      COMPARE_TEXT[ordered], b.text);
}

static void put_comparison(Writer *writer, const Shader_Operation *operation) {
  const uint32_t to[2] = {operation->predicate_destination, operation->predicate_destination_not};
  const Shader_Predicate with = operation->predicates[2];
  const Shader_Operand *a = &operation->sources[0], *b = &operation->sources[1];
  put(writer, "  test = ");
  if (operation->op == SHADER_OP_FLOAT_COMPARE) {
    put_float_compare(writer, operation->compare, a, b);
  } else if (operation->op == SHADER_OP_PREDICATE_LOGIC) {
    put(writer, "%s %s %s", predicate_text(operation->predicates[0]).text,
        logic_text(operation->logic_first), predicate_text(operation->predicates[1]).text);
  } else {
    put_integer_compare(writer, operation->compare,
                        operation->op == SHADER_OP_INTEGER_COMPARE_SIGNED, a, b);
  }
  put(writer, ";\n");
  /* Read before either result is written: it may be one of them. */
  const bool plain = is_always(with) && operation->logic == SHADER_LOGIC_AND;
  if (!plain) put(writer, "  other = %s;\n", predicate_text(with).text);
  for (uint32_t i = 0; i < 2; i++) {
    if (to[i] == SHADER_PREDICATE_TRUE) continue;
    put(writer, "  p%u = %stest", to[i], i == 0 ? "" : "!");
    if (!plain) put(writer, " %s other", logic_text(operation->logic));
    put(writer, ";\n");
  }
  if (operation->destination == SHADER_REGISTER_ZERO) return;
  put(writer, "  r%u = select(0u, 0x%xu, test", operation->destination, operation->true_value);
  if (!plain) put(writer, " %s other", logic_text(operation->logic));
  put(writer, ");\n");
}

static void put_choice(Writer *writer, const Shader_Operation *operation) {
  static const Shader_Operand k_zero = {.kind = SHADER_OPERAND_REGISTER,
                                        .value = SHADER_REGISTER_ZERO};
  const Operand_Text a = bits_text(writer, &operation->sources[0]);
  const Operand_Text b = bits_text(writer, &operation->sources[1]);
  put(writer, "  r%u = select(%s, %s, ", operation->destination, b.text, a.text);
  if (operation->op == SHADER_OP_FLOAT_CHOOSE) {
    put_float_compare(writer, operation->compare, &operation->sources[2], &k_zero);
  } else {
    put_integer_compare(writer, operation->compare,
                        operation->op == SHADER_OP_INTEGER_CHOOSE_SIGNED, &operation->sources[2],
                        &k_zero);
  }
  put(writer, ");\n");
}

static void put_min_max(Writer *writer, const Shader_Operation *operation) {
  const Operand_Text a = bits_text(writer, &operation->sources[0]);
  const Operand_Text b = bits_text(writer, &operation->sources[1]);
  const Predicate_Text is_min = predicate_text(operation->predicates[2]);
  put(writer, "  r%u = ", operation->destination);
  if (operation->op == SHADER_OP_FLOAT_MIN_MAX) {
    const Operand_Text a_float = float_text(writer, &operation->sources[0]);
    const Operand_Text b_float = float_text(writer, &operation->sources[1]);
    put(writer, "min_max(%s, %s, %s, %s, %s);\n", is_min.text, a.text, b.text, a_float.text,
        b_float.text);
  } else if (operation->op == SHADER_OP_INTEGER_MIN_MAX_SIGNED) {
    put(writer, "min_max_i32(%s, bitcast<i32>(%s), bitcast<i32>(%s));\n", is_min.text, a.text,
        b.text);
  } else {
    put(writer, "min_max_u32(%s, %s, %s);\n", is_min.text, a.text, b.text);
  }
}

static Operand_Text bit_logic_text(const Writer *writer, const Shader_Operand *operand) {
  const Operand_Text bits = bits_text(writer, operand);
  Operand_Text result;
  snprintf(result.text, sizeof(result.text), "%s%.40s", operand->invert ? "~" : "", bits.text);
  return result;
}

static void put_bit_logic(Writer *writer, const Shader_Operation *operation) {
  static const char k_signs[SHADER_LOGIC_COUNT] = {'&', '|', '^'};
  const Operand_Text a = bit_logic_text(writer, &operation->sources[0]);
  const Operand_Text b = bit_logic_text(writer, &operation->sources[1]);
  const char sign = k_signs[operation->logic];
  /* First the predicate: the result may replace an operand. */
  if (operation->predicate_destination != SHADER_PREDICATE_TRUE) {
    put(writer, "  p%u = ", operation->predicate_destination);
    if (operation->compare == 0 || operation->compare == COMPARE_ORDERED) {
      put(writer, "%s;\n", operation->compare == 0 ? "false" : "true");
    } else {
      put(writer, "(%s %c %s) %s 0u;\n", a.text, sign, b.text, COMPARE_TEXT[operation->compare]);
    }
  }
  if (operation->destination == SHADER_REGISTER_ZERO) return;
  put(writer, "  r%u = %s %c %s;\n", operation->destination, a.text, sign, b.text);
}

static Operand_Text half_text(const Writer *writer, const Shader_Operand *operand) {
  static const struct {
    const char *before, *after;
  } k_halves[] = {
      [SHADER_HALF_BOTH] = {"", ""},
      [SHADER_HALF_LOW] = {"(", " & 0xffffu)"},
      [SHADER_HALF_HIGH] = {"(", " >> 16u)"},
      [SHADER_HALF_LOW_SIGNED] = {"half_i32(", " << 16u)"},
      [SHADER_HALF_HIGH_SIGNED] = {"half_i32(", ")"},
  };
  const Operand_Text bits = bits_text(writer, operand);
  Operand_Text result;
  snprintf(result.text, sizeof(result.text), "%s%.40s%s", k_halves[operand->half].before, bits.text,
           k_halves[operand->half].after);
  return result;
}

static void put_half_multiply_add(Writer *writer, const Shader_Operation *operation) {
  const Operand_Text a = half_text(writer, &operation->sources[0]);
  const Operand_Text b = half_text(writer, &operation->sources[1]);
  const Operand_Text c = half_text(writer, &operation->sources[2]);
  const Operand_Text b_bits = bits_text(writer, &operation->sources[1]);
  const bool shifts = operation->shift != 0, inserts = operation->merge == SHADER_MERGE_INSERT;
  put(writer, "  r%u = %s%s%s * %s", operation->destination, inserts ? "((" : "",
      shifts ? "((" : "", a.text, b.text);
  if (shifts) put(writer, ") << %uu)", operation->shift);
  put(writer, " + %s", c.text);
  if (inserts) put(writer, ") & 0xffffu) | (%s << 16u)", b_bits.text);
  if (operation->merge == SHADER_MERGE_ADD) put(writer, " + (%s << 16u)", b_bits.text);
  put(writer, ";\n");
}

/* Functions of one float that check what it is. */
static void put_function(Writer *writer, const Shader_Operation *operation,
                                 const char *name) {
  const Operand_Text bits = bits_text(writer, &operation->sources[0]);
  char format[sizeof(bits.text) + 24];
  snprintf(format, sizeof(format), "%s(%s, A)", name, bits.text);
  put_float_operation(writer, operation, format);
}

/* What is needed of these is written in front of the program. Arguments
 * called `bits` are a float's before its modifiers: compilers may assume that
 * a calculated one is not NaN. */
static const struct {
  Shader_Op op;
  const char *text;
} FUNCTIONS[] = {
    {SHADER_OP_FLOAT_MIN_MAX,
     "fn min_max(is_min: bool, a_bits: u32, b_bits: u32, a: f32, b: f32) -> u32 {\n"
     "  if (is_nan(a_bits)) { return bitcast<u32>(b); }\n"
     "  if (is_nan(b_bits)) { return bitcast<u32>(a); }\n"
     "  return bitcast<u32>(select(max(a, b), min(a, b), is_min));\n}\n"},
    {SHADER_OP_INTEGER_MIN_MAX,
     "fn min_max_u32(is_min: bool, a: u32, b: u32) -> u32 { return select(max(a, b), min(a, b), is_min); }\n"},
    {SHADER_OP_INTEGER_MIN_MAX_SIGNED,
     "fn min_max_i32(is_min: bool, a: i32, b: i32) -> u32 {\n"
     "  return bitcast<u32>(select(max(a, b), min(a, b), is_min));\n}\n"},
    {SHADER_OP_FLOAT_TO_INTEGER,
     "fn to_u32(bits: u32, value: f32) -> u32 {\n"
     "  if (is_nan(bits) || value <= 0.0) { return 0u; }\n"
     "  if (value >= 4294967296.0) { return 0xffffffffu; }\n"
     "  return u32(value);\n}\n"},
    {SHADER_OP_FLOAT_TO_INTEGER_SIGNED,
     "fn to_i32(bits: u32, value: f32) -> u32 {\n"
     "  if (is_nan(bits)) { return 0u; }\n"
     "  if (value >= 2147483648.0) { return 0x7fffffffu; }\n"
     "  if (value <= -2147483648.0) { return 0x80000000u; }\n"
     "  return bitcast<u32>(i32(value));\n}\n"},
    {SHADER_OP_FLOAT_SQUARE_ROOT,
     "fn root(bits: u32, value: f32) -> f32 {\n"
     "  if (is_nan(bits) || value < 0.0) { return not_a_number(bits); }\n"
     "  return sqrt(value);\n}\n"},
    {SHADER_OP_FLOAT_INVERSE_ROOT,
     "fn inverse_root(bits: u32, value: f32) -> f32 {\n"
     "  if (is_nan(bits) || value < 0.0) { return not_a_number(bits); }\n"
     "  return inverseSqrt(value);\n}\n"},
    {SHADER_OP_FLOAT_LOGARITHM,
     "fn logarithm(bits: u32, value: f32) -> f32 {\n"
     "  if (is_nan(bits) || value < 0.0) { return not_a_number(bits); }\n"
     "  return log2(value);\n}\n"},
    {SHADER_OP_FLOAT_SINE,
     "fn sine(bits: u32, value: f32) -> f32 {\n"
     "  if (is_nan(bits)) { return not_a_number(bits); }\n"
     "  return sin(value);\n}\n"},
    {SHADER_OP_FLOAT_COSINE,
     "fn cosine(bits: u32, value: f32) -> f32 {\n"
     "  if (is_nan(bits)) { return not_a_number(bits); }\n"
     "  return cos(value);\n}\n"},
    {SHADER_OP_FLOAT_EXPONENT,
     "fn exponent(bits: u32, value: f32) -> f32 {\n"
     "  if (is_nan(bits)) { return not_a_number(bits); }\n"
     "  return exp2(value);\n}\n"},
    {SHADER_OP_INTEGER_HALF_MULTIPLY_ADD, /* the high half, with its sign */
     "fn half_i32(bits: u32) -> u32 { return bitcast<u32>(bitcast<i32>(bits) >> 16u); }\n"},
};

static const char *const ROUNDING_TEXT[] = {
    [SHADER_ROUNDING_NEAREST] = "round(A)", /* WGSL's goes to the even one, too */
    [SHADER_ROUNDING_DOWN] = "floor(A)",
    [SHADER_ROUNDING_UP] = "ceil(A)",
    [SHADER_ROUNDING_TO_ZERO] = "trunc(A)",
};

static void put_float_to_integer(Writer *writer, const Shader_Operation *operation) {
  const Operand_Text bits = bits_text(writer, &operation->sources[0]);
  const Operand_Text value = float_text(writer, &operation->sources[0]);
  put(writer, "  r%u = %s(%s, %.*s(%s));\n", operation->destination,
      operation->op == SHADER_OP_FLOAT_TO_INTEGER_SIGNED ? "to_i32" : "to_u32", bits.text,
      (int)strcspn(ROUNDING_TEXT[operation->rounding], "("), ROUNDING_TEXT[operation->rounding],
      value.text);
}

static bool sets_predicates(const Shader_Operation *operation) {
  return operation->op == SHADER_OP_FLOAT_COMPARE || operation->op == SHADER_OP_INTEGER_COMPARE ||
         operation->op == SHADER_OP_INTEGER_COMPARE_SIGNED ||
         operation->op == SHADER_OP_PREDICATE_LOGIC;
}

/* Whether it writes anything, or more. Most without a register do not. */
static bool has_effect(const Writer *writer, const Shader_Operation *operation) {
  switch ((Shader_Op)operation->op) {
    case SHADER_OP_STORE_ATTRIBUTE: /* reads its "destination" */
    case SHADER_OP_SAMPLE:          /* has another one */
    case SHADER_OP_DISCARD: return true;
    case SHADER_OP_JUMP: return operation->offset != writer->block + 1;
    default:
      return operation->destination != SHADER_REGISTER_ZERO ||
             operation->predicate_destination != SHADER_PREDICATE_TRUE ||
             operation->predicate_destination_not != SHADER_PREDICATE_TRUE;
  }
}

static void put_effect(Writer *writer, const Shader_Operation *operation) {
  const Operand_Text a = integer_text(writer, &operation->sources[0]);
  const Operand_Text b = integer_text(writer, &operation->sources[1]);
  switch ((Shader_Op)operation->op) {
    case SHADER_OP_MOVE:
      /* Most of them are not floats: those bits must stay as they are. */
      if (operation->saturate || operation->sources[0].absolute || operation->sources[0].negate) {
        put_float_operation(writer, operation, "A");
      } else {
        put(writer, "  r%u = %s;\n", operation->destination, a.text);
      }
      break;
    case SHADER_OP_FLOAT_ADD: put_float_operation(writer, operation, "A + B"); break;
    case SHADER_OP_FLOAT_MULTIPLY: put_float_operation(writer, operation, "A * B"); break;
    case SHADER_OP_FLOAT_FUSED: put_float_operation(writer, operation, "fma(A, B, C)"); break;
    case SHADER_OP_FLOAT_RECIPROCAL: put_float_operation(writer, operation, "1.0 / A"); break;
    case SHADER_OP_FLOAT_INVERSE_ROOT:
      put_function(writer, operation, "inverse_root");
      break;
    case SHADER_OP_FLOAT_SQUARE_ROOT: put_function(writer, operation, "root"); break;
    case SHADER_OP_FLOAT_LOGARITHM: put_function(writer, operation, "logarithm"); break;
    case SHADER_OP_FLOAT_SINE: put_function(writer, operation, "sine"); break;
    case SHADER_OP_FLOAT_COSINE: put_function(writer, operation, "cosine"); break;
    case SHADER_OP_FLOAT_EXPONENT: put_function(writer, operation, "exponent"); break;
    case SHADER_OP_INTEGER_HALF_MULTIPLY_ADD: put_half_multiply_add(writer, operation); break;
    case SHADER_OP_INTEGER_ADD:
      put(writer, "  r%u = %s + %s;\n", operation->destination, a.text, b.text);
      break;
    case SHADER_OP_INTEGER_SHIFT_ADD:
      put(writer, "  r%u = (%s << %uu) + %s;\n", operation->destination, a.text, operation->shift,
          b.text);
      break;
    case SHADER_OP_SHIFT_LEFT:
    case SHADER_OP_SHIFT_RIGHT:
    case SHADER_OP_SHIFT_RIGHT_SIGNED: put_shift(writer, operation); break;
    case SHADER_OP_LOAD_CONSTANT: put_load_constant(writer, operation); break;
    case SHADER_OP_LOAD_ATTRIBUTE: put_load_attribute(writer, operation); break;
    case SHADER_OP_STORE_ATTRIBUTE: put_store_attribute(writer, operation); break;
    case SHADER_OP_INTERPOLATE: put_interpolate(writer, operation); break;
    case SHADER_OP_SAMPLE: put_sample(writer, operation); break;
    case SHADER_OP_FLOAT_COMPARE:
    case SHADER_OP_INTEGER_COMPARE:
    case SHADER_OP_INTEGER_COMPARE_SIGNED:
    case SHADER_OP_PREDICATE_LOGIC: put_comparison(writer, operation); break;
    case SHADER_OP_FLOAT_MIN_MAX:
    case SHADER_OP_INTEGER_MIN_MAX:
    case SHADER_OP_INTEGER_MIN_MAX_SIGNED: put_min_max(writer, operation); break;
    case SHADER_OP_BIT_LOGIC: put_bit_logic(writer, operation); break;
    case SHADER_OP_FLOAT_ROUND:
      put_float_operation(writer, operation, ROUNDING_TEXT[operation->rounding]);
      break;
    case SHADER_OP_FLOAT_TO_INTEGER:
    case SHADER_OP_FLOAT_TO_INTEGER_SIGNED: put_float_to_integer(writer, operation); break;
    case SHADER_OP_INTEGER_TO_FLOAT:
      put(writer, "  r%u = bitcast<u32>(f32(%s));\n", operation->destination, a.text);
      break;
    case SHADER_OP_INTEGER_TO_FLOAT_SIGNED:
      put(writer, "  r%u = bitcast<u32>(f32(bitcast<i32>(%s)));\n", operation->destination, a.text);
      break;
    case SHADER_OP_FLOAT_CHOOSE:
    case SHADER_OP_INTEGER_CHOOSE:
    case SHADER_OP_INTEGER_CHOOSE_SIGNED: put_choice(writer, operation); break;
    case SHADER_OP_SELECT:
      put(writer, "  r%u = select(%s, %s, %s);\n", operation->destination, b.text, a.text,
          predicate_text(operation->predicates[2]).text);
      break;
    case SHADER_OP_DISCARD: put(writer, "  discard;\n"); break;
    case SHADER_OP_JUMP:
      put(writer, "  next = 0x%xu;\n",
          operation->offset | (operation->offset <= writer->block ? AGAIN : 0u));
      break;
  }
}

static void put_operation(Writer *writer, const Shader_Operation *operation) {
  if (!has_effect(writer, operation)) return;
  const bool conditional = !is_always(operation->only_if);
  if (conditional) put(writer, "  if (%s) {\n", predicate_text(operation->only_if).text);
  put_effect(writer, operation);
  if (conditional) put(writer, "  }\n");
}

/* What WGSL would refuse: see the header. */
static bool samples_apart(const Shader_Program *program) {
  if (program->stage != SHADER_STAGE_FRAGMENT) return false;
  for (uint32_t block = 0; block < program->block_count; block++) {
    const Shader_Block *at = &program->blocks[block];
    bool apart = at->guarded;
    for (uint32_t i = 0; i < program->loop_count; i++) {
      apart |= block >= program->loops[i].first && block <= program->loops[i].last;
    }
    for (uint32_t i = 0; i < at->operation_count; i++) {
      const Shader_Operation *operation = &program->operations[at->first_operation + i];
      if (operation->op == SHADER_OP_SAMPLE && (apart || !is_always(operation->only_if)) &&
          (operation->detail == SHADER_DETAIL_AUTOMATIC ||
           operation->detail == SHADER_DETAIL_BIAS)) {
        return true;
      }
    }
  }
  return false;
}

static bool uses(const Shader_Program *program, Shader_Op op) {
  for (uint32_t i = 0; i < program->operation_count; i++) {
    if (program->operations[i].op == op) return true;
  }
  return false;
}

static bool uses_any(const Shader_Program *program, const Shader_Op *ops, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (uses(program, ops[i])) return true;
  }
  return false;
}

static void put_functions(Writer *writer) {
  static const Shader_Op k_checked[] = {
      SHADER_OP_FLOAT_SQUARE_ROOT, SHADER_OP_FLOAT_INVERSE_ROOT, SHADER_OP_FLOAT_LOGARITHM,
      SHADER_OP_FLOAT_SINE,        SHADER_OP_FLOAT_COSINE,       SHADER_OP_FLOAT_EXPONENT};
  static const Shader_Op k_others[] = {
      SHADER_OP_FLOAT_COMPARE, SHADER_OP_FLOAT_CHOOSE, SHADER_OP_FLOAT_MIN_MAX,
      SHADER_OP_FLOAT_TO_INTEGER, SHADER_OP_FLOAT_TO_INTEGER_SIGNED};
  const Shader_Program *program = writer->program;
  const bool is_checked = uses_any(program, k_checked, sizeof(k_checked) / sizeof(k_checked[0]));
  if (is_checked || uses_any(program, k_others, sizeof(k_others) / sizeof(k_others[0]))) {
    put(writer, "fn is_nan(bits: u32) -> bool { return (bits & 0x7fffffffu) > 0x7f800000u; }\n");
  }
  if (is_checked) { /* a constant NaN is an error */
    put(writer, "fn not_a_number(bits: u32) -> f32 { return bitcast<f32>(bits | 0x7fc00000u); }\n");
  }
  for (size_t i = 0; i < sizeof(FUNCTIONS) / sizeof(FUNCTIONS[0]); i++) {
    if (uses(program, FUNCTIONS[i].op)) put(writer, "%s", FUNCTIONS[i].text);
  }
}

static void put_predicate_variables(Writer *writer) {
  bool used[SHADER_PREDICATE_COUNT + 1] = {false}, sets = false;
  for (uint32_t i = 0; i < writer->program->operation_count; i++) {
    const Shader_Operation *operation = &writer->program->operations[i];
    used[operation->only_if.number] = true;
    used[operation->predicate_destination] = true;
    used[operation->predicate_destination_not] = true;
    for (uint32_t k = 0; k < 3; k++) used[operation->predicates[k].number] = true;
    sets |= sets_predicates(operation);
  }
  if (sets) put(writer, "  var test = false;\n  var other = false;\n");
  for (uint32_t i = 0; i < SHADER_PREDICATE_COUNT; i++) {
    if (used[i]) put(writer, "  var p%u = false;\n", i);
  }
}

static void put_registers(Writer *writer) {
  const Shader_Program *program = writer->program;
  bool used[REGISTER_COUNT] = {false};
  for (uint32_t i = 0; i < program->operation_count; i++) {
    const Shader_Operation *operation = &program->operations[i];
    const bool samples = operation->op == SHADER_OP_SAMPLE;
    for (uint32_t k = 0; k < operation->count; k++) {
      const uint32_t to = samples ? sample_register(operation, k) : operation->destination + k;
      if (to < REGISTER_COUNT) used[to] = true;
    }
    for (uint32_t k = 0; k < sizeof(operation->sources) / sizeof(operation->sources[0]); k++) {
      const Shader_Operand *source = &operation->sources[k];
      if (source->kind == SHADER_OPERAND_REGISTER) used[source->value % REGISTER_COUNT] = true;
    }
  }
  for (uint32_t i = 0; i < COMPONENTS && program->color_outputs != 0; i++) used[i] = true;
  put(writer, "  var rz = 0u;\n  var at = 0u;\n");
  if (program->texture_count > 0) put(writer, "  var texel = vec4<f32>();\n");
  for (uint32_t i = 0; i < SHADER_REGISTER_ZERO; i++) {
    if (used[i]) put(writer, "  var r%u = 0u;\n", i);
  }
}

static void put_constant_buffers(Writer *writer) {
  const Shader_Program *program = writer->program;
  for (uint32_t i = 0; i < SHADER_CONSTANT_BUFFER_COUNT; i++) {
    const uint32_t bytes = writer->shape->constant_bytes[i];
    if ((program->constant_buffers >> i & 1u) == 0 || bytes == 0) continue;
    put(writer, "@group(%u) @binding(%u) var<uniform> c%u: array<vec4<u32>, %u>;\n",
        program->stage == SHADER_STAGE_VERTEX ? 1u : 2u, i, i, bytes / VECTOR_BYTES);
    put(writer,
        "fn read_c%u(at: u32) -> u32 {\n  if (at >= %uu) { return 0u; }\n"
        "  return c%u[at >> 4u][(at >> 2u) & 3u];\n}\n",
        i, bytes, i);
  }
}

static void put_textures(Writer *writer) {
  const uint32_t stage = writer->program->stage;
  for (uint32_t i = 0; i < writer->program->texture_count; i++) {
    put(writer,
        "@group(%u) @binding(%u) var t%u: texture_2d<f32>;\n"
        "@group(%u) @binding(%u) var s%u: sampler;\n",
        WGSL_TEXTURE_GROUP, WGSL_TEXTURE_BINDING(stage, i), i, WGSL_TEXTURE_GROUP,
        WGSL_SAMPLER_BINDING(stage, i), i);
  }
}

static void put_varyings(Writer *writer) {
  put(writer, "struct Varyings {\n  @builtin(position) position: vec4<f32>,\n");
  uint32_t location = 0;
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    const uint8_t interpolation = writer->shape->varyings[i];
    if (interpolation == SHADER_INTERPOLATION_NONE) continue;
    put(writer, "  @location(%u) ", location++);
    switch ((Shader_Interpolation)interpolation) {
      case SHADER_INTERPOLATION_FLAT: put(writer, "@interpolate(flat) v%u: vec4<u32>,\n", i); break;
      case SHADER_INTERPOLATION_LINEAR:
        put(writer, "@interpolate(linear) v%u: vec4<f32>,\n", i);
        break;
      default: put(writer, "v%u: vec4<f32>,\n", i); break;
    }
  }
  put(writer, "}\n");
}

static void put_vertex_inputs(Writer *writer) {
  static const char *const TYPES[] = {
      [WGSL_INPUT_FLOAT] = "f32", [WGSL_INPUT_SIGNED] = "i32", [WGSL_INPUT_UNSIGNED] = "u32"};
  put(writer, "struct Inputs {\n  @builtin(vertex_index) vertex_index: u32,\n"
              "  @builtin(instance_index) instance_index: u32,\n");
  uint32_t location = 0;
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    if ((writer->shape->inputs >> i & 1u) == 0) continue;
    put(writer, "  @location(%u) a%u: vec4<%s>,\n", location++, i,
        TYPES[writer->shape->input_types[i]]);
  }
  put(writer, "}\n");
}

static void put_body(Writer *writer) {
  put_registers(writer);
  put_predicate_variables(writer);
  const Shader_Program *program = writer->program;
  if (program->block_count > 1) put(writer, "  var next = 0u;\n");
  for (uint32_t block = 0; block < program->block_count; block++) {
    const Shader_Block *at = &program->blocks[block];
    writer->block = block;
    for (uint32_t i = 0; i < program->loop_count; i++) {
      if (program->loops[i].first == block) put(writer, "  loop {\n");
    }
    if (at->guarded) put(writer, "  if (next <= %uu) {\n", block);
    for (uint32_t i = 0; i < at->operation_count; i++) {
      put_operation(writer, &program->operations[at->first_operation + i]);
    }
    if (at->guarded) put(writer, "  }\n");
    for (uint32_t i = program->loop_count; i-- > 0;) { /* inner ones first */
      if (program->loops[i].last != block) continue;
      put(writer, "  if (next != 0x%xu) { break; }\n  next = 0u;\n  }\n",
          program->loops[i].first | AGAIN);
    }
  }
}

static void put_vertex_program(Writer *writer) {
  put(writer, "struct Environment { scale: vec4<f32>, offset: vec4<f32> }\n"
              "@group(0) @binding(0) var<uniform> environment: Environment;\n");
  put_vertex_inputs(writer);
  put(writer, "@vertex fn vertex(in: Inputs) -> Varyings {\n"
              "  var position = vec4<u32>(0u, 0u, 0u, 0x3f800000u);\n");
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    if (writer->shape->varyings[i] != SHADER_INTERPOLATION_NONE) {
      put(writer, "  var o%u = vec4<u32>(0u, 0u, 0u, 0x3f800000u);\n", i);
    }
  }
  put_body(writer);
  put(writer, "  let clip = bitcast<vec4<f32>>(position);\n  var out: Varyings;\n"
              "  out.position = clip * environment.scale + clip.w * environment.offset;\n");
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    const uint8_t interpolation = writer->shape->varyings[i];
    if (interpolation == SHADER_INTERPOLATION_NONE) continue;
    put(writer, interpolation == SHADER_INTERPOLATION_FLAT ? "  out.v%u = o%u;\n"
                                                           : "  out.v%u = bitcast<vec4<f32>>(o%u);\n",
        i, i);
  }
  put(writer, "  return out;\n}\n");
}

static void put_fragment_program(Writer *writer) {
  const bool colored = writer->program->color_outputs != 0;
  put(writer, "@fragment fn fragment(in: Varyings)%s {\n",
      colored ? " -> @location(0) vec4<f32>" : "");
  put_body(writer);
  if (colored) put(writer, "  return bitcast<vec4<f32>>(vec4<u32>(r0, r1, r2, r3));\n");
  put(writer, "}\n");
}

static bool shape_is_valid(const Wgsl_Interface *shape, bool *too_many) {
  uint32_t inputs = 0, varyings = 0;
  for (uint32_t i = 0; i < SHADER_GENERIC_COUNT; i++) {
    if (shape->input_types[i] > WGSL_INPUT_UNSIGNED ||
        shape->varyings[i] > SHADER_INTERPOLATION_LINEAR) {
      return false;
    }
    inputs += shape->inputs >> i & 1u;
    varyings += shape->varyings[i] != SHADER_INTERPOLATION_NONE;
  }
  for (uint32_t i = 0; i < SHADER_CONSTANT_BUFFER_COUNT; i++) {
    if (shape->constant_bytes[i] % VECTOR_BYTES != 0 ||
        shape->constant_bytes[i] > SHADER_CONSTANT_BUFFER_MAX_BYTES) {
      return false;
    }
  }
  for (uint32_t i = 0; i < SHADER_TEXTURE_COUNT; i++) {
    for (uint32_t k = 0; k < COMPONENTS; k++) {
      if (shape->textures[i].swizzle[k] > TEXTURE_SWIZZLE_ONE) return false;
    }
    if (shape->textures[i].lod_bias < -MAX_LOD_BIAS || shape->textures[i].lod_bias > MAX_LOD_BIAS) {
      return false;
    }
  }
  *too_many = inputs > WGSL_MAX_LOCATIONS || varyings > WGSL_MAX_LOCATIONS;
  return true;
}

Error wgsl_write(const Shader_Program *program, const Wgsl_Interface *shape, char *out,
                 uint32_t capacity, uint32_t *out_bytes) {
  bool too_many = false;
  if (program == NULL || shape == NULL || out == NULL || out_bytes == NULL || capacity == 0 ||
      !shape_is_valid(shape, &too_many)) {
    return ERR(RESULT_INVALID_ARGUMENT, "no program or no interface to write a shader for");
  }
  if (too_many) return ERR(RESULT_NOT_IMPLEMENTED, "more shader locations than WebGPU promises");
  Writer writer = {.program = program, .shape = shape, .out = out, .capacity = capacity};
  if (samples_apart(program)) put(&writer, "diagnostic(off, derivative_uniformity);\n");
  put_functions(&writer);
  put_constant_buffers(&writer);
  put_textures(&writer);
  put_varyings(&writer);
  if (program->stage == SHADER_STAGE_VERTEX) {
    put_vertex_program(&writer);
  } else {
    put_fragment_program(&writer);
  }
  if (writer.invalid) return ERR(RESULT_INVALID_ARGUMENT, "a varying that no one writes");
  if (writer.full) return ERR(RESULT_OUT_OF_MEMORY, "the shader's text is too long");
  *out_bytes = writer.bytes;
  return OK;
}
