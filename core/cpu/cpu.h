/**
 * Abstract CPU backend interface. This is the most important abstraction
 * in the project: every backend (noop, interpreter, ballistic) implements
 * it exactly. Nothing outside backend code should care which backend is
 * active. See docs/DESIGN.md section 8.
 */
#ifndef SWITCH_CPU_CPU_H
#define SWITCH_CPU_CPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/vmm.h"

typedef struct CPU_State CPU_State;
typedef struct CPU_Backend CPU_Backend;

/* ------------------------------------------------------------------ */
/* Common architectural state, embedded by every backend. Layout is    */
/* fixed: the JIT's linear-memory register file (WASM_JIT.md J5)      */
/* pins it.                                                            */
/* ------------------------------------------------------------------ */

typedef struct CPU_Register_File {
  uint64_t x[31];  /* X0-X30; index 31 does not exist (see get_reg note) */
  uint64_t sp;
  uint64_t pc;
  uint32_t pstate; /* NZCV */
} CPU_Register_File;

typedef enum CPU_ExitReason {
  CPU_EXIT_CYCLES_ELAPSED, /* budget consumed; thread is preempted */
  CPU_EXIT_SVC,            /* svc_handler ran; thread may now be blocked */
  CPU_EXIT_HALT,           /* guest executed a halting condition */
  CPU_EXIT_BREAKPOINT,
  CPU_EXIT_FAULT,          /* MMU fault or undefined instruction */
} CPU_ExitReason;

/* ------------------------------------------------------------------ */
/* Callbacks set by the emulator core, invoked by the backend.         */
/* ------------------------------------------------------------------ */

typedef void (*CPU_SVC_Handler)(CPU_State *state, uint32_t swi, void *userdata);
typedef void (*CPU_Undefined_Handler)(CPU_State *state, uint32_t instruction, void *userdata);
typedef void (*CPU_Breakpoint_Handler)(CPU_State *state, uint64_t address, void *userdata);

/* Exclusive monitor grace cap (DESIGN.md section 7 layer 2, WASM_JIT.md J7.6):
 * once a run is more than this many cycles past its budget with the monitor
 * still open, the next check event preempts anyway and closes the monitor, so
 * a guest that takes a monitor and never stores cannot hold the scheduler.
 * Real load/store-exclusive loops are a handful of instructions. The
 * interpreter and the JIT both use this one value. */
#define CPU_EXCLUSIVE_GRACE_CYCLES 1024u

/* SIMD&FP registers V0-V31 (get_vector_register/set_vector_register). */
#define CPU_VECTOR_REGISTER_COUNT 32u
#define CPU_VECTOR_REGISTER_BYTES 16u

/* ------------------------------------------------------------------ */
/* Backend interface vtable.                                           */
/* ------------------------------------------------------------------ */

struct CPU_Backend
{
  /* Lifecycle. One CPU_State per guest thread; vmm is shared. */
  CPU_State *(*create)(VMM_Context *vmm, void *userdata);
  void (*destroy)(CPU_State *state);

  /* Execution. Runs the thread whose register file is `state` until the
   * budget of `cycle_budget` cycles (one retired instruction each) is spent.
   * The budget is tested only at check events (section 7: a taken backward
   * direct branch, or any indirect branch), so a run can overrun it by up
   * to one loop body; SVC, BRK, faults and YIELD/WFE/WFI exit sooner.
   * A check event is skipped while the exclusive monitor is open, so a
   * load-exclusive/store-exclusive window is never split, until the run is
   * more than CPU_EXCLUSIVE_GRACE_CYCLES past the budget; then the next check
   * event preempts anyway. Entering run() closes the monitor (a context
   * switch does, section 7). Never runs to completion. */
  CPU_ExitReason (*run)(CPU_State *state, uint64_t cycle_budget);
  CPU_ExitReason (*step)(CPU_State *state);

  /* Exit details, valid after run()/step() returns. */
  uint64_t (*get_fault_address)(CPU_State *state);   /* CPU_EXIT_FAULT */
  uint64_t (*get_cycles_consumed)(CPU_State *state); /* for virtual time */

