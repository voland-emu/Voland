/**
 * Maxwell shader programs: microcode in, a flat list of operations out. See
 * docs/DESIGN.md section 13 ("Shader pipeline"). backends/wgsl.h turns the
 * list into a shader the renderer can compile.
 *
 * A program is an 80-byte header (NVIDIA's Shader Program Header, version 3)
 * and 64-bit instructions, three after each word of scheduling hints, which
 * do not matter here. The header says what the program reads and writes.
 *
 * So far: vertex and fragment programs with arithmetic, bit logic, number
 * conversions, comparisons, predicates, branches, loops, discard and
 * two-dimensional textures. Everything not in Shader_Op is
 * RESULT_NOT_IMPLEMENTED: the draw is then skipped, never drawn wrongly.
 *
 * Control flow. Only instructions that can be reached are decoded. They are
 * cut into blocks, in the order of their addresses, and every jump is made
 * one operation, SHADER_OP_JUMP, at the end of its block. Shading languages
 * have no goto, so the list also says how to do without:
 *   - a forward jump skips blocks. A block that some jump can pass is
 *     `guarded`: it runs only if no jump is under way past it;
 *   - a backward jump goes round a loop, a range of blocks that is run again
 *     as a whole. Loops are nested or apart, never crossing.
 * This works for any jumps, also into the middle of a loop, and keeps the
 * guest's instructions once each and in order.
 *
 * SSY, PBK and PCNT push an address; SYNC, BRK and CONT pop it and go there.
 * Each of these must have one known target: the same stack on every way to an
 * instruction. BRK drops SSY and PCNT entries above its own, CONT drops SSY
 * entries. A jump to a word of hints goes to the instruction behind it. Not
 * taken: calls, indexed and absolute jumps, jumps that a condition code
 * decides, a jump out of the program, and a loop that no path leaves, which
 * would hang the host's GPU.
 *
 * Sine, cosine and exponent. The hardware first brings the operand into a
 * format of its own (RRO), which only the function itself (MUFU) understands.
 * Here RRO is a MOVE and the function takes the plain number, so a program that
 * did anything else with RRO's result would get the wrong one.
 *
 * Textures. TEX and TEXS name a texture by where its handle is: a word of a
 * constant buffer, which one the channel says, not the program. Only the word's
 * offset is known here, so `textures` lists offsets. Not taken: other
 * dimensions, layers, depth comparison, offsets in texels, a handle from a
 * register, 16-bit results, texel fetches, gathers, size queries and
 * derivatives of the program's own.
 *
 * Encodings are from envytools (envydis/gm107.c, MIT) and NVIDIA's
 * open-gpu-doc (cla097sph.h, MIT). Pure: bytes in, structs out, no guest
 * memory and no allocation. Any bytes are safe input.
 */
#ifndef SWITCH_GPU_SHADER_DECOMPILER_H
#define SWITCH_GPU_SHADER_DECOMPILER_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"

/* Part of any cache's key: bumped when the output can change. */
#define SHADER_DECOMPILER_VERSION 7u

#define SHADER_HEADER_BYTES 80u
/* The most of a program that is looked at, header included. */
#define SHADER_MAX_BYTES (64u * 1024u)
#define SHADER_MAX_OPERATIONS 2048u
#define SHADER_MAX_BLOCKS 512u
#define SHADER_MAX_LOOPS 64u
#define SHADER_REGISTER_ZERO 255u /* reads 0, writes go nowhere */
#define SHADER_PREDICATE_COUNT 7u
#define SHADER_PREDICATE_TRUE 7u /* reads true, writes go nowhere */
#define SHADER_GENERIC_COUNT 32u /* four-component inputs and outputs */
#define SHADER_CONSTANT_BUFFER_COUNT 18u
/* Where inputs and outputs are, in bytes: four words each, a word for the
 * two indices. A fragment program reads 1 / w as the position's w. */
#define SHADER_ATTRIBUTE_POSITION 0x70u
#define SHADER_ATTRIBUTE_GENERIC 0x80u
#define SHADER_ATTRIBUTE_INSTANCE_INDEX 0x2F8u
#define SHADER_ATTRIBUTE_VERTEX_INDEX 0x2FCu
#define SHADER_CONSTANT_BUFFER_MAX_BYTES (64u * 1024u)
#define SHADER_TEXTURE_COUNT 16u /* per program; what every WebGPU device has */

