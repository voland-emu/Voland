/**
 * Differential fuzzer: Voland's A64 interpreter against Unicorn (DESIGN.md
 * section 10, "Differential fuzzing against Unicorn").
 *
 * Each iteration builds one instruction word from the encoding pattern of a
 * decoded form (the fixed bits of the core/cpu/a64/forms tables, every named
 * field randomised; the patterns come from tools/a64gen/fuzz_patterns.py),
 * builds one randomised pre-state (X0-X30, SP, NZCV, the thread pointers,
 * V0-V31, FPCR, FPSR, and the code and data windows), executes the instruction once through
 * CPU_BACKEND_INTERPRETER and once through Unicorn, and compares everything
 * the instruction could have changed. A divergence is shrunk to the few
 * registers and memory words that matter and printed as an entry in the
 * format of a64_vectors.inc, ready to be pasted into the regression table.
 *
 * Unicorn is GPLv2. This file is a developer-run test tool built only under
 * -DVOLAND_UNICORN_FUZZ=ON; it is linked into its own executable and into
 * nothing that ships (DESIGN.md section 10).
 *
 * Scope. The generator derives words from whatever forms exist, then keeps
 * only the families this file models (form_is_modelled). Of FP/SIMD, the
 * SIMD&FP loads/stores and FMOV (FP-1), scalar FP arithmetic (FP-2), FP
 * conversions (FP-3), Advanced SIMD integer (SIMD-1), Advanced SIMD
 * floating point (SIMD-2), the structure loads and stores (SIMD-3) and
 * the saturating, long, by-element, scalar integer and table forms (SIMD-4)
 * are modelled, and so are the Cryptographic Extension (AES, SHA-1,
 * SHA-256, PMULL of 64-bit elements) and CRC32: Unicorn's Cortex-A57 model
 * implements them all, and random V and general registers exercise them
 * fully. A family that lands later stays
 * skipped, and is listed in the summary, until the state and comparison
 * below learn about it.
 *
 * Where the two sides legitimately differ, the fuzzer constrains the input
 * instead of ignoring the output:
 *   - Voland models EL0 (a Horizon title); Unicorn starts at EL1. MRS and
 *     MSR are therefore limited to the registers both treat identically
 *     (NZCV, TPIDR_EL0, FPCR, FPSR, and TPIDRRO_EL0 for reads), and SYS to
 *     the cache maintenance an EL0 program may issue. LDTR/STTR need no
 *     constraint: with Unicorn's MMU off an unprivileged access is checked
 *     like any other, as Voland's EL0 access is.
 *   - WFE and WFI stop a Unicorn CPU until an event that never arrives.
 *   - A faulting access leaves memory architecturally unknown when it is a
 *     multi-part store, so memory is not compared after a fault; registers,
 *     SP, NZCV and PC are.
 *   - Encodings the Arm ARM calls CONSTRAINED UNPREDICTABLE (a load pair
 *     with Rt == Rt2, general or SIMD&FP; writeback with the base equal to a
 *     transfer register) are not generated; see insn_is_predictable.
 *   - Unicorn runs at EL1 with CPACR_EL1.FPEN cleared at reset, so every
 *     SIMD&FP instruction would trap; unicorn_init sets FPEN to "no trap",
 *     the state a Horizon title runs in.
 *   - FPCR and FPSR are generated within the bits both sides store the same
 *     way (FPCR's A57 mode bits AHP, DN, FZ, RMode; FPSR's cumulative flags
 *     and QC). After MSR FPCR/FPSR, QEMU keeps bits the Cortex-A57 does not
 *     implement (FPCR's trap enables), so its side is compared through
 *     A64_FPCR_WRITE_MASK and A64_FPSR_WRITE_MASK, the A57's bits.
 *   - FPSR's cumulative exception bits are a documented divergence (DESIGN.md
 *     section 9): QEMU sets them, Voland never does. They are compared only
 *     after MSR FPSR; otherwise Voland must leave them as they were.
 *   - V registers are seeded with FP edge values (gen_fp_low_half) so the
 *     arithmetic meets NaNs, infinities, denormals and exact halfway sums,
 *     and the conversions meet half-precision edges, exact halves and the
 *     integer range limits (2^31, 2^32, 2^63, 2^64 and their neighbours).
 *     A third of the V registers instead hold integer lane edges
 *     (gen_lane_half), for the SIMD-1 integer forms, and a third FP edge
 *     values in every lane (gen_fp_lanes_half), for SIMD-2; some equal
 *     their neighbour, so compares see equal lanes. A quarter of the
 *     integer halves are SIMD-4 patterns (gen_lane_pattern): every lane the
 *     signed minimum, shift counts around the lane width, or table indices.
 *     FPSR.QC is generated either way and compared after every instruction.
 *     General registers include integers that round exactly halfway when
 *     converted to binary32 or binary64 (gen_tie_integer).
 *   - Four Unicorn differences are tolerated, in results_match. A faulting
 *     DC ZVA leaves Unicorn's PC on the next instruction; Voland's PC is
 *     checked against the architecture (the DC ZVA itself). QEMU checks the
 *     exclusive monitor before alignment, so a misaligned store-exclusive on
 *     a closed monitor fails quietly (status 1, no abort), where the Arm ARM
 *     pseudocode (AArch64.ExclusiveMonitorsPass) and Voland fault first.
 *     And Unicorn 2.x (QEMU 5.0) performs a misaligned LDAR or STLR, which
 *     the architecture faults on (WASM_JIT.md J7.3). Last, QEMU marks a closed
 *     monitor with the address -1, so a byte store-exclusive to -1 looks armed
 *     to it: it goes on to the store and faults, where Voland fails the store
 *     (status 1). The last three are in is_known_exclusive_difference;
 *     Voland's own alignment faults are asserted in interpreter_test.c.
 *   - A SIMD&FP load that faults leaves its destination registers UNKNOWN in
 *     the Arm ARM. Voland leaves them unchanged (precise; asserted in
 *     interpreter_test.c); QEMU loads an FP pair element by element straight
 *     into the register file, so a fault on the second element has already
 *     written Vt. After a fault of a SIMD&FP load, Vt and Vt2 are therefore
 *     not compared (vec_is_unknown_after_fault); every other register is.
 *     The structure loads (SIMD-3) are the same in QEMU, element by element,
 *     so after one faults no register of its list is compared.
 *   - Each side keeps its exclusive monitor from one iteration to the next
 *     (Unicorn always; Voland's step() too), so a CLREX before each run puts
 *     both in the same closed state (unicorn_close_monitor, voland_close_monitor).
 *
 * Findings from the first campaigns (seeds 1-7, about 18 million
 * instructions over the 233 modelled forms) are in docs/DESIGN.md section 10.
 */
#define CHECK_NAME "a64_unicorn_fuzz"
#include "check.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <unicorn/unicorn.h>

#include "a64_harness.h"
#include "cpu/a64/decode_support.h"
#include "cpu/a64/decoder.h"
#include "cpu/a64/fp.h"

/* ------------------------------------------------------------------ */
/* Constants.                                                          */
/* ------------------------------------------------------------------ */

/* Same instruction address as a64_vector_test.c, so emitted vectors replay. */
#define FUZZ_PC (HARNESS_CODE_BASE + 0x100)
#define CODE_BYTES (HARNESS_CODE_PAGES * HARNESS_PAGE)
#define RODATA_BYTES (HARNESS_RODATA_PAGES * HARNESS_PAGE)
#define GPR_COUNT 31u
#define INSTRUCTION_BYTES 4u

#define DEFAULT_SEED 1u
#define DEFAULT_ITERATIONS 200000u
#define DEFAULT_MAX_FAILURES 5u
#define WORD_ATTEMPTS 256u              /* tries to land a word the decoder maps to the form */
#define COVERAGE_CHECK_FACTOR 20u       /* a run this many iterations per form must hit every form */

#define FUZZ_MAX_FIELDS 16
#define NZCV_BITS 0xFu
#define REGISTER_WIDTH 5u
#define SHRINK_CHUNKS_COUNT 4u

/* Bounded buffers for failure reports. */
#define DETAIL_BYTES 160u
#define VECTOR_MAX_REGS 6u              /* a64_vector_test.c limits */
#define VECTOR_MAX_MEM 4u
#define VECTOR_CHUNK_BYTES 8u
#define VECTOR_MAX_VECS 3u

/* SIMD&FP state. FPCR: AHP (26), DN (25), FZ (24), RMode (23:22), the mode
 * bits the Cortex-A57 implements. FPSR: QC (27) and the cumulative flags
 * IDC (7), IXC, UFC, OFC, DZC, IOC (4:0). */
#define VEC_COUNT CPU_VECTOR_REGISTER_COUNT
#define VEC_BYTES CPU_VECTOR_REGISTER_BYTES
#define FUZZ_FPCR_MASK 0x07C00000u
#define FUZZ_FPSR_MASK 0x0800009Fu
#define CPACR_EL1_FPEN_NO_TRAP (3ull << 20)

/* ------------------------------------------------------------------ */
/* Deterministic random numbers (xoshiro256**, SplitMix64 seeding).     */
/* ------------------------------------------------------------------ */

typedef struct Rng {
  uint64_t s[4];
} Rng;