  /* Virtual time (section 7): sets the state's clock to `cycles`, the
   * scheduler's virtual-time cycle count at the start of the next run() or
   * step(). Every retired instruction then advances it by one, and
   * CNTVCT_EL0 / CNTPCT_EL0 read vt_cycles_to_counter() of it
   * (common/virtual_time.h). A state the scheduler never sets counts from 0
   * at create. */
  void (*set_time_base)(CPU_State *state, uint64_t cycles);

  /* General purpose registers X0-X30 (index 0-30).
   * Index 31 is INVALID at this interface. ARM64 encoding field 31 means
   * XZR or SP depending on instruction context; that disambiguation is
   * internal to each backend's decode. SP has dedicated accessors below.
   * Backends must debug-assert index <= 30. */
  uint64_t (*get_reg)(CPU_State *state, uint8_t reg_index);
  void (*set_reg)(CPU_State *state, uint8_t reg_index, uint64_t value);

  uint64_t (*get_pc)(CPU_State *state);
  void (*set_pc)(CPU_State *state, uint64_t value);
  uint64_t (*get_sp)(CPU_State *state);
  void (*set_sp)(CPU_State *state, uint64_t value);
  uint32_t (*get_pstate)(CPU_State *state); /* NZCV */
  void (*set_pstate)(CPU_State *state, uint32_t value);

  /* Fast path for HLE. Every SVC reads/writes 6-10 registers; paying an
   * indirect call per register on the hottest HLE path is waste. Backends
   * embed CPU_Register_File as their architectural state and return a
   * pointer that is stable for the state's lifetime. HLE reads regs->x[8]
   * directly. The accessors above remain for the debugger and tests. */
  CPU_Register_File *(*get_register_file)(CPU_State *state);

  /* SIMD&FP registers V0-V31. One register is CPU_VECTOR_REGISTER_BYTES
   * bytes, little-endian: byte 0 holds bits 7:0, so a scalar Sn or Dn is the
   * low 4 or 8 bytes. Unlike the GPR accessors there is no reserved index:
   * V31 is a real register. An index of CPU_VECTOR_REGISTER_COUNT or more is
   * ignored by set and reads as all-zero from get. FPCR and FPSR stay on
   * get_sys_reg/set_sys_reg (CPU_SYSREG_FPCR, CPU_SYSREG_FPSR). */
  void (*get_vector_register)(CPU_State *state, uint8_t index,
                              uint8_t out[CPU_VECTOR_REGISTER_BYTES]);
  void (*set_vector_register)(CPU_State *state, uint8_t index,
                              const uint8_t value[CPU_VECTOR_REGISTER_BYTES]);

  uint64_t (*get_sys_reg)(CPU_State *state, uint32_t encoded_reg);
  void (*set_sys_reg)(CPU_State *state, uint32_t encoded_reg, uint64_t value);

  /* Code cache management. Called by the SMC path (§5) and module loaders.
   * Shared across all CPU_States of the same process. */
  void (*invalidate_cache)(CPU_State *state, uint64_t guest_va, uint64_t size_bytes);
  void (*clear_cache)(CPU_State *state);

  void (*set_svc_handler)(CPU_State *state, CPU_SVC_Handler handler);
  void (*set_undefined_handler)(CPU_State *state, CPU_Undefined_Handler handler);
  void (*set_breakpoint_handler)(CPU_State *state, CPU_Breakpoint_Handler handler);

  const char *name; /* "noop", "interpreter", "ballistic" */
  const char *version;
  bool supports_jit;
};

/* ------------------------------------------------------------------ */
/* Register index reference.                                           */
/* ------------------------------------------------------------------ */

/* X0-X7: args/returns   X29: FP   X30: LR
 * (X8 is NOT the syscall number on Horizon - the SVC immediate is. §12.) */
