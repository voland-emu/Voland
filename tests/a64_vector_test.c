/**
 * Data-driven instruction vectors for the A64 interpreter (CLAUDE.md:
 * "CPU instruction tests are data-driven vectors (encoding, pre-state,
 * post-state), not ad-hoc asserts").
 *
 * Every vector in a64_vectors.inc executes one instruction through
 * CPU_Backend.step() and then checks:
 *   - the registers it lists, and that every other register is unchanged;
 *   - SP and NZCV (unchanged unless listed);
 *   - all 32 SIMD&FP registers, FPCR and FPSR: the ones listed, and that
 *     every other one is unchanged;
 *   - the memory it lists, and that the rest of the data window is unchanged;
 *   - PC, relative to the instruction or absolute;
 *   - that exactly one cycle retired and the exit reason is
 *     CYCLES_ELAPSED.
 * Encodings in the table come from LLVM's AArch64 assembler, so a mistake
 * in Voland's decoder cannot also be in the expected values.
 */
#define CHECK_NAME "a64_vector_test"
#include "check.h"

#include "a64_harness.h"

/* The instruction under test sits here, so backward branch offsets stay in the code window. */
#define VECTOR_PC (HARNESS_CODE_BASE + 0x100)

#define VECTOR_MAX_REGS 6u
#define VECTOR_MAX_MEM 8u /* 64 bytes: an LD4/ST4 of four Q registers */
#define VECTOR_MAX_VECS 6u /* a four-register table with its index register and Vd (TBX) */

typedef struct Reg_Value {
  uint8_t index;
  uint64_t value;
} Reg_Value;

typedef struct Mem_Value {
  uint64_t address;
  uint64_t value;
  uint8_t size;
} Mem_Value;

typedef struct Vec_Value {
  uint8_t index;
  uint64_t lo; /* bits 63:0 */
  uint64_t hi; /* bits 127:64 */
} Vec_Value;

typedef struct Vector_State {
  Reg_Value regs[VECTOR_MAX_REGS];
  uint8_t reg_count;
  Mem_Value mem[VECTOR_MAX_MEM];
  uint8_t mem_count;
  bool has_sp;
  uint64_t sp;
  bool has_nzcv;
  uint32_t nzcv;
  Vec_Value vecs[VECTOR_MAX_VECS];
  uint8_t vec_count;
  bool has_fpcr;
  uint32_t fpcr;
  bool has_fpsr;
  uint32_t fpsr;
} Vector_State;

typedef struct Vector {
  const char *text;
  uint32_t word;
  Vector_State pre;
  Vector_State post;
  int64_t pc_delta;
  bool pc_is_absolute;
  uint64_t pc_target;
} Vector;

static const Vector VECTORS[] = {
#include "a64_vectors.inc"
};

static void store_value(Harness *h, const Mem_Value *mem) {
  uint8_t bytes[sizeof(uint64_t)];
  memcpy(bytes, &mem->value, sizeof(bytes)); /* little-endian hosts only (vmm.h) */
  CHECK_OK(vmm_write_block(h->vmm, mem->address, bytes, mem->size));
}

static void fail_vector(const Vector *vector, const char *what, uint64_t got, uint64_t want) {
  fprintf(stderr, "[" CHECK_NAME "] FAIL `%s` (0x%08X): %s: got 0x%llx, want 0x%llx\n", vector->text,
          vector->word, what, (unsigned long long)got, (unsigned long long)want);
  exit(1);
}