typedef enum Shader_Stage {
  SHADER_STAGE_VERTEX = 0,
  SHADER_STAGE_FRAGMENT = 1,
  SHADER_STAGE_COUNT = 2,
} Shader_Stage;

typedef enum Shader_Op {
  SHADER_OP_MOVE = 0,        /* d = a; modifiers as for floats */
  SHADER_OP_FLOAT_ADD,       /* d = a + b */
  SHADER_OP_FLOAT_MULTIPLY,  /* d = a * b */
  SHADER_OP_FLOAT_FUSED,     /* d = a * b + c */
  SHADER_OP_FLOAT_RECIPROCAL,
  SHADER_OP_FLOAT_INVERSE_ROOT,
  SHADER_OP_FLOAT_SQUARE_ROOT,
  SHADER_OP_FLOAT_SINE, /* radians */
  SHADER_OP_FLOAT_COSINE,
  SHADER_OP_FLOAT_EXPONENT,  /* 2 to the a */
  SHADER_OP_FLOAT_LOGARITHM, /* to base 2 */
  SHADER_OP_INTEGER_ADD,         /* d = a + b */
  SHADER_OP_INTEGER_SHIFT_ADD,   /* d = (a << shift) + b */
  SHADER_OP_SHIFT_LEFT,          /* d = a << b; 32 and above give 0 */
  SHADER_OP_SHIFT_RIGHT,         /* the same */
  SHADER_OP_SHIFT_RIGHT_SIGNED,  /* 32 and above give the sign */
  /* XMAD: d = ((a * b) << shift) + c, then `merge`. Each of a and b is one half
   * of its source, c can be. Three of them make a 32-bit product. */
  SHADER_OP_INTEGER_HALF_MULTIPLY_ADD,
  /* d = predicate c ? min(a, b) : max(a, b). Floats: if one is NaN, the other. */
  SHADER_OP_FLOAT_MIN_MAX,
  SHADER_OP_INTEGER_MIN_MAX,
  SHADER_OP_INTEGER_MIN_MAX_SIGNED,
  SHADER_OP_BIT_LOGIC,   /* d = a `logic` b; p = d `compare` 0, unsigned */
  SHADER_OP_FLOAT_ROUND, /* d = a, a whole number as `rounding` says */
  /* `rounding`, then the nearest integer there is; NaN gives 0. */
  SHADER_OP_FLOAT_TO_INTEGER,
  SHADER_OP_FLOAT_TO_INTEGER_SIGNED,
  SHADER_OP_INTEGER_TO_FLOAT, /* the nearest float */
  SHADER_OP_INTEGER_TO_FLOAT_SIGNED,
  /* d = (c ? 0) ? a : b, with `compare` for the first "?" */
  SHADER_OP_FLOAT_CHOOSE,
  SHADER_OP_INTEGER_CHOOSE,
  SHADER_OP_INTEGER_CHOOSE_SIGNED,
  SHADER_OP_LOAD_CONSTANT,       /* `count` words of buffer `buffer`, from a + offset */
  SHADER_OP_LOAD_ATTRIBUTE,      /* `count` words, from byte `offset` of the inputs */
  SHADER_OP_STORE_ATTRIBUTE,     /* `count` words from register `destination` on */
  SHADER_OP_INTERPOLATE,         /* d = input at `offset`; times a for perspective */
  SHADER_OP_SAMPLE, /* texture number `buffer` at (a, b); c as `detail` says */
  /* p = (a ? b) logic c, and q = !(a ? b) logic c, with `compare` for "?";
   * d = p ? `true_value` : 0 */
  SHADER_OP_FLOAT_COMPARE,
  SHADER_OP_INTEGER_COMPARE,
  SHADER_OP_INTEGER_COMPARE_SIGNED,
  SHADER_OP_PREDICATE_LOGIC, /* p = (a logic_first b) logic c, q = !(a logic_first b) logic c */
  SHADER_OP_SELECT,          /* d = predicate c ? a : b */
  SHADER_OP_DISCARD, /* fragment: writes nothing, but runs on, as its neighbors may need it */
  SHADER_OP_JUMP,    /* go on at block `offset`; EXIT is one to block_count */
} Shader_Op;

