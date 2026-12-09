/**
 * The A64 interpreter backend (docs/DESIGN.md sections 8 and 10): fetch,
 * decode through the shared generated decoder (cpu/a64/decoder.h), execute.
 * The reference execution path on every platform until a JIT reaches
 * coverage. Every guest memory access goes through the vmm (section 5).
 *
 * CPU_BACKEND_INTERPRETER is declared in cpu.h; this header exists so tests
 * and integration code can include the backend explicitly, like noop.h.
 */
#ifndef SWITCH_CPU_BACKENDS_INTERPRETER_H
#define SWITCH_CPU_BACKENDS_INTERPRETER_H

#include "cpu/cpu.h"

/* Size of the data-cache-zero block DC ZVA clears, and the DCZID_EL0 value
 * that advertises it (log2 of the block size in 4-byte words). */
#define INTERPRETER_DC_ZVA_BLOCK_BYTES 64u
#define INTERPRETER_DCZID_EL0_VALUE 4u

#endif /* SWITCH_CPU_BACKENDS_INTERPRETER_H */