static void run_vector(Harness *h, const Vector *vector) {
  harness_reset(h);
  harness_write_code(h, VECTOR_PC, &vector->word, 1);
  h->regs->pc = VECTOR_PC;

  uint64_t expected_x[CPU_REG_X30 + 1u];
  for (uint8_t i = 0; i <= CPU_REG_X30; i++) expected_x[i] = h->regs->x[i];
  for (uint8_t i = 0; i < vector->pre.reg_count; i++) {
    h->regs->x[vector->pre.regs[i].index] = vector->pre.regs[i].value;
    expected_x[vector->pre.regs[i].index] = vector->pre.regs[i].value;
  }
  if (vector->pre.has_sp) h->regs->sp = vector->pre.sp;
  const uint64_t expected_sp = vector->post.has_sp ? vector->post.sp : h->regs->sp;
  if (vector->pre.has_nzcv) h->regs->pstate = vector->pre.nzcv << CPU_PSTATE_NZCV_SHIFT;
  const uint32_t expected_nzcv =
      vector->post.has_nzcv ? vector->post.nzcv : (h->regs->pstate >> CPU_PSTATE_NZCV_SHIFT);
  for (uint8_t i = 0; i < vector->pre.mem_count; i++) store_value(h, &vector->pre.mem[i]);

  uint64_t expected_lo[CPU_VECTOR_REGISTER_COUNT], expected_hi[CPU_VECTOR_REGISTER_COUNT];
  for (uint8_t i = 0; i < CPU_VECTOR_REGISTER_COUNT; i++) harness_get_vec(h, i, &expected_lo[i], &expected_hi[i]);
  for (uint8_t i = 0; i < vector->pre.vec_count; i++) {
    const Vec_Value *vec = &vector->pre.vecs[i];
    harness_set_vec(h, vec->index, vec->lo, vec->hi);
    expected_lo[vec->index] = vec->lo;
    expected_hi[vec->index] = vec->hi;
  }
  if (vector->pre.has_fpcr) h->cpu->set_sys_reg(h->state, CPU_SYSREG_FPCR, vector->pre.fpcr);
  if (vector->pre.has_fpsr) h->cpu->set_sys_reg(h->state, CPU_SYSREG_FPSR, vector->pre.fpsr);
  const uint64_t expected_fpcr =
      vector->post.has_fpcr ? vector->post.fpcr : h->cpu->get_sys_reg(h->state, CPU_SYSREG_FPCR);
  const uint64_t expected_fpsr =
      vector->post.has_fpsr ? vector->post.fpsr : h->cpu->get_sys_reg(h->state, CPU_SYSREG_FPSR);

  /* Expected data window: the pre-state with the listed post writes applied. */
  uint8_t expected_data[HARNESS_DATA_BYTES];
  CHECK_OK(vmm_read_block(h->vmm, HARNESS_DATA_BASE, expected_data, HARNESS_DATA_BYTES));
  for (uint8_t i = 0; i < vector->post.mem_count; i++) {
    const Mem_Value *mem = &vector->post.mem[i];
    CHECK(mem->address >= HARNESS_DATA_BASE &&
          mem->address + mem->size <= HARNESS_DATA_BASE + HARNESS_DATA_BYTES);
    memcpy(expected_data + (mem->address - HARNESS_DATA_BASE), &mem->value, mem->size);
  }

  const CPU_ExitReason reason = h->cpu->step(h->state);
  if (reason != CPU_EXIT_CYCLES_ELAPSED) fail_vector(vector, "exit reason", (uint64_t)reason, 0);
  if (h->cpu->get_cycles_consumed(h->state) != 1) {
    fail_vector(vector, "cycles consumed", h->cpu->get_cycles_consumed(h->state), 1);
  }

  const uint64_t expected_pc = vector->pc_is_absolute ? vector->pc_target
                                                      : VECTOR_PC + (uint64_t)vector->pc_delta;
  if (h->regs->pc != expected_pc) fail_vector(vector, "pc", h->regs->pc, expected_pc);
  for (uint8_t i = 0; i < vector->post.reg_count; i++) {
    expected_x[vector->post.regs[i].index] = vector->post.regs[i].value;
  }
  for (uint8_t i = 0; i <= CPU_REG_X30; i++) {
    if (h->regs->x[i] != expected_x[i]) {
      char what[16];
      snprintf(what, sizeof(what), "x%u", i);
      fail_vector(vector, what, h->regs->x[i], expected_x[i]);
    }
  }
  if (h->regs->sp != expected_sp) fail_vector(vector, "sp", h->regs->sp, expected_sp);
  if ((h->regs->pstate >> CPU_PSTATE_NZCV_SHIFT) != expected_nzcv) {
    fail_vector(vector, "nzcv", h->regs->pstate >> CPU_PSTATE_NZCV_SHIFT, expected_nzcv);
  }

  for (uint8_t i = 0; i < vector->post.vec_count; i++) {
    expected_lo[vector->post.vecs[i].index] = vector->post.vecs[i].lo;
    expected_hi[vector->post.vecs[i].index] = vector->post.vecs[i].hi;
  }
  for (uint8_t i = 0; i < CPU_VECTOR_REGISTER_COUNT; i++) {
    uint64_t lo, hi;
    harness_get_vec(h, i, &lo, &hi);
    char what[24];
    snprintf(what, sizeof(what), "v%u bits 63:0", i);
    if (lo != expected_lo[i]) fail_vector(vector, what, lo, expected_lo[i]);
    snprintf(what, sizeof(what), "v%u bits 127:64", i);
    if (hi != expected_hi[i]) fail_vector(vector, what, hi, expected_hi[i]);
  }
  const uint64_t fpcr = h->cpu->get_sys_reg(h->state, CPU_SYSREG_FPCR);
  const uint64_t fpsr = h->cpu->get_sys_reg(h->state, CPU_SYSREG_FPSR);
  if (fpcr != expected_fpcr) fail_vector(vector, "fpcr", fpcr, expected_fpcr);
  if (fpsr != expected_fpsr) fail_vector(vector, "fpsr", fpsr, expected_fpsr);

  uint8_t actual_data[HARNESS_DATA_BYTES];
  CHECK_OK(vmm_read_block(h->vmm, HARNESS_DATA_BASE, actual_data, HARNESS_DATA_BYTES));
  for (uint32_t offset = 0; offset < HARNESS_DATA_BYTES; offset++) {
    if (actual_data[offset] != expected_data[offset]) {
      fail_vector(vector, "data byte", HARNESS_DATA_BASE + offset, expected_data[offset]);
    }
  }
}

int main(void) {
  Harness h;
  harness_init(&h);
  const size_t count = sizeof(VECTORS) / sizeof(VECTORS[0]);
  CHECK(count > 200);
  for (size_t i = 0; i < count; i++) run_vector(&h, &VECTORS[i]);
  harness_destroy(&h);
  printf("[" CHECK_NAME "] %zu vectors passed\n", count);
  return 0;
}