static uint64_t splitmix64(uint64_t *x) {
  uint64_t z = (*x += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

static void rng_seed(Rng *r, uint64_t seed) {
  for (int i = 0; i < 4; i++) r->s[i] = splitmix64(&seed);
}

static uint64_t rotl64(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

static uint64_t rng_next(Rng *r) {
  const uint64_t result = rotl64(r->s[1] * 5, 7) * 9;
  const uint64_t t = r->s[1] << 17;
  r->s[2] ^= r->s[0];
  r->s[3] ^= r->s[1];
  r->s[1] ^= r->s[2];
  r->s[0] ^= r->s[3];
  r->s[2] ^= t;
  r->s[3] = rotl64(r->s[3], 45);
  return result;
}

/* Uniform enough for test generation: the modulo bias is irrelevant here. */
static uint32_t rng_below(Rng *r, uint32_t bound) { return (uint32_t)(rng_next(r) % bound); }

/* ------------------------------------------------------------------ */
/* Instruction patterns (generated into the build tree).                */
/* ------------------------------------------------------------------ */

typedef struct Fuzz_Field {
  uint8_t lsb;
  uint8_t width;
  uint8_t is_register;
} Fuzz_Field;

typedef struct Fuzz_Form {
  uint16_t op;
  uint32_t mask;
  uint32_t value;
  uint8_t field_count;
  Fuzz_Field fields[FUZZ_MAX_FIELDS];
} Fuzz_Form;

static const Fuzz_Form FUZZ_FORMS[] = {
#include "a64_fuzz_forms.inc"
};
#define FORM_COUNT (sizeof(FUZZ_FORMS) / sizeof(FUZZ_FORMS[0]))

/* The families this file knows how to run and compare. Anything else the
 * decoder learns later is skipped and reported, never silently compared on
 * incomplete state. */
static bool form_is_modelled(uint16_t op) {
  switch ((A64_Family)a64_op_info(op)->family) {
    case A64_FAMILY_BRANCH:
    case A64_FAMILY_BRANCH_COND:
    case A64_FAMILY_COMPARE_BRANCH:
    case A64_FAMILY_TEST_BRANCH:
    case A64_FAMILY_BRANCH_REG:
    case A64_FAMILY_ADDSUB_IMM:
    case A64_FAMILY_LOGIC_IMM:
    case A64_FAMILY_MOVE_WIDE:
    case A64_FAMILY_PCREL:
    case A64_FAMILY_BITFIELD:
    case A64_FAMILY_EXTRACT:
    case A64_FAMILY_ADDSUB_SHIFT:
    case A64_FAMILY_ADDSUB_EXT:
    case A64_FAMILY_ADDSUB_CARRY:
    case A64_FAMILY_LOGIC_SHIFT:
    case A64_FAMILY_SHIFT_VAR:
    case A64_FAMILY_MUL_ADD:
    case A64_FAMILY_MUL_LONG:
    case A64_FAMILY_MUL_HIGH:
    case A64_FAMILY_DIV:
    case A64_FAMILY_COND_SELECT:
    case A64_FAMILY_COND_COMPARE:
    case A64_FAMILY_BIT_1SRC:
    case A64_FAMILY_LDST_SINGLE:
    case A64_FAMILY_LDST_PAIR:
    case A64_FAMILY_LDST_LITERAL:
    case A64_FAMILY_LDST_EXCL:
    case A64_FAMILY_CLREX:
    case A64_FAMILY_PREFETCH:
    case A64_FAMILY_EXCEPTION_SVC:
    case A64_FAMILY_EXCEPTION_BRK:
    case A64_FAMILY_HINT:
    case A64_FAMILY_BARRIER:
    case A64_FAMILY_SYSREG_READ:
    case A64_FAMILY_SYSREG_WRITE:
    case A64_FAMILY_SYSTEM_OP:
    case A64_FAMILY_LDST_VEC_SINGLE:
    case A64_FAMILY_LDST_VEC_PAIR:
    case A64_FAMILY_LDST_VEC_LITERAL:
    case A64_FAMILY_FP_MOV_REG:
    case A64_FAMILY_FP_MOV_IMM:
    case A64_FAMILY_FP_MOV_TO_GPR:
    case A64_FAMILY_FP_MOV_FROM_GPR:
    case A64_FAMILY_FP_ARITH1:
    case A64_FAMILY_FP_ARITH2:
    case A64_FAMILY_FP_FMA:
    case A64_FAMILY_FP_CMP:
    case A64_FAMILY_FP_CCMP:
    case A64_FAMILY_FP_CSEL:
    case A64_FAMILY_FP_CVT_PREC:
    case A64_FAMILY_FP_ROUND_INT:
    case A64_FAMILY_FP_TO_INT:
    case A64_FAMILY_FP_FROM_INT:
    case A64_FAMILY_VEC_ARITH3:
    case A64_FAMILY_VEC_LOGIC:
    case A64_FAMILY_VEC_ARITH1:
    case A64_FAMILY_VEC_REDUCE:
    case A64_FAMILY_VEC_SHIFT_IMM:
    case A64_FAMILY_VEC_FP_ARITH3:
    case A64_FAMILY_VEC_FP_ARITH1:
    case A64_FAMILY_VEC_FP_ROUND_INT:
    case A64_FAMILY_VEC_FP_TO_INT:
    case A64_FAMILY_VEC_FP_FROM_INT:
    case A64_FAMILY_VEC_FP_CVT_PREC:
    case A64_FAMILY_VEC_FP_REDUCE:
    case A64_FAMILY_VEC_FP_ELEM:
    case A64_FAMILY_VEC_LDST_MULTI:
    case A64_FAMILY_VEC_LDST_LANE:
    case A64_FAMILY_VEC_LD_REPL:
    case A64_FAMILY_VEC_IMM:
    case A64_FAMILY_VEC_DUP_ELEM:
    case A64_FAMILY_VEC_DUP_GPR:
    case A64_FAMILY_VEC_MOV_TO_GPR:
    case A64_FAMILY_VEC_INS_GPR:
    case A64_FAMILY_VEC_INS_ELEM:
    case A64_FAMILY_VEC_PERMUTE:
    case A64_FAMILY_VEC_EXT:
    case A64_FAMILY_VEC_ARITH3_SCALAR:
    case A64_FAMILY_VEC_ARITH1_SCALAR:
    case A64_FAMILY_VEC_SHIFT_IMM_SCALAR:
    case A64_FAMILY_VEC_ARITH3_DIFF:
    case A64_FAMILY_VEC_ELEM:
    case A64_FAMILY_VEC_TABLE:
    case A64_FAMILY_CRYPTO_AES:
    case A64_FAMILY_CRYPTO_SHA3:
    case A64_FAMILY_CRYPTO_SHA2:
    case A64_FAMILY_CRC32:
      return true;
    case A64_FAMILY_WAIT:
      /* YIELD is a hint; WFE and WFI halt a Unicorn CPU with no wake-up. */
      return op == A64_OP_YIELD;
    case A64_FAMILY_NONE:
    case A64_FAMILY_COUNT:
    default:
      return false;
  }
}

/* The system registers and cache operations both sides treat the same way. */
static const uint32_t MRS_REGISTERS[] = {CPU_SYSREG_NZCV, CPU_SYSREG_TPIDR_EL0,
                                         CPU_SYSREG_TPIDRRO_EL0, CPU_SYSREG_FPCR, CPU_SYSREG_FPSR};
static const uint32_t MSR_REGISTERS[] = {CPU_SYSREG_NZCV, CPU_SYSREG_TPIDR_EL0, CPU_SYSREG_FPCR,
                                         CPU_SYSREG_FPSR};
static const uint32_t SYS_OPERANDS[] = {
    A64_SYS_OPERAND_PACK(3u, 7u, 4u, 1u),   /* DC ZVA   */
    A64_SYS_OPERAND_PACK(3u, 7u, 10u, 1u),  /* DC CVAC  */
    A64_SYS_OPERAND_PACK(3u, 7u, 11u, 1u),  /* DC CVAU  */
    A64_SYS_OPERAND_PACK(3u, 7u, 14u, 1u),  /* DC CIVAC */
    A64_SYS_OPERAND_PACK(3u, 7u, 5u, 1u),   /* IC IVAU  */
};

#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* ------------------------------------------------------------------ */
/* State.                                                              */
/* ------------------------------------------------------------------ */

/* Everything an instruction can observe or change. */
typedef struct Fuzz_State {
  uint64_t x[GPR_COUNT];
  uint64_t sp;
  uint32_t nzcv;  /* the four flags, unshifted */
  uint64_t tpidr_el0;
  uint64_t tpidrro_el0;
  uint8_t v[VEC_COUNT][VEC_BYTES];
  uint32_t fpcr;
  uint32_t fpsr;
  uint8_t code[CODE_BYTES];
  uint8_t data[HARNESS_DATA_BYTES];
} Fuzz_State;

typedef enum Exit_Class {
  EXIT_NORMAL,  /* one instruction retired */
  EXIT_SVC,
  EXIT_BRK,
  EXIT_FAULT,   /* memory fault or undefined instruction */
  EXIT_OTHER    /* something neither side should produce here */
} Exit_Class;

typedef struct Fuzz_Result {
  Exit_Class exit;
  uint64_t pc;
  Fuzz_State state;
} Fuzz_Result;

static const char *exit_name(Exit_Class exit) {
  static const char *const names[] = {"normal", "svc", "brk", "fault", "other"};
  return names[exit];
}

static uint8_t rodata_image[RODATA_BYTES];

/* V<index> as the harness's background value (HARNESS_VEC_BG_*). */
static void baseline_vec(Fuzz_State *s, uint32_t index) {
  const uint64_t lo = HARNESS_VEC_BG_LO(index), hi = HARNESS_VEC_BG_HI(index);
  memcpy(s->v[index], &lo, sizeof(lo));
  memcpy(s->v[index] + sizeof(lo), &hi, sizeof(hi));
}

/* The state a64_vector_test.c starts every vector from. Shrinking resets
 * toward it, so what survives is what the divergence needs. */
static void baseline_state(Fuzz_State *s, uint32_t word) {
  memset(s, 0, sizeof(*s));
  for (uint32_t i = 0; i < GPR_COUNT; i++) s->x[i] = HARNESS_BACKGROUND_SEED | i;
  s->sp = HARNESS_INITIAL_SP;
  for (uint32_t i = 0; i < VEC_COUNT; i++) baseline_vec(s, i);
  memcpy(s->code + (FUZZ_PC - HARNESS_CODE_BASE), &word, sizeof(word));
}

/* ------------------------------------------------------------------ */
/* Generation.                                                         */
/* ------------------------------------------------------------------ */

static uint64_t data_pointer(Rng *r) {
  return HARNESS_DATA_BASE + 16u + rng_below(r, HARNESS_DATA_BYTES - 32u);
}

/* An integer that SCVTF/UCVTF round exactly halfway: a leading one, the
 * significand's bits, a one just below them and zeros (25 significant bits
 * for binary32, 54 for binary64), shifted anywhere and of either sign. */
#define TIE_BITS_SINGLE 25u
#define TIE_BITS_DOUBLE 54u

static uint64_t gen_tie_integer(Rng *r) {
  const uint32_t bits = rng_below(r, 2) ? TIE_BITS_SINGLE : TIE_BITS_DOUBLE;
  const uint64_t body = rng_next(r) & (((uint64_t)1 << (bits - 1u)) - 1u) & ~(uint64_t)1;
  const uint64_t odd = ((uint64_t)1 << (bits - 1u)) | body | 1u;
  const uint64_t value = odd << rng_below(r, 64u - bits + 1u);
  return rng_below(r, 2) ? (uint64_t)0 - value : value;
}

/* Values that make loads, stores and address arithmetic interesting: mostly
 * pointers into the mapped windows (so accesses succeed), their edges (so
 * they fault or straddle), small numbers, and the usual integer boundaries. */
static uint64_t gen_register_value(Rng *r) {
  static const uint64_t special[] = {0ull,
                                     1ull,
                                     0xFFFFFFFFFFFFFFFFull,
                                     0x7FFFFFFFFFFFFFFFull,
                                     0x8000000000000000ull,
                                     0x00000000FFFFFFFFull,
                                     0x0000000080000000ull,
                                     0x000000007FFFFFFFull,
                                     0xFFFFFFFF80000000ull,
                                     0x00000000FFFF0000ull};
  switch (rng_below(r, 26)) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7:
      return data_pointer(r);
    case 24: case 25:
      return gen_tie_integer(r);
    case 8:
      return data_pointer(r) & ~(uint64_t)0xF;
    case 9: {  /* around either end of the data window */
      const uint64_t edge = rng_below(r, 2) ? HARNESS_DATA_BASE + HARNESS_DATA_BYTES : HARNESS_DATA_BASE;
      return edge + (uint64_t)(int64_t)((int32_t)rng_below(r, 64) - 32);
    }
    case 10:
      return HARNESS_RODATA_BASE + rng_below(r, RODATA_BYTES);
    case 11:
      return HARNESS_CODE_BASE + rng_below(r, CODE_BYTES);
    case 12: case 13: case 14:
      return rng_next(r) & 0xFF;
    case 15:
      return (uint64_t)0 - (rng_next(r) & 0xFF);
    case 16: case 17:
      return special[rng_below(r, ARRAY_COUNT(special))];
    case 18: case 19:
      return rng_next(r) & 0xFFFFFFFFull;
    default:
      return rng_next(r);
  }
}

/* FP operands: zeros, infinities, NaNs of both kinds, denormals, the
 * extremes, values around 1, and numbers built from a random fraction with a
 * small exponent spread (so sums cancel and products neither overflow nor
 * underflow). Used as a binary64 value or as two binary32 values. */
#define FP_SHORT_FRACTION 0x7u
#define FP_QUARTERS 4.0f
#define FP_QUARTERS_MASK 0xFFFFu /* up to 16383.75 */

static uint32_t gen_fp32(Rng *r) {
  static const uint32_t special[] = {
      0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00001u, 0x7F800001u,
      0xFFA00000u, 0x00000001u, 0x807FFFFFu, 0x00800000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x3F800000u,
      0xBF800000u, 0x3F7FFFFFu, 0x3F800001u, 0x40000000u, 0x00400000u,
      /* integer range limits: 2^31, 2^32, 2^63, 2^64, one ulp either side */
      0x4F000000u, 0x4EFFFFFFu, 0x4F000001u, 0x4F800000u, 0x4F7FFFFFu, 0x5F000000u, 0x5EFFFFFFu,
      0x5F800000u, 0x5F7FFFFFu, 0xCF000000u, 0xCF000001u, 0xDF000000u, 0xDF000001u,
      /* the half-precision range: 65504, 65520, 2^-24, 2^-25 */
      0x477FE000u, 0x477FF000u, 0x33800000u, 0x33000000u};
  const uint32_t sign = (uint32_t)rng_below(r, 2) << 31;
  switch (rng_below(r, 6)) {
    case 4: { /* an exact quarter: rounding to integral meets ties */
      const float value = (float)(int32_t)(rng_next(r) & FP_QUARTERS_MASK) / FP_QUARTERS;
      uint32_t bits;
      memcpy(&bits, &value, sizeof(bits));
      return sign | bits;
    }
    case 0: return special[rng_below(r, ARRAY_COUNT(special))];
    case 1: return sign | ((uint32_t)(0x7Cu + rng_below(r, 8)) << 23) | ((uint32_t)rng_next(r) & 0x7FFFFFu);
    case 3: /* few low fraction bits: sums of these round exactly halfway */
      return sign | ((uint32_t)(0x7Cu + rng_below(r, 8)) << 23) | ((uint32_t)rng_next(r) & FP_SHORT_FRACTION);
    case 2: return sign | ((uint32_t)rng_next(r) & 0x7FFFFFu); /* denormal */
    default: return (uint32_t)rng_next(r);
  }
}

static uint64_t gen_fp64(Rng *r) {
  static const uint64_t special[] = {
      0x0000000000000000ull, 0x8000000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
      0x7FF8000000000000ull, 0xFFF8000000000001ull, 0x7FF0000000000001ull, 0xFFF4000000000000ull,
      0x0000000000000001ull, 0x800FFFFFFFFFFFFFull, 0x0010000000000000ull, 0x7FEFFFFFFFFFFFFFull,
      0xFFEFFFFFFFFFFFFFull, 0x3FF0000000000000ull, 0xBFF0000000000000ull, 0x3FEFFFFFFFFFFFFFull,
      0x3FF0000000000001ull, 0x4000000000000000ull, 0x0008000000000000ull,
      /* integer range limits, and 2^31 - 0.5, 2^32 - 0.5 */
      0x41E0000000000000ull, 0x41DFFFFFFFC00000ull, 0x41DFFFFFFFE00000ull, 0x41E0000000100000ull,
      0x41F0000000000000ull, 0x41EFFFFFFFE00000ull, 0x41EFFFFFFFF00000ull, 0x43E0000000000000ull,
      0x43DFFFFFFFFFFFFFull, 0x43F0000000000000ull, 0x43EFFFFFFFFFFFFFull, 0xC1E0000000000000ull,
      0xC1E0000000200000ull, 0xC3E0000000000000ull, 0xC3E0000000000001ull,
      /* binary32 and binary16 edges, for FCVT */
      0x47EFFFFFE0000000ull, 0x47EFFFFFF0000000ull, 0x380FFFFFF0000000ull, 0x40EFFC0000000000ull,
      0x40EFFE0000000000ull, 0x3E70000000000000ull, 0x3E60000000000000ull};
  const uint64_t sign = (uint64_t)rng_below(r, 2) << 63;
  switch (rng_below(r, 6)) {
    case 4: {
      const double value = (double)(int64_t)(rng_next(r) & FP_QUARTERS_MASK) / FP_QUARTERS;
      uint64_t bits;
      memcpy(&bits, &value, sizeof(bits));
      return sign | bits;
    }
    case 0: return special[rng_below(r, ARRAY_COUNT(special))];
    case 1: return sign | ((0x3FCull + rng_below(r, 8)) << 52) | (rng_next(r) & 0xFFFFFFFFFFFFFull);
    case 3: return sign | ((0x3FCull + rng_below(r, 8)) << 52) | (rng_next(r) & FP_SHORT_FRACTION);
    case 2: return sign | (rng_next(r) & 0xFFFFFFFFFFFFFull); /* denormal */
    default: return rng_next(r);
  }
}

/* Half-precision operands for FCVT: zeros, infinities, NaNs, denormals,
 * the extremes (0x7FFF is 131008 under AHP), values around 1, or random. */
#define FP16_MASK 0xFFFFu

static uint16_t gen_fp16(Rng *r) {
  static const uint16_t special[] = {0x0000u, 0x8000u, 0x7C00u, 0xFC00u, 0x7E00u, 0xFE01u, 0x7C01u, 0x7D00u,
                                     0x0001u, 0x83FFu, 0x0400u, 0x7BFFu, 0xFBFFu, 0x7FFFu, 0x3C00u, 0xBC00u,
                                     0x3BFFu, 0x3800u, 0x4100u};
  if (rng_below(r, 2)) return special[rng_below(r, ARRAY_COUNT(special))];
  return (uint16_t)rng_next(r);
}

static uint64_t gen_fp_low_half(Rng *r) {
  switch (rng_below(r, 4)) {
    case 0: return gen_fp64(r);
    case 1: return ((uint64_t)gen_fp32(r) << 32) | gen_fp32(r);
    case 2: return (rng_next(r) & ~(uint64_t)FP16_MASK) | gen_fp16(r);
    default: return rng_next(r);
  }
}

/* Integer lane edges for Advanced SIMD (SIMD-1): every lane of the chosen
 * width (8, 16, 32 or 64 bits) holds 0, 1, -1, the signed limits and their
 * neighbours, a small value or random bits, so wrap-around, sign and
 * saturation-free boundaries are met in every lane position. */
static uint64_t lane_bits_mask(uint32_t bits) {
  return bits >= 64u ? ~(uint64_t)0 : (((uint64_t)1 << bits) - 1u);
}

static uint64_t gen_lane_edge(Rng *r, uint32_t bits) {
  const uint64_t mask = bits >= 64u ? ~(uint64_t)0 : (((uint64_t)1 << bits) - 1u);
  const uint64_t sign = (uint64_t)1 << (bits - 1u);
  switch (rng_below(r, 9)) {
    case 0: return 0;
    case 1: return 1;
    case 2: return mask;               /* -1 */
    case 3: return sign;               /* signed minimum */
    case 4: return sign - 1u;          /* signed maximum */
    case 5: return sign + 1u;
    case 6: return mask - 1u;          /* -2 */
    case 7: return rng_below(r, 8);    /* small: shift counts, popcounts */
    default: return rng_next(r) & mask;
  }
}

/* Whole-half patterns for SIMD-4: every lane the signed minimum (so
 * SQDMULH, SQDMULL and SQRDMULH meet min * min in every lane and by-element
 * index), signed shift counts around the lane width in each lane's low byte
 * (SQSHL, UQSHL, SQRSHL, UQRSHL), or table indices mostly within a
 * four-register table (TBL, TBX). */
#define TABLE_INDEX_MASK 0x3F3F3F3F3F3F3F3Full
#define TABLE_INDEX_SPILL 0x4040404040404040ull

static uint64_t gen_lane_pattern(Rng *r, uint32_t bits) {
  uint64_t value = 0;
  switch (rng_below(r, 3)) {
    case 0:
      for (uint32_t pos = 0; pos < 64u; pos += bits) value |= ((uint64_t)1 << (bits - 1u)) << pos;
      return value;
    case 1:
      for (uint32_t pos = 0; pos < 64u; pos += bits) {
        const int32_t count = (int32_t)rng_below(r, 2u * bits + 5u) - (int32_t)bits - 2;
        value |= ((uint64_t)(uint8_t)count | (bits > 8u ? (rng_next(r) & ~(uint64_t)0xFF) & lane_bits_mask(bits) : 0))
                 << pos;
      }
      return value;
    default:
      return (rng_next(r) & TABLE_INDEX_MASK) | (rng_below(r, 4) ? 0 : rng_next(r) & TABLE_INDEX_SPILL);
  }
}

static uint64_t gen_lane_half(Rng *r) {
  const uint32_t bits = 8u << rng_below(r, 4);
  if (rng_below(r, 4) == 0) return gen_lane_pattern(r, bits);
  uint64_t value = 0;
  for (uint32_t pos = 0; pos < 64u; pos += bits) value |= gen_lane_edge(r, bits) << pos;
  return value;
}

/* FP edge values in every lane, single or double precision, for the
 * Advanced SIMD FP forms (SIMD-2): a NaN, infinity or denormal can sit in
 * any lane of either half, and pairwise and across-lanes forms see two in
 * one reduction. */
static uint64_t gen_fp_lanes_half(Rng *r) {
  if (rng_below(r, 2)) return gen_fp64(r);
  return ((uint64_t)gen_fp32(r) << 32) | gen_fp32(r);
}

static void gen_state(Rng *r, Fuzz_State *s, uint32_t word) {
  for (uint32_t i = 0; i < GPR_COUNT; i++) s->x[i] = gen_register_value(r);
  s->sp = rng_below(r, 10) ? (data_pointer(r) & ~(uint64_t)0xF) : gen_register_value(r);
  s->nzcv = rng_below(r, 16);
  s->tpidr_el0 = rng_next(r);
  s->tpidrro_el0 = rng_next(r);
  /* V registers: random, or with one half zero, so both a value that
   * survives in the upper half and one that must be cleared are seen. They
   * hold integer lane edges (SIMD-1), FP edge values in every lane
   * (SIMD-2), or an FP edge value in the low half (scalar FP). */
  for (uint32_t i = 0; i < VEC_COUNT; i++) {
    const uint32_t kind = (uint32_t)rng_below(r, 3);
    const uint64_t lo = kind == 0 ? gen_lane_half(r) : kind == 1 ? gen_fp_lanes_half(r) : gen_fp_low_half(r);
    const uint64_t hi = rng_below(r, 4) ? (kind == 0   ? gen_lane_half(r)
                                           : kind == 1 ? gen_fp_lanes_half(r)
                                                       : rng_next(r))
                                        : 0;
    memcpy(s->v[i], &lo, sizeof(lo));
    memcpy(s->v[i] + sizeof(lo), &hi, sizeof(hi));
    /* Sometimes equal to the previous register, so CMEQ, CMHS and the
     * zero-difference cases see equal lanes. */
    if (i > 0 && rng_below(r, 8) == 0) memcpy(s->v[i], s->v[i - 1u], VEC_BYTES);
  }
  s->fpcr = (uint32_t)rng_next(r) & FUZZ_FPCR_MASK;
  s->fpsr = (uint32_t)rng_next(r) & FUZZ_FPSR_MASK;
  /* The windows hold random bytes, or mostly zeros with random words, so
   * both dense and sparse memory contents get loaded. */
  const bool sparse = rng_below(r, 4) == 0;
  for (uint32_t i = 0; i < CODE_BYTES; i += 8) {
    const uint64_t v = sparse && rng_below(r, 8) ? 0 : rng_next(r);
    memcpy(s->code + i, &v, 8);
  }
  for (uint32_t i = 0; i < HARNESS_DATA_BYTES; i += 8) {
    const uint64_t v = sparse && rng_below(r, 8) ? 0 : rng_next(r);
    memcpy(s->data + i, &v, 8);
  }
  memcpy(s->code + (FUZZ_PC - HARNESS_CODE_BASE), &word, sizeof(word));
}

static uint32_t gen_field_value(Rng *r, const Fuzz_Field *field, bool *have_prev, uint32_t *prev) {
  const uint32_t mask = field->width >= 32 ? 0xFFFFFFFFu : ((1u << field->width) - 1u);
  uint32_t value;
  if (field->is_register) {
    if (*have_prev && rng_below(r, 100) < 15) {
      value = *prev;  /* alias an earlier register field: Rd == Rn and the like */
    } else {
      switch (rng_below(r, 10)) {
        case 0: value = 31; break;  /* XZR or SP, as the form says */
        case 1: value = 30; break;
        case 2: value = 0; break;
        default: value = rng_below(r, 32); break;
      }
    }
    *prev = value;
    *have_prev = true;
    return value & mask;
  }
  switch (rng_below(r, 9)) {
    case 0: value = 0; break;
    case 1: value = mask; break;
    case 2: value = (uint32_t)rng_next(r) & 0xF; break;
    case 3: case 4: value = (uint32_t)(0u - ((uint32_t)rng_next(r) & 0xF)); break;
    default: value = (uint32_t)rng_next(r); break;
  }
  return value & mask;
}

/* MRS, MSR and SYS take their operand from the allow-lists above: random
 * system-register and cache-op fields are almost never ones both sides
 * agree on, and an EL0-versus-EL1 UNDEF is not what is under test. */
static uint32_t constrain_word(Rng *r, uint32_t word, uint16_t op) {
  switch ((A64_Family)a64_op_info(op)->family) {
    case A64_FAMILY_SYSREG_READ: {
      const uint32_t enc = MRS_REGISTERS[rng_below(r, ARRAY_COUNT(MRS_REGISTERS))];
      return (word & ~(uint32_t)A64_SYSREG_FIELD_MASK) | enc;
    }
    case A64_FAMILY_SYSREG_WRITE: {
      const uint32_t enc = MSR_REGISTERS[rng_below(r, ARRAY_COUNT(MSR_REGISTERS))];
      return (word & ~(uint32_t)A64_SYSREG_FIELD_MASK) | enc;
    }
    case A64_FAMILY_SYSTEM_OP: {
      const uint32_t operand = SYS_OPERANDS[rng_below(r, ARRAY_COUNT(SYS_OPERANDS))];
      return (word & ~((uint32_t)A64_SYS_OPERAND_MASK << A64_SYS_OPERAND_SHIFT)) |
             (operand << A64_SYS_OPERAND_SHIFT);
    }
    default:
      return word;
  }
}

/* Encodings the Arm ARM marks CONSTRAINED UNPREDICTABLE: hardware, Unicorn
 * and a faithful interpreter may each legitimately do something different,
 * so comparing them proves nothing. They are not generated.
 *   - a load pair whose two destinations are the same register;
 *   - a load or store with writeback whose base register is also a transfer
 *     register (register 31 is SP for the base and XZR for the data, so two
 *     31s never alias);
 *   - a load-exclusive pair whose two destinations are the same register;
 *   - a store-exclusive whose status register is also a transfer register
 *     or, other than SP, the base. */
static bool insn_is_predictable(const A64_Insn *insn) {
  const A64_Op_Info *info = a64_op_info(insn->op);
  if (info->family == A64_FAMILY_LDST_EXCL) {
    if ((insn->aux & A64_AUX_EXCL_EXCLUSIVE_MASK) == 0) return true; /* LDAR, STLR */
    const bool pair = info->mem_count == 2u;
    if (info->mem_kind == A64_MEM_LOAD) return !(pair && insn->rd == insn->ra);
    if (insn->rm == insn->rd || (pair && insn->rm == insn->ra)) return false;
    return insn->rm != insn->rn || insn->rn == A64_REGISTER_FIELD_31;
  }
  /* SIMD&FP transfers: Vt and the GPR base never alias, so only a load pair
   * into one register is unpredictable. */
  if (info->family == A64_FAMILY_LDST_VEC_PAIR) return !(info->mem_kind == A64_MEM_LOAD && insn->rd == insn->ra);
  const bool pair = info->family == A64_FAMILY_LDST_PAIR;
  if (!pair && info->family != A64_FAMILY_LDST_SINGLE) return true;
  if (pair && info->mem_kind == A64_MEM_LOAD && insn->rd == insn->ra) return false;
  const uint32_t mode = A64_AUX_FIELD(insn->aux, A64_AUX_LS_MODE_POS, A64_AUX_LS_MODE_MASK);
  if (mode != A64_LS_MODE_PRE && mode != A64_LS_MODE_POST) return true;
  if (insn->rn == A64_REGISTER_FIELD_31) return true;
  return insn->rn != insn->rd && !(pair && insn->rn == insn->ra);
}

/* One word of `form`, or false if the decoder maps every attempt to a
 * different form (a shadowed pattern) or rejects it (reserved field values). */
static bool gen_word(Rng *r, const Fuzz_Form *form, uint32_t *out) {
  for (uint32_t attempt = 0; attempt < WORD_ATTEMPTS; attempt++) {
    uint32_t word = form->value;
    bool have_prev = false;
    uint32_t prev = 0;
    for (uint8_t i = 0; i < form->field_count; i++) {
      const Fuzz_Field *field = &form->fields[i];
      word |= gen_field_value(r, field, &have_prev, &prev) << field->lsb;
    }
    word = constrain_word(r, word, form->op);
    A64_Insn insn;
    if (a64_decode(word, &insn) && insn.op == form->op && insn_is_predictable(&insn)) {
      *out = word;
      return true;
    }
  }
  return false;
}

/* ------------------------------------------------------------------ */
/* Voland side.                                                         */
/* ------------------------------------------------------------------ */

typedef struct Voland_Side {
  Harness h;
  bool saw_undefined;
  bool saw_svc;
  uint32_t svc_immediate;
} Voland_Side;

static void on_svc(CPU_State *state, uint32_t swi, void *userdata) {
  (void)state;
  Voland_Side *side = (Voland_Side *)userdata;
  side->saw_svc = true;
  side->svc_immediate = swi;
}

static void on_undefined(CPU_State *state, uint32_t word, void *userdata) {
  (void)state;
  (void)word;
  ((Voland_Side *)userdata)->saw_undefined = true;
}

static void voland_init(Voland_Side *side) {
  harness_init(&side->h);
  /* harness_init created the state without userdata; recreate it with ours. */
  side->h.cpu->destroy(side->h.state);
  side->h.state = side->h.cpu->create(side->h.vmm, side);
  CHECK(side->h.state != NULL);
  side->h.regs = side->h.cpu->get_register_file(side->h.state);
  side->h.cpu->set_svc_handler(side->h.state, on_svc);
  side->h.cpu->set_undefined_handler(side->h.state, on_undefined);

  CHECK_OK(vmm_reprotect(side->h.vmm, HARNESS_RODATA_BASE, RODATA_BYTES, VMM_PERM_RW));
  CHECK_OK(vmm_write_block(side->h.vmm, HARNESS_RODATA_BASE, rodata_image, RODATA_BYTES));
  CHECK_OK(vmm_reprotect(side->h.vmm, HARNESS_RODATA_BASE, RODATA_BYTES, VMM_PERM_R));
}

/* The harness steps one instruction at a time, and step() leaves the exclusive monitor
 * alone (so a debugger can single-step a load/store-exclusive pair), which means a
 * load-exclusive in one iteration would leave it open for the next. A CLREX starts every
 * iteration with it closed, as run() would, and as unicorn_close_monitor does for Unicorn. */
static void voland_close_monitor(Voland_Side *side) {
  Harness *h = &side->h;
  const uint32_t clrex = 0xD5033F5Fu;
  CHECK_OK(vmm_write_block(h->vmm, FUZZ_PC, &clrex, sizeof(clrex)));
  h->regs->pc = FUZZ_PC;
  CHECK(h->cpu->step(h->state) == CPU_EXIT_CYCLES_ELAPSED);
}

static void voland_run(Voland_Side *side, const Fuzz_State *pre, Fuzz_Result *out) {
  Harness *h = &side->h;
  voland_close_monitor(side);
  for (uint32_t i = 0; i < GPR_COUNT; i++) h->regs->x[i] = pre->x[i];
  h->regs->sp = pre->sp;
  h->regs->pc = FUZZ_PC;
  h->regs->pstate = pre->nzcv << CPU_PSTATE_NZCV_SHIFT;
  h->cpu->set_sys_reg(h->state, CPU_SYSREG_TPIDR_EL0, pre->tpidr_el0);
  h->cpu->set_sys_reg(h->state, CPU_SYSREG_TPIDRRO_EL0, pre->tpidrro_el0);
  for (uint8_t i = 0; i < VEC_COUNT; i++) h->cpu->set_vector_register(h->state, i, pre->v[i]);
  h->cpu->set_sys_reg(h->state, CPU_SYSREG_FPCR, pre->fpcr);
  h->cpu->set_sys_reg(h->state, CPU_SYSREG_FPSR, pre->fpsr);
  CHECK_OK(vmm_write_block(h->vmm, HARNESS_CODE_BASE, pre->code, CODE_BYTES));
  CHECK_OK(vmm_write_block(h->vmm, HARNESS_DATA_BASE, pre->data, HARNESS_DATA_BYTES));
  side->saw_undefined = false;
  side->saw_svc = false;

  const CPU_ExitReason reason = h->cpu->step(h->state);
  switch (reason) {
    case CPU_EXIT_CYCLES_ELAPSED: out->exit = EXIT_NORMAL; break;
    case CPU_EXIT_SVC: out->exit = EXIT_SVC; break;
    case CPU_EXIT_BREAKPOINT: out->exit = EXIT_BRK; break;
    case CPU_EXIT_FAULT: out->exit = EXIT_FAULT; break;
    default: out->exit = EXIT_OTHER; break;
  }

  Fuzz_State *post = &out->state;
  for (uint32_t i = 0; i < GPR_COUNT; i++) post->x[i] = h->regs->x[i];
  post->sp = h->regs->sp;
  out->pc = h->regs->pc;
  post->nzcv = h->regs->pstate >> CPU_PSTATE_NZCV_SHIFT;
  post->tpidr_el0 = h->cpu->get_sys_reg(h->state, CPU_SYSREG_TPIDR_EL0);
  post->tpidrro_el0 = h->cpu->get_sys_reg(h->state, CPU_SYSREG_TPIDRRO_EL0);
  for (uint8_t i = 0; i < VEC_COUNT; i++) h->cpu->get_vector_register(h->state, i, post->v[i]);
  post->fpcr = (uint32_t)h->cpu->get_sys_reg(h->state, CPU_SYSREG_FPCR);
  post->fpsr = (uint32_t)h->cpu->get_sys_reg(h->state, CPU_SYSREG_FPSR);
  CHECK_OK(vmm_read_block(h->vmm, HARNESS_CODE_BASE, post->code, CODE_BYTES));
  CHECK_OK(vmm_read_block(h->vmm, HARNESS_DATA_BASE, post->data, HARNESS_DATA_BYTES));
}

/* ------------------------------------------------------------------ */
/* Unicorn side.                                                        */
/* ------------------------------------------------------------------ */

#define UC_REGISTER_COUNT (GPR_COUNT + 7u) /* X0-X30, SP, PC, NZCV, TPIDR_EL0, TPIDRRO_EL0, FPCR, FPSR */
#define UC_REG_SP_SLOT GPR_COUNT
#define UC_REG_PC_SLOT (GPR_COUNT + 1u)
#define UC_REG_NZCV_SLOT (GPR_COUNT + 2u)
#define UC_REG_TPIDR_SLOT (GPR_COUNT + 3u)
#define UC_REG_TPIDRRO_SLOT (GPR_COUNT + 4u)
#define UC_REG_FPCR_SLOT (GPR_COUNT + 5u)
#define UC_REG_FPSR_SLOT (GPR_COUNT + 6u)
#define UC_EXCP_SWI 2u  /* QEMU's exception numbering, as Unicorn reports it */
#define UC_EXCP_BKPT 7u
#define UC_EXCP_DATA_ABORT 4u /* how Unicorn delivers an alignment fault */

typedef struct Unicorn_Side {
  uc_engine *uc;
  int reg_ids[UC_REGISTER_COUNT];
  int vec_ids[VEC_COUNT];
  bool intr_seen;
  uint32_t intr_number;
} Unicorn_Side;

static void uc_check(uc_err err, const char *what) {
  if (err != UC_ERR_OK) {
    fprintf(stderr, "[" CHECK_NAME "] unicorn: %s failed: %s\n", what, uc_strerror(err));
    exit(2);
  }
}

static void on_interrupt(uc_engine *uc, uint32_t intno, void *userdata) {
  Unicorn_Side *side = (Unicorn_Side *)userdata;
  side->intr_seen = true;
  side->intr_number = intno;
  uc_emu_stop(uc);
}

static void unicorn_init(Unicorn_Side *side) {
  uc_check(uc_open(UC_ARCH_ARM64, UC_MODE_ARM, &side->uc), "uc_open");
  uc_check(uc_ctl_set_cpu_model(side->uc, UC_CPU_ARM64_A57), "set cpu model"); /* the Switch's core */
  uc_check(uc_mem_map(side->uc, HARNESS_CODE_BASE, CODE_BYTES, UC_PROT_ALL), "map code");
  uc_check(uc_mem_map(side->uc, HARNESS_DATA_BASE, HARNESS_DATA_BYTES, UC_PROT_READ | UC_PROT_WRITE),
           "map data");
  uc_check(uc_mem_map(side->uc, HARNESS_RODATA_BASE, RODATA_BYTES, UC_PROT_READ), "map rodata");
  uc_check(uc_mem_write(side->uc, HARNESS_RODATA_BASE, rodata_image, RODATA_BYTES), "write rodata");
  /* uc_hook_add takes the callback as void *; memcpy keeps that conversion legal C. */
  void (*callback)(uc_engine *, uint32_t, void *) = on_interrupt;
  void *callback_object;
  memcpy(&callback_object, &callback, sizeof(callback_object));
  uc_hook hook;
  uc_check(uc_hook_add(side->uc, &hook, UC_HOOK_INTR, callback_object, side, 1, 0), "hook");

  for (uint32_t i = 0; i <= 28; i++) side->reg_ids[i] = UC_ARM64_REG_X0 + (int)i;
  side->reg_ids[29] = UC_ARM64_REG_X29;
  side->reg_ids[30] = UC_ARM64_REG_X30;
  side->reg_ids[UC_REG_SP_SLOT] = UC_ARM64_REG_SP;
  side->reg_ids[UC_REG_PC_SLOT] = UC_ARM64_REG_PC;
  side->reg_ids[UC_REG_NZCV_SLOT] = UC_ARM64_REG_NZCV;
  side->reg_ids[UC_REG_TPIDR_SLOT] = UC_ARM64_REG_TPIDR_EL0;
  side->reg_ids[UC_REG_TPIDRRO_SLOT] = UC_ARM64_REG_TPIDRRO_EL0;
  side->reg_ids[UC_REG_FPCR_SLOT] = UC_ARM64_REG_FPCR;
  side->reg_ids[UC_REG_FPSR_SLOT] = UC_ARM64_REG_FPSR;
  for (uint32_t i = 0; i < VEC_COUNT; i++) side->vec_ids[i] = UC_ARM64_REG_Q0 + (int)i;

  /* SIMD&FP instructions trap at EL1 until CPACR_EL1.FPEN says otherwise. */
  uint64_t cpacr = 0;
  uc_check(uc_reg_read(side->uc, UC_ARM64_REG_CPACR_EL1, &cpacr), "read cpacr_el1");
  cpacr |= CPACR_EL1_FPEN_NO_TRAP;
  uc_check(uc_reg_write(side->uc, UC_ARM64_REG_CPACR_EL1, &cpacr), "write cpacr_el1");
}

/* One Unicorn instance serves every iteration and QEMU keeps its exclusive monitor
 * from one to the next, while Voland's run() closes the monitor on entry. A CLREX
 * puts Unicorn in the same starting state, so a store-exclusive here always faces
 * a closed monitor, as it does in Voland. */
static void unicorn_close_monitor(Unicorn_Side *side) {
  const uint32_t clrex = 0xD5033F5Fu;
  const uint64_t pc = FUZZ_PC;
  uc_check(uc_mem_write(side->uc, FUZZ_PC, &clrex, sizeof(clrex)), "write clrex");
  uc_check(uc_ctl_remove_cache(side->uc, FUZZ_PC, FUZZ_PC + INSTRUCTION_BYTES), "remove cache");
  uc_check(uc_reg_write(side->uc, UC_ARM64_REG_PC, &pc), "write pc");
  uc_check(uc_emu_start(side->uc, FUZZ_PC, FUZZ_PC + INSTRUCTION_BYTES, 0, 1), "run clrex");
}

static void unicorn_run(Unicorn_Side *side, const Fuzz_State *pre, Fuzz_Result *out) {
  uc_engine *uc = side->uc;
  unicorn_close_monitor(side);
  uint64_t values[UC_REGISTER_COUNT];
  void *pointers[UC_REGISTER_COUNT];
  for (uint32_t i = 0; i < GPR_COUNT; i++) values[i] = pre->x[i];
  values[UC_REG_SP_SLOT] = pre->sp;
  values[UC_REG_PC_SLOT] = FUZZ_PC;
  values[UC_REG_NZCV_SLOT] = (uint64_t)pre->nzcv << CPU_PSTATE_NZCV_SHIFT;
  values[UC_REG_TPIDR_SLOT] = pre->tpidr_el0;
  values[UC_REG_TPIDRRO_SLOT] = pre->tpidrro_el0;
  values[UC_REG_FPCR_SLOT] = pre->fpcr;
  values[UC_REG_FPSR_SLOT] = pre->fpsr;
  for (uint32_t i = 0; i < UC_REGISTER_COUNT; i++) pointers[i] = &values[i];
  /* Q registers are 16-byte little-endian buffers, as the CPU_Backend accessors. */
  uint8_t vecs[VEC_COUNT][VEC_BYTES];
  void *vec_pointers[VEC_COUNT];
  memcpy(vecs, pre->v, sizeof(vecs));
  for (uint32_t i = 0; i < VEC_COUNT; i++) vec_pointers[i] = vecs[i];
  uc_check(uc_reg_write_batch(uc, side->vec_ids, vec_pointers, (int)VEC_COUNT), "write q regs");

  uc_check(uc_mem_write(uc, HARNESS_CODE_BASE, pre->code, CODE_BYTES), "write code");
  uc_check(uc_mem_write(uc, HARNESS_DATA_BASE, pre->data, HARNESS_DATA_BYTES), "write data");
  /* The instruction at FUZZ_PC changes every iteration; drop any translation of the old one. */
  uc_check(uc_ctl_remove_cache(uc, FUZZ_PC, FUZZ_PC + INSTRUCTION_BYTES), "remove cache");
  uc_check(uc_reg_write_batch(uc, side->reg_ids, pointers, (int)UC_REGISTER_COUNT), "write regs");
  side->intr_seen = false;

  /* count = 1 retires exactly one instruction. Unicorn counts by stopping
   * when it reaches the *next* one, so a branch to an unmapped address
   * reports a fetch error for an instruction that was never going to run:
   * that is a normal exit with the PC at the target. */
  const uc_err err = uc_emu_start(uc, FUZZ_PC, FUZZ_PC + INSTRUCTION_BYTES, 0, 1);
  switch (err) {
    case UC_ERR_OK:
    case UC_ERR_FETCH_UNMAPPED:
    case UC_ERR_FETCH_PROT:
    case UC_ERR_FETCH_UNALIGNED:
      out->exit = EXIT_NORMAL;
      if (side->intr_seen) {
        out->exit = side->intr_number == UC_EXCP_SWI ? EXIT_SVC
                    : side->intr_number == UC_EXCP_BKPT ? EXIT_BRK
                    : side->intr_number == UC_EXCP_DATA_ABORT ? EXIT_FAULT : EXIT_OTHER;
      }
      break;
    case UC_ERR_READ_UNMAPPED:
    case UC_ERR_WRITE_UNMAPPED:
    case UC_ERR_READ_PROT:
    case UC_ERR_WRITE_PROT:
    case UC_ERR_READ_UNALIGNED:
    case UC_ERR_WRITE_UNALIGNED:
      out->exit = EXIT_FAULT;
      break;
    default:
      fprintf(stderr, "[" CHECK_NAME "] unicorn returned unexpected error: %s\n", uc_strerror(err));
      out->exit = EXIT_OTHER;
      break;
  }

  uc_check(uc_reg_read_batch(uc, side->reg_ids, pointers, (int)UC_REGISTER_COUNT), "read regs");
  Fuzz_State *post = &out->state;
  for (uint32_t i = 0; i < GPR_COUNT; i++) post->x[i] = values[i];
  post->sp = values[UC_REG_SP_SLOT];
  out->pc = values[UC_REG_PC_SLOT];
  post->nzcv = (uint32_t)(values[UC_REG_NZCV_SLOT] >> CPU_PSTATE_NZCV_SHIFT) & NZCV_BITS;
  post->tpidr_el0 = values[UC_REG_TPIDR_SLOT];
  post->tpidrro_el0 = values[UC_REG_TPIDRRO_SLOT];
  post->fpcr = (uint32_t)values[UC_REG_FPCR_SLOT];
  post->fpsr = (uint32_t)values[UC_REG_FPSR_SLOT];
  uc_check(uc_reg_read_batch(uc, side->vec_ids, vec_pointers, (int)VEC_COUNT), "read q regs");
  memcpy(post->v, vecs, sizeof(vecs));
  uc_check(uc_mem_read(uc, HARNESS_CODE_BASE, post->code, CODE_BYTES), "read code");
  uc_check(uc_mem_read(uc, HARNESS_DATA_BASE, post->data, HARNESS_DATA_BYTES), "read data");
}

/* ------------------------------------------------------------------ */
/* Comparison.                                                          */
/* ------------------------------------------------------------------ */

static void detail_printf(char *buffer, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vsnprintf(buffer, DETAIL_BYTES, format, args);
  va_end(args);
}

/* The tolerated QEMU differences for the exclusive family (see the header
 * comment), each accepted only in its exact shape. */
static bool is_known_exclusive_difference(uint32_t word, const Fuzz_Result *voland,
                                          const Fuzz_Result *unicorn) {
  A64_Insn insn;
  if (!a64_decode(word, &insn)) return false;
  const A64_Op_Info *info = a64_op_info(insn.op);
  if (info->family != A64_FAMILY_LDST_EXCL) return false;
  const bool exclusive = (insn.aux & A64_AUX_EXCL_EXCLUSIVE_MASK) != 0;
  const bool exclusive_store = exclusive && info->mem_kind == A64_MEM_STORE;
  const uint64_t address = insn.rn == A64_REGISTER_FIELD_31 ? voland->state.sp : voland->state.x[insn.rn];

  /* True when Unicorn's registers are Voland's, but with the status register set to 1
   * (the failed store-exclusive a closed monitor gives). */
  bool others_unchanged = true;
  for (uint32_t i = 0; i < GPR_COUNT; i++) {
    const bool is_status = i == insn.rm && insn.rm != A64_REGISTER_FIELD_31;
    if (voland->state.x[i] != unicorn->state.x[i] && !is_status) others_unchanged = false;
  }

  /* The -1 marker: Voland fails the store, Unicorn faults trying to do it. */
  if (exclusive_store && address == ~(uint64_t)0 && voland->exit == EXIT_NORMAL &&
      unicorn->exit == EXIT_FAULT) {
    const bool status_set = insn.rm == A64_REGISTER_FIELD_31 || voland->state.x[insn.rm] == 1u;
    return status_set && others_unchanged && voland->pc == FUZZ_PC + INSTRUCTION_BYTES &&
           unicorn->pc == FUZZ_PC;
  }

  /* Alignment: Voland took the fault on a really misaligned address, Unicorn retired it. */
  if (voland->exit != EXIT_FAULT || unicorn->exit != EXIT_NORMAL) return false;
  if (unicorn->pc != FUZZ_PC + INSTRUCTION_BYTES) return false;
  if ((address & (info->mem_bytes * info->mem_count - 1u)) == 0) return false; /* aligned: a real difference */
  if (!exclusive) return true;                                                  /* LDAR, STLR */
  if (!exclusive_store) return false;                                           /* a load-exclusive must fault on both */
  /* A misaligned store-exclusive must match a failed one exactly: status 1, PC on the
   * next instruction, nothing else changed (Voland's faulting state is the pre-state). */
  return unicorn->state.x[insn.rm == A64_REGISTER_FIELD_31 ? 0 : insn.rm] ==
             (insn.rm == A64_REGISTER_FIELD_31 ? voland->state.x[0] : 1u) &&
         others_unchanged && unicorn->state.sp == voland->state.sp &&
         unicorn->state.nzcv == voland->state.nzcv &&
         memcmp(unicorn->state.data, voland->state.data, HARNESS_DATA_BYTES) == 0;
}

/* Returns true when the two results agree; otherwise describes the first
 * difference in `detail`. Unicorn's result is the reference ("want"). */
static bool is_dc_zva(uint32_t word) {
  A64_Insn insn;
  return a64_decode(word, &insn) && a64_op_info(insn.op)->family == A64_FAMILY_SYSTEM_OP &&
         insn.imm == A64_SYS_OPERAND_PACK(3u, 7u, 4u, 1u);
}

/* True for the V registers a faulting SIMD&FP load leaves UNKNOWN. */
static bool vec_is_unknown_after_fault(uint32_t word, const Fuzz_Result *voland, uint32_t index) {
  A64_Insn insn;
  if (voland->exit != EXIT_FAULT || !a64_decode(word, &insn)) return false;
  const A64_Op_Info *info = a64_op_info(insn.op);
  const bool vec_load = info->mem_kind == A64_MEM_LOAD && (info->vec_writes & A64_VEC_RD) != 0 &&
                        (info->family == A64_FAMILY_LDST_VEC_SINGLE || info->family == A64_FAMILY_LDST_VEC_PAIR ||
                         info->family == A64_FAMILY_LDST_VEC_LITERAL);
  if ((info->vec_writes & A64_VEC_LIST) != 0 && info->mem_kind == A64_MEM_LOAD) {
    /* A structure load (SIMD-3): every register of the list. */
    return ((index + CPU_VECTOR_REGISTER_COUNT - insn.rd) % CPU_VECTOR_REGISTER_COUNT) < info->mem_count;
  }
  if (!vec_load) return false;
  return index == insn.rd || ((info->vec_writes & A64_VEC_RA) != 0 && index == insn.ra);
}

static bool writes_fpsr(uint32_t word) {
  A64_Insn insn;
  return a64_decode(word, &insn) && a64_op_info(insn.op)->family == A64_FAMILY_SYSREG_WRITE &&
         insn.imm == CPU_SYSREG_FPSR;
}

static bool results_match(uint32_t word, uint32_t pre_fpsr, const Fuzz_Result *voland,
                          const Fuzz_Result *unicorn, char *detail) {
  if (is_known_exclusive_difference(word, voland, unicorn)) return true;
  if (voland->exit != unicorn->exit) {
    detail_printf(detail, "exit: voland %s, unicorn %s", exit_name(voland->exit),
                  exit_name(unicorn->exit));
    return false;
  }
  if (voland->exit == EXIT_OTHER) {
    detail_printf(detail, "both sides reported an unexpected exit");
    return false;
  }
  /* Known Unicorn artifact: when DC ZVA faults, Unicorn reports the abort but
   * leaves the PC on the next instruction (QEMU's helper raises it without
   * restoring the PC). The architecture, and Voland, report the DC ZVA itself,
   * so Voland's PC is checked against that instead. */
  const bool zva_fault_pc = voland->exit == EXIT_FAULT && is_dc_zva(word) &&
                            unicorn->pc == FUZZ_PC + INSTRUCTION_BYTES;
  const uint64_t want_pc = zva_fault_pc ? FUZZ_PC : unicorn->pc;
  if (voland->pc != want_pc) {
    detail_printf(detail, "pc: got 0x%" PRIx64 ", want 0x%" PRIx64, voland->pc, want_pc);
    return false;
  }
  for (uint32_t i = 0; i < GPR_COUNT; i++) {
    if (voland->state.x[i] != unicorn->state.x[i]) {
      detail_printf(detail, "x%u: got 0x%" PRIx64 ", want 0x%" PRIx64, i, voland->state.x[i],
                    unicorn->state.x[i]);
      return false;
    }
  }
  if (voland->state.sp != unicorn->state.sp) {
    detail_printf(detail, "sp: got 0x%" PRIx64 ", want 0x%" PRIx64, voland->state.sp,
                  unicorn->state.sp);
    return false;
  }
  if (voland->state.nzcv != unicorn->state.nzcv) {
    detail_printf(detail, "nzcv: got 0x%x, want 0x%x", voland->state.nzcv, unicorn->state.nzcv);
    return false;
  }
  if (voland->state.tpidr_el0 != unicorn->state.tpidr_el0 ||
      voland->state.tpidrro_el0 != unicorn->state.tpidrro_el0) {
    detail_printf(detail, "thread pointer registers differ");
    return false;
  }
  for (uint32_t i = 0; i < VEC_COUNT; i++) {
    if (vec_is_unknown_after_fault(word, voland, i)) continue;
    if (memcmp(voland->state.v[i], unicorn->state.v[i], VEC_BYTES) != 0) {
      uint64_t got[2], want[2];
      memcpy(got, voland->state.v[i], VEC_BYTES);
      memcpy(want, unicorn->state.v[i], VEC_BYTES);
      detail_printf(detail, "v%u: got 0x%016" PRIx64 "_%016" PRIx64 ", want 0x%016" PRIx64 "_%016" PRIx64, i,
                    got[1], got[0], want[1], want[0]);
      return false;
    }
  }
  /* FPSR's cumulative exception bits are a documented divergence: QEMU sets
   * them, Voland never does (DESIGN.md section 9), so they are compared only
   * after MSR FPSR, and are otherwise required to keep their old value. FPCR
   * and FPSR bits the A57 does not implement read as zero on Voland; QEMU
   * keeps some of them (fp.h, A64_FPCR_WRITE_MASK). */
  const uint32_t ignored = writes_fpsr(word) ? 0u : A64_FPSR_CUMULATIVE_MASK;
  const uint32_t want_fpcr = unicorn->state.fpcr & A64_FPCR_WRITE_MASK;
  const uint32_t want_fpsr = unicorn->state.fpsr & A64_FPSR_WRITE_MASK & ~ignored;
  const uint32_t got_fpsr = voland->state.fpsr & ~ignored;
  if (voland->state.fpcr != want_fpcr || got_fpsr != want_fpsr) {
    detail_printf(detail, "fpcr/fpsr: got 0x%x/0x%x, want 0x%x/0x%x", voland->state.fpcr,
                  voland->state.fpsr, unicorn->state.fpcr, unicorn->state.fpsr);
    return false;
  }
  if ((voland->state.fpsr & ignored) != (pre_fpsr & ignored)) {
    detail_printf(detail, "fpsr cumulative bits changed: 0x%x -> 0x%x", pre_fpsr, voland->state.fpsr);
    return false;
  }
  if (voland->exit == EXIT_FAULT) return true; /* memory is unspecified after an abort */
  for (uint32_t i = 0; i < CODE_BYTES; i++) {
    if (voland->state.code[i] != unicorn->state.code[i]) {
      detail_printf(detail, "code window byte 0x%x: got 0x%02x, want 0x%02x", i,
                    voland->state.code[i], unicorn->state.code[i]);
      return false;
    }
  }
  for (uint32_t i = 0; i < HARNESS_DATA_BYTES; i++) {
    if (voland->state.data[i] != unicorn->state.data[i]) {
      detail_printf(detail, "data window byte 0x%x: got 0x%02x, want 0x%02x", i,
                    voland->state.data[i], unicorn->state.data[i]);
      return false;
    }
  }
  return true;
}

typedef struct Sides {
  uint32_t word;               /* the instruction under test */
  Voland_Side voland;
  Unicorn_Side unicorn;
  Fuzz_Result voland_result;   /* scratch, reused: results are 33 KiB each */
  Fuzz_Result unicorn_result;
} Sides;

static bool run_and_compare(Sides *sides, const Fuzz_State *pre, char *detail) {
  voland_run(&sides->voland, pre, &sides->voland_result);
  unicorn_run(&sides->unicorn, pre, &sides->unicorn_result);
  return results_match(sides->word, pre->fpsr, &sides->voland_result, &sides->unicorn_result, detail);
}

/* ------------------------------------------------------------------ */
/* Shrinking and reporting.                                             */
/* ------------------------------------------------------------------ */

/* Resets as much of `state` as possible to the vector-test baseline while
 * the two sides still disagree. */
static void shrink_state(Sides *sides, uint32_t word, Fuzz_State *state) {
  Fuzz_State *base = (Fuzz_State *)malloc(sizeof(*base));
  CHECK(base != NULL);
  baseline_state(base, word);
  char detail[DETAIL_BYTES];

  for (uint32_t i = 0; i < GPR_COUNT; i++) {
    const uint64_t kept = state->x[i];
    state->x[i] = base->x[i];
    if (run_and_compare(sides, state, detail)) state->x[i] = kept;
  }
  const uint64_t kept_sp = state->sp;
  state->sp = base->sp;
  if (run_and_compare(sides, state, detail)) state->sp = kept_sp;
  const uint32_t kept_nzcv = state->nzcv;
  state->nzcv = 0;
  if (run_and_compare(sides, state, detail)) state->nzcv = kept_nzcv;
  const uint64_t kept_tpidr = state->tpidr_el0;
  state->tpidr_el0 = 0;
  if (run_and_compare(sides, state, detail)) state->tpidr_el0 = kept_tpidr;
  const uint64_t kept_tpidrro = state->tpidrro_el0;
  state->tpidrro_el0 = 0;
  if (run_and_compare(sides, state, detail)) state->tpidrro_el0 = kept_tpidrro;
  for (uint32_t i = 0; i < VEC_COUNT; i++) {
    uint8_t kept[VEC_BYTES];
    memcpy(kept, state->v[i], VEC_BYTES);
    baseline_vec(state, i);
    if (run_and_compare(sides, state, detail)) memcpy(state->v[i], kept, VEC_BYTES);
  }
  const uint32_t kept_fpcr = state->fpcr;
  state->fpcr = 0;
  if (run_and_compare(sides, state, detail)) state->fpcr = kept_fpcr;
  const uint32_t kept_fpsr = state->fpsr;
  state->fpsr = 0;
  if (run_and_compare(sides, state, detail)) state->fpsr = kept_fpsr;

  /* Memory: zero big chunks first, then ever smaller ones. */
  static const uint32_t chunk_sizes[SHRINK_CHUNKS_COUNT] = {4096u, 512u, 64u, 8u};
  uint8_t *regions[2] = {state->code, state->data};
  const uint32_t region_bytes[2] = {CODE_BYTES, HARNESS_DATA_BYTES};
  for (uint32_t region = 0; region < 2; region++) {
    for (uint32_t c = 0; c < SHRINK_CHUNKS_COUNT; c++) {
      const uint32_t size = chunk_sizes[c];
      for (uint32_t offset = 0; offset < region_bytes[region]; offset += size) {
        uint8_t kept[4096];
        uint8_t zeros_or_base[4096];
        const uint8_t *baseline = region == 0 ? base->code : base->data;
        memcpy(kept, regions[region] + offset, size);
        memcpy(zeros_or_base, baseline + offset, size);
        if (memcmp(kept, zeros_or_base, size) == 0) continue;
        memcpy(regions[region] + offset, zeros_or_base, size);
        if (run_and_compare(sides, state, detail)) memcpy(regions[region] + offset, kept, size);
      }
    }
  }
  free(base);
}

/* The V registers that differ between `then` and `now`, as Vec_Value entries. */
static void emit_vecs(const Fuzz_State *now, const Fuzz_State *then, const char *prefix) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < VEC_COUNT; i++) {
    if (memcmp(now->v[i], then->v[i], VEC_BYTES) == 0) continue;
    uint64_t halves[2];
    memcpy(halves, now->v[i], VEC_BYTES);
    printf("%s%s{%u, 0x%" PRIx64 "ull, 0x%" PRIx64 "ull}", count ? "" : prefix, count ? ", " : "", i,
           halves[0], halves[1]);
    count++;
  }
  if (count) printf("}, .vec_count = %u%s", count, count > VECTOR_MAX_VECS ? " /* exceeds VECTOR_MAX_VECS */" : "");
  if (now->fpcr != then->fpcr) printf(", .has_fpcr = true, .fpcr = 0x%xu", now->fpcr);
  if (now->fpsr != then->fpsr) printf(", .has_fpsr = true, .fpsr = 0x%xu", now->fpsr);
}

