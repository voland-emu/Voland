/**
 * The A64 interpreter backend. See interpreter.h and docs/DESIGN.md
 * sections 7 (bounded execution), 8 (the backend interface) and 10.
 *
 * Execution contract (section 7):
 *   - A cycle is one retired instruction. run() stops only at a check
 *     event with the budget exhausted: a taken direct branch whose target is
 *     at or below its own address, or any indirect branch (BR, BLR, RET).
 *     PC is then at the branch target.
 *   - Faults are precise: PC and every register are as they were before the
 *     faulting instruction, and a faulting instruction is not retired.
 *   - SVC retires, advances PC past itself (the preferred return address),
 *     calls the SVC handler, and exits with CPU_EXIT_SVC. The handler may
 *     leave the thread waiting; the scheduler decides what runs next.
 *   - BRK, an undefined encoding and a memory fault leave PC at the
 *     instruction. YIELD, WFE and WFI retire and end the quantum early.
 *   - The exclusive monitor (WASM_JIT.md J7.4) is one flag and one address.
 *     Entering run() closes it, as a context switch does. A check event is
 *     skipped while it is open, up to CPU_EXCLUSIVE_GRACE_CYCLES past the
 *     budget, so preemption never lands between a load-exclusive and its
 *     store-exclusive (DESIGN.md section 7).
 *
 *   - SIMD&FP registers (FP-1): V0-V31 are 16 bytes each, little-endian. A
 *     scalar write (a B/H/S/D load, an FMOV to Sd or Dd) zeros the rest of
 *     the register. SIMD&FP loads and stores need no alignment; a pair moves
 *     as one access, so a fault changes nothing.
 *
 * Scalar FP arithmetic and compares (FP-2) run on the soft-float library
 * (cpu/a64/fp.h); FPSR's cumulative exception bits are never set.
 *
 * Not implemented yet, so they exit through the undefined-instruction path:
 * FP conversions and FRINT* (FP-3), vector (SIMD) instructions and the
 * crypto extensions. Each is a follow-up on the Phase 2 list
 * (docs/DESIGN.md section 25). The ARMv8.1 LSE atomics are undefined on the
 * Cortex-A57 and stay that way.
 */
#include "cpu/backends/interpreter/interpreter.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "common/assert.h"
#include "common/virtual_time.h"
#include "cpu/a64/decode_support.h"
#include "cpu/a64/crypto_ext.h"
#include "cpu/a64/decoder.h"
#include "cpu/a64/fp.h"

#define BITS_32 32u
#define BITS_64 64u
#define MASK_32 0xFFFFFFFFull
#define BYTES_IN_PAIR_MAX 16u
#define VEC_BYTES CPU_VECTOR_REGISTER_BYTES
#define VEC_PAIR_BYTES_MAX (2u * VEC_BYTES)
#define VEC_HALF_BYTES 8u /* one 64-bit lane: Vn.D[0] is bytes 0-7, Vn.D[1] bytes 8-15 */
#define INSTRUCTION_BYTES 4u
#define INSTRUCTION_ALIGN_MASK (INSTRUCTION_BYTES - 1u)
#define CONDITION_NEVER_ALIAS 15u
#define CTR_EL0_VALUE 0x8444C004ull /* Cortex-A57: 64-byte lines, PIPT instruction cache */
#define BITS_PER_BYTE 8u

/* SYS operand (A64_SYS_OPERAND_PACK) of the cache maintenance the interpreter acts on. */
#define SYS_OPERAND_DC_ZVA A64_SYS_OPERAND_PACK(3u, 7u, 4u, 1u)

typedef struct InterpreterState {
  CPU_Register_File regs;

  /* SIMD&FP state, in the order of WASM_JIT.md J5.1's A64_State. FPCR and
   * FPSR are 32-bit registers; their upper halves are RES0. */
  _Alignas(16) uint8_t v[CPU_VECTOR_REGISTER_COUNT][CPU_VECTOR_REGISTER_BYTES];
  uint32_t fpcr;
  uint32_t fpsr;

  uint64_t fault_address;
  uint64_t cycles_consumed; /* retired during the latest run() or step() */
  uint64_t time_cycles;     /* virtual-time clock: set_time_base, +1 per retired instruction */

  /* System registers HLE and guest code touch (see CPU_SYSREG_*). */
  uint64_t tpidrro_el0;
  uint64_t tpidr_el0;

  /* The exclusive monitor (WASM_JIT.md J7.4): opened by a load-exclusive on
   * its address, consumed by the next store-exclusive, closed by CLREX and by
   * every entry to run(). Not part of CPU_Register_File, whose layout the
   * JIT pins. */
  bool monitor_open;
  uint64_t monitor_address;

  VMM_Context *vmm;
  const uint64_t *l1; /* the vmm's L1 table, fetched once at create */
  void *userdata;
  CPU_SVC_Handler svc_handler;
  CPU_Undefined_Handler undefined_handler;
  CPU_Breakpoint_Handler breakpoint_handler;
} InterpreterState;

/* What one executed instruction means for the run loop. */
typedef enum Outcome {
  OUTCOME_CONTINUE,    /* retired; keep going */
  OUTCOME_CHECK_EVENT, /* retired a taken backward or indirect branch (section 7) */
  OUTCOME_SVC,
  OUTCOME_YIELD,       /* YIELD, WFE, WFI: quantum ends early */
  OUTCOME_BREAKPOINT,
  OUTCOME_FAULT,       /* memory fault or undefined instruction; PC unchanged */
} Outcome;

/* ------------------------------------------------------------------ */
/* Register, flag and width helpers.                                   */
/* ------------------------------------------------------------------ */

static inline uint64_t width_mask(uint32_t bits) {
  return bits == BITS_64 ? ~(uint64_t)0 : MASK_32;
}

static inline uint64_t read_gpr(const InterpreterState *s, uint8_t field, bool field_is_sp) {
  if (field == A64_REGISTER_FIELD_31) return field_is_sp ? s->regs.sp : 0;
  SWITCH_ASSERT(field <= 30, "read_gpr: register field out of range");
  return s->regs.x[field];
}

static inline void write_gpr(InterpreterState *s, uint8_t field, bool field_is_sp, uint64_t value) {
  if (field == A64_REGISTER_FIELD_31) {
    if (field_is_sp) s->regs.sp = value;
    return;
  }
  SWITCH_ASSERT(field <= 30, "write_gpr: register field out of range");
  s->regs.x[field] = value;
}

/* Writes `size` bytes to the low end of Vn and zeros the rest (a scalar
 * write, as every SIMD&FP load and FMOV to Sd/Dd does). */
static inline void write_vec_scalar(InterpreterState *s, uint8_t field, const void *src, uint32_t size) {
  SWITCH_ASSERT(field < CPU_VECTOR_REGISTER_COUNT && size <= VEC_BYTES, "write_vec_scalar: operand");
  memset(s->v[field], 0, VEC_BYTES);
  memcpy(s->v[field], src, size);
}

static inline uint64_t read_vec_u64(const InterpreterState *s, uint8_t field, uint32_t byte_offset) {
  SWITCH_ASSERT(field < CPU_VECTOR_REGISTER_COUNT, "read_vec_u64: register field");
  uint64_t value;
  memcpy(&value, s->v[field] + byte_offset, sizeof(value));
  return value;
}

static inline bool field_is_sp(const A64_Op_Info *info, uint8_t which) {
  return (info->sp_operands & which) != 0;
}

static inline uint32_t get_nzcv(const InterpreterState *s) {
  return (s->regs.pstate & CPU_PSTATE_NZCV_MASK) >> CPU_PSTATE_NZCV_SHIFT;
}

static inline void set_nzcv(InterpreterState *s, uint32_t nzcv) {
  s->regs.pstate = (s->regs.pstate & ~CPU_PSTATE_NZCV_MASK) |
                   ((nzcv << CPU_PSTATE_NZCV_SHIFT) & CPU_PSTATE_NZCV_MASK);
}

static inline uint64_t sign_extend(uint64_t value, uint32_t bits) {
  return bits >= BITS_64 ? value : A64_SEXT(value & a64_ones(bits), bits);
}

static bool condition_holds(uint32_t cond, uint32_t nzcv) {
  const bool n = (nzcv & A64_FLAG_N) != 0;
  const bool z = (nzcv & A64_FLAG_Z) != 0;
  const bool c = (nzcv & A64_FLAG_C) != 0;
  const bool v = (nzcv & A64_FLAG_V) != 0;
  bool result = false;
  switch (cond >> 1) {
    case 0: result = z; break;                 /* EQ, NE */
    case 1: result = c; break;                 /* CS, CC */
    case 2: result = n; break;                 /* MI, PL */
    case 3: result = v; break;                 /* VS, VC */
    case 4: result = c && !z; break;           /* HI, LS */
    case 5: result = n == v; break;            /* GE, LT */
    case 6: result = (n == v) && !z; break;    /* GT, LE */
    default: result = true; break;             /* AL, NV */
  }
  /* The low bit inverts every condition except AL (14) and NV (15), which are both "always". */
  if ((cond & 1u) && cond != CONDITION_NEVER_ALIAS) result = !result;
  return result;
}

/* ------------------------------------------------------------------ */
/* Arithmetic and logic.                                               */
/* ------------------------------------------------------------------ */

/* The architecture's AddWithCarry, with NZCV as the A64_FLAG_* nibble. */
static uint64_t add_with_carry(uint64_t x, uint64_t y, uint32_t carry_in, uint32_t bits,
                               uint32_t *nzcv) {
  const uint64_t mask = width_mask(bits);
  x &= mask;
  y &= mask;
  const uint64_t partial = (x + y) & mask;
  const uint64_t result = (partial + carry_in) & mask;
  const bool carry_partial = partial < x;
  const bool carry_final = result < partial;
  const uint32_t sign_shift = bits - 1u;
  const bool overflow = ((((x ^ result) & (y ^ result)) >> sign_shift) & 1u) != 0;
  *nzcv = (((result >> sign_shift) & 1u) ? A64_FLAG_N : 0u) | (result == 0 ? A64_FLAG_Z : 0u) |
          ((carry_partial || carry_final) ? A64_FLAG_C : 0u) | (overflow ? A64_FLAG_V : 0u);
  return result;
}

/* a + b, or a - b (as a + ~b + 1, carry_in = 1) with an optional carry. */
static uint64_t add_sub(InterpreterState *s, uint64_t a, uint64_t b, bool subtract,
                        uint32_t carry_in, uint32_t bits, bool set_flags) {
  const uint64_t mask = width_mask(bits);
  uint32_t nzcv = 0;
  const uint64_t result = add_with_carry(a, subtract ? ~b & mask : b, carry_in, bits, &nzcv);
  if (set_flags) set_nzcv(s, nzcv);
  return result;
}

static uint64_t shift_value(uint64_t value, uint32_t type, uint32_t amount, uint32_t bits) {
  const uint64_t mask = width_mask(bits);
  value &= mask;
  if (amount == 0) return value;
  switch (type) {
    case A64_SHIFT_LSL: return (value << amount) & mask;
    case A64_SHIFT_LSR: return value >> amount;
    case A64_SHIFT_ASR: {
      const bool negative = ((value >> (bits - 1u)) & 1u) != 0;
      const uint64_t shifted = value >> amount;
      return (negative ? shifted | (~(uint64_t)0 << (bits - amount)) : shifted) & mask;
    }
    default: return a64_ror(value, amount, bits);
  }
}

static uint64_t extend_value(uint64_t value, uint32_t option, uint32_t left_shift) {
  switch (option) {
    case A64_EXTEND_UXTB: value &= 0xFFu; break;
    case A64_EXTEND_UXTH: value &= 0xFFFFu; break;
    case A64_EXTEND_UXTW: value &= MASK_32; break;
    case A64_EXTEND_UXTX: break;
    case A64_EXTEND_SXTB: value = sign_extend(value, 8u); break;
    case A64_EXTEND_SXTH: value = sign_extend(value, 16u); break;
    case A64_EXTEND_SXTW: value = sign_extend(value, 32u); break;
    default: break; /* SXTX */
  }
  return value << left_shift;
}

static void set_logic_flags(InterpreterState *s, uint64_t result, uint32_t bits) {
  set_nzcv(s, ((result >> (bits - 1u)) & 1u ? A64_FLAG_N : 0u) | (result == 0 ? A64_FLAG_Z : 0u));
}

static uint64_t logic_op(uint32_t opc, uint64_t a, uint64_t b) {
  switch (opc) {
    case A64_LOGIC_ORR: return a | b;
    case A64_LOGIC_EOR: return a ^ b;
    default: return a & b; /* AND, ANDS */
  }
}

static uint32_t count_leading_zeros(uint64_t value, uint32_t bits) {
  uint32_t count = 0;
  for (uint32_t bit = bits; bit > 0; bit--) {
    if ((value >> (bit - 1u)) & 1u) break;
    count++;
  }
  return count;
}

static uint64_t reverse_bits(uint64_t value, uint32_t bits) {
  uint64_t result = 0;
  for (uint32_t bit = 0; bit < bits; bit++) result |= ((value >> bit) & 1u) << (bits - 1u - bit);
  return result;
}

/* Reverses the order of the bytes inside each `chunk_bytes` group. */
static uint64_t reverse_bytes(uint64_t value, uint32_t bits, uint32_t chunk_bytes) {
  uint64_t result = 0;
  const uint32_t bytes = bits / BITS_PER_BYTE;
  for (uint32_t index = 0; index < bytes; index++) {
    const uint32_t chunk_base = index - (index % chunk_bytes);
    const uint32_t mirrored = chunk_base + (chunk_bytes - 1u - (index % chunk_bytes));
    result |= ((value >> (index * BITS_PER_BYTE)) & 0xFFu) << (mirrored * BITS_PER_BYTE);
  }
  return result;
}

static uint64_t unsigned_multiply_high(uint64_t a, uint64_t b) {
  const uint64_t a_low = a & MASK_32, a_high = a >> 32;
  const uint64_t b_low = b & MASK_32, b_high = b >> 32;
  const uint64_t low_low = a_low * b_low;
  const uint64_t high_low = a_high * b_low + (low_low >> 32);
  const uint64_t low_high = a_low * b_high + (high_low & MASK_32);
  return a_high * b_high + (high_low >> 32) + (low_high >> 32);
}

static uint64_t signed_multiply_high(uint64_t a, uint64_t b) {
  uint64_t high = unsigned_multiply_high(a, b);
  if ((int64_t)a < 0) high -= b;
  if ((int64_t)b < 0) high -= a;
  return high;
}

/* ------------------------------------------------------------------ */
/* Guest memory (section 5): every access walks the vmm tables.         */
/* ------------------------------------------------------------------ */

static bool fetch_instruction(InterpreterState *s, uint64_t pc, uint32_t *word) {
  if (!s->l1 || (pc & INSTRUCTION_ALIGN_MASK) != 0) {
    s->fault_address = pc;
    return false;
  }
  VMM_Fault fault;
  const uint8_t *host = vmm_translate_inline(s->l1, pc, VMM_PERM_X, &fault);
  if (!host) {
    s->fault_address = fault.gva;
    return false;
  }
  memcpy(word, host, sizeof(*word));
  return true;
}

static bool guest_read(InterpreterState *s, uint64_t address, void *out, uint32_t size) {
  VMM_Fault fault;
  if (!s->l1) {
    s->fault_address = address;
    return false;
  }
  if (vmm_access_crosses_page(address, size)) {
    if (vmm_read_cross_page(s->l1, address, out, size, &fault)) return true;
  } else {
    const uint8_t *host = vmm_translate_inline(s->l1, address, VMM_PERM_R, &fault);
    if (host) {
      memcpy(out, host, size);
      return true;
    }
  }
  s->fault_address = fault.gva;
  return false;
}

static bool guest_write(InterpreterState *s, uint64_t address, const void *src, uint32_t size) {
  VMM_Fault fault;
  if (!s->l1) {
    s->fault_address = address;
    return false;
  }
  if (vmm_access_crosses_page(address, size)) {
    if (vmm_write_cross_page(s->l1, address, src, size, &fault)) return true;
  } else {
    uint8_t *host = vmm_translate_inline(s->l1, address, VMM_PERM_W, &fault);
    if (host) {
      memcpy(host, src, size);
      return true;
    }
  }
  s->fault_address = fault.gva;
  return false;
}

/* ------------------------------------------------------------------ */
/* Retirement and control flow.                                         */
/* ------------------------------------------------------------------ */

static void retire(InterpreterState *s) {
  s->cycles_consumed++;
  s->time_cycles++;
}

static Outcome retire_sequential(InterpreterState *s) {
  s->regs.pc += INSTRUCTION_BYTES;
  retire(s);
  return OUTCOME_CONTINUE;
}

/* A taken direct branch is a check event only when it goes backward (section 7). */
static Outcome retire_direct_branch(InterpreterState *s, uint64_t target) {
  const uint64_t from = s->regs.pc;
  s->regs.pc = target;
  retire(s);
  return target <= from ? OUTCOME_CHECK_EVENT : OUTCOME_CONTINUE;
}

static Outcome retire_indirect_branch(InterpreterState *s, uint64_t target) {
  s->regs.pc = target;
  retire(s);
  return OUTCOME_CHECK_EVENT;
}

static Outcome raise_undefined(InterpreterState *s, uint32_t word) {
  s->fault_address = s->regs.pc;
  if (s->undefined_handler) s->undefined_handler((CPU_State *)s, word, s->userdata);
  return OUTCOME_FAULT;
}

/* ------------------------------------------------------------------ */
/* Instruction families.                                                */
/* ------------------------------------------------------------------ */

static Outcome exec_addsub_imm(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint64_t a = read_gpr(s, insn->rn, field_is_sp(info, A64_GPR_RN));
  const bool subtract = (insn->aux & A64_AUX_BIT0) != 0;
  const uint64_t result =
      add_sub(s, a, insn->imm, subtract, subtract ? 1u : 0u, bits, info->flags_written != 0);
  write_gpr(s, insn->rd, field_is_sp(info, A64_GPR_RD), result);
  return retire_sequential(s);
}

static Outcome exec_logic_imm(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint32_t opc = insn->aux & A64_AUX_LOGIC_OPC_MASK;
  const uint64_t result = logic_op(opc, read_gpr(s, insn->rn, false), insn->imm) & width_mask(bits);
  if (opc == A64_LOGIC_ANDS) set_logic_flags(s, result, bits);
  write_gpr(s, insn->rd, field_is_sp(info, A64_GPR_RD), result);
  return retire_sequential(s);
}

static Outcome exec_move_wide(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint64_t mask = width_mask(info->datasize);
  const uint32_t opc = insn->aux & A64_AUX_MOVW_OPC_MASK;
  const uint32_t shift = A64_AUX_FIELD(insn->aux, A64_AUX_MOVW_SHIFT_POS, A64_AUX_MOVW_SHIFT_MASK);
  uint64_t result;
  if (opc == A64_MOVW_MOVN) {
    result = ~insn->imm & mask;
  } else if (opc == A64_MOVW_MOVK) {
    result = (read_gpr(s, insn->rd, false) & ~((uint64_t)0xFFFFu << shift)) | insn->imm;
  } else {
    result = insn->imm;
  }
  write_gpr(s, insn->rd, false, result & mask);
  return retire_sequential(s);
}