#define CPU_REG_X0 0u
#define CPU_REG_X29 29u
#define CPU_REG_X30 30u
/* There is no CPU_REG_XZR / CPU_REG_SP constant at this interface.
 * SP: get_sp/set_sp. XZR: not architectural state; nothing to access. */

/* System registers (get_sys_reg/set_sys_reg) are addressed by the MRS/MSR
 * instruction's own field encoding - op0:op1:CRn:CRm:op2 packed into
 * instruction bits [20:5] - so a backend can pass the decoded field group
 * through unchanged and HLE can name registers without a second table.
 * The kernel sets tpidrro_el0 (the TLS block pointer, §12) on every
 * context switch through this interface. */
#define CPU_SYSREG_ENCODE(op0, op1, crn, crm, op2) \
  ((uint32_t)(((op0) << 19) | ((op1) << 16) | ((crn) << 12) | ((crm) << 8) | ((op2) << 5)))
#define CPU_SYSREG_TPIDRRO_EL0 CPU_SYSREG_ENCODE(3u, 3u, 13u, 0u, 3u) /* S3_3_C13_C0_3 */

/* The registers a Horizon title's own code reads and writes (libnx and the
 * toolchain's runtime): the thread pointer, flags, FP control and status,
 * the system counter, and the cache geometry the cache-maintenance
 * sequences consult. The interpreter implements exactly these; any other
 * MRS/MSR is an undefined-instruction exit. */
#define CPU_SYSREG_TPIDR_EL0 CPU_SYSREG_ENCODE(3u, 3u, 13u, 0u, 2u)  /* S3_3_C13_C0_2 */
#define CPU_SYSREG_NZCV CPU_SYSREG_ENCODE(3u, 3u, 4u, 2u, 0u)        /* S3_3_C4_C2_0 */
#define CPU_SYSREG_FPCR CPU_SYSREG_ENCODE(3u, 3u, 4u, 4u, 0u)        /* S3_3_C4_C4_0 */
#define CPU_SYSREG_FPSR CPU_SYSREG_ENCODE(3u, 3u, 4u, 4u, 1u)        /* S3_3_C4_C4_1 */
#define CPU_SYSREG_CTR_EL0 CPU_SYSREG_ENCODE(3u, 3u, 0u, 0u, 1u)     /* S3_3_C0_C0_1 */
#define CPU_SYSREG_DCZID_EL0 CPU_SYSREG_ENCODE(3u, 3u, 0u, 0u, 7u)   /* S3_3_C0_C0_7 */
#define CPU_SYSREG_CNTFRQ_EL0 CPU_SYSREG_ENCODE(3u, 3u, 14u, 0u, 0u) /* S3_3_C14_C0_0 */
#define CPU_SYSREG_CNTPCT_EL0 CPU_SYSREG_ENCODE(3u, 3u, 14u, 0u, 1u) /* S3_3_C14_C0_1 */
#define CPU_SYSREG_CNTVCT_EL0 CPU_SYSREG_ENCODE(3u, 3u, 14u, 0u, 2u) /* S3_3_C14_C0_2 */

/* PSTATE.NZCV sits in bits 31:28 of CPU_Register_File.pstate (N 31, Z 30,
 * C 29, V 28): the architectural position, which is also what MRS NZCV
 * returns. The remaining bits are zero. */
#define CPU_PSTATE_NZCV_SHIFT 28u
#define CPU_PSTATE_NZCV_MASK (0xFu << CPU_PSTATE_NZCV_SHIFT)

/* ------------------------------------------------------------------ */
/* Backend registry.                                                   */
/* ------------------------------------------------------------------ */

extern const CPU_Backend CPU_BACKEND_NOOP;
extern const CPU_Backend CPU_BACKEND_INTERPRETER; /* core/cpu/backends/interpreter */
extern const CPU_Backend CPU_BACKEND_BALLISTIC;   /* only if -DCPU_BACKEND=ballistic */

/* Returns the backend selected at configure time (see CPU_BACKEND CMake option). */
const CPU_Backend *cpu_get_active_backend(void);

#endif /* SWITCH_CPU_CPU_H */