static void emit_post_mem(const Fuzz_State *pre, const Fuzz_State *post, uint32_t *count,
                          bool *overflow) {
  for (uint32_t offset = 0; offset < HARNESS_DATA_BYTES; offset += VECTOR_CHUNK_BYTES) {
    if (memcmp(pre->data + offset, post->data + offset, VECTOR_CHUNK_BYTES) == 0) continue;
    if (*count >= VECTOR_MAX_MEM) {
      *overflow = true;
      continue;
    }
    uint64_t value;
    memcpy(&value, post->data + offset, sizeof(value));
    printf("%s{0x%" PRIx64 "ull, 0x%" PRIx64 "ull, 8}", *count ? ", " : "",
           (uint64_t)HARNESS_DATA_BASE + offset, value);
    (*count)++;
  }
}

/* Prints the failure in a64_vectors.inc format: pre-state as the difference
 * from the vector-test baseline, post-state as what Unicorn produced. */
static void report_vector(const char *form_name, uint64_t seed, uint32_t iteration, uint32_t word,
                          const Fuzz_State *pre, const Fuzz_Result *want, const char *detail) {
  Fuzz_State *base = (Fuzz_State *)malloc(sizeof(*base));
  CHECK(base != NULL);
  baseline_state(base, word);
  const Fuzz_State *post = &want->state;

  printf("\n/* DIVERGENCE %s 0x%08X (seed %" PRIu64 ", iteration %u): %s */\n", form_name, word, seed,
         iteration, detail);
  if (want->exit != EXIT_NORMAL) {
    printf("/* Unicorn exit: %s. a64_vector_test.c expresses only retired instructions; "
           "reproduce this with interpreter_test.c. */\n", exit_name(want->exit));
  }
  if (pre->tpidr_el0 || pre->tpidrro_el0) {
    printf("/* Needs TPIDR_EL0 = 0x%" PRIx64 ", TPIDRRO_EL0 = 0x%" PRIx64 ", which vectors cannot set. */\n",
           pre->tpidr_el0, pre->tpidrro_el0);
  }
  if (memcmp(pre->code, post->code, CODE_BYTES) != 0) {
    printf("/* The instruction also writes the code window, which vectors do not check. */\n");
  }

  printf("  {\"%s fuzz\", 0x%08Xu, .pre = {", form_name, word);
  uint32_t reg_count = 0;
  printf(".regs = {");
  for (uint32_t i = 0; i < GPR_COUNT; i++) {
    if (pre->x[i] == base->x[i]) continue;
    printf("%s{%u, 0x%" PRIx64 "ull}", reg_count ? ", " : "", i, pre->x[i]);
    reg_count++;
  }
  printf("}, .reg_count = %u", reg_count);
  if (reg_count > VECTOR_MAX_REGS) printf(" /* exceeds VECTOR_MAX_REGS */");
  if (pre->sp != base->sp) printf(", .has_sp = true, .sp = 0x%" PRIx64 "ull", pre->sp);
  if (pre->nzcv != base->nzcv) printf(", .has_nzcv = true, .nzcv = %u", pre->nzcv);
  emit_vecs(pre, base, ", .vecs = {");
  uint32_t mem_count = 0;
  bool mem_overflow = false;
  printf(", .mem = {");
  for (uint32_t region = 0; region < 2; region++) {
    const uint8_t *now = region == 0 ? pre->code : pre->data;
    const uint8_t *then = region == 0 ? base->code : base->data;
    const uint64_t origin = region == 0 ? HARNESS_CODE_BASE : HARNESS_DATA_BASE;
    const uint32_t bytes = region == 0 ? CODE_BYTES : HARNESS_DATA_BYTES;
    for (uint32_t offset = 0; offset < bytes; offset += VECTOR_CHUNK_BYTES) {
      if (memcmp(now + offset, then + offset, VECTOR_CHUNK_BYTES) == 0) continue;
      uint64_t value;
      memcpy(&value, now + offset, sizeof(value));
      printf("%s{0x%" PRIx64 "ull, 0x%" PRIx64 "ull, 8}", mem_count ? ", " : "", origin + offset, value);
      if (++mem_count > VECTOR_MAX_MEM) mem_overflow = true;
    }
  }
  printf("}, .mem_count = %u%s}", mem_count, mem_overflow ? " /* exceeds VECTOR_MAX_MEM */" : "");

  printf(", .post = {.regs = {");
  uint32_t post_regs = 0;
  for (uint32_t i = 0; i < GPR_COUNT; i++) {
    if (post->x[i] == pre->x[i]) continue;
    printf("%s{%u, 0x%" PRIx64 "ull}", post_regs ? ", " : "", i, post->x[i]);
    post_regs++;
  }
  printf("}, .reg_count = %u", post_regs);
  if (post->sp != pre->sp) printf(", .has_sp = true, .sp = 0x%" PRIx64 "ull", post->sp);
  if (post->nzcv != pre->nzcv) printf(", .has_nzcv = true, .nzcv = %u", post->nzcv);
  emit_vecs(post, pre, ", .vecs = {");
  uint32_t post_mem = 0;
  bool post_overflow = false;
  printf(", .mem = {");
  emit_post_mem(pre, post, &post_mem, &post_overflow);
  printf("}, .mem_count = %u%s}", post_mem, post_overflow ? " /* exceeds VECTOR_MAX_MEM */" : "");

  if (want->pc == FUZZ_PC + INSTRUCTION_BYTES) {
    printf(", .pc_delta = 4},\n");
  } else {
    printf(", .pc_is_absolute = true, .pc_target = 0x%" PRIx64 "ull},\n", want->pc);
  }
  free(base);
}