static Outcome exec_pcrel(InterpreterState *s, const A64_Insn *insn) {
  const uint64_t base = (insn->aux & A64_AUX_BIT0) ? (s->regs.pc & ~VMM_PAGE_OFFSET_MASK) : s->regs.pc;
  write_gpr(s, insn->rd, false, base + insn->imm);
  return retire_sequential(s);
}

static Outcome exec_bitfield(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint32_t imms = A64_AUX_FIELD(insn->aux, 0, A64_AUX_BF_FIELD_MASK);
  const uint32_t immr = A64_AUX_FIELD(insn->aux, A64_AUX_BF_IMMR_POS, A64_AUX_BF_FIELD_MASK);
  const uint32_t opc = A64_AUX_FIELD(insn->aux, A64_AUX_BF_OPC_POS, A64_AUX_BF_OPC_MASK);
  uint64_t wmask, tmask;
  a64_decode_bitfield_masks(bits == BITS_64 ? 1u : 0u, imms, immr, bits, &wmask, &tmask);

  const uint64_t destination = (opc == A64_BF_BFM) ? read_gpr(s, insn->rd, false) : 0;
  const uint64_t source = read_gpr(s, insn->rn, false) & width_mask(bits);
  const uint64_t bottom = (destination & ~wmask) | (a64_ror(source, immr, bits) & wmask);
  uint64_t top = destination;
  if (opc == A64_BF_SBFM) top = ((source >> imms) & 1u) ? width_mask(bits) : 0;
  write_gpr(s, insn->rd, false, ((top & ~tmask) | (bottom & tmask)) & width_mask(bits));
  return retire_sequential(s);
}

static Outcome exec_extract(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint32_t lsb = insn->aux;
  const uint64_t high = read_gpr(s, insn->rn, false) & width_mask(bits);
  const uint64_t low = read_gpr(s, insn->rm, false) & width_mask(bits);
  const uint64_t result = lsb == 0 ? low : ((low >> lsb) | (high << (bits - lsb))) & width_mask(bits);
  write_gpr(s, insn->rd, false, result);
  return retire_sequential(s);
}

static Outcome exec_addsub_shift(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint32_t amount = insn->aux & A64_AUX_SHIFT_AMOUNT_MASK;
  const uint32_t type = A64_AUX_FIELD(insn->aux, A64_AUX_SHIFT_TYPE_POS, A64_AUX_SHIFT_TYPE_MASK);
  const bool subtract = A64_AUX_FIELD(insn->aux, A64_AUX_ADDSUB_SUBTRACT_POS, 1u) != 0;
  const uint64_t operand = shift_value(read_gpr(s, insn->rm, false), type, amount, bits);
  const uint64_t result = add_sub(s, read_gpr(s, insn->rn, false), operand, subtract,
                                  subtract ? 1u : 0u, bits, info->flags_written != 0);
  write_gpr(s, insn->rd, false, result);
  return retire_sequential(s);
}

static Outcome exec_addsub_ext(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint32_t amount = insn->aux & A64_AUX_EXT_AMOUNT_MASK;
  const uint32_t option = A64_AUX_FIELD(insn->aux, A64_AUX_EXT_OPTION_POS, A64_AUX_EXT_OPTION_MASK);
  const bool subtract = A64_AUX_FIELD(insn->aux, A64_AUX_EXT_SUBTRACT_POS, 1u) != 0;
  const uint64_t operand = extend_value(read_gpr(s, insn->rm, false), option, amount);
  const uint64_t result =
      add_sub(s, read_gpr(s, insn->rn, true), operand, subtract, subtract ? 1u : 0u, bits,
              info->flags_written != 0);
  write_gpr(s, insn->rd, field_is_sp(info, A64_GPR_RD), result);
  return retire_sequential(s);
}

static Outcome exec_addsub_carry(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool subtract = (insn->aux & A64_AUX_BIT0) != 0;
  const uint32_t carry = (get_nzcv(s) & A64_FLAG_C) ? 1u : 0u;
  const uint64_t result =
      add_sub(s, read_gpr(s, insn->rn, false), read_gpr(s, insn->rm, false), subtract, carry,
              info->datasize, info->flags_written != 0);
  write_gpr(s, insn->rd, false, result);
  return retire_sequential(s);
}

static Outcome exec_logic_shift(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint64_t mask = width_mask(bits);
  const uint32_t amount = insn->aux & A64_AUX_SHIFT_AMOUNT_MASK;
  const uint32_t type = A64_AUX_FIELD(insn->aux, A64_AUX_SHIFT_TYPE_POS, A64_AUX_SHIFT_TYPE_MASK);
  const uint32_t opc = A64_AUX_FIELD(insn->aux, A64_AUX_LOGIC_OPC_POS, A64_AUX_LOGIC_OPC_MASK);
  const bool invert = A64_AUX_FIELD(insn->aux, A64_AUX_LOGIC_INVERT_POS, 1u) != 0;
  uint64_t operand = shift_value(read_gpr(s, insn->rm, false), type, amount, bits);
  if (invert) operand = ~operand & mask;
  const uint64_t result = logic_op(opc, read_gpr(s, insn->rn, false) & mask, operand) & mask;
  if (opc == A64_LOGIC_ANDS) set_logic_flags(s, result, bits);
  write_gpr(s, insn->rd, false, result);
  return retire_sequential(s);
}

static Outcome exec_shift_var(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint32_t amount = (uint32_t)(read_gpr(s, insn->rm, false) % bits);
  const uint32_t type = insn->aux & A64_AUX_SHIFT_VAR_TYPE_MASK;
  write_gpr(s, insn->rd, false, shift_value(read_gpr(s, insn->rn, false), type, amount, bits));
  return retire_sequential(s);
}

static Outcome exec_mul_add(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint64_t mask = width_mask(info->datasize);
  const uint64_t product = (read_gpr(s, insn->rn, false) & mask) * (read_gpr(s, insn->rm, false) & mask);
  const uint64_t addend = read_gpr(s, insn->ra, false);
  const bool subtract = (insn->aux & A64_AUX_BIT0) != 0;
  write_gpr(s, insn->rd, false, (subtract ? addend - product : addend + product) & mask);
  return retire_sequential(s);
}

static Outcome exec_mul_long(InterpreterState *s, const A64_Insn *insn) {
  const bool subtract = (insn->aux & A64_AUX_BIT0) != 0;
  const bool is_unsigned = A64_AUX_FIELD(insn->aux, A64_AUX_MUL_LONG_UNSIGNED_POS, 1u) != 0;
  uint64_t a = read_gpr(s, insn->rn, false) & MASK_32;
  uint64_t b = read_gpr(s, insn->rm, false) & MASK_32;
  if (!is_unsigned) {
    a = sign_extend(a, BITS_32);
    b = sign_extend(b, BITS_32);
  }
  const uint64_t product = a * b; /* modulo 2^64 is the correct low half either way */
  const uint64_t addend = read_gpr(s, insn->ra, false);
  write_gpr(s, insn->rd, false, subtract ? addend - product : addend + product);
  return retire_sequential(s);
}

static Outcome exec_mul_high(InterpreterState *s, const A64_Insn *insn) {
  const uint64_t a = read_gpr(s, insn->rn, false);
  const uint64_t b = read_gpr(s, insn->rm, false);
  const bool is_unsigned = (insn->aux & A64_AUX_BIT0) != 0;
  write_gpr(s, insn->rd, false, is_unsigned ? unsigned_multiply_high(a, b) : signed_multiply_high(a, b));
  return retire_sequential(s);
}

static Outcome exec_div(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint64_t mask = width_mask(bits);
  const uint64_t dividend = read_gpr(s, insn->rn, false) & mask;
  const uint64_t divisor = read_gpr(s, insn->rm, false) & mask;
  uint64_t result = 0; /* division by zero yields zero on A64 */
  if (divisor != 0) {
    if ((insn->aux & A64_AUX_BIT0) != 0) {
      const int64_t signed_dividend = (int64_t)sign_extend(dividend, bits);
      const int64_t signed_divisor = (int64_t)sign_extend(divisor, bits);
      if (signed_divisor == -1) {
        result = (uint64_t)0 - (uint64_t)signed_dividend; /* INT_MIN / -1 wraps to INT_MIN */
      } else {
        result = (uint64_t)(signed_dividend / signed_divisor);
      }
    } else {
      result = dividend / divisor;
    }
  }
  write_gpr(s, insn->rd, false, result & mask);
  return retire_sequential(s);
}

static Outcome exec_cond_select(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint64_t mask = width_mask(info->datasize);
  const uint32_t cond = insn->aux & A64_AUX_COND_MASK;
  const bool invert = A64_AUX_FIELD(insn->aux, A64_AUX_SELECT_INVERT_POS, 1u) != 0;
  const bool increment = A64_AUX_FIELD(insn->aux, A64_AUX_SELECT_INCREMENT_POS, 1u) != 0;
  uint64_t result;
  if (condition_holds(cond, get_nzcv(s))) {
    result = read_gpr(s, insn->rn, false);
  } else {
    result = read_gpr(s, insn->rm, false);
    if (invert) result = ~result;
    if (increment) result += 1u;
  }
  write_gpr(s, insn->rd, false, result & mask);
  return retire_sequential(s);
}

static Outcome exec_cond_compare(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint32_t cond = A64_AUX_FIELD(insn->aux, A64_AUX_CMP_COND_POS, A64_AUX_COND_MASK);
  const bool subtract = A64_AUX_FIELD(insn->aux, A64_AUX_CMP_SUBTRACT_POS, 1u) != 0;
  const bool immediate = A64_AUX_FIELD(insn->aux, A64_AUX_CMP_IMMEDIATE_POS, 1u) != 0;
  if (condition_holds(cond, get_nzcv(s))) {
    const uint64_t operand = immediate ? insn->imm : read_gpr(s, insn->rm, false);
    (void)add_sub(s, read_gpr(s, insn->rn, false), operand, subtract, subtract ? 1u : 0u, bits, true);
  } else {
    set_nzcv(s, insn->aux & A64_AUX_CMP_NZCV_MASK);
  }
  return retire_sequential(s);
}

static Outcome exec_bits_1src(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bits = info->datasize;
  const uint64_t mask = width_mask(bits);
  const uint64_t value = read_gpr(s, insn->rn, false) & mask;
  uint64_t result = 0;
  switch (insn->aux & A64_AUX_BITS_OP_MASK) {
    case A64_BITS_RBIT: result = reverse_bits(value, bits); break;
    case A64_BITS_REV16: result = reverse_bytes(value, bits, 2u); break;
    case A64_BITS_REV32: result = reverse_bytes(value, bits, 4u); break;
    case A64_BITS_REV64: result = reverse_bytes(value, bits, bits / BITS_PER_BYTE); break;
    case A64_BITS_CLZ: result = count_leading_zeros(value, bits); break;
    default: { /* CLS: leading bits equal to the sign bit, excluding the sign bit itself */
      const bool negative = ((value >> (bits - 1u)) & 1u) != 0;
      result = count_leading_zeros(negative ? ~value & mask : value, bits) - 1u;
      break;
    }
  }
  write_gpr(s, insn->rd, false, result);
  return retire_sequential(s);
}

/* ---- Branches ---- */

static Outcome exec_branch(InterpreterState *s, const A64_Insn *insn) {
  if (insn->aux & A64_AUX_BIT0) s->regs.x[CPU_REG_X30] = s->regs.pc + INSTRUCTION_BYTES;
  return retire_direct_branch(s, s->regs.pc + insn->imm);
}

static Outcome exec_branch_cond(InterpreterState *s, const A64_Insn *insn) {
  if (condition_holds(insn->aux & A64_AUX_COND_MASK, get_nzcv(s))) {
    return retire_direct_branch(s, s->regs.pc + insn->imm);
  }
  return retire_sequential(s);
}

static Outcome exec_compare_branch(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool branch_when_nonzero = (insn->aux & A64_AUX_BIT0) != 0;
  const bool is_zero = (read_gpr(s, insn->rd, false) & width_mask(info->datasize)) == 0;
  if (is_zero != branch_when_nonzero) return retire_direct_branch(s, s->regs.pc + insn->imm);
  return retire_sequential(s);
}

static Outcome exec_test_branch(InterpreterState *s, const A64_Insn *insn) {
  const uint32_t bit = insn->aux & A64_AUX_TB_BIT_MASK;
  const bool branch_when_set = A64_AUX_FIELD(insn->aux, A64_AUX_TB_NONZERO_POS, 1u) != 0;
  const bool is_set = ((read_gpr(s, insn->rd, false) >> bit) & 1u) != 0;
  if (is_set == branch_when_set) return retire_direct_branch(s, s->regs.pc + insn->imm);
  return retire_sequential(s);
}

static Outcome exec_branch_reg(InterpreterState *s, const A64_Insn *insn) {
  const uint64_t target = read_gpr(s, insn->rn, false); /* read before the link write: BLR X30 */
  if (insn->aux & A64_AUX_BIT0) s->regs.x[CPU_REG_X30] = s->regs.pc + INSTRUCTION_BYTES;
  return retire_indirect_branch(s, target);
}

/* ---- Loads and stores ---- */

/* The effective address of a single-register access, and the base value to
 * write back (pre/post-index) if the access succeeds. */
static uint64_t ldst_address(const InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info,
                             uint32_t mode, uint64_t *writeback_value) {
  const uint64_t base = read_gpr(s, insn->rn, true);
  *writeback_value = base + insn->imm;
  switch (mode) {
    case A64_LS_MODE_POST: return base;
    case A64_LS_MODE_REGISTER: {
      const uint32_t option = A64_AUX_FIELD(insn->aux, A64_AUX_LS_OPTION_POS, A64_AUX_LS_OPTION_MASK);
      const bool scaled = A64_AUX_FIELD(insn->aux, A64_AUX_LS_SCALED_POS, 1u) != 0;
      uint32_t scale = 0;
      while (scaled && ((1u << scale) < info->mem_bytes)) scale++;
      return base + extend_value(read_gpr(s, insn->rm, false), option, scale);
    }
    default: return base + insn->imm; /* offset and pre-index */
  }
}

static Outcome exec_ldst_single(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t mode = A64_AUX_FIELD(insn->aux, A64_AUX_LS_MODE_POS, A64_AUX_LS_MODE_MASK);
  uint64_t writeback_value;
  const uint64_t address = ldst_address(s, insn, info, mode, &writeback_value);
  const uint32_t size = info->mem_bytes;
  uint64_t value = 0;

  if (info->mem_kind == A64_MEM_STORE) {
    value = read_gpr(s, insn->rd, false);
    if (!guest_write(s, address, &value, size)) return OUTCOME_FAULT;
  } else {
    if (!guest_read(s, address, &value, size)) return OUTCOME_FAULT;
    if (insn->aux & A64_AUX_LS_SIGNEXT_MASK) value = sign_extend(value, size * BITS_PER_BYTE);
    write_gpr(s, insn->rd, false, value & width_mask(info->datasize));
  }
  if (mode == A64_LS_MODE_PRE || mode == A64_LS_MODE_POST) {
    write_gpr(s, insn->rn, true, writeback_value);
  }
  return retire_sequential(s);
}

static Outcome exec_ldst_pair(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t mode = A64_AUX_FIELD(insn->aux, A64_AUX_LS_MODE_POS, A64_AUX_LS_MODE_MASK);
  const uint64_t base = read_gpr(s, insn->rn, true);
  const uint64_t address = (mode == A64_LS_MODE_POST) ? base : base + insn->imm;
  const uint32_t size = info->mem_bytes;
  uint8_t buffer[BYTES_IN_PAIR_MAX];
  SWITCH_ASSERT(2u * size <= sizeof(buffer), "ldst_pair: element size");

  /* Both elements move as one access, so a fault on either leaves everything untouched. */
  if (info->mem_kind == A64_MEM_STORE) {
    const uint64_t first = read_gpr(s, insn->rd, false);
    const uint64_t second = read_gpr(s, insn->ra, false);
    memcpy(buffer, &first, size);
    memcpy(buffer + size, &second, size);
    if (!guest_write(s, address, buffer, 2u * size)) return OUTCOME_FAULT;
  } else {
    if (!guest_read(s, address, buffer, 2u * size)) return OUTCOME_FAULT;
    uint64_t first = 0, second = 0;
    memcpy(&first, buffer, size);
    memcpy(&second, buffer + size, size);
    if (insn->aux & A64_AUX_LS_SIGNEXT_MASK) {
      first = sign_extend(first, size * BITS_PER_BYTE);
      second = sign_extend(second, size * BITS_PER_BYTE);
    }
    write_gpr(s, insn->rd, false, first & width_mask(info->datasize));
    write_gpr(s, insn->ra, false, second & width_mask(info->datasize));
  }
  if (mode == A64_LS_MODE_PRE || mode == A64_LS_MODE_POST) {
    write_gpr(s, insn->rn, true, base + insn->imm);
  }
  return retire_sequential(s);
}

static Outcome exec_ldst_literal(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  uint64_t value = 0;
  if (!guest_read(s, s->regs.pc + insn->imm, &value, info->mem_bytes)) return OUTCOME_FAULT;
  if (insn->aux & A64_AUX_LS_SIGNEXT_MASK) value = sign_extend(value, info->mem_bytes * BITS_PER_BYTE);
  write_gpr(s, insn->rd, false, value & width_mask(info->datasize));
  return retire_sequential(s);
}

/* Exclusives, LDAR and STLR (WASM_JIT.md J7.3, J7.4). Every access must be
 * naturally aligned over the whole transfer, and that is checked first, before
 * the monitor is consulted. Nothing else runs between two instructions of a
 * thread (green threading), so the monitor needs no host atomics. */
static Outcome exec_ldst_excl(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool exclusive = (insn->aux & A64_AUX_EXCL_EXCLUSIVE_MASK) != 0;
  const uint32_t size = info->mem_bytes;
  const uint32_t total = size * info->mem_count;
  const uint64_t address = read_gpr(s, insn->rn, true);
  uint8_t buffer[BYTES_IN_PAIR_MAX];
  SWITCH_ASSERT(total <= sizeof(buffer), "ldst_excl: transfer size");

  if ((address & (total - 1u)) != 0) {
    s->fault_address = address;
    return OUTCOME_FAULT;
  }

  if (info->mem_kind == A64_MEM_LOAD) {
    if (!guest_read(s, address, buffer, total)) return OUTCOME_FAULT;
    /* As if all were load-acquire: a GPU semaphore the guest polls. */
    atomic_thread_fence(memory_order_acquire);
    uint64_t first = 0, second = 0;
    memcpy(&first, buffer, size);
    write_gpr(s, insn->rd, false, first & width_mask(info->datasize));
    if (info->mem_count == 2u) {
      memcpy(&second, buffer + size, size);
      write_gpr(s, insn->ra, false, second & width_mask(info->datasize));
    }
    if (exclusive) {
      s->monitor_open = true;
      s->monitor_address = address;
    }
    return retire_sequential(s);
  }

  /* A store. A store-exclusive writes only if the monitor is open on this
   * address; either way it closes the monitor and reports in Rs. A failed one
   * does not touch memory, so it cannot fault on it. */
  const bool pass = !exclusive || (s->monitor_open && s->monitor_address == address);
  if (pass) {
    const uint64_t first = read_gpr(s, insn->rd, false);
    memcpy(buffer, &first, size);
    if (info->mem_count == 2u) {
      const uint64_t second = read_gpr(s, insn->ra, false);
      memcpy(buffer + size, &second, size);
    }
    if (!guest_write(s, address, buffer, total)) return OUTCOME_FAULT;
  }
  if (exclusive) {
    s->monitor_open = false;
    write_gpr(s, insn->rm, false, pass ? 0u : 1u);
  }
  return retire_sequential(s);
}

