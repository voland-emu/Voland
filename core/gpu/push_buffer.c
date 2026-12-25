#include "gpu/push_buffer.h"

/* GPFIFO entry, high word. */
#define ENTRY_ADDRESS_LOW_MASK 0xFFFFFFFCu
#define ENTRY_ADDRESS_HIGH_MASK 0xFFu
#define ENTRY_COUNT_SHIFT 10u
#define ENTRY_COUNT_MASK 0x1FFFFFu
#define ENTRY_SYNC_SHIFT 31u

/* Method header. */
#define HEADER_OPCODE_SHIFT 29u
#define HEADER_COUNT_SHIFT 16u
#define HEADER_COUNT_MASK 0x1FFFu /* also the immediate value */
#define HEADER_SUBCHANNEL_SHIFT 13u
#define HEADER_SUBCHANNEL_MASK 0x7u
#define HEADER_METHOD_MASK (PUSH_BUFFER_METHOD_COUNT - 1u)
/* Opcodes 0 and 2 have a second opcode and, for methods, an older layout. */
#define HEADER_TERTIARY_SHIFT 16u
#define HEADER_TERTIARY_MASK 0x3u
#define HEADER_OLD_COUNT_SHIFT 18u
#define HEADER_OLD_COUNT_MASK 0x7FFu
#define HEADER_OLD_METHOD_SHIFT 2u
#define HEADER_OLD_METHOD_MASK 0x7FFu

typedef enum Header_Opcode {
  OPCODE_OLD_INCREASING = 0,
  OPCODE_INCREASING = 1,
  OPCODE_OLD_NON_INCREASING = 2,
  OPCODE_NON_INCREASING = 3,
  OPCODE_IMMEDIATE = 4,
  OPCODE_INCREASE_ONCE = 5,
  OPCODE_RESERVED = 6,
  OPCODE_END_SEGMENT = 7,
} Header_Opcode;

Push_Buffer_Segment push_buffer_decode_entry(uint64_t entry) {
  const uint32_t low = (uint32_t)entry;
  const uint32_t high = (uint32_t)(entry >> 32);
  return (Push_Buffer_Segment){
      .gpu_va = (uint64_t)(high & ENTRY_ADDRESS_HIGH_MASK) << 32 | (low & ENTRY_ADDRESS_LOW_MASK),
      .word_count = high >> ENTRY_COUNT_SHIFT & ENTRY_COUNT_MASK,
      .sync = (high >> ENTRY_SYNC_SHIFT) != 0,
  };
}

static Header_Opcode opcode_of(uint32_t header) {
  return (Header_Opcode)(header >> HEADER_OPCODE_SHIFT);
}

static uint32_t subchannel_of(uint32_t header) {
  return header >> HEADER_SUBCHANNEL_SHIFT & HEADER_SUBCHANNEL_MASK;
}

static uint32_t tertiary_of(uint32_t header) {
  return header >> HEADER_TERTIARY_SHIFT & HEADER_TERTIARY_MASK;
}

Push_Buffer_Step push_buffer_peek(const Push_Buffer_Parser *parser, uint32_t word,
                                  Push_Buffer_Method *out) {
  if (parser->remaining > 0) {
    *out = (Push_Buffer_Method){
        .subchannel = parser->subchannel, .method = parser->method, .value = word};
    return PUSH_BUFFER_STEP_METHOD;
  }
  switch (opcode_of(word)) {
    case OPCODE_IMMEDIATE:
      *out = (Push_Buffer_Method){.subchannel = subchannel_of(word),
                                  .method = word & HEADER_METHOD_MASK,
                                  .value = word >> HEADER_COUNT_SHIFT & HEADER_COUNT_MASK};
      return PUSH_BUFFER_STEP_METHOD;
    case OPCODE_END_SEGMENT: return PUSH_BUFFER_STEP_END_SEGMENT;
    case OPCODE_RESERVED: return PUSH_BUFFER_STEP_INVALID;
    case OPCODE_OLD_NON_INCREASING:
      return tertiary_of(word) == 0 ? PUSH_BUFFER_STEP_NONE : PUSH_BUFFER_STEP_INVALID;
    case OPCODE_OLD_INCREASING: /* the others choose among several GPUs: nothing here */
    case OPCODE_INCREASING:
    case OPCODE_NON_INCREASING:
    case OPCODE_INCREASE_ONCE: break;
  }
  return PUSH_BUFFER_STEP_NONE;
}

static void begin(Push_Buffer_Parser *parser, uint32_t header, Push_Buffer_Mode mode) {
  *parser = (Push_Buffer_Parser){.remaining = header >> HEADER_COUNT_SHIFT & HEADER_COUNT_MASK,
                                 .subchannel = subchannel_of(header),
                                 .method = header & HEADER_METHOD_MASK,
                                 .mode = mode};
}

static void begin_old(Push_Buffer_Parser *parser, uint32_t header, Push_Buffer_Mode mode) {
  if (tertiary_of(header) != 0) return;
  *parser =
      (Push_Buffer_Parser){.remaining = header >> HEADER_OLD_COUNT_SHIFT & HEADER_OLD_COUNT_MASK,
                           .subchannel = subchannel_of(header),
                           .method = header >> HEADER_OLD_METHOD_SHIFT & HEADER_OLD_METHOD_MASK,
                           .mode = mode};
}

void push_buffer_accept(Push_Buffer_Parser *parser, uint32_t word) {
  if (parser->remaining > 0) {
    parser->remaining--;
    if (parser->mode != PUSH_BUFFER_NON_INCREASING) {
      parser->method = (parser->method + 1u) & HEADER_METHOD_MASK;
    }
    if (parser->mode == PUSH_BUFFER_INCREASE_ONCE) parser->mode = PUSH_BUFFER_NON_INCREASING;
    return;
  }
  switch (opcode_of(word)) {
    case OPCODE_OLD_INCREASING: begin_old(parser, word, PUSH_BUFFER_INCREASING); break;
    case OPCODE_INCREASING: begin(parser, word, PUSH_BUFFER_INCREASING); break;
    case OPCODE_OLD_NON_INCREASING: begin_old(parser, word, PUSH_BUFFER_NON_INCREASING); break;
    case OPCODE_NON_INCREASING: begin(parser, word, PUSH_BUFFER_NON_INCREASING); break;
    case OPCODE_INCREASE_ONCE: begin(parser, word, PUSH_BUFFER_INCREASE_ONCE); break;
    case OPCODE_IMMEDIATE:
    case OPCODE_RESERVED:
    case OPCODE_END_SEGMENT: break;
  }
}