/* ------------------------------------------------------------------ */
/* Driver.                                                              */
/* ------------------------------------------------------------------ */

typedef struct Options {
  uint64_t seed;
  uint32_t iterations;
  uint32_t max_failures;
  const char *only;  /* restrict to one form by name, e.g. LDP_X_POST */
} Options;

static void usage(void) {
  printf("usage: a64_unicorn_fuzz [--seed N] [--iterations N] [--max-failures N] [--only FORM]\n"
         "  Executes random instructions through the Voland interpreter and Unicorn and\n"
         "  compares the results. Defaults: --seed %u --iterations %u --max-failures %u.\n"
         "  Exit status 0: no divergence; 1: divergence or coverage hole; 2: setup error.\n",
         DEFAULT_SEED, DEFAULT_ITERATIONS, DEFAULT_MAX_FAILURES);
}

static bool parse_number(const char *text, uint64_t *out) {
  char *end = NULL;
  *out = strtoull(text, &end, 0);
  return end != text && *end == '\0';
}

static bool parse_options(int argc, char **argv, Options *options) {
  options->seed = DEFAULT_SEED;
  options->iterations = DEFAULT_ITERATIONS;
  options->max_failures = DEFAULT_MAX_FAILURES;
  options->only = NULL;
  for (int i = 1; i < argc; i++) {
    const char *flag = argv[i];
    uint64_t number;
    if (strcmp(flag, "--help") == 0 || strcmp(flag, "-h") == 0) {
      usage();
      exit(0);
    }
    if (i + 1 >= argc) return false;
    const char *value = argv[++i];
    if (strcmp(flag, "--only") == 0) {
      options->only = value;
    } else if (!parse_number(value, &number)) {
      return false;
    } else if (strcmp(flag, "--seed") == 0) {
      options->seed = number;
    } else if (strcmp(flag, "--iterations") == 0) {
      options->iterations = (uint32_t)number;
    } else if (strcmp(flag, "--max-failures") == 0) {
      options->max_failures = (uint32_t)number;
    } else {
      return false;
    }
  }
  return true;
}