static Outcome exec_clrex(InterpreterState *s) {
  s->monitor_open = false;
  return retire_sequential(s);
}

/* ---- SIMD&FP loads and stores (FP-1) ---- */

/* Rt is a V register; the base and offset registers are general-purpose. The
 * register file is little-endian, so a store moves the low mem_bytes of Vt. */
static Outcome exec_ldst_vec_single(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t mode = A64_AUX_FIELD(insn->aux, A64_AUX_LS_MODE_POS, A64_AUX_LS_MODE_MASK);
  uint64_t writeback_value;
  const uint64_t address = ldst_address(s, insn, info, mode, &writeback_value);
  const uint32_t size = info->mem_bytes;
  SWITCH_ASSERT(size <= VEC_BYTES, "ldst_vec_single: access size");

  if (info->mem_kind == A64_MEM_STORE) {
    if (!guest_write(s, address, s->v[insn->rd], size)) return OUTCOME_FAULT;
  } else {
    uint8_t buffer[VEC_BYTES];
    if (!guest_read(s, address, buffer, size)) return OUTCOME_FAULT;
    write_vec_scalar(s, insn->rd, buffer, size);
  }
  if (mode == A64_LS_MODE_PRE || mode == A64_LS_MODE_POST) {
    write_gpr(s, insn->rn, true, writeback_value);
  }
  return retire_sequential(s);
}

static Outcome exec_ldst_vec_pair(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t mode = A64_AUX_FIELD(insn->aux, A64_AUX_LS_MODE_POS, A64_AUX_LS_MODE_MASK);
  const uint64_t base = read_gpr(s, insn->rn, true);
  const uint64_t address = (mode == A64_LS_MODE_POST) ? base : base + insn->imm;
  const uint32_t size = info->mem_bytes;
  uint8_t buffer[VEC_PAIR_BYTES_MAX];
  SWITCH_ASSERT(2u * size <= sizeof(buffer), "ldst_vec_pair: element size");

  /* Both elements move as one access (up to 32 bytes for a Q pair), so a
   * fault on either leaves registers, base and memory untouched. */
  if (info->mem_kind == A64_MEM_STORE) {
    memcpy(buffer, s->v[insn->rd], size);
    memcpy(buffer + size, s->v[insn->ra], size);
    if (!guest_write(s, address, buffer, 2u * size)) return OUTCOME_FAULT;
  } else {
    if (!guest_read(s, address, buffer, 2u * size)) return OUTCOME_FAULT;
    write_vec_scalar(s, insn->rd, buffer, size);
    write_vec_scalar(s, insn->ra, buffer + size, size); /* Vt == Vt2: the second element wins */
  }
  if (mode == A64_LS_MODE_PRE || mode == A64_LS_MODE_POST) {
    write_gpr(s, insn->rn, true, base + insn->imm);
  }
  return retire_sequential(s);
}

static Outcome exec_ldst_vec_literal(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  uint8_t buffer[VEC_BYTES];
  SWITCH_ASSERT(info->mem_bytes <= sizeof(buffer), "ldst_vec_literal: access size");
  if (!guest_read(s, s->regs.pc + insn->imm, buffer, info->mem_bytes)) return OUTCOME_FAULT;
  write_vec_scalar(s, insn->rd, buffer, info->mem_bytes);
  return retire_sequential(s);
}

/* ---- FMOV (FP-1): bit copies, independent of FPCR, no FPSR effect ---- */

static Outcome exec_fp_mov_reg(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  uint8_t value[VEC_BYTES];
  memcpy(value, s->v[insn->rn], VEC_BYTES); /* Vd == Vn is fine: copy first */
  write_vec_scalar(s, insn->rd, value, info->datasize / BITS_PER_BYTE);
  return retire_sequential(s);
}

static Outcome exec_fp_mov_imm(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint64_t value = insn->imm;
  write_vec_scalar(s, insn->rd, &value, info->datasize / BITS_PER_BYTE);
  return retire_sequential(s);
}

static Outcome exec_fp_mov_to_gpr(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool upper = (insn->aux & A64_AUX_BIT0) != 0;
  const uint64_t value = read_vec_u64(s, insn->rn, upper ? VEC_HALF_BYTES : 0u);
  write_gpr(s, insn->rd, false, value & width_mask(info->datasize));
  return retire_sequential(s);
}

static Outcome exec_fp_mov_from_gpr(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint64_t value = read_gpr(s, insn->rn, false) & width_mask(info->datasize);
  if (insn->aux & A64_AUX_BIT0) {
    memcpy(s->v[insn->rd] + VEC_HALF_BYTES, &value, sizeof(value)); /* Vd.D[1]: the lower half stays */
  } else {
    write_vec_scalar(s, insn->rd, &value, info->datasize / BITS_PER_BYTE);
  }
  return retire_sequential(s);
}

/* ---- Scalar FP arithmetic (FP-2) ----
 * Every operation goes through the soft-float library (cpu/a64/fp.h) with
 * FPCR's RMode, FZ and DN. The cumulative exception flags it raises are
 * discarded: neither backend updates FPSR's IOC..IDC (DESIGN.md section 9,
 * WASM_JIT.md J7.8). Operands are read before Vd is written, so Vd may
 * alias any source. */

#define FP_DOUBLE_BITS 64u
#define FP_SINGLE_BITS 32u
#define FP_INT32_BITS 32u
#define FP_INT64_BITS 64u

static inline uint64_t read_fp_scalar(const InterpreterState *s, uint8_t field, uint32_t datasize) {
  return read_vec_u64(s, field, 0) & width_mask(datasize);
}

static inline void write_fp_scalar(InterpreterState *s, uint8_t field, uint64_t value, uint32_t datasize) {
  write_vec_scalar(s, field, &value, datasize / BITS_PER_BYTE);
}

static inline uint64_t fp_sign_bit(uint32_t datasize) { return (uint64_t)1 << (datasize - 1u); }

static Outcome exec_fp_arith1(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  const uint64_t operand = read_fp_scalar(s, insn->rn, datasize);
  A64_FP_Env env = {s->fpcr, 0};
  uint64_t result;
  switch (insn->aux & A64_AUX_FP1_OP_MASK) {
    case A64_FP1_ABS: result = operand & ~fp_sign_bit(datasize); break;
    case A64_FP1_NEG: result = operand ^ fp_sign_bit(datasize); break;
    default:
      result = datasize == FP_DOUBLE_BITS ? a64_fp64_sqrt(operand, &env)
                                          : a64_fp32_sqrt((uint32_t)operand, &env);
      break;
  }
  write_fp_scalar(s, insn->rd, result, datasize);
  return retire_sequential(s);
}

static uint64_t fp_binary(uint32_t op, bool dbl, uint64_t a, uint64_t b, A64_FP_Env *env) {
  const uint32_t x = (uint32_t)a, y = (uint32_t)b;
  switch (op) {
    case A64_FP2_MUL:
    case A64_FP2_NMUL: return dbl ? a64_fp64_mul(a, b, env) : a64_fp32_mul(x, y, env);
    case A64_FP2_DIV: return dbl ? a64_fp64_div(a, b, env) : a64_fp32_div(x, y, env);
    case A64_FP2_ADD: return dbl ? a64_fp64_add(a, b, env) : a64_fp32_add(x, y, env);
    case A64_FP2_SUB: return dbl ? a64_fp64_sub(a, b, env) : a64_fp32_sub(x, y, env);
    case A64_FP2_MAX: return dbl ? a64_fp64_max(a, b, env) : a64_fp32_max(x, y, env);
    case A64_FP2_MIN: return dbl ? a64_fp64_min(a, b, env) : a64_fp32_min(x, y, env);
    case A64_FP2_MAXNM: return dbl ? a64_fp64_maxnum(a, b, env) : a64_fp32_maxnum(x, y, env);
    default: return dbl ? a64_fp64_minnum(a, b, env) : a64_fp32_minnum(x, y, env);
  }
}

static Outcome exec_fp_arith2(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  const uint32_t op = insn->aux & A64_AUX_FP2_OP_MASK;
  const uint64_t a = read_fp_scalar(s, insn->rn, datasize);
  const uint64_t b = read_fp_scalar(s, insn->rm, datasize);
  A64_FP_Env env = {s->fpcr, 0};
  uint64_t result = fp_binary(op, datasize == FP_DOUBLE_BITS, a, b, &env);
  if (op == A64_FP2_NMUL) result ^= fp_sign_bit(datasize); /* FPNeg of the rounded product, NaNs too */
  write_fp_scalar(s, insn->rd, result, datasize);
  return retire_sequential(s);
}

/* The negations are FPNeg on the operands before FPMulAdd, so a NaN operand
 * propagates with its sign flipped. */
static Outcome exec_fp_fma(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  uint64_t n = read_fp_scalar(s, insn->rn, datasize);
  const uint64_t m = read_fp_scalar(s, insn->rm, datasize);
  uint64_t addend = read_fp_scalar(s, insn->ra, datasize);
  if (insn->aux & A64_AUX_BIT0) n ^= fp_sign_bit(datasize);
  if (A64_AUX_FIELD(insn->aux, A64_AUX_FMA_NEGATE_ADDEND_POS, A64_AUX_BIT0)) addend ^= fp_sign_bit(datasize);
  A64_FP_Env env = {s->fpcr, 0};
  const uint64_t result = datasize == FP_DOUBLE_BITS
                              ? a64_fp64_muladd(addend, n, m, &env)
                              : a64_fp32_muladd((uint32_t)addend, (uint32_t)n, (uint32_t)m, &env);
  write_fp_scalar(s, insn->rd, result, datasize);
  return retire_sequential(s);
}

static uint32_t fp_compare_nzcv(const InterpreterState *s, uint64_t a, uint64_t b, bool signal,
                                uint32_t datasize) {
  A64_FP_Env env = {s->fpcr, 0};
  const uint32_t word = datasize == FP_DOUBLE_BITS
                            ? a64_fp64_compare(a, b, signal, &env)
                            : a64_fp32_compare((uint32_t)a, (uint32_t)b, signal, &env);
  return word >> A64_FP_NZCV_SHIFT;
}

static Outcome exec_fp_cmp(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  const bool with_zero = A64_AUX_FIELD(insn->aux, A64_AUX_FCMP_WITH_ZERO_POS, A64_AUX_BIT0) != 0;
  const uint64_t a = read_fp_scalar(s, insn->rn, datasize);
  const uint64_t b = with_zero ? 0u : read_fp_scalar(s, insn->rm, datasize);
  set_nzcv(s, fp_compare_nzcv(s, a, b, (insn->aux & A64_AUX_BIT0) != 0, datasize));
  return retire_sequential(s);
}

static Outcome exec_fp_ccmp(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  const uint32_t cond = A64_AUX_FIELD(insn->aux, A64_AUX_CMP_COND_POS, A64_AUX_COND_MASK);
  if (condition_holds(cond, get_nzcv(s))) {
    const bool signal = A64_AUX_FIELD(insn->aux, A64_AUX_FCCMP_SIGNAL_POS, A64_AUX_BIT0) != 0;
    set_nzcv(s, fp_compare_nzcv(s, read_fp_scalar(s, insn->rn, datasize),
                                read_fp_scalar(s, insn->rm, datasize), signal, datasize));
  } else {
    set_nzcv(s, insn->aux & A64_AUX_CMP_NZCV_MASK);
  }
  return retire_sequential(s);
}

static Outcome exec_fp_csel(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  const bool take_n = condition_holds(insn->aux & A64_AUX_COND_MASK, get_nzcv(s));
  write_fp_scalar(s, insn->rd, read_fp_scalar(s, take_n ? insn->rn : insn->rm, datasize), datasize);
  return retire_sequential(s);
}

/* FP-3: conversions and rounding to integral. Flags are computed and
 * discarded, as in FP-2 (FPSR's cumulative bits are not kept: J17 Q7). */

static Outcome exec_fp_cvt_prec(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t from = insn->aux & A64_AUX_FP_CVT_SRC_MASK;
  const uint32_t to = info->datasize;
  const uint64_t operand = read_fp_scalar(s, insn->rn, from);
  A64_FP_Env env = {s->fpcr, 0};
  uint64_t result;
  if (from == FP_DOUBLE_BITS) {
    result = to == FP_SINGLE_BITS ? a64_fp64_to_fp32(operand, &env) : a64_fp64_to_fp16(operand, &env);
  } else if (from == FP_SINGLE_BITS) {
    result = to == FP_DOUBLE_BITS ? a64_fp32_to_fp64((uint32_t)operand, &env)
                                  : a64_fp32_to_fp16((uint32_t)operand, &env);
  } else {
    result = to == FP_DOUBLE_BITS ? a64_fp16_to_fp64((uint16_t)operand, &env)
                                  : a64_fp16_to_fp32((uint16_t)operand, &env);
  }
  write_fp_scalar(s, insn->rd, result, to);
  return retire_sequential(s);
}

/* The rounding an FP-3 aux field names; A64_FP_ROUND_FPCR means FPCR.RMode. */
static inline uint32_t fp_aux_rounding(const InterpreterState *s, uint16_t aux) {
  const uint32_t rounding = aux & A64_AUX_FP_ROUND_MASK;
  if (rounding != A64_FP_ROUND_FPCR) return rounding;
  return (s->fpcr >> A64_FPCR_RMODE_SHIFT) & A64_FPCR_RMODE_MASK;
}

static Outcome exec_fp_round_int(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  const uint64_t operand = read_fp_scalar(s, insn->rn, datasize);
  const uint32_t rounding = fp_aux_rounding(s, insn->aux);
  const bool exact = (insn->aux >> A64_AUX_FP_EXACT_POS) & 1u;
  A64_FP_Env env = {s->fpcr, 0};
  const uint64_t result = datasize == FP_DOUBLE_BITS
                              ? a64_fp64_round_int(operand, rounding, exact, &env)
                              : a64_fp32_round_int((uint32_t)operand, rounding, exact, &env);
  write_fp_scalar(s, insn->rd, result, datasize);
  return retire_sequential(s);
}

static inline uint32_t fp_aux_int_bits(uint16_t aux) {
  return ((aux >> A64_AUX_FP_INT64_POS) & 1u) ? FP_INT64_BITS : FP_INT32_BITS;
}

static inline uint32_t fp_aux_fbits(uint16_t aux) {
  return (aux >> A64_AUX_FP_FBITS_POS) & A64_AUX_FP_FBITS_MASK;
}

static Outcome exec_fp_to_int(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  const uint64_t operand = read_fp_scalar(s, insn->rn, datasize);
  const uint32_t int_bits = fp_aux_int_bits(insn->aux);
  const uint32_t fbits = fp_aux_fbits(insn->aux);
  const bool is_unsigned = (insn->aux >> A64_AUX_FP_UNSIGNED_POS) & 1u;
  const uint32_t rounding = insn->aux & A64_AUX_FP_ROUND_MASK;
  A64_FP_Env env = {s->fpcr, 0};
  const uint64_t result =
      datasize == FP_DOUBLE_BITS
          ? a64_fp64_to_fixed(operand, fbits, int_bits, is_unsigned, rounding, &env)
          : a64_fp32_to_fixed((uint32_t)operand, fbits, int_bits, is_unsigned, rounding, &env);
  write_gpr(s, insn->rd, false, result & width_mask(int_bits));
  return retire_sequential(s);
}

static Outcome exec_fp_from_int(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t datasize = info->datasize;
  const uint32_t int_bits = fp_aux_int_bits(insn->aux);
  const uint64_t value = read_gpr(s, insn->rn, false) & width_mask(int_bits);
  const uint32_t fbits = fp_aux_fbits(insn->aux);
  const bool is_unsigned = (insn->aux >> A64_AUX_FP_UNSIGNED_POS) & 1u;
  A64_FP_Env env = {s->fpcr, 0};
  const uint64_t result = datasize == FP_DOUBLE_BITS
                              ? a64_fixed_to_fp64(value, fbits, int_bits, is_unsigned, &env)
                              : a64_fixed_to_fp32(value, fbits, int_bits, is_unsigned, &env);
  write_fp_scalar(s, insn->rd, result, datasize);
  return retire_sequential(s);
}

/* ---- Advanced SIMD integer (SIMD-1) ---- */

/* Lanes are little-endian, as the register file stores them. Every
 * executor copies its sources first (Vd may alias Vn or Vm), builds the
 * result in a local array and writes it once. */

#define VEC_HALF_BITS 64u
#define VEC_U_OP_MASK A64_AUX_VEC_OP_MASK
#define VEC_SHIFT_BYTE_MASK 0xFFu /* SSHL/USHL: the shift is Vm's low byte, signed */
#define VEC_REV16_BYTES 2u
#define VEC_REV32_BYTES 4u
#define VEC_REV64_BYTES 8u

static inline uint32_t vec_lane_bytes(uint16_t aux) { return 1u << (aux & A64_AUX_VEC_SIZE_MASK); }
static inline uint32_t vec_op(uint16_t aux) { return (aux >> A64_AUX_VEC_OP_POS) & VEC_U_OP_MASK; }
static inline uint64_t lane_mask(uint32_t bits) { return bits >= BITS_64 ? ~(uint64_t)0 : (((uint64_t)1 << bits) - 1u); }

static inline uint64_t lane_get(const uint8_t *v, uint32_t lane_bytes, uint32_t index) {
  uint64_t value = 0;
  memcpy(&value, v + index * lane_bytes, lane_bytes);
  return value;
}

static inline void lane_set(uint8_t *v, uint32_t lane_bytes, uint32_t index, uint64_t value) {
  memcpy(v + index * lane_bytes, &value, lane_bytes);
}

/* The lane's value sign-extended from `bits` (two's complement, as int64). */
static inline int64_t lane_signed(uint64_t value, uint32_t bits) {
  return (int64_t)A64_SEXT(value & lane_mask(bits), bits);
}

/* Arithmetic shift right, defined for negative values and any amount. */
static inline int64_t asr64(int64_t value, uint32_t amount) {
  if (amount >= BITS_64) return value < 0 ? -1 : 0;
  return value < 0 ? (int64_t)~(~(uint64_t)value >> amount) : (int64_t)((uint64_t)value >> amount);
}

/* Shift right by n >= 1, optionally rounding (adding 2^(n-1) first, without
 * overflow): the result is floor(v / 2^n) plus bit n-1 of v. */
static uint64_t shift_right(uint64_t value, uint32_t amount, uint32_t bits, bool is_signed, bool round) {
  const int64_t sv = lane_signed(value, bits);
  const uint64_t uv = value & lane_mask(bits);
  uint64_t result;
  uint64_t round_bit;
  if (is_signed) {
    result = (uint64_t)asr64(sv, amount);
    round_bit = (uint64_t)asr64(sv, amount - 1u) & 1u;
  } else {
    result = amount >= BITS_64 ? 0 : uv >> amount;
    round_bit = amount - 1u >= BITS_64 ? 0 : (uv >> (amount - 1u)) & 1u;
  }
  return round ? result + round_bit : result;
}

