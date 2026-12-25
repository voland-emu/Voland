/**
 * Pushbuffers: the words a program gives a GPU channel, turned into method
 * writes. See docs/DESIGN.md section 13 ("CPU<->GPU split").
 *
 * A submission is a list of GPFIFO entries, each naming a segment of words.
 * Segments hold headers followed by data; a method is one register write:
 * (subchannel, register, value).
 *
 * The parser takes one word at a time and keeps its place in between,
 * because a header's data may lie in the next segment: deko3d puts an
 * indirect draw's parameters there. It touches no memory and knows no
 * engine.
 *
 * Looking at a word and moving past it are two calls, so a method that has
 * to wait (a semaphore, a full command ring) is offered again unchanged.
 *
 * Field layouts from NVIDIA's published clb06f.h (open-gpu-doc, MIT). In use
 * they agree with libnx and deko3d.
 */
#ifndef SWITCH_GPU_PUSH_BUFFER_H
#define SWITCH_GPU_PUSH_BUFFER_H

#include <stdbool.h>
#include <stdint.h>

/* A GPFIFO entry, decoded. */
typedef struct Push_Buffer_Segment {
  uint64_t gpu_va;     /* bits [2:40) of the entry; word-aligned */
  uint32_t word_count; /* bits [42:63); 0: a control entry, nothing to read */
  /* Bit 63, SYNC: do not fetch this segment before the ones ahead of it have
   * been processed. Voland always reads a segment when it gets to it, so
   * this changes nothing. */
  bool sync;
} Push_Buffer_Segment;

Push_Buffer_Segment push_buffer_decode_entry(uint64_t entry);

#define PUSH_BUFFER_SUBCHANNELS 8u
#define PUSH_BUFFER_METHOD_COUNT 0x1000u /* registers per subchannel, in words */

typedef struct Push_Buffer_Method {
  uint32_t subchannel;
  uint32_t method; /* word index: NVIDIA's byte offset / 4 */
  uint32_t value;
} Push_Buffer_Method;

typedef enum Push_Buffer_Mode {
  PUSH_BUFFER_INCREASING = 0, /* each word goes to the next register */
  PUSH_BUFFER_NON_INCREASING, /* every word goes to the same one */
  PUSH_BUFFER_INCREASE_ONCE,  /* the first to one, the rest to the next */
} Push_Buffer_Mode;

/* All zero: between commands. */
typedef struct Push_Buffer_Parser {
  uint32_t remaining; /* data words the current header still expects */
  uint32_t subchannel;
  uint32_t method;
  Push_Buffer_Mode mode;
} Push_Buffer_Parser;

typedef enum Push_Buffer_Step {
  PUSH_BUFFER_STEP_NONE = 0,    /* a header, or a no-op: nothing to do */
  PUSH_BUFFER_STEP_METHOD,      /* *out is a method: a data word, or an immediate header */
  PUSH_BUFFER_STEP_END_SEGMENT, /* skip the rest of the segment */
  PUSH_BUFFER_STEP_INVALID,     /* not a header this GPU has: skip the word */
} Push_Buffer_Step;

/* What `word` is, given what came before. Changes nothing. */
Push_Buffer_Step push_buffer_peek(const Push_Buffer_Parser *parser, uint32_t word,
                                  Push_Buffer_Method *out);
/* Moves past `word`. */
void push_buffer_accept(Push_Buffer_Parser *parser, uint32_t word);

#endif /* SWITCH_GPU_PUSH_BUFFER_H */