/* What a comparison takes as true: any of these, the hardware's numbers. */
typedef enum Shader_Compare {
  SHADER_COMPARE_LESS = 1u << 0,
  SHADER_COMPARE_EQUAL = 1u << 1,
  SHADER_COMPARE_GREATER = 1u << 2,
  SHADER_COMPARE_UNORDERED = 1u << 3, /* floats: one is NaN */
} Shader_Compare;

typedef enum Shader_Logic {
  SHADER_LOGIC_AND = 0,
  SHADER_LOGIC_OR,
  SHADER_LOGIC_XOR,
  SHADER_LOGIC_COUNT,
} Shader_Logic;

typedef enum Shader_Rounding { /* the hardware's numbers */
  SHADER_ROUNDING_NEAREST = 0, /* halves to the even one */
  SHADER_ROUNDING_DOWN,
  SHADER_ROUNDING_UP,
  SHADER_ROUNDING_TO_ZERO,
} Shader_Rounding;

/* What HALF_MULTIPLY_ADD does with b's low half, whichever half it multiplied. */
typedef enum Shader_Merge {
  SHADER_MERGE_NONE = 0,
  SHADER_MERGE_ADD,    /* d = d + (b << 16) */
  SHADER_MERGE_INSERT, /* d = (d & 0xFFFF) | (b << 16) */
} Shader_Merge;

/* A predicate that is read. */
typedef struct Shader_Predicate {
  uint8_t number; /* or SHADER_PREDICATE_TRUE */
  bool negate;
} Shader_Predicate;

typedef enum Shader_Operand_Kind {
  SHADER_OPERAND_NONE = 0,
  SHADER_OPERAND_REGISTER,
  SHADER_OPERAND_IMMEDIATE, /* 32 bits, as they are after `absolute` and `negate` */
  SHADER_OPERAND_CONSTANT,  /* a word of a constant buffer */
} Shader_Operand_Kind;

typedef enum Shader_Half {
  SHADER_HALF_BOTH = 0, /* all 32 bits */
  SHADER_HALF_LOW,
  SHADER_HALF_HIGH,
  SHADER_HALF_LOW_SIGNED,
  SHADER_HALF_HIGH_SIGNED,
} Shader_Half;

typedef struct Shader_Operand {
  uint8_t kind;   /* Shader_Operand_Kind */
  uint8_t buffer; /* CONSTANT */
  bool absolute;  /* taken before `negate` */
  bool negate;    /* as the operation's type has it */
  bool invert;    /* BIT_LOGIC: every bit */
  uint8_t half;   /* Shader_Half; HALF_MULTIPLY_ADD only */
  uint32_t value; /* register number, bits, or byte offset */
} Shader_Operand;

/* Which mip level SHADER_OP_SAMPLE takes. */
typedef enum Shader_Detail {
  SHADER_DETAIL_AUTOMATIC = 0, /* from the neighboring pixels; level 0 in a vertex program */
  SHADER_DETAIL_BIAS,          /* automatic, plus c */
  SHADER_DETAIL_LEVEL,         /* c */
  SHADER_DETAIL_ZERO,          /* level 0 */
} Shader_Detail;