/* SSHL/USHL/SRSHL/URSHL: shift left by a positive count, right by a negative one. */
static uint64_t shift_by_register(uint64_t value, uint64_t count_lane, uint32_t bits, bool is_signed, bool round) {
  const int32_t count = (int8_t)(count_lane & VEC_SHIFT_BYTE_MASK);
  if (count >= 0) return (uint32_t)count >= bits ? 0 : value << count;
  return shift_right(value, (uint32_t)-count, bits, is_signed, round);
}

static inline uint64_t all_ones_if(bool condition) { return condition ? ~(uint64_t)0 : 0; }

/* ---- Saturation (SIMD-4). A clamp sets FPSR.QC; nothing clears it. ---- */

#define POLY_BYTE_BITS 8u

static inline void set_qc(InterpreterState *s) { s->fpsr |= A64_FPSR_QC; }
static inline int64_t signed_max(uint32_t bits) { return (int64_t)(lane_mask(bits) >> 1); }
static inline int64_t signed_min(uint32_t bits) { return -signed_max(bits) - 1; }

/* An exact signed value into a signed lane of `bits` (bits < 64 or a value
 * already in range). */
static uint64_t sat_signed(InterpreterState *s, int64_t value, uint32_t bits) {
  if (value > signed_max(bits)) { set_qc(s); return (uint64_t)signed_max(bits); }
  if (value < signed_min(bits)) { set_qc(s); return (uint64_t)signed_min(bits); }
  return (uint64_t)value;
}

/* An exact signed value into an unsigned lane of `bits` < 64. */
static uint64_t sat_unsigned_from_signed(InterpreterState *s, int64_t value, uint32_t bits) {
  if (value < 0) { set_qc(s); return 0; }
  if ((uint64_t)value > lane_mask(bits)) { set_qc(s); return lane_mask(bits); }
  return (uint64_t)value;
}

/* An unsigned value into an unsigned lane of `bits`. */
static uint64_t sat_unsigned(InterpreterState *s, uint64_t value, uint32_t bits) {
  if (value > lane_mask(bits)) { set_qc(s); return lane_mask(bits); }
  return value;
}

static inline uint64_t ext_lane(uint64_t value, uint32_t bits, bool is_signed) {
  return is_signed ? (uint64_t)lane_signed(value, bits) : value & lane_mask(bits);
}

/* SQADD, UQADD. Below 64 bits the sum is exact in int64. */
static uint64_t sat_add(InterpreterState *s, uint64_t x, uint64_t y, uint32_t bits, bool is_signed) {
  if (bits < BITS_64) {
    const int64_t sum = (int64_t)ext_lane(x, bits, is_signed) + (int64_t)ext_lane(y, bits, is_signed);
    return is_signed ? sat_signed(s, sum, bits) : sat_unsigned_from_signed(s, sum, bits);
  }
  const uint64_t r = x + y;
  if (is_signed) {
    if (((x ^ r) & (y ^ r)) >> (BITS_64 - 1u)) { set_qc(s); return (uint64_t)((x >> (BITS_64 - 1u)) ? INT64_MIN : INT64_MAX); }
    return r;
  }
  if (r < x) { set_qc(s); return UINT64_MAX; }
  return r;
}

/* SQSUB, UQSUB. */
static uint64_t sat_sub(InterpreterState *s, uint64_t x, uint64_t y, uint32_t bits, bool is_signed) {
  if (bits < BITS_64) {
    const int64_t diff = (int64_t)ext_lane(x, bits, is_signed) - (int64_t)ext_lane(y, bits, is_signed);
    return is_signed ? sat_signed(s, diff, bits) : sat_unsigned_from_signed(s, diff, bits);
  }
  const uint64_t r = x - y;
  if (is_signed) {
    if (((x ^ y) & (x ^ r)) >> (BITS_64 - 1u)) { set_qc(s); return (uint64_t)((x >> (BITS_64 - 1u)) ? INT64_MIN : INT64_MAX); }
    return r;
  }
  if (x < y) { set_qc(s); return 0; }
  return r;
}

/* SUQADD: a signed accumulator plus an unsigned operand, saturated signed. */
static uint64_t sat_add_signed_unsigned(InterpreterState *s, uint64_t acc, uint64_t operand, uint32_t bits) {
  if (bits < BITS_64) return sat_signed(s, lane_signed(acc, bits) + (int64_t)(operand & lane_mask(bits)), bits);
  if (operand <= (uint64_t)INT64_MAX) return sat_add(s, acc, operand, bits, true);
  /* operand >= 2^63: the exact sum is >= 0 when acc < 0, and too big otherwise. */
  const uint64_t sum = acc + operand;
  if ((int64_t)acc >= 0 || sum > (uint64_t)INT64_MAX) { set_qc(s); return (uint64_t)INT64_MAX; }
  return sum;
}

/* USQADD: an unsigned accumulator plus a signed operand, saturated unsigned. */
static uint64_t sat_add_unsigned_signed(InterpreterState *s, uint64_t acc, uint64_t operand, uint32_t bits) {
  if (bits < BITS_64) return sat_unsigned_from_signed(s, (int64_t)(acc & lane_mask(bits)) + lane_signed(operand, bits), bits);
  if ((int64_t)operand >= 0) return sat_add(s, acc, operand, bits, false);
  const uint64_t magnitude = (uint64_t)0 - operand;
  if (acc < magnitude) { set_qc(s); return 0; }
  return acc - magnitude;
}

/* SQABS, SQNEG: only the most negative value saturates. */
static uint64_t sat_abs_neg(InterpreterState *s, uint64_t x, uint32_t bits, bool negate) {
  const int64_t v = lane_signed(x, bits);
  if (v == signed_min(bits)) { set_qc(s); return (uint64_t)signed_max(bits); }
  return (negate || v < 0) ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
}

/* SQSHL, UQSHL, SQSHLU by a left shift of any size: the source is signed
 * unless src_unsigned, the destination unsigned when dst_unsigned. */
static uint64_t sat_shift_left(InterpreterState *s, uint64_t x, uint32_t shift, uint32_t bits, bool src_signed,
                               bool dst_signed) {
  if (src_signed) {
    const int64_t v = lane_signed(x, bits);
    if (v == 0) return 0;
    if (!dst_signed && v < 0) { set_qc(s); return 0; }
    if (dst_signed) {
      const uint64_t r = shift >= bits ? 0 : ((uint64_t)v << shift) & lane_mask(bits);
      if (shift < bits && asr64(lane_signed(r, bits), shift) == v) return r;
      set_qc(s);
      return (uint64_t)(v < 0 ? signed_min(bits) : signed_max(bits));
    }
    x = (uint64_t)v; /* non-negative: continue as unsigned */
  }
  const uint64_t u = x & lane_mask(bits);
  if (u == 0) return 0;
  const uint64_t r = shift >= bits ? 0 : (u << shift) & lane_mask(bits);
  if (shift < bits && (r >> shift) == u) return r;
  set_qc(s);
  return lane_mask(bits);
}

/* SQSHL, UQSHL, SQRSHL, UQRSHL (register): left by a positive count,
 * saturating; right by a negative one, optionally rounding. */
static uint64_t sat_shift_by_register(InterpreterState *s, uint64_t x, uint64_t count_lane, uint32_t bits,
                                      bool is_signed, bool round) {
  const int32_t count = (int8_t)(count_lane & VEC_SHIFT_BYTE_MASK);
  if (count >= 0) return sat_shift_left(s, x, (uint32_t)count, bits, is_signed, is_signed);
  return shift_right(x, (uint32_t)-count, bits, is_signed, round);
}

/* SQDMULH, SQRDMULH on H or S lanes: (2 * x * y [+ 2^(bits-1)]) >> bits.
 * Only min * min saturates. */
static uint64_t sat_doubling_mul_high(InterpreterState *s, uint64_t x, uint64_t y, uint32_t bits, bool round) {
  const int64_t a = lane_signed(x, bits), b = lane_signed(y, bits);
  if (a == signed_min(bits) && b == signed_min(bits)) { set_qc(s); return (uint64_t)signed_max(bits); }
  const int64_t doubled = 2 * a * b + (round ? (int64_t)1 << (bits - 1u) : 0);
  return (uint64_t)asr64(doubled, bits);
}

/* SQDMULL: 2 * x * y into a lane twice as wide. Only min * min saturates. */
static uint64_t sat_doubling_mul_long(InterpreterState *s, uint64_t x, uint64_t y, uint32_t bits) {
  const int64_t a = lane_signed(x, bits), b = lane_signed(y, bits);
  if (a == signed_min(bits) && b == signed_min(bits)) { set_qc(s); return (uint64_t)signed_max(2u * bits); }
  return (uint64_t)(2 * a * b);
}

/* Carry-less product of two bytes (PMUL keeps 8 bits, PMULL 16). */
static uint64_t poly_mul8(uint64_t x, uint64_t y) {
  uint64_t result = 0;
  for (uint32_t bit = 0; bit < POLY_BYTE_BITS; bit++) {
    if ((y >> bit) & 1u) result ^= (x & 0xFFu) << bit;
  }
  return result;
}

static void write_vec_result(InterpreterState *s, uint8_t field, const uint8_t *result, uint32_t datasize) {
  memset(s->v[field], 0, VEC_BYTES); /* a 64-bit operation zeros bits 127:64 */
  memcpy(s->v[field], result, datasize / BITS_PER_BYTE);
}

static uint64_t vec3_lane(InterpreterState *s, uint32_t op, uint64_t x, uint64_t y, uint64_t acc, uint32_t bits) {
  const int64_t sx = lane_signed(x, bits), sy = lane_signed(y, bits);
  const uint64_t ux = x & lane_mask(bits), uy = y & lane_mask(bits);
  /* Halving, absolute-difference, min/max and multiply forms have no 64-bit
   * lanes, so their int64 intermediates cannot overflow. */
  switch (op) {
    case A64_VEC3_SHADD: return (uint64_t)asr64(sx + sy, 1);
    case A64_VEC3_UHADD: return (ux + uy) >> 1;
    case A64_VEC3_SRHADD: return (uint64_t)asr64(sx + sy + 1, 1);
    case A64_VEC3_URHADD: return (ux + uy + 1u) >> 1;
    case A64_VEC3_SHSUB: return (uint64_t)asr64(sx - sy, 1);
    case A64_VEC3_UHSUB: return (uint64_t)asr64((int64_t)ux - (int64_t)uy, 1);
    case A64_VEC3_CMGT: return all_ones_if(sx > sy);
    case A64_VEC3_CMHI: return all_ones_if(ux > uy);
    case A64_VEC3_CMGE: return all_ones_if(sx >= sy);
    case A64_VEC3_CMHS: return all_ones_if(ux >= uy);
    case A64_VEC3_SSHL: return shift_by_register(x, y, bits, true, false);
    case A64_VEC3_USHL: return shift_by_register(x, y, bits, false, false);
    case A64_VEC3_SRSHL: return shift_by_register(x, y, bits, true, true);
    case A64_VEC3_URSHL: return shift_by_register(x, y, bits, false, true);
    case A64_VEC3_SMAX:
    case A64_VEC3_SMAXP: return sx > sy ? x : y;
    case A64_VEC3_UMAX:
    case A64_VEC3_UMAXP: return ux > uy ? x : y;
    case A64_VEC3_SMIN:
    case A64_VEC3_SMINP: return sx < sy ? x : y;
    case A64_VEC3_UMIN:
    case A64_VEC3_UMINP: return ux < uy ? x : y;
    case A64_VEC3_SABD: return (uint64_t)(sx > sy ? sx - sy : sy - sx);
    case A64_VEC3_UABD: return ux > uy ? ux - uy : uy - ux;
    case A64_VEC3_SABA: return acc + (uint64_t)(sx > sy ? sx - sy : sy - sx);
    case A64_VEC3_UABA: return acc + (ux > uy ? ux - uy : uy - ux);
    case A64_VEC3_ADD:
    case A64_VEC3_ADDP: return x + y;
    case A64_VEC3_SUB: return x - y;
    case A64_VEC3_CMTST: return all_ones_if((ux & uy) != 0);
    case A64_VEC3_CMEQ: return all_ones_if(ux == uy);
    case A64_VEC3_MLA: return acc + x * y;
    case A64_VEC3_MLS: return acc - x * y;
    case A64_VEC3_MUL: return x * y;
    case A64_VEC3_SQADD: return sat_add(s, x, y, bits, true);
    case A64_VEC3_UQADD: return sat_add(s, x, y, bits, false);
    case A64_VEC3_SQSUB: return sat_sub(s, x, y, bits, true);
    case A64_VEC3_UQSUB: return sat_sub(s, x, y, bits, false);
    case A64_VEC3_SQSHL: return sat_shift_by_register(s, x, y, bits, true, false);
    case A64_VEC3_UQSHL: return sat_shift_by_register(s, x, y, bits, false, false);
    case A64_VEC3_SQRSHL: return sat_shift_by_register(s, x, y, bits, true, true);
    case A64_VEC3_UQRSHL: return sat_shift_by_register(s, x, y, bits, false, true);
    case A64_VEC3_SQDMULH: return sat_doubling_mul_high(s, x, y, bits, false);
    case A64_VEC3_SQRDMULH: return sat_doubling_mul_high(s, x, y, bits, true);
    case A64_VEC3_PMUL: return poly_mul8(x, y);
    default: SWITCH_ASSERT(false, "vec3_lane: operation"); return 0;
  }
}

static inline bool vec3_is_pairwise(uint32_t op) {
  return op == A64_VEC3_ADDP || op == A64_VEC3_SMAXP || op == A64_VEC3_SMINP || op == A64_VEC3_UMAXP ||
         op == A64_VEC3_UMINP;
}

