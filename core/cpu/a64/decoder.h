/**
 * The A64 decoder interface. `a64_decode` and the metadata tables are
 * generated (gen/a64_decode.c); everything else about the A64 front end
 * (record layout, aux encodings) is in insn.h. See WASM_JIT.md J3, J15.
 */
#ifndef SWITCH_CPU_A64_DECODER_H
#define SWITCH_CPU_A64_DECODER_H

#include <stdbool.h>
#include <stdint.h>

#include "cpu/a64/insn.h"

/* Decodes one instruction word. Returns false for an encoding that is
 * unallocated or not implemented yet (the caller raises the undefined
 * instruction exit); `*out` is untouched then. Total: every 32-bit word
 * either decodes or is rejected, nothing traps or asserts. */
bool a64_decode(uint32_t word, A64_Insn *out);

/* Per-form metadata, indexed by A64_Op. */
extern const A64_Op_Info A64_OP_INFO[A64_OP_COUNT];

/* Form names ("ADD_IMM_X"), for tests, traces and the debugger. */
extern const char *const A64_OP_NAMES[A64_OP_COUNT];

static inline const A64_Op_Info *a64_op_info(uint16_t op) {
  return &A64_OP_INFO[op < A64_OP_COUNT ? op : A64_OP_INVALID];
}

static inline const char *a64_op_name(uint16_t op) {
  return A64_OP_NAMES[op < A64_OP_COUNT ? op : A64_OP_INVALID];
}

#endif /* SWITCH_CPU_A64_DECODER_H */