typedef struct Shader_Operation {
  uint8_t op; /* Shader_Op */
  Shader_Predicate only_if; /* else the operation does nothing */
  uint8_t destination;
  bool saturate; /* clamp the result to [0, 1] */
  bool wrap;     /* a shift's amount counts modulo 32 */
  uint8_t count; /* registers, 1 to 4 */
  uint8_t buffer;
  uint8_t shift;
  /* SAMPLE. The `count` components in the mask go, in order, to `destination`,
   * the one after it, `destination_high`, and the one after that. Either pair
   * can be SHADER_REGISTER_ZERO: then its components are dropped. No source
   * changes before all are read. */
  uint8_t components; /* bit 0 is red */
  uint8_t destination_high;
  uint8_t detail; /* Shader_Detail */
  /* Comparisons and logic. Both results are found before either is written.
   * They never go to the same predicate, unless that is
   * SHADER_PREDICATE_TRUE. */
  uint8_t compare;     /* Shader_Compare bits: none is never, all is always */
  uint8_t logic_first; /* Shader_Logic */
  uint8_t logic;
  uint8_t predicate_destination, predicate_destination_not; /* p and q */
  uint32_t true_value; /* comparisons: all ones, or 1.0 */
  uint8_t rounding;    /* Shader_Rounding */
  uint8_t merge;       /* Shader_Merge */
  /* a, b, c; comparisons, SELECT and MIN_MAX have only c. Unused ones are
   * SHADER_PREDICATE_TRUE. */
  Shader_Predicate predicates[3];
  uint32_t offset;
  Shader_Operand sources[3];
} Shader_Operation;

/* Operations that run one after another. A JUMP is always the last. */
typedef struct Shader_Block {
  uint16_t first_operation, operation_count;
  bool guarded; /* a jump can pass it */
} Shader_Block;

/* Blocks `first` to `last`, run again after a JUMP to `first` from inside. */
typedef struct Shader_Loop {
  uint16_t first, last;
} Shader_Loop;

typedef enum Shader_Interpolation {
  SHADER_INTERPOLATION_NONE = 0, /* not read */
  SHADER_INTERPOLATION_FLAT,
  SHADER_INTERPOLATION_PERSPECTIVE,
  SHADER_INTERPOLATION_LINEAR, /* in screen space */
} Shader_Interpolation;

typedef struct Shader_Program {
  uint32_t stage; /* Shader_Stage */
  /* Up to the end of the last instruction looked at, header included: what a
   * cache compares. Also set after RESULT_NOT_IMPLEMENTED. */
  uint32_t bytes;
  uint32_t operation_count;
  Shader_Operation operations[SHADER_MAX_OPERATIONS];
  uint32_t block_count; /* 1 for a program that only ever runs straight down */
  Shader_Block blocks[SHADER_MAX_BLOCKS];
  uint32_t loop_count; /* by `first`, no two the same: an outer loop before its inner ones */
  Shader_Loop loops[SHADER_MAX_LOOPS];

  /* What it uses. Component masks: bit 0 is x. */
  uint8_t generic_inputs[SHADER_GENERIC_COUNT];
  uint8_t generic_outputs[SHADER_GENERIC_COUNT];     /* vertex */
  uint8_t interpolation[SHADER_GENERIC_COUNT];       /* fragment: Shader_Interpolation */
  uint8_t color_outputs;                             /* fragment, target 0 */
  bool reads_vertex_index, reads_instance_index;
  bool reads_position;                               /* fragment */
  uint32_t constant_buffers;                         /* bit per buffer */
  /* Bytes needed of each: up to the last one read, or all that is bound
   * (SHADER_CONSTANT_BUFFER_MAX_BYTES) if a register picks the offset. */
  uint32_t constant_bytes[SHADER_CONSTANT_BUFFER_COUNT];
  /* Byte offsets of the handles, each once, in the order the program first
   * samples them. */
  uint32_t texture_count;
  uint32_t textures[SHADER_TEXTURE_COUNT];

  /* After RESULT_NOT_IMPLEMENTED, for the log. */
  uint32_t failed_offset;
  uint64_t failed_word;
} Shader_Program;

/* Decodes the program at the start of `bytes`, which is a multiple of 8 and
 * may run on past the program's end. `out` is large: not for the stack.
 *   RESULT_INVALID_ARGUMENT  not a header of `stage`, or it runs past `size`
 *   RESULT_NOT_IMPLEMENTED   it uses what is not supported, or more than
 *                            SHADER_TEXTURE_COUNT textures: failed_*
 *   RESULT_OUT_OF_MEMORY     more than SHADER_MAX_OPERATIONS, _BLOCKS or _LOOPS,
 *                            or over 254 different addresses pushed */
Error shader_decompile(Shader_Stage stage, const uint8_t *bytes, uint32_t size,
                       Shader_Program *out);

#endif /* SWITCH_GPU_SHADER_DECOMPILER_H */