static Outcome exec_vec_arith3(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux), bits = lane_bytes * BITS_PER_BYTE;
  const uint32_t lanes = info->datasize / bits, op = vec_op(insn->aux);
  uint8_t n[VEC_BYTES], m[VEC_BYTES], d[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  memcpy(m, s->v[insn->rm], VEC_BYTES);
  memcpy(d, s->v[insn->rd], VEC_BYTES);
  const bool pairwise = vec3_is_pairwise(op);
  for (uint32_t i = 0; i < lanes; i++) {
    uint64_t x, y;
    if (pairwise) { /* lanes of Vm:Vn (Vn first), taken two at a time */
      const uint32_t first = 2u * i;
      const uint8_t *src = first < lanes ? n : m;
      x = lane_get(src, lane_bytes, first % lanes);
      y = lane_get(src, lane_bytes, first % lanes + 1u);
    } else {
      x = lane_get(n, lane_bytes, i);
      y = lane_get(m, lane_bytes, i);
    }
    lane_set(r, lane_bytes, i, vec3_lane(s, op, x, y, lane_get(d, lane_bytes, i), bits));
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static Outcome exec_vec_logic(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  uint8_t r[VEC_BYTES] = {0};
  for (uint32_t half = 0; half < info->datasize / VEC_HALF_BITS; half++) {
    const uint32_t offset = half * VEC_HALF_BYTES;
    const uint64_t n = read_vec_u64(s, insn->rn, offset), m = read_vec_u64(s, insn->rm, offset);
    const uint64_t d = read_vec_u64(s, insn->rd, offset);
    uint64_t value;
    switch (insn->aux & A64_AUX_VLOGIC_MASK) {
      case A64_VLOGIC_AND: value = n & m; break;
      case A64_VLOGIC_BIC: value = n & ~m; break;
      case A64_VLOGIC_ORR: value = n | m; break;
      case A64_VLOGIC_ORN: value = n | ~m; break;
      case A64_VLOGIC_EOR: value = n ^ m; break;
      case A64_VLOGIC_BSL: value = (n & d) | (m & ~d); break;   /* Vd selects */
      case A64_VLOGIC_BIT: value = (n & m) | (d & ~m); break;   /* insert where Vm is set */
      default: value = (n & ~m) | (d & m); break;               /* BIF: insert where Vm is clear */
    }
    memcpy(r + offset, &value, sizeof(value));
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static uint64_t lane_clz(uint64_t value, uint32_t bits) {
  uint32_t count = 0;
  while (count < bits && !((value >> (bits - 1u - count)) & 1u)) count++;
  return count;
}

static uint64_t lane_cls(uint64_t value, uint32_t bits) {
  /* The bits below the sign bit that equal it. */
  const uint64_t sign = (value >> (bits - 1u)) & 1u;
  uint32_t count = 0;
  while (count + 1u < bits && ((value >> (bits - 2u - count)) & 1u) == sign) count++;
  return count;
}

static uint64_t reverse_byte_bits(uint64_t byte) {
  uint64_t result = 0;
  for (uint32_t bit = 0; bit < BITS_PER_BYTE; bit++) result |= ((byte >> bit) & 1u) << (BITS_PER_BYTE - 1u - bit);
  return result;
}

static uint64_t popcount64(uint64_t value) {
  uint64_t count = 0;
  for (; value; value &= value - 1u) count++;
  return count;
}

/* REV16/32/64: reverse the lanes within each container. */
static void reverse_lanes(uint8_t *r, const uint8_t *n, uint32_t lane_bytes, uint32_t container_bytes,
                          uint32_t total_bytes) {
  const uint32_t per = container_bytes / lane_bytes;
  for (uint32_t i = 0; i < total_bytes / lane_bytes; i++) {
    const uint32_t base = i - i % per;
    lane_set(r, lane_bytes, base + (per - 1u - i % per), lane_get(n, lane_bytes, i));
  }
}

/* XTN, SHRN, RSHRN: narrowed lanes go to the lower half, zeroing the upper
 * one, or (the "2" forms) to the upper half, keeping the lower one. */
static void write_narrowed(InterpreterState *s, uint8_t field, const uint8_t *half, bool upper) {
  uint8_t r[VEC_BYTES] = {0};
  if (upper) memcpy(r, s->v[field], VEC_HALF_BYTES);
  memcpy(r + (upper ? VEC_HALF_BYTES : 0u), half, VEC_HALF_BYTES);
  memcpy(s->v[field], r, VEC_BYTES);
}

/* XTN and the saturating narrows: lanes twice as wide become lanes of
 * `bits`. Vector forms fill a half register (write_narrowed); scalar forms
 * one lane, zeroing the rest. */
static uint64_t narrow_lane(InterpreterState *s, uint32_t op, uint64_t wide, uint32_t bits) {
  switch (op) {
    case A64_VEC2_SQXTN: return sat_signed(s, lane_signed(wide, 2u * bits), bits);
    case A64_VEC2_SQXTUN: return sat_unsigned_from_signed(s, lane_signed(wide, 2u * bits), bits);
    case A64_VEC2_UQXTN: return sat_unsigned(s, wide & lane_mask(2u * bits), bits);
    default: return wide; /* XTN */
  }
}

static Outcome write_narrow_result(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info,
                                   const uint8_t *half, bool scalar, bool upper) {
  if (scalar) {
    write_vec_result(s, insn->rd, half, info->datasize);
  } else {
    write_narrowed(s, insn->rd, half, upper);
  }
  return retire_sequential(s);
}

static Outcome exec_vec_arith1(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux), bits = lane_bytes * BITS_PER_BYTE;
  const uint32_t total = info->datasize / BITS_PER_BYTE, op = vec_op(insn->aux);
  const bool scalar = info->family == A64_FAMILY_VEC_ARITH1_SCALAR;
  const bool upper = (insn->aux >> A64_AUX_VEC_UPPER_MISC_POS) & 1u;
  uint8_t n[VEC_BYTES], d[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  memcpy(d, s->v[insn->rd], VEC_BYTES);
  switch (op) {
    case A64_VEC2_REV16: reverse_lanes(r, n, lane_bytes, VEC_REV16_BYTES, total); break;
    case A64_VEC2_REV32: reverse_lanes(r, n, lane_bytes, VEC_REV32_BYTES, total); break;
    case A64_VEC2_REV64: reverse_lanes(r, n, lane_bytes, VEC_REV64_BYTES, total); break;
    case A64_VEC2_XTN:
    case A64_VEC2_SQXTN:
    case A64_VEC2_UQXTN:
    case A64_VEC2_SQXTUN: {
      uint8_t half[VEC_HALF_BYTES] = {0};
      const uint32_t lanes = scalar ? 1u : VEC_HALF_BYTES / lane_bytes;
      for (uint32_t i = 0; i < lanes; i++) {
        lane_set(half, lane_bytes, i, narrow_lane(s, op, lane_get(n, 2u * lane_bytes, i), bits));
      }
      return write_narrow_result(s, insn, info, half, scalar, upper);
    }
    case A64_VEC2_SADDLP:
    case A64_VEC2_UADDLP:
    case A64_VEC2_SADALP:
    case A64_VEC2_UADALP: { /* adjacent pairs, widened and summed (into Vd) */
      const bool is_signed = op == A64_VEC2_SADDLP || op == A64_VEC2_SADALP;
      const bool accumulate = op == A64_VEC2_SADALP || op == A64_VEC2_UADALP;
      for (uint32_t i = 0; i < total / (2u * lane_bytes); i++) {
        uint64_t sum = ext_lane(lane_get(n, lane_bytes, 2u * i), bits, is_signed) +
                       ext_lane(lane_get(n, lane_bytes, 2u * i + 1u), bits, is_signed);
        if (accumulate) sum += lane_get(d, 2u * lane_bytes, i);
        lane_set(r, 2u * lane_bytes, i, sum);
      }
      break;
    }
    case A64_VEC2_SHLL: { /* the lower (upper) half widened, shifted by the element width */
      const uint8_t *src = n + (upper ? VEC_HALF_BYTES : 0u);
      for (uint32_t i = 0; i < VEC_HALF_BYTES / lane_bytes; i++) {
        lane_set(r, 2u * lane_bytes, i, lane_get(src, lane_bytes, i) << bits);
      }
      memcpy(s->v[insn->rd], r, VEC_BYTES);
      return retire_sequential(s);
    }
    default:
      for (uint32_t i = 0; i < total / lane_bytes; i++) {
        const uint64_t x = lane_get(n, lane_bytes, i) & lane_mask(bits);
        const int64_t sx = lane_signed(x, bits);
        uint64_t value;
        switch (op) {
          case A64_VEC2_CLS: value = lane_cls(x, bits); break;
          case A64_VEC2_CLZ: value = lane_clz(x, bits); break;
          case A64_VEC2_CNT: value = popcount64(x); break;
          case A64_VEC2_NOT_RBIT: /* size 0 is NOT; size 1 (RBIT) still works on bytes */
            value = (insn->aux & A64_AUX_VEC_SIZE_MASK) ? 0 : ~x;
            break;
          case A64_VEC2_CMGT_ZERO: value = all_ones_if(sx > 0); break;
          case A64_VEC2_CMGE_ZERO: value = all_ones_if(sx >= 0); break;
          case A64_VEC2_CMEQ_ZERO: value = all_ones_if(x == 0); break;
          case A64_VEC2_CMLE_ZERO: value = all_ones_if(sx <= 0); break;
          case A64_VEC2_CMLT_ZERO: value = all_ones_if(sx < 0); break;
          case A64_VEC2_ABS: value = sx < 0 ? (uint64_t)0 - x : x; break;
          case A64_VEC2_SQABS: value = sat_abs_neg(s, x, bits, false); break;
          case A64_VEC2_SQNEG: value = sat_abs_neg(s, x, bits, true); break;
          case A64_VEC2_SUQADD: value = sat_add_signed_unsigned(s, lane_get(d, lane_bytes, i), x, bits); break;
          case A64_VEC2_USQADD: value = sat_add_unsigned_signed(s, lane_get(d, lane_bytes, i), x, bits); break;
          default: value = (uint64_t)0 - x; break; /* NEG */
        }
        lane_set(r, lane_bytes, i, value);
      }
      if (op == A64_VEC2_NOT_RBIT && (insn->aux & A64_AUX_VEC_SIZE_MASK)) {
        for (uint32_t i = 0; i < total; i++) r[i] = (uint8_t)reverse_byte_bits(n[i]);
      }
      break;
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static inline bool vshift_is_narrow(uint32_t op) {
  return op == A64_VSHIFT_SHRN || op == A64_VSHIFT_RSHRN || op == A64_VSHIFT_SQSHRN || op == A64_VSHIFT_UQSHRN ||
         op == A64_VSHIFT_SQRSHRN || op == A64_VSHIFT_UQRSHRN || op == A64_VSHIFT_SQSHRUN ||
         op == A64_VSHIFT_SQRSHRUN;
}

/* A narrowing right shift of a lane of 2 * bits into a lane of bits. */
static uint64_t narrow_shift_lane(InterpreterState *s, uint32_t op, uint64_t wide, uint32_t shift, uint32_t bits) {
  const bool round = op == A64_VSHIFT_RSHRN || op == A64_VSHIFT_SQRSHRN || op == A64_VSHIFT_UQRSHRN ||
                     op == A64_VSHIFT_SQRSHRUN;
  switch (op) {
    case A64_VSHIFT_SQSHRN:
    case A64_VSHIFT_SQRSHRN:
      return sat_signed(s, (int64_t)shift_right(wide, shift, 2u * bits, true, round), bits);
    case A64_VSHIFT_SQSHRUN:
    case A64_VSHIFT_SQRSHRUN:
      return sat_unsigned_from_signed(s, (int64_t)shift_right(wide, shift, 2u * bits, true, round), bits);
    case A64_VSHIFT_UQSHRN:
    case A64_VSHIFT_UQRSHRN:
      return sat_unsigned(s, shift_right(wide, shift, 2u * bits, false, round), bits);
    default: return shift_right(wide, shift, 2u * bits, false, round); /* SHRN, RSHRN */
  }
}

static Outcome exec_vec_shift_imm(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux), bits = lane_bytes * BITS_PER_BYTE;
  const uint32_t op = vec_op(insn->aux);
  const uint32_t shift = (insn->aux >> A64_AUX_VEC_SHIFT_POS) & A64_AUX_VEC_SHIFT_MASK;
  const bool upper = (insn->aux >> A64_AUX_VEC_UPPER_SHIFT_POS) & 1u;
  const bool scalar = info->family == A64_FAMILY_VEC_SHIFT_IMM_SCALAR;
  uint8_t n[VEC_BYTES], d[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  memcpy(d, s->v[insn->rd], VEC_BYTES);
  if (vshift_is_narrow(op)) {
    uint8_t half[VEC_HALF_BYTES] = {0};
    const uint32_t lanes = scalar ? 1u : VEC_HALF_BYTES / lane_bytes;
    for (uint32_t i = 0; i < lanes; i++) {
      lane_set(half, lane_bytes, i, narrow_shift_lane(s, op, lane_get(n, 2u * lane_bytes, i), shift, bits));
    }
    return write_narrow_result(s, insn, info, half, scalar, upper);
  }
  if (op == A64_VSHIFT_SSHLL || op == A64_VSHIFT_USHLL) {
    const uint8_t *src = n + (upper ? VEC_HALF_BYTES : 0u);
    for (uint32_t i = 0; i < VEC_HALF_BYTES / lane_bytes; i++) {
      const uint64_t x = lane_get(src, lane_bytes, i);
      const uint64_t wide = op == A64_VSHIFT_SSHLL ? (uint64_t)lane_signed(x, bits) : x;
      lane_set(r, 2u * lane_bytes, i, wide << shift);
    }
    memcpy(s->v[insn->rd], r, VEC_BYTES);
    return retire_sequential(s);
  }
  const uint64_t mask = lane_mask(bits);
  for (uint32_t i = 0; i < info->datasize / bits; i++) {
    const uint64_t x = lane_get(n, lane_bytes, i) & mask, acc = lane_get(d, lane_bytes, i);
    uint64_t value;
    switch (op) {
      case A64_VSHIFT_SSHR: value = shift_right(x, shift, bits, true, false); break;
      case A64_VSHIFT_USHR: value = shift_right(x, shift, bits, false, false); break;
      case A64_VSHIFT_SRSHR: value = shift_right(x, shift, bits, true, true); break;
      case A64_VSHIFT_URSHR: value = shift_right(x, shift, bits, false, true); break;
      case A64_VSHIFT_SSRA: value = acc + shift_right(x, shift, bits, true, false); break;
      case A64_VSHIFT_USRA: value = acc + shift_right(x, shift, bits, false, false); break;
      case A64_VSHIFT_SRSRA: value = acc + shift_right(x, shift, bits, true, true); break;
      case A64_VSHIFT_URSRA: value = acc + shift_right(x, shift, bits, false, true); break;
      case A64_VSHIFT_SRI: { /* shift right and insert: Vd keeps the top `shift` bits */
        const uint64_t inserted = shift >= bits ? 0 : mask >> shift;
        value = (acc & ~inserted) | (shift >= bits ? 0 : x >> shift);
        break;
      }
      case A64_VSHIFT_SLI: { /* shift left and insert: Vd keeps the low `shift` bits */
        const uint64_t inserted = (mask << shift) & mask;
        value = (acc & ~inserted) | ((x << shift) & inserted);
        break;
      }
      case A64_VSHIFT_SQSHL: value = sat_shift_left(s, x, shift, bits, true, true); break;
      case A64_VSHIFT_UQSHL: value = sat_shift_left(s, x, shift, bits, false, false); break;
      case A64_VSHIFT_SQSHLU: value = sat_shift_left(s, x, shift, bits, true, false); break;
      default: value = x << shift; break; /* SHL */
    }
    lane_set(r, lane_bytes, i, value);
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static Outcome exec_vec_reduce(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux), bits = lane_bytes * BITS_PER_BYTE;
  const uint32_t lanes = info->datasize / bits, op = vec_op(insn->aux);
  uint64_t result = lane_get(s->v[insn->rn], lane_bytes, 0);
  if (op == A64_VREDUCE_SADDLV) result = (uint64_t)lane_signed(result, bits);
  for (uint32_t i = 1; i < lanes; i++) {
    const uint64_t x = lane_get(s->v[insn->rn], lane_bytes, i);
    const int64_t sx = lane_signed(x, bits), sr = lane_signed(result, bits);
    switch (op) {
      case A64_VREDUCE_SADDLV: result += (uint64_t)sx; break;
      case A64_VREDUCE_SMAXV: result = sx > sr ? x : result; break;
      case A64_VREDUCE_SMINV: result = sx < sr ? x : result; break;
      case A64_VREDUCE_UMAXV: result = x > result ? x : result; break;
      case A64_VREDUCE_UMINV: result = x < result ? x : result; break;
      default: result += x; break; /* ADDV, UADDLV */
    }
  }
  /* SADDLV and UADDLV produce a scalar twice the lane width. */
  const uint32_t out_bytes = (op == A64_VREDUCE_SADDLV || op == A64_VREDUCE_UADDLV) ? 2u * lane_bytes : lane_bytes;
  write_vec_scalar(s, insn->rd, &result, out_bytes);
  return retire_sequential(s);
}

static Outcome exec_vec_permute(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux), lanes = info->datasize / (lane_bytes * BITS_PER_BYTE);
  const uint32_t opcode = (insn->aux >> A64_AUX_VPERM_POS) & A64_AUX_VPERM_MASK;
  const uint32_t second = (opcode & A64_VPERM_SECOND) ? 1u : 0u, half = lanes / 2u;
  uint8_t n[VEC_BYTES], m[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  memcpy(m, s->v[insn->rm], VEC_BYTES);
  for (uint32_t i = 0; i < lanes; i++) {
    uint64_t value;
    switch (opcode & A64_VPERM_KIND_MASK) {
      case A64_VPERM_UZP: { /* even (UZP1) or odd (UZP2) lanes of Vm:Vn */
        const uint32_t source = 2u * i + second;
        value = lane_get(source < lanes ? n : m, lane_bytes, source % lanes);
        break;
      }
      case A64_VPERM_TRN: /* lanes 2k+second of Vn and Vm, interleaved */
        value = lane_get(i % 2u ? m : n, lane_bytes, i - i % 2u + second);
        break;
      default: /* ZIP: the lower (ZIP1) or upper (ZIP2) halves, interleaved */
        value = lane_get(i % 2u ? m : n, lane_bytes, i / 2u + second * half);
        break;
    }
    lane_set(r, lane_bytes, i, value);
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static Outcome exec_vec_ext(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t bytes = info->datasize / BITS_PER_BYTE;
  uint8_t both[2u * VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(both, s->v[insn->rn], bytes); /* Vm:Vn, Vn in the low bytes */
  memcpy(both + bytes, s->v[insn->rm], bytes);
  memcpy(r, both + insn->imm, bytes);
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static inline uint32_t vcopy_index(uint16_t aux, uint32_t pos) {
  return (aux >> pos) & A64_AUX_VCOPY_INDEX_MASK;
}

static void broadcast(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info, uint64_t value) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux);
  uint8_t r[VEC_BYTES] = {0};
  for (uint32_t i = 0; i < info->datasize / (lane_bytes * BITS_PER_BYTE); i++) lane_set(r, lane_bytes, i, value);
  write_vec_result(s, insn->rd, r, info->datasize);
}

static Outcome exec_vec_dup_elem(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  broadcast(s, insn, info, lane_get(s->v[insn->rn], vec_lane_bytes(insn->aux), vcopy_index(insn->aux, A64_AUX_VCOPY_SRC_POS)));
  return retire_sequential(s);
}

static Outcome exec_vec_dup_gpr(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  broadcast(s, insn, info, read_gpr(s, insn->rn, false));
  return retire_sequential(s);
}

static Outcome exec_vec_ins_gpr(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  (void)info;
  lane_set(s->v[insn->rd], vec_lane_bytes(insn->aux), vcopy_index(insn->aux, A64_AUX_VCOPY_DST_POS),
           read_gpr(s, insn->rn, false));
  return retire_sequential(s);
}

static Outcome exec_vec_ins_elem(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  (void)info;
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux);
  const uint64_t value = lane_get(s->v[insn->rn], lane_bytes, vcopy_index(insn->aux, A64_AUX_VCOPY_SRC_POS));
  lane_set(s->v[insn->rd], lane_bytes, vcopy_index(insn->aux, A64_AUX_VCOPY_DST_POS), value);
  return retire_sequential(s);
}

static Outcome exec_vec_mov_to_gpr(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux);
  uint64_t value = lane_get(s->v[insn->rn], lane_bytes, vcopy_index(insn->aux, A64_AUX_VCOPY_SRC_POS));
  if ((insn->aux >> A64_AUX_VCOPY_SIGNED_POS) & 1u) value = (uint64_t)lane_signed(value, lane_bytes * BITS_PER_BYTE);
  write_gpr(s, insn->rd, false, value & width_mask(info->datasize)); /* SMOV to W zeros bits 63:32 */
  return retire_sequential(s);
}

static Outcome exec_vec_imm(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  uint8_t r[VEC_BYTES] = {0};
  for (uint32_t half = 0; half < info->datasize / VEC_HALF_BITS; half++) {
    const uint32_t offset = half * VEC_HALF_BYTES;
    const uint64_t d = read_vec_u64(s, insn->rd, offset);
    uint64_t value = insn->imm;
    switch (insn->aux & A64_AUX_VIMM_MASK) {
      case A64_VIMM_ORR: value |= d; break;
      case A64_VIMM_AND: value &= d; break;
      default: break;
    }
    memcpy(r + offset, &value, sizeof(value));
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

/* ---- Advanced SIMD integer, second part (SIMD-4) ---- */

static inline bool aux_bit(uint16_t aux, uint32_t pos) { return (aux >> pos) & 1u; }

/* One long (widening) lane: x and y are already extended to the wide lane
 * (2 * bits), acc is the wide Vd lane. op is an A64_VEC3D_* code. */
static uint64_t long_lane(InterpreterState *s, uint32_t op, uint64_t x, uint64_t y, uint64_t acc, uint32_t bits) {
  const uint32_t wide_bits = 2u * bits;
  switch (op) {
    case A64_VEC3D_SADDL: case A64_VEC3D_UADDL:
    case A64_VEC3D_SADDW: case A64_VEC3D_UADDW: return x + y;
    case A64_VEC3D_SSUBL: case A64_VEC3D_USUBL:
    case A64_VEC3D_SSUBW: case A64_VEC3D_USUBW: return x - y;
    case A64_VEC3D_SABDL: return (int64_t)x > (int64_t)y ? x - y : y - x;
    case A64_VEC3D_UABDL: return x > y ? x - y : y - x;
    case A64_VEC3D_SABAL: return acc + ((int64_t)x > (int64_t)y ? x - y : y - x);
    case A64_VEC3D_UABAL: return acc + (x > y ? x - y : y - x);
    case A64_VEC3D_SMLAL: case A64_VEC3D_UMLAL: return acc + x * y;
    case A64_VEC3D_SMLSL: case A64_VEC3D_UMLSL: return acc - x * y;
    case A64_VEC3D_SMULL: case A64_VEC3D_UMULL: return x * y;
    case A64_VEC3D_PMULL: return poly_mul8(x, y);
    case A64_VEC3D_SQDMULL: return sat_doubling_mul_long(s, x, y, bits);
    case A64_VEC3D_SQDMLAL:
      return sat_add(s, acc & lane_mask(wide_bits), sat_doubling_mul_long(s, x, y, bits), wide_bits, true);
    case A64_VEC3D_SQDMLSL:
      return sat_sub(s, acc & lane_mask(wide_bits), sat_doubling_mul_long(s, x, y, bits), wide_bits, true);
    default: SWITCH_ASSERT(false, "long_lane: operation"); return 0;
  }
}

static inline bool vec3d_is_signed(uint32_t op) { return !((op >> A64_VEC_U_POS) & 1u); }
static inline bool vec3d_is_wide(uint32_t op) {
  return op == A64_VEC3D_SADDW || op == A64_VEC3D_UADDW || op == A64_VEC3D_SSUBW || op == A64_VEC3D_USUBW;
}
static inline bool vec3d_is_narrow(uint32_t op) {
  return op == A64_VEC3D_ADDHN || op == A64_VEC3D_RADDHN || op == A64_VEC3D_SUBHN || op == A64_VEC3D_RSUBHN;
}

/* Writes the wide result of a long operation: a whole register, or (scalar)
 * one lane with the rest zeroed. */
static void write_long_result(InterpreterState *s, uint8_t field, const uint8_t *r, const A64_Op_Info *info,
                              bool scalar) {
  write_vec_result(s, field, r, scalar ? info->datasize : VEC_BYTES * BITS_PER_BYTE);
}

static Outcome exec_vec_arith3_diff(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux), bits = lane_bytes * BITS_PER_BYTE;
  const uint32_t op = vec_op(insn->aux), wide_bytes = 2u * lane_bytes;
  const bool upper = aux_bit(insn->aux, A64_AUX_VEC_UPPER_POS), scalar = aux_bit(insn->aux, A64_AUX_VEC_SCALAR_POS);
  const uint32_t lanes = scalar ? 1u : VEC_HALF_BYTES / lane_bytes;
  const uint32_t half = upper ? VEC_HALF_BYTES : 0u;
  uint8_t n[VEC_BYTES], m[VEC_BYTES], d[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  memcpy(m, s->v[insn->rm], VEC_BYTES);
  memcpy(d, s->v[insn->rd], VEC_BYTES);
  if (op == A64_VEC3D_PMULL && lane_bytes == VEC_HALF_BYTES) { /* 1Q (Crypto): one 128-bit product */
    uint64_t product[2];
    a64_pmull64(lane_get(n + half, VEC_HALF_BYTES, 0), lane_get(m + half, VEC_HALF_BYTES, 0), product);
    lane_set(r, VEC_HALF_BYTES, 0, product[0]);
    lane_set(r, VEC_HALF_BYTES, 1, product[1]);
    write_vec_result(s, insn->rd, r, VEC_BYTES * BITS_PER_BYTE);
    return retire_sequential(s);
  }
  if (vec3d_is_narrow(op)) { /* ADDHN, SUBHN (R: rounding): the high half of each wide sum */
    const bool round = op == A64_VEC3D_RADDHN || op == A64_VEC3D_RSUBHN;
    const bool subtract = op == A64_VEC3D_SUBHN || op == A64_VEC3D_RSUBHN;
    uint8_t narrow[VEC_HALF_BYTES];
    for (uint32_t i = 0; i < lanes; i++) {
      const uint64_t x = lane_get(n, wide_bytes, i), y = lane_get(m, wide_bytes, i);
      const uint64_t sum = (subtract ? x - y : x + y) + (round ? (uint64_t)1 << (bits - 1u) : 0);
      lane_set(narrow, lane_bytes, i, sum >> bits);
    }
    write_narrowed(s, insn->rd, narrow, upper);
    return retire_sequential(s);
  }
  const bool is_signed = vec3d_is_signed(op) && op != A64_VEC3D_PMULL;
  for (uint32_t i = 0; i < lanes; i++) {
    const uint64_t x = vec3d_is_wide(op) ? lane_get(n, wide_bytes, i)
                                         : ext_lane(lane_get(n + half, lane_bytes, i), bits, is_signed);
    const uint64_t y = ext_lane(lane_get(m + half, lane_bytes, i), bits, is_signed);
    lane_set(r, wide_bytes, i, long_lane(s, op, x, y, lane_get(d, wide_bytes, i), bits));
  }
  write_long_result(s, insn->rd, r, info, scalar);
  return retire_sequential(s);
}

/* The A64_VEC3D_* operation of a long by-element form, or 0 with
 * *same_width set for MLA, MLS, MUL, SQDMULH and SQRDMULH (returned as
 * their A64_VEC3_* code instead). */
static uint32_t velem_operation(uint32_t op, bool *same_width) {
  *same_width = true;
  switch (op) {
    case A64_VELEM_MLA: return A64_VEC3_MLA;
    case A64_VELEM_MLS: return A64_VEC3_MLS;
    case A64_VELEM_MUL: return A64_VEC3_MUL;
    case A64_VELEM_SQDMULH: return A64_VEC3_SQDMULH;
    case A64_VELEM_SQRDMULH: return A64_VEC3_SQRDMULH;
    default: break;
  }
  *same_width = false;
  switch (op) {
    case A64_VELEM_SMLAL: return A64_VEC3D_SMLAL;
    case A64_VELEM_UMLAL: return A64_VEC3D_UMLAL;
    case A64_VELEM_SMLSL: return A64_VEC3D_SMLSL;
    case A64_VELEM_UMLSL: return A64_VEC3D_UMLSL;
    case A64_VELEM_SMULL: return A64_VEC3D_SMULL;
    case A64_VELEM_UMULL: return A64_VEC3D_UMULL;
    case A64_VELEM_SQDMLAL: return A64_VEC3D_SQDMLAL;
    case A64_VELEM_SQDMLSL: return A64_VEC3D_SQDMLSL;
    default: return A64_VEC3D_SQDMULL;
  }
}

static Outcome exec_vec_elem(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t lane_bytes = vec_lane_bytes(insn->aux), bits = lane_bytes * BITS_PER_BYTE;
  const bool upper = aux_bit(insn->aux, A64_AUX_VEC_UPPER_POS), scalar = aux_bit(insn->aux, A64_AUX_VEC_SCALAR_POS);
  const uint32_t index = (insn->aux >> A64_AUX_VELEM_INDEX_POS) & A64_AUX_VELEM_INDEX_MASK;
  bool same_width;
  const uint32_t op = velem_operation(vec_op(insn->aux), &same_width);
  uint8_t n[VEC_BYTES], d[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  memcpy(d, s->v[insn->rd], VEC_BYTES);
  const uint64_t element = lane_get(s->v[insn->rm], lane_bytes, index);
  if (same_width) {
    for (uint32_t i = 0; i < info->datasize / bits; i++) {
      lane_set(r, lane_bytes, i, vec3_lane(s, op, lane_get(n, lane_bytes, i), element, lane_get(d, lane_bytes, i), bits));
    }
    write_vec_result(s, insn->rd, r, info->datasize);
    return retire_sequential(s);
  }
  const bool is_signed = vec3d_is_signed(op);
  const uint32_t lanes = scalar ? 1u : VEC_HALF_BYTES / lane_bytes, half = upper ? VEC_HALF_BYTES : 0u;
  const uint64_t y = ext_lane(element, bits, is_signed);
  for (uint32_t i = 0; i < lanes; i++) {
    const uint64_t x = ext_lane(lane_get(n + half, lane_bytes, i), bits, is_signed);
    lane_set(r, 2u * lane_bytes, i, long_lane(s, op, x, y, lane_get(d, 2u * lane_bytes, i), bits));
  }
  write_long_result(s, insn->rd, r, info, scalar);
  return retire_sequential(s);
}

#define VTBL_MAX_REGS 4u

static Outcome exec_vec_table(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t regs = (insn->aux & A64_AUX_VTBL_LEN_MASK) + 1u;
  const bool tbx = aux_bit(insn->aux, A64_AUX_VTBL_TBX_POS);
  uint8_t table[VTBL_MAX_REGS * VEC_BYTES], indices[VEC_BYTES], r[VEC_BYTES] = {0};
  for (uint32_t k = 0; k < regs; k++) {
    memcpy(table + k * VEC_BYTES, s->v[(insn->rn + k) % CPU_VECTOR_REGISTER_COUNT], VEC_BYTES);
  }
  memcpy(indices, s->v[insn->rm], VEC_BYTES);
  memcpy(r, s->v[insn->rd], VEC_BYTES);
  for (uint32_t i = 0; i < info->datasize / BITS_PER_BYTE; i++) {
    if (indices[i] < regs * VEC_BYTES) {
      r[i] = table[indices[i]];
    } else if (!tbx) {
      r[i] = 0; /* TBL: out of range gives 0; TBX keeps Vd's byte */
    }
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

/* ---- Advanced SIMD floating point (SIMD-2) ---- */

/* Every lane goes through fp.h with FPCR, as a scalar FP instruction does;
 * the flags the library reports are dropped (DESIGN.md section 9). Lanes
 * are single or double precision (A64_AUX_VFP bit 0). As in SIMD-1, the
 * sources are copied before the result is written, so Vd may alias them. */

#define VFP_SINGLE_BYTES 4u
#define VFP_DOUBLE_BYTES 8u
#define VFP_HALF_BYTES 2u
#define VFP_MAX_REDUCE_LANES 4u

static inline bool vfp_is_double(uint16_t aux) { return (aux & A64_AUX_VFP_DOUBLE_MASK) != 0; }
static inline uint32_t vfp_op(uint16_t aux) { return (aux >> A64_AUX_VFP_OP_POS) & A64_AUX_VFP_OP_MASK; }
static inline uint32_t vfp_lane_bytes(bool dbl) { return dbl ? VFP_DOUBLE_BYTES : VFP_SINGLE_BYTES; }
static inline uint64_t vfp_sign(bool dbl) { return fp_sign_bit(dbl ? FP_DOUBLE_BITS : FP_SINGLE_BITS); }

/* One library call in the lane's precision. */
#define VFP_CALL2(dbl, name, a, b, env) \
  ((dbl) ? a64_fp64_##name((a), (b), (env)) : (uint64_t)a64_fp32_##name((uint32_t)(a), (uint32_t)(b), (env)))
#define VFP_CALL1(dbl, name, a, env) \
  ((dbl) ? a64_fp64_##name((a), (env)) : (uint64_t)a64_fp32_##name((uint32_t)(a), (env)))

/* FPCompare's NZCV for a and b. */
static uint32_t vfp_compare(bool dbl, uint64_t a, uint64_t b, bool signal, A64_FP_Env *env) {
  const uint32_t word = dbl ? a64_fp64_compare(a, b, signal, env)
                            : a64_fp32_compare((uint32_t)a, (uint32_t)b, signal, env);
  return word >> A64_FP_NZCV_SHIFT;
}

/* FPCompareEQ (quiet), FPCompareGE and FPCompareGT (signaling) as a mask. */
static uint64_t vfp_cmp_eq(bool dbl, uint64_t a, uint64_t b, A64_FP_Env *env) {
  return all_ones_if(vfp_compare(dbl, a, b, false, env) == A64_FP_NZCV_EQUAL);
}
static uint64_t vfp_cmp_ge(bool dbl, uint64_t a, uint64_t b, A64_FP_Env *env) {
  const uint32_t nzcv = vfp_compare(dbl, a, b, true, env);
  return all_ones_if(nzcv == A64_FP_NZCV_EQUAL || nzcv == A64_FP_NZCV_GREATER);
}
static uint64_t vfp_cmp_gt(bool dbl, uint64_t a, uint64_t b, A64_FP_Env *env) {
  return all_ones_if(vfp_compare(dbl, a, b, true, env) == A64_FP_NZCV_GREATER);
}

static uint64_t vfp_arith3_lane(uint32_t op, bool dbl, uint64_t a, uint64_t b, uint64_t acc, A64_FP_Env *env) {
  const uint64_t sign = vfp_sign(dbl);
  switch (op) {
    case A64_VFP3_FADD:
    case A64_VFP3_FADDP: return VFP_CALL2(dbl, add, a, b, env);
    case A64_VFP3_FSUB: return VFP_CALL2(dbl, sub, a, b, env);
    case A64_VFP3_FMUL: return VFP_CALL2(dbl, mul, a, b, env);
    case A64_VFP3_FDIV: return VFP_CALL2(dbl, div, a, b, env);
    case A64_VFP3_FMULX: return VFP_CALL2(dbl, mulx, a, b, env);
    case A64_VFP3_FMAX:
    case A64_VFP3_FMAXP: return VFP_CALL2(dbl, max, a, b, env);
    case A64_VFP3_FMIN:
    case A64_VFP3_FMINP: return VFP_CALL2(dbl, min, a, b, env);
    case A64_VFP3_FMAXNM:
    case A64_VFP3_FMAXNMP: return VFP_CALL2(dbl, maxnum, a, b, env);
    case A64_VFP3_FMINNM:
    case A64_VFP3_FMINNMP: return VFP_CALL2(dbl, minnum, a, b, env);
    case A64_VFP3_FMLA:
      return dbl ? a64_fp64_muladd(acc, a, b, env)
                 : a64_fp32_muladd((uint32_t)acc, (uint32_t)a, (uint32_t)b, env);
    case A64_VFP3_FMLS: /* FPNeg of the Vn element, NaNs too, then the fused sum */
      return dbl ? a64_fp64_muladd(acc, a ^ sign, b, env)
                 : a64_fp32_muladd((uint32_t)acc, (uint32_t)(a ^ sign), (uint32_t)b, env);
    case A64_VFP3_FABD: return VFP_CALL2(dbl, sub, a, b, env) & ~sign; /* FPAbs clears a NaN's sign too */
    case A64_VFP3_FRECPS: return VFP_CALL2(dbl, recip_step, a, b, env);
    case A64_VFP3_FRSQRTS: return VFP_CALL2(dbl, rsqrt_step, a, b, env);
    case A64_VFP3_FCMEQ: return vfp_cmp_eq(dbl, a, b, env);
    case A64_VFP3_FCMGE: return vfp_cmp_ge(dbl, a, b, env);
    case A64_VFP3_FCMGT: return vfp_cmp_gt(dbl, a, b, env);
    case A64_VFP3_FACGE: return vfp_cmp_ge(dbl, a & ~sign, b & ~sign, env);
    case A64_VFP3_FACGT: return vfp_cmp_gt(dbl, a & ~sign, b & ~sign, env);
    default: SWITCH_ASSERT(false, "vfp_arith3_lane: operation"); return 0;
  }
}

static inline bool vfp3_is_pairwise(uint32_t op) {
  return op == A64_VFP3_FADDP || op == A64_VFP3_FMAXP || op == A64_VFP3_FMINP || op == A64_VFP3_FMAXNMP ||
         op == A64_VFP3_FMINNMP;
}

static Outcome exec_vec_fp_arith3(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool dbl = vfp_is_double(insn->aux);
  const uint32_t lane_bytes = vfp_lane_bytes(dbl), op = vfp_op(insn->aux);
  const uint32_t lanes = info->datasize / (lane_bytes * BITS_PER_BYTE);
  uint8_t n[VEC_BYTES], m[VEC_BYTES], d[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  memcpy(m, s->v[insn->rm], VEC_BYTES);
  memcpy(d, s->v[insn->rd], VEC_BYTES);
  const bool pairwise = vfp3_is_pairwise(op);
  A64_FP_Env env = {s->fpcr, 0};
  for (uint32_t i = 0; i < lanes; i++) {
    uint64_t a, b;
    if (pairwise) { /* lanes of Vm:Vn (Vn first), taken two at a time */
      const uint32_t first = 2u * i;
      const uint8_t *src = first < lanes ? n : m;
      a = lane_get(src, lane_bytes, first % lanes);
      b = lane_get(src, lane_bytes, first % lanes + 1u);
    } else {
      a = lane_get(n, lane_bytes, i);
      b = lane_get(m, lane_bytes, i);
    }
    lane_set(r, lane_bytes, i, vfp_arith3_lane(op, dbl, a, b, lane_get(d, lane_bytes, i), &env));
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static uint64_t vfp_arith1_lane(uint32_t op, bool dbl, uint64_t a, A64_FP_Env *env) {
  const uint64_t sign = vfp_sign(dbl);
  const uint64_t zero = 0;
  switch (op) {
    case A64_VFP2_FABS: return a & ~sign;
    case A64_VFP2_FNEG: return a ^ sign;
    case A64_VFP2_FSQRT: return VFP_CALL1(dbl, sqrt, a, env);
    case A64_VFP2_FRECPE: return VFP_CALL1(dbl, recip_estimate, a, env);
    case A64_VFP2_FRSQRTE: return VFP_CALL1(dbl, rsqrt_estimate, a, env);
    case A64_VFP2_FRECPX: return VFP_CALL1(dbl, recpx, a, env);
    case A64_VFP2_URECPE: return a64_unsigned_recip_estimate((uint32_t)a);
    case A64_VFP2_URSQRTE: return a64_unsigned_rsqrt_estimate((uint32_t)a);
    /* Against +0.0; LE and LT are GE and GT with the operands swapped. */
    case A64_VFP2_FCMGT_ZERO: return vfp_cmp_gt(dbl, a, zero, env);
    case A64_VFP2_FCMGE_ZERO: return vfp_cmp_ge(dbl, a, zero, env);
    case A64_VFP2_FCMEQ_ZERO: return vfp_cmp_eq(dbl, a, zero, env);
    case A64_VFP2_FCMLE_ZERO: return vfp_cmp_ge(dbl, zero, a, env);
    case A64_VFP2_FCMLT_ZERO: return vfp_cmp_gt(dbl, zero, a, env);
    default: SWITCH_ASSERT(false, "vfp_arith1_lane: operation"); return 0;
  }
}

static Outcome exec_vec_fp_arith1(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool dbl = vfp_is_double(insn->aux);
  const uint32_t lane_bytes = vfp_lane_bytes(dbl), op = vfp_op(insn->aux);
  uint8_t n[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  A64_FP_Env env = {s->fpcr, 0};
  for (uint32_t i = 0; i < info->datasize / (lane_bytes * BITS_PER_BYTE); i++) {
    lane_set(r, lane_bytes, i, vfp_arith1_lane(op, dbl, lane_get(n, lane_bytes, i), &env));
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static inline bool vfp_wide_is_double(uint16_t aux) { return ((aux >> A64_AUX_VFP_DOUBLE_POS) & 1u) != 0; }

static Outcome exec_vec_fp_round_int(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool dbl = vfp_wide_is_double(insn->aux);
  const uint32_t lane_bytes = vfp_lane_bytes(dbl);
  const uint32_t rounding = fp_aux_rounding(s, insn->aux);
  const bool exact = (insn->aux >> A64_AUX_FP_EXACT_POS) & 1u;
  uint8_t n[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  A64_FP_Env env = {s->fpcr, 0};
  for (uint32_t i = 0; i < info->datasize / (lane_bytes * BITS_PER_BYTE); i++) {
    const uint64_t a = lane_get(n, lane_bytes, i);
    lane_set(r, lane_bytes, i,
             dbl ? a64_fp64_round_int(a, rounding, exact, &env)
                 : a64_fp32_round_int((uint32_t)a, rounding, exact, &env));
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static Outcome exec_vec_fp_to_int(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool dbl = vfp_wide_is_double(insn->aux);
  const uint32_t lane_bytes = vfp_lane_bytes(dbl), bits = lane_bytes * BITS_PER_BYTE;
  const uint32_t fbits = fp_aux_fbits(insn->aux), rounding = insn->aux & A64_AUX_FP_ROUND_MASK;
  const bool is_unsigned = (insn->aux >> A64_AUX_FP_UNSIGNED_POS) & 1u;
  uint8_t n[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  A64_FP_Env env = {s->fpcr, 0};
  for (uint32_t i = 0; i < info->datasize / bits; i++) {
    const uint64_t a = lane_get(n, lane_bytes, i);
    lane_set(r, lane_bytes, i,
             dbl ? a64_fp64_to_fixed(a, fbits, bits, is_unsigned, rounding, &env)
                 : a64_fp32_to_fixed((uint32_t)a, fbits, bits, is_unsigned, rounding, &env));
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

static Outcome exec_vec_fp_from_int(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool dbl = vfp_wide_is_double(insn->aux);
  const uint32_t lane_bytes = vfp_lane_bytes(dbl), bits = lane_bytes * BITS_PER_BYTE;
  const uint32_t fbits = fp_aux_fbits(insn->aux);
  const bool is_unsigned = (insn->aux >> A64_AUX_FP_UNSIGNED_POS) & 1u;
  uint8_t n[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  A64_FP_Env env = {s->fpcr, 0};
  for (uint32_t i = 0; i < info->datasize / bits; i++) {
    const uint64_t a = lane_get(n, lane_bytes, i);
    lane_set(r, lane_bytes, i,
             dbl ? a64_fixed_to_fp64(a, fbits, bits, is_unsigned, &env)
                 : a64_fixed_to_fp32(a, fbits, bits, is_unsigned, &env));
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

/* FCVTL widens; FCVTN and FCVTXN narrow (H<->S, or S<->D when the aux
 * says double). datasize is the narrow side's width. */
static Outcome exec_vec_fp_cvt_prec(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t kind = insn->aux & A64_AUX_VFPCVT_KIND_MASK;
  const bool wide_dbl = (insn->aux >> A64_AUX_VFPCVT_DOUBLE_POS) & 1u;
  const bool upper = (insn->aux >> A64_AUX_VFPCVT_UPPER_POS) & 1u;
  const uint32_t narrow_bytes = wide_dbl ? VFP_SINGLE_BYTES : VFP_HALF_BYTES, wide_bytes = 2u * narrow_bytes;
  const uint32_t lanes = info->datasize / (narrow_bytes * BITS_PER_BYTE);
  const uint32_t half_offset = upper ? VEC_HALF_BYTES : 0u;
  uint8_t n[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  A64_FP_Env env = {s->fpcr, 0};
  if (kind == A64_VFPCVT_LONG) {
    for (uint32_t i = 0; i < lanes; i++) {
      const uint64_t a = lane_get(n + half_offset, narrow_bytes, i);
      lane_set(r, wide_bytes, i,
               wide_dbl ? a64_fp32_to_fp64((uint32_t)a, &env) : a64_fp16_to_fp32((uint16_t)a, &env));
    }
    memcpy(s->v[insn->rd], r, VEC_BYTES);
    return retire_sequential(s);
  }
  if (upper) memcpy(r, s->v[insn->rd], VEC_HALF_BYTES); /* the "2" form keeps the lower half */
  for (uint32_t i = 0; i < lanes; i++) {
    const uint64_t a = lane_get(n, wide_bytes, i);
    uint64_t value;
    if (kind == A64_VFPCVT_NARROW_ODD) {
      value = a64_fp64_to_fp32_round_odd(a, &env);
    } else {
      value = wide_dbl ? a64_fp64_to_fp32(a, &env) : a64_fp32_to_fp16((uint32_t)a, &env);
    }
    lane_set(r + half_offset, narrow_bytes, i, value);
  }
  memcpy(s->v[insn->rd], r, VEC_BYTES);
  return retire_sequential(s);
}

static uint64_t vfp_reduce_op(uint32_t op, bool dbl, uint64_t a, uint64_t b, A64_FP_Env *env) {
  switch (op) {
    case A64_VFPRED_ADD: return VFP_CALL2(dbl, add, a, b, env);
    case A64_VFPRED_MAX: return VFP_CALL2(dbl, max, a, b, env);
    case A64_VFPRED_MIN: return VFP_CALL2(dbl, min, a, b, env);
    case A64_VFPRED_MAXNUM: return VFP_CALL2(dbl, maxnum, a, b, env);
    default: return VFP_CALL2(dbl, minnum, a, b, env); /* A64_VFPRED_MINNUM */
  }
}

/* Arm's Reduce: the lower half's reduction combined with the upper half's,
 * which for four lanes is (e0 op e1) op (e2 op e3). */
static Outcome exec_vec_fp_reduce(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool dbl = vfp_is_double(insn->aux);
  const uint32_t lane_bytes = vfp_lane_bytes(dbl), op = vfp_op(insn->aux);
  uint32_t count = info->datasize / (lane_bytes * BITS_PER_BYTE);
  SWITCH_ASSERT(count <= VFP_MAX_REDUCE_LANES, "exec_vec_fp_reduce: lanes");
  uint64_t values[VFP_MAX_REDUCE_LANES];
  for (uint32_t i = 0; i < count; i++) values[i] = lane_get(s->v[insn->rn], lane_bytes, i);
  A64_FP_Env env = {s->fpcr, 0};
  for (; count > 1u; count /= 2u) {
    for (uint32_t i = 0; i < count / 2u; i++) {
      values[i] = vfp_reduce_op(op, dbl, values[2u * i], values[2u * i + 1u], &env);
    }
  }
  write_vec_scalar(s, insn->rd, &values[0], lane_bytes);
  return retire_sequential(s);
}

static Outcome exec_vec_fp_elem(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const bool dbl = vfp_is_double(insn->aux);
  const uint32_t lane_bytes = vfp_lane_bytes(dbl), op = vfp_op(insn->aux);
  const uint32_t index = (insn->aux >> A64_AUX_VFP_INDEX_POS) & A64_AUX_VFP_INDEX_MASK;
  const uint64_t element = lane_get(s->v[insn->rm], lane_bytes, index);
  const uint64_t sign = vfp_sign(dbl);
  uint8_t n[VEC_BYTES], d[VEC_BYTES], r[VEC_BYTES] = {0};
  memcpy(n, s->v[insn->rn], VEC_BYTES);
  memcpy(d, s->v[insn->rd], VEC_BYTES);
  A64_FP_Env env = {s->fpcr, 0};
  for (uint32_t i = 0; i < info->datasize / (lane_bytes * BITS_PER_BYTE); i++) {
    const uint64_t a = lane_get(n, lane_bytes, i), acc = lane_get(d, lane_bytes, i);
    uint64_t value;
    switch (op) {
      case A64_VFPE_FMUL: value = VFP_CALL2(dbl, mul, a, element, &env); break;
      case A64_VFPE_FMULX: value = VFP_CALL2(dbl, mulx, a, element, &env); break;
      case A64_VFPE_FMLA:
        value = dbl ? a64_fp64_muladd(acc, a, element, &env)
                    : a64_fp32_muladd((uint32_t)acc, (uint32_t)a, (uint32_t)element, &env);
        break;
      default: /* A64_VFPE_FMLS: FPNeg of the Vn element first */
        value = dbl ? a64_fp64_muladd(acc, a ^ sign, element, &env)
                    : a64_fp32_muladd((uint32_t)acc, (uint32_t)(a ^ sign), (uint32_t)element, &env);
        break;
    }
    lane_set(r, lane_bytes, i, value);
  }
  write_vec_result(s, insn->rd, r, info->datasize);
  return retire_sequential(s);
}

/* ---- Advanced SIMD structure loads and stores (SIMD-3) ---- */

/* The list is mem_count registers from Vt, wrapping from V31 to V0. The
 * whole transfer (at most four Q registers) is one guest access, so a fault
 * changes no register, base or memory (WASM_JIT.md J7); the base is written
 * back only after it succeeds. */
#define VSTRUCT_MAX_REGS 4u
#define VSTRUCT_MAX_BYTES (VSTRUCT_MAX_REGS * VEC_BYTES)

static inline uint32_t vstruct_reg(const A64_Insn *insn, uint32_t i) {
  return (insn->rd + i) % CPU_VECTOR_REGISTER_COUNT;
}

static inline uint32_t vstruct_mode(uint16_t aux) {
  return (aux >> A64_AUX_VSTRUCT_MODE_POS) & A64_AUX_VSTRUCT_MODE_MASK;
}

/* Post-index: by the immediate (the transfer size) or by Xm. */
static void vstruct_writeback(InterpreterState *s, const A64_Insn *insn, uint64_t base) {
  switch (vstruct_mode(insn->aux)) {
    case A64_VSTRUCT_MODE_POST_IMM: write_gpr(s, insn->rn, true, base + insn->imm); break;
    case A64_VSTRUCT_MODE_POST_REG: write_gpr(s, insn->rn, true, base + read_gpr(s, insn->rm, false)); break;
    default: break;
  }
}

/* Multiple structures. Memory holds the structures one after another; with
 * selem elements per structure, element e of register r + s is at
 * ((r * lanes + e) * selem + s) * esize, which for LD1 (selem 1) is each
 * register's bytes in turn and for LDn (one repeat) interleaves the n
 * registers lane by lane. A load replaces whole registers: with Q = 0 bits
 * 127:64 are zeroed. */
static Outcome exec_vec_ldst_multi(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t esize = 1u << (insn->aux & A64_AUX_VSTRUCT_SIZE_MASK);
  const uint32_t selem = (insn->aux >> A64_AUX_VSTRUCT_SELEM_POS) & A64_AUX_VSTRUCT_SELEM_MASK;
  const uint32_t regs = info->mem_count, reg_bytes = info->mem_bytes, total = regs * reg_bytes;
  const uint32_t lanes = reg_bytes / esize, repeats = regs / selem;
  SWITCH_ASSERT(regs <= VSTRUCT_MAX_REGS && selem >= 1u && regs % selem == 0, "vec_ldst_multi: list");
  const uint64_t base = read_gpr(s, insn->rn, true);
  uint8_t memory[VSTRUCT_MAX_BYTES];
  uint8_t r[VSTRUCT_MAX_REGS][VEC_BYTES] = {{0}};
  const bool load = info->mem_kind == A64_MEM_LOAD;
  if (load) {
    if (!guest_read(s, base, memory, total)) return OUTCOME_FAULT;
  } else {
    for (uint32_t i = 0; i < regs; i++) memcpy(r[i], s->v[vstruct_reg(insn, i)], VEC_BYTES);
  }
  uint32_t offset = 0;
  for (uint32_t rep = 0; rep < repeats; rep++) {
    for (uint32_t e = 0; e < lanes; e++) {
      for (uint32_t k = 0; k < selem; k++, offset += esize) {
        uint8_t *lane = r[rep + k] + e * esize;
        if (load) {
          memcpy(lane, memory + offset, esize);
        } else {
          memcpy(memory + offset, lane, esize);
        }
      }
    }
  }
  if (load) {
    for (uint32_t i = 0; i < regs; i++) memcpy(s->v[vstruct_reg(insn, i)], r[i], VEC_BYTES);
  } else if (!guest_write(s, base, memory, total)) {
    return OUTCOME_FAULT;
  }
  vstruct_writeback(s, insn, base);
  return retire_sequential(s);
}

/* Single structure: element k of the structure is lane `index` of register
 * Vt + k. A load leaves every other lane, and both halves, as they were. */
static Outcome exec_vec_ldst_lane(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t n = info->mem_count, esize = info->mem_bytes, total = n * esize;
  const uint32_t index = (insn->aux >> A64_AUX_VSTRUCT_INDEX_POS) & A64_AUX_VSTRUCT_INDEX_MASK;
  SWITCH_ASSERT(n <= VSTRUCT_MAX_REGS && (index + 1u) * esize <= VEC_BYTES, "vec_ldst_lane: lane");
  const uint64_t base = read_gpr(s, insn->rn, true);
  uint8_t memory[VSTRUCT_MAX_REGS * VEC_HALF_BYTES];
  if (info->mem_kind == A64_MEM_LOAD) {
    if (!guest_read(s, base, memory, total)) return OUTCOME_FAULT;
    for (uint32_t k = 0; k < n; k++) memcpy(s->v[vstruct_reg(insn, k)] + index * esize, memory + k * esize, esize);
  } else {
    for (uint32_t k = 0; k < n; k++) memcpy(memory + k * esize, s->v[vstruct_reg(insn, k)] + index * esize, esize);
    if (!guest_write(s, base, memory, total)) return OUTCOME_FAULT;
  }
  vstruct_writeback(s, insn, base);
  return retire_sequential(s);
}

/* Load and replicate: element k fills every lane of Vt + k; with Q = 0
 * (datasize 64) bits 127:64 are zeroed. */
static Outcome exec_vec_ld_repl(InterpreterState *s, const A64_Insn *insn, const A64_Op_Info *info) {
  const uint32_t n = info->mem_count, esize = info->mem_bytes, total = n * esize;
  const uint32_t bytes = info->datasize / BITS_PER_BYTE;
  SWITCH_ASSERT(n <= VSTRUCT_MAX_REGS && bytes <= VEC_BYTES, "vec_ld_repl: list");
  const uint64_t base = read_gpr(s, insn->rn, true);
  uint8_t memory[VSTRUCT_MAX_REGS * VEC_HALF_BYTES];
  if (!guest_read(s, base, memory, total)) return OUTCOME_FAULT;
  for (uint32_t k = 0; k < n; k++) {
    uint8_t r[VEC_BYTES] = {0};
    for (uint32_t offset = 0; offset < bytes; offset += esize) memcpy(r + offset, memory + k * esize, esize);
    memcpy(s->v[vstruct_reg(insn, k)], r, VEC_BYTES);
  }
  vstruct_writeback(s, insn, base);
  return retire_sequential(s);
}

/* ---- System ---- */

/* ------------------------------------------------------------------ */
/* Cryptographic Extension and CRC32 (crypto_ext.h; DESIGN.md 1.6).    */
/* ------------------------------------------------------------------ */

static void vec_words(const InterpreterState *s, uint8_t field, uint32_t w[A64_CRYPTO_WORDS]) {
  for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) w[i] = (uint32_t)lane_get(s->v[field], sizeof(uint32_t), i);
}

static void write_vec_words(InterpreterState *s, uint8_t field, const uint32_t w[A64_CRYPTO_WORDS]) {
  uint8_t r[VEC_BYTES];
  for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) lane_set(r, sizeof(uint32_t), i, w[i]);
  write_vec_result(s, field, r, VEC_BYTES * BITS_PER_BYTE);
}

static Outcome exec_crypto_aes(InterpreterState *s, const A64_Insn *insn) {
  uint8_t r[VEC_BYTES];
  switch (insn->aux) {
    case A64_CRYPTO_AESE: a64_aese(r, s->v[insn->rd], s->v[insn->rn]); break;
    case A64_CRYPTO_AESD: a64_aesd(r, s->v[insn->rd], s->v[insn->rn]); break;
    case A64_CRYPTO_AESMC: a64_aesmc(r, s->v[insn->rn]); break;
    default: a64_aesimc(r, s->v[insn->rn]); break;
  }
  write_vec_result(s, insn->rd, r, VEC_BYTES * BITS_PER_BYTE);
  return retire_sequential(s);
}

static Outcome exec_crypto_sha3(InterpreterState *s, const A64_Insn *insn) {
  uint32_t d[A64_CRYPTO_WORDS], n[A64_CRYPTO_WORDS], m[A64_CRYPTO_WORDS], r[A64_CRYPTO_WORDS];
  vec_words(s, insn->rd, d);
  vec_words(s, insn->rn, n);
  vec_words(s, insn->rm, m);
  switch (insn->aux) {
    case A64_CRYPTO_SHA3_SHA1C: a64_sha1_hash(d, n[0], m, A64_SHA1_CHOOSE); break;
    case A64_CRYPTO_SHA3_SHA1P: a64_sha1_hash(d, n[0], m, A64_SHA1_PARITY); break;
    case A64_CRYPTO_SHA3_SHA1M: a64_sha1_hash(d, n[0], m, A64_SHA1_MAJORITY); break;
    case A64_CRYPTO_SHA3_SHA1SU0: a64_sha1su0(d, n, m); break;
    case A64_CRYPTO_SHA3_SHA256H: a64_sha256_hash(r, d, n, m, true); memcpy(d, r, sizeof(d)); break;
    case A64_CRYPTO_SHA3_SHA256H2: a64_sha256_hash(r, n, d, m, false); memcpy(d, r, sizeof(d)); break;
    default: a64_sha256su1(d, n, m); break;
  }
  write_vec_words(s, insn->rd, d);
  return retire_sequential(s);
}

static Outcome exec_crypto_sha2(InterpreterState *s, const A64_Insn *insn) {
  uint32_t d[A64_CRYPTO_WORDS], n[A64_CRYPTO_WORDS];
  vec_words(s, insn->rd, d);
  vec_words(s, insn->rn, n);
  if (insn->aux == A64_CRYPTO_SHA2_SHA1H) {
    const uint32_t value = a64_sha1h(n[0]);
    write_vec_scalar(s, insn->rd, &value, sizeof(value));
    return retire_sequential(s);
  }
  if (insn->aux == A64_CRYPTO_SHA2_SHA1SU1) {
    a64_sha1su1(d, n);
  } else {
    a64_sha256su0(d, n);
  }
  write_vec_words(s, insn->rd, d);
  return retire_sequential(s);
}

static Outcome exec_crc32(InterpreterState *s, const A64_Insn *insn) {
  const uint32_t bytes = 1u << (insn->aux & A64_AUX_CRC32_SIZE_MASK);
  const bool castagnoli = aux_bit(insn->aux, A64_AUX_CRC32_C_POS);
  const uint32_t acc = (uint32_t)read_gpr(s, insn->rn, false);
  const uint32_t result = a64_crc32(acc, read_gpr(s, insn->rm, false), bytes, castagnoli);
  write_gpr(s, insn->rd, false, result); /* a W result zeros bits 63:32 */
  return retire_sequential(s);
}

static bool sysreg_read(const InterpreterState *s, uint32_t encoding, uint64_t *value) {
  switch (encoding) {
    case CPU_SYSREG_TPIDRRO_EL0: *value = s->tpidrro_el0; return true;
    case CPU_SYSREG_TPIDR_EL0: *value = s->tpidr_el0; return true;
    case CPU_SYSREG_NZCV: *value = s->regs.pstate & CPU_PSTATE_NZCV_MASK; return true;
    case CPU_SYSREG_FPCR: *value = s->fpcr; return true;
    case CPU_SYSREG_FPSR: *value = s->fpsr; return true;
    case CPU_SYSREG_CTR_EL0: *value = CTR_EL0_VALUE; return true;
    case CPU_SYSREG_DCZID_EL0: *value = INTERPRETER_DCZID_EL0_VALUE; return true;
    case CPU_SYSREG_CNTFRQ_EL0: *value = VT_COUNTER_HZ; return true;
    case CPU_SYSREG_CNTPCT_EL0:
    case CPU_SYSREG_CNTVCT_EL0: *value = vt_cycles_to_counter(s->time_cycles); return true;
    default: return false;
  }
}

static bool sysreg_write(InterpreterState *s, uint32_t encoding, uint64_t value) {
  switch (encoding) {
    case CPU_SYSREG_TPIDR_EL0: s->tpidr_el0 = value; return true;
    case CPU_SYSREG_NZCV: set_nzcv(s, (uint32_t)(value >> CPU_PSTATE_NZCV_SHIFT) & 0xFu); return true;
    /* Unimplemented bits, 63:32 included, read as zero (fp.h). */
    case CPU_SYSREG_FPCR: s->fpcr = (uint32_t)value & A64_FPCR_WRITE_MASK; return true;
    case CPU_SYSREG_FPSR: s->fpsr = (uint32_t)value & A64_FPSR_WRITE_MASK; return true;
    default: return false; /* read-only at EL0, or not implemented */
  }
}

static Outcome exec_sysreg_read(InterpreterState *s, const A64_Insn *insn, uint32_t word) {
  uint64_t value;
  if (!sysreg_read(s, (uint32_t)insn->imm, &value)) return raise_undefined(s, word);
  write_gpr(s, insn->rd, false, value);
  return retire_sequential(s);
}

static Outcome exec_sysreg_write(InterpreterState *s, const A64_Insn *insn, uint32_t word) {
  if (!sysreg_write(s, (uint32_t)insn->imm, read_gpr(s, insn->rd, false))) {
    return raise_undefined(s, word);
  }
  return retire_sequential(s);
}

/* SYS: DC ZVA clears a block; every other cache-maintenance operation is a
 * no-op here, because the interpreter keeps no instruction or data cache. */
static Outcome exec_system_op(InterpreterState *s, const A64_Insn *insn) {
  if (insn->imm == SYS_OPERAND_DC_ZVA) {
    static const uint8_t zeros[INTERPRETER_DC_ZVA_BLOCK_BYTES] = {0};
    const uint64_t block = read_gpr(s, insn->rd, false) & ~(uint64_t)(INTERPRETER_DC_ZVA_BLOCK_BYTES - 1u);
    if (!guest_write(s, block, zeros, INTERPRETER_DC_ZVA_BLOCK_BYTES)) return OUTCOME_FAULT;
  }
  return retire_sequential(s);
}

static Outcome exec_svc(InterpreterState *s, const A64_Insn *insn) {
  (void)retire_sequential(s); /* PC is past the SVC before the handler runs */
  if (s->svc_handler) s->svc_handler((CPU_State *)s, insn->aux, s->userdata);
  return OUTCOME_SVC;
}

static Outcome exec_brk(InterpreterState *s) {
  s->fault_address = s->regs.pc;
  if (s->breakpoint_handler) s->breakpoint_handler((CPU_State *)s, s->regs.pc, s->userdata);
  return OUTCOME_BREAKPOINT;
}

/* ------------------------------------------------------------------ */
/* One instruction.                                                     */
/* ------------------------------------------------------------------ */

static Outcome execute_one(InterpreterState *s) {
  uint32_t word;
  if (!fetch_instruction(s, s->regs.pc, &word)) return OUTCOME_FAULT;
  A64_Insn insn;
  if (!a64_decode(word, &insn)) return raise_undefined(s, word);
  const A64_Op_Info *info = a64_op_info(insn.op);

  switch ((A64_Family)info->family) {
    case A64_FAMILY_ADDSUB_IMM: return exec_addsub_imm(s, &insn, info);
    case A64_FAMILY_LOGIC_IMM: return exec_logic_imm(s, &insn, info);
    case A64_FAMILY_MOVE_WIDE: return exec_move_wide(s, &insn, info);
    case A64_FAMILY_PCREL: return exec_pcrel(s, &insn);
    case A64_FAMILY_BITFIELD: return exec_bitfield(s, &insn, info);
    case A64_FAMILY_EXTRACT: return exec_extract(s, &insn, info);
    case A64_FAMILY_ADDSUB_SHIFT: return exec_addsub_shift(s, &insn, info);
    case A64_FAMILY_ADDSUB_EXT: return exec_addsub_ext(s, &insn, info);
    case A64_FAMILY_ADDSUB_CARRY: return exec_addsub_carry(s, &insn, info);
    case A64_FAMILY_LOGIC_SHIFT: return exec_logic_shift(s, &insn, info);
    case A64_FAMILY_SHIFT_VAR: return exec_shift_var(s, &insn, info);
    case A64_FAMILY_MUL_ADD: return exec_mul_add(s, &insn, info);
    case A64_FAMILY_MUL_LONG: return exec_mul_long(s, &insn);
    case A64_FAMILY_MUL_HIGH: return exec_mul_high(s, &insn);
    case A64_FAMILY_DIV: return exec_div(s, &insn, info);
    case A64_FAMILY_COND_SELECT: return exec_cond_select(s, &insn, info);
    case A64_FAMILY_COND_COMPARE: return exec_cond_compare(s, &insn, info);
    case A64_FAMILY_BIT_1SRC: return exec_bits_1src(s, &insn, info);

    case A64_FAMILY_BRANCH: return exec_branch(s, &insn);
    case A64_FAMILY_BRANCH_COND: return exec_branch_cond(s, &insn);
    case A64_FAMILY_COMPARE_BRANCH: return exec_compare_branch(s, &insn, info);
    case A64_FAMILY_TEST_BRANCH: return exec_test_branch(s, &insn);
    case A64_FAMILY_BRANCH_REG: return exec_branch_reg(s, &insn);

    case A64_FAMILY_LDST_SINGLE: return exec_ldst_single(s, &insn, info);
    case A64_FAMILY_LDST_PAIR: return exec_ldst_pair(s, &insn, info);
    case A64_FAMILY_LDST_LITERAL: return exec_ldst_literal(s, &insn, info);
    case A64_FAMILY_LDST_EXCL: return exec_ldst_excl(s, &insn, info);
    case A64_FAMILY_CLREX: return exec_clrex(s);
    case A64_FAMILY_LDST_VEC_SINGLE: return exec_ldst_vec_single(s, &insn, info);
    case A64_FAMILY_LDST_VEC_PAIR: return exec_ldst_vec_pair(s, &insn, info);
    case A64_FAMILY_LDST_VEC_LITERAL: return exec_ldst_vec_literal(s, &insn, info);

    case A64_FAMILY_FP_MOV_REG: return exec_fp_mov_reg(s, &insn, info);
    case A64_FAMILY_FP_MOV_IMM: return exec_fp_mov_imm(s, &insn, info);
    case A64_FAMILY_FP_MOV_TO_GPR: return exec_fp_mov_to_gpr(s, &insn, info);
    case A64_FAMILY_FP_MOV_FROM_GPR: return exec_fp_mov_from_gpr(s, &insn, info);
    case A64_FAMILY_FP_ARITH1: return exec_fp_arith1(s, &insn, info);
    case A64_FAMILY_FP_ARITH2: return exec_fp_arith2(s, &insn, info);
    case A64_FAMILY_FP_FMA: return exec_fp_fma(s, &insn, info);
    case A64_FAMILY_FP_CMP: return exec_fp_cmp(s, &insn, info);
    case A64_FAMILY_FP_CCMP: return exec_fp_ccmp(s, &insn, info);
    case A64_FAMILY_FP_CSEL: return exec_fp_csel(s, &insn, info);
    case A64_FAMILY_FP_CVT_PREC: return exec_fp_cvt_prec(s, &insn, info);
    case A64_FAMILY_FP_ROUND_INT: return exec_fp_round_int(s, &insn, info);
    case A64_FAMILY_FP_TO_INT: return exec_fp_to_int(s, &insn, info);
    case A64_FAMILY_FP_FROM_INT: return exec_fp_from_int(s, &insn, info);
    case A64_FAMILY_VEC_ARITH3:
    case A64_FAMILY_VEC_ARITH3_SCALAR: return exec_vec_arith3(s, &insn, info);
    case A64_FAMILY_VEC_LOGIC: return exec_vec_logic(s, &insn, info);
    case A64_FAMILY_VEC_ARITH1:
    case A64_FAMILY_VEC_ARITH1_SCALAR: return exec_vec_arith1(s, &insn, info);
    case A64_FAMILY_VEC_REDUCE: return exec_vec_reduce(s, &insn, info);
    case A64_FAMILY_VEC_SHIFT_IMM:
    case A64_FAMILY_VEC_SHIFT_IMM_SCALAR: return exec_vec_shift_imm(s, &insn, info);
    case A64_FAMILY_VEC_ARITH3_DIFF: return exec_vec_arith3_diff(s, &insn, info);
    case A64_FAMILY_VEC_ELEM: return exec_vec_elem(s, &insn, info);
    case A64_FAMILY_VEC_TABLE: return exec_vec_table(s, &insn, info);
    case A64_FAMILY_CRYPTO_AES: return exec_crypto_aes(s, &insn);
    case A64_FAMILY_CRYPTO_SHA3: return exec_crypto_sha3(s, &insn);
    case A64_FAMILY_CRYPTO_SHA2: return exec_crypto_sha2(s, &insn);
    case A64_FAMILY_CRC32: return exec_crc32(s, &insn);
    case A64_FAMILY_VEC_IMM: return exec_vec_imm(s, &insn, info);
    case A64_FAMILY_VEC_DUP_ELEM: return exec_vec_dup_elem(s, &insn, info);
    case A64_FAMILY_VEC_DUP_GPR: return exec_vec_dup_gpr(s, &insn, info);
    case A64_FAMILY_VEC_MOV_TO_GPR: return exec_vec_mov_to_gpr(s, &insn, info);
    case A64_FAMILY_VEC_INS_GPR: return exec_vec_ins_gpr(s, &insn, info);
    case A64_FAMILY_VEC_INS_ELEM: return exec_vec_ins_elem(s, &insn, info);
    case A64_FAMILY_VEC_PERMUTE: return exec_vec_permute(s, &insn, info);
    case A64_FAMILY_VEC_EXT: return exec_vec_ext(s, &insn, info);
    case A64_FAMILY_VEC_FP_ARITH3: return exec_vec_fp_arith3(s, &insn, info);
    case A64_FAMILY_VEC_FP_ARITH1: return exec_vec_fp_arith1(s, &insn, info);
    case A64_FAMILY_VEC_FP_ROUND_INT: return exec_vec_fp_round_int(s, &insn, info);
    case A64_FAMILY_VEC_FP_TO_INT: return exec_vec_fp_to_int(s, &insn, info);
    case A64_FAMILY_VEC_FP_FROM_INT: return exec_vec_fp_from_int(s, &insn, info);
    case A64_FAMILY_VEC_FP_CVT_PREC: return exec_vec_fp_cvt_prec(s, &insn, info);
    case A64_FAMILY_VEC_FP_REDUCE: return exec_vec_fp_reduce(s, &insn, info);
    case A64_FAMILY_VEC_FP_ELEM: return exec_vec_fp_elem(s, &insn, info);
    case A64_FAMILY_VEC_LDST_MULTI: return exec_vec_ldst_multi(s, &insn, info);
    case A64_FAMILY_VEC_LDST_LANE: return exec_vec_ldst_lane(s, &insn, info);
    case A64_FAMILY_VEC_LD_REPL: return exec_vec_ld_repl(s, &insn, info);

    case A64_FAMILY_SYSREG_READ: return exec_sysreg_read(s, &insn, word);
    case A64_FAMILY_SYSREG_WRITE: return exec_sysreg_write(s, &insn, word);
    case A64_FAMILY_SYSTEM_OP: return exec_system_op(s, &insn);
    case A64_FAMILY_EXCEPTION_SVC: return exec_svc(s, &insn);
    case A64_FAMILY_EXCEPTION_BRK: return exec_brk(s);

    /* Hints and prefetches do nothing observable. */
    case A64_FAMILY_HINT:
    case A64_FAMILY_PREFETCH: return retire_sequential(s);
    /* Guest threads share one host thread and need no ordering, but the GPU
     * may write guest memory from another one (WASM_JIT.md J7.4). */
    case A64_FAMILY_BARRIER:
      atomic_thread_fence(memory_order_seq_cst);
      return retire_sequential(s);
    case A64_FAMILY_WAIT:
      (void)retire_sequential(s);
      return OUTCOME_YIELD;

    case A64_FAMILY_NONE:
    case A64_FAMILY_COUNT:
    default: return raise_undefined(s, word);
  }
}

static CPU_ExitReason outcome_exit_reason(Outcome outcome) {
  switch (outcome) {
    case OUTCOME_SVC: return CPU_EXIT_SVC;
    case OUTCOME_BREAKPOINT: return CPU_EXIT_BREAKPOINT;
    case OUTCOME_FAULT: return CPU_EXIT_FAULT;
    default: return CPU_EXIT_CYCLES_ELAPSED;
  }
}

/* ------------------------------------------------------------------ */
/* CPU_Backend implementation.                                          */
/* ------------------------------------------------------------------ */

static CPU_State *interpreter_create(VMM_Context *vmm, void *userdata) {
  InterpreterState *state = (InterpreterState *)calloc(1, sizeof(InterpreterState));
  if (!state) return NULL;
  state->vmm = vmm;
  state->l1 = vmm ? vmm_page_table_l1(vmm) : NULL;
  state->userdata = userdata;
  return (CPU_State *)state;
}

static void interpreter_destroy(CPU_State *state) { free(state); }

static CPU_ExitReason interpreter_run(CPU_State *state, uint64_t cycle_budget) {
  InterpreterState *s = (InterpreterState *)state;
  s->cycles_consumed = 0;
  s->monitor_open = false; /* entering run() is a context switch (DESIGN.md section 7) */
  for (;;) {
    const Outcome outcome = execute_one(s);
    if (outcome == OUTCOME_CONTINUE) continue;
    if (outcome == OUTCOME_CHECK_EVENT) {
      if (s->cycles_consumed < cycle_budget) continue;
      /* Budget spent. An open monitor defers the preemption, but only by the
       * grace cap, so a guest that never stores cannot hold the scheduler. */
      if (s->monitor_open && s->cycles_consumed - cycle_budget <= CPU_EXCLUSIVE_GRACE_CYCLES) continue;
      s->monitor_open = false;
      return CPU_EXIT_CYCLES_ELAPSED;
    }
    return outcome_exit_reason(outcome);
  }
}

static CPU_ExitReason interpreter_step(CPU_State *state) {
  InterpreterState *s = (InterpreterState *)state;
  s->cycles_consumed = 0;
  return outcome_exit_reason(execute_one(s));
}

static uint64_t interpreter_get_fault_address(CPU_State *state) {
  return ((InterpreterState *)state)->fault_address;
}
static uint64_t interpreter_get_cycles_consumed(CPU_State *state) {
  return ((InterpreterState *)state)->cycles_consumed;
}
static void interpreter_set_time_base(CPU_State *state, uint64_t cycles) {
  ((InterpreterState *)state)->time_cycles = cycles;
}

static uint64_t interpreter_get_reg(CPU_State *state, uint8_t index) {
  SWITCH_ASSERT(index <= 30, "interpreter_get_reg: index out of range");
  return ((InterpreterState *)state)->regs.x[index];
}
static void interpreter_set_reg(CPU_State *state, uint8_t index, uint64_t value) {
  SWITCH_ASSERT(index <= 30, "interpreter_set_reg: index out of range");
  ((InterpreterState *)state)->regs.x[index] = value;
}

static uint64_t interpreter_get_pc(CPU_State *state) { return ((InterpreterState *)state)->regs.pc; }
static void interpreter_set_pc(CPU_State *state, uint64_t value) { ((InterpreterState *)state)->regs.pc = value; }
static uint64_t interpreter_get_sp(CPU_State *state) { return ((InterpreterState *)state)->regs.sp; }
static void interpreter_set_sp(CPU_State *state, uint64_t value) { ((InterpreterState *)state)->regs.sp = value; }
static uint32_t interpreter_get_pstate(CPU_State *state) { return ((InterpreterState *)state)->regs.pstate; }
static void interpreter_set_pstate(CPU_State *state, uint32_t value) {
  ((InterpreterState *)state)->regs.pstate = value & CPU_PSTATE_NZCV_MASK;
}

static CPU_Register_File *interpreter_get_register_file(CPU_State *state) {
  return &((InterpreterState *)state)->regs;
}

static void interpreter_get_vector_register(CPU_State *state, uint8_t index,
                                            uint8_t out[CPU_VECTOR_REGISTER_BYTES]) {
  if (index >= CPU_VECTOR_REGISTER_COUNT) {
    memset(out, 0, CPU_VECTOR_REGISTER_BYTES);
    return;
  }
  memcpy(out, ((InterpreterState *)state)->v[index], CPU_VECTOR_REGISTER_BYTES);
}

static void interpreter_set_vector_register(CPU_State *state, uint8_t index,
                                            const uint8_t value[CPU_VECTOR_REGISTER_BYTES]) {
  if (index >= CPU_VECTOR_REGISTER_COUNT) return;
  memcpy(((InterpreterState *)state)->v[index], value, CPU_VECTOR_REGISTER_BYTES);
}

static uint64_t interpreter_get_sys_reg(CPU_State *state, uint32_t encoding) {
  uint64_t value = 0;
  (void)sysreg_read((InterpreterState *)state, encoding, &value);
  return value;
}

static void interpreter_set_sys_reg(CPU_State *state, uint32_t encoding, uint64_t value) {
  InterpreterState *s = (InterpreterState *)state;
  if (encoding == CPU_SYSREG_TPIDRRO_EL0) {
    s->tpidrro_el0 = value; /* the kernel's register: EL0 code may only read it */
    return;
  }
  (void)sysreg_write(s, encoding, value);
}

/* No translation cache exists yet: every instruction is fetched and decoded
 * through the vmm each time, so there is nothing to invalidate. The
 * predecoded interpreter (Phase 5) gives these a body. */
static void interpreter_invalidate_cache(CPU_State *state, uint64_t guest_va, uint64_t size_bytes) {
  (void)state;
  (void)guest_va;
  (void)size_bytes;
}
static void interpreter_clear_cache(CPU_State *state) { (void)state; }

static void interpreter_set_svc_handler(CPU_State *state, CPU_SVC_Handler handler) {
  ((InterpreterState *)state)->svc_handler = handler;
}
static void interpreter_set_undefined_handler(CPU_State *state, CPU_Undefined_Handler handler) {
  ((InterpreterState *)state)->undefined_handler = handler;
}
static void interpreter_set_breakpoint_handler(CPU_State *state, CPU_Breakpoint_Handler handler) {
  ((InterpreterState *)state)->breakpoint_handler = handler;
}

const CPU_Backend CPU_BACKEND_INTERPRETER = {
    .create = interpreter_create,
    .destroy = interpreter_destroy,
    .run = interpreter_run,
    .step = interpreter_step,
    .get_fault_address = interpreter_get_fault_address,
    .get_cycles_consumed = interpreter_get_cycles_consumed,
    .set_time_base = interpreter_set_time_base,
    .get_reg = interpreter_get_reg,
    .set_reg = interpreter_set_reg,
    .get_pc = interpreter_get_pc,
    .set_pc = interpreter_set_pc,
    .get_sp = interpreter_get_sp,
    .set_sp = interpreter_set_sp,
    .get_pstate = interpreter_get_pstate,
    .set_pstate = interpreter_set_pstate,
    .get_register_file = interpreter_get_register_file,
    .get_vector_register = interpreter_get_vector_register,
    .set_vector_register = interpreter_set_vector_register,
    .get_sys_reg = interpreter_get_sys_reg,
    .set_sys_reg = interpreter_set_sys_reg,
    .invalidate_cache = interpreter_invalidate_cache,
    .clear_cache = interpreter_clear_cache,
    .set_svc_handler = interpreter_set_svc_handler,
    .set_undefined_handler = interpreter_set_undefined_handler,
    .set_breakpoint_handler = interpreter_set_breakpoint_handler,
    .name = "interpreter",
    .version = "0.1.0",
    .supports_jit = false,
};