typedef struct Form_Stats {
  uint32_t compared;
  uint32_t starved;     /* no word of this form could be generated */
} Form_Stats;

int main(int argc, char **argv) {
  Options options;
  if (!parse_options(argc, argv, &options)) {
    usage();
    return 2;
  }

  Rng rng;
  rng_seed(&rng, options.seed);
  /* The read-only page's contents are part of the run, so seed them too. */
  for (uint32_t i = 0; i < RODATA_BYTES; i += 8) {
    const uint64_t v = rng_next(&rng);
    memcpy(rodata_image + i, &v, 8);
  }

  Sides *sides = (Sides *)calloc(1, sizeof(*sides));
  Fuzz_State *pre = (Fuzz_State *)calloc(1, sizeof(*pre));
  CHECK(sides != NULL && pre != NULL);
  voland_init(&sides->voland);
  unicorn_init(&sides->unicorn);

  static Form_Stats stats[FORM_COUNT];
  uint32_t skipped_forms = 0;
  uint32_t exits[EXIT_OTHER + 1] = {0};
  uint32_t failures = 0;
  uint32_t iteration_count = 0;

  /* Round-robin over the forms so every one is exercised equally. */
  for (uint32_t iteration = 0; iteration < options.iterations && failures < options.max_failures;
       iteration++) {
    const Fuzz_Form *form = &FUZZ_FORMS[iteration % FORM_COUNT];
    if (!form_is_modelled(form->op)) continue;
    if (options.only && strcmp(options.only, a64_op_name(form->op)) != 0) continue;
    iteration_count++;

    uint32_t word;
    if (!gen_word(&rng, form, &word)) {
      stats[iteration % FORM_COUNT].starved++;
      continue;
    }
    gen_state(&rng, pre, word);
    sides->word = word;

    char detail[DETAIL_BYTES];
    if (run_and_compare(sides, pre, detail)) {
      stats[iteration % FORM_COUNT].compared++;
      exits[sides->voland_result.exit]++;
      continue;
    }

    failures++;
    shrink_state(sides, word, pre);
    char shrunk_detail[DETAIL_BYTES];
    CHECK(!run_and_compare(sides, pre, shrunk_detail));
    report_vector(a64_op_name(form->op), options.seed, iteration, word, pre, &sides->unicorn_result,
                  shrunk_detail);
  }

  uint32_t covered = 0;
  uint32_t holes = 0;
  for (size_t i = 0; i < FORM_COUNT; i++) {
    if (!form_is_modelled(FUZZ_FORMS[i].op)) {
      skipped_forms++;
    } else if (stats[i].compared > 0) {
      covered++;
    } else if (!options.only) {
      holes++;
    }
  }
  /* Coverage is only judged for a run that went the distance: a run cut short by
   * --max-failures or restricted by --only has not tried most forms. */
  const bool long_enough = options.iterations >= COVERAGE_CHECK_FACTOR * FORM_COUNT &&
                           failures < options.max_failures && !options.only;

  printf("[" CHECK_NAME "] seed %" PRIu64 ": %u instructions over %zu forms; exits: %u normal, %u svc, "
         "%u brk, %u fault; %u divergence(s)\n",
         options.seed, iteration_count, FORM_COUNT, exits[EXIT_NORMAL], exits[EXIT_SVC],
         exits[EXIT_BRK], exits[EXIT_FAULT], failures);
  printf("[" CHECK_NAME "] forms compared: %u; skipped (family not modelled): %u; never compared: %u\n",
         covered, skipped_forms, holes);
  for (size_t i = 0; i < FORM_COUNT; i++) {
    if (!form_is_modelled(FUZZ_FORMS[i].op)) {
      printf("[" CHECK_NAME "]   skipped %s\n", a64_op_name(FUZZ_FORMS[i].op));
    } else if (stats[i].compared == 0 && long_enough) {
      printf("[" CHECK_NAME "]   never compared %s (%u starved)\n", a64_op_name(FUZZ_FORMS[i].op),
             stats[i].starved);
    }
  }

  uc_close(sides->unicorn.uc);
  harness_destroy(&sides->voland.h);
  free(pre);
  free(sides);
  if (failures) return 1;
  if (holes && long_enough) {
    fprintf(stderr, "[" CHECK_NAME "] FAIL: %u form(s) were never compared\n", holes);
    return 1;
  }
  return 0;
}
