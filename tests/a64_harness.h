/**
 * Shared fixture for the A64 interpreter tests: a live layout and vmm, a
 * code window the harness can both write and execute, a data window, a
 * read-only window, and one interpreter CPU_State. Include after
 * CHECK_NAME and check.h.
 */
#ifndef VOLAND_TESTS_A64_HARNESS_H
#define VOLAND_TESTS_A64_HARNESS_H

#include <string.h>

#include "common/layout.h"
#include "common/vmm.h"
#include "cpu/backends/interpreter/interpreter.h"
#include "cpu/cpu.h"

#define HARNESS_PAGE VMM_PAGE_SIZE

/* Code: read/write/execute, so tests can assemble into it and run it. */
#define HARNESS_CODE_BASE ((uint64_t)0x08000000)
#define HARNESS_CODE_PAGES 4u
/* Data: read/write, never executable. The page just past it is unmapped. */
#define HARNESS_DATA_BASE ((uint64_t)0x10000000)
#define HARNESS_DATA_PAGES 4u
#define HARNESS_DATA_BYTES (HARNESS_DATA_PAGES * HARNESS_PAGE)
/* Read-only data. */
#define HARNESS_RODATA_BASE ((uint64_t)0x18000000)
#define HARNESS_RODATA_PAGES 1u

#define HARNESS_PA_CODE ((uint64_t)0x0)
#define HARNESS_PA_DATA ((uint64_t)0x10000)
#define HARNESS_PA_RODATA ((uint64_t)0x20000)
#define HARNESS_PA_END ((uint64_t)0x30000)

/* The stack pointer a fresh harness starts with: inside the data window. */
#define HARNESS_INITIAL_SP (HARNESS_DATA_BASE + 0x2000)

/* Registers are filled with a recognisable background so an instruction
 * that reads or writes a register it should not is caught. */
#define HARNESS_BACKGROUND_SEED 0xDEADBEEF00000000ull

/* SIMD&FP background: both halves non-zero and distinct per register, so a
 * missing zeroing of the upper bytes, or a write to the wrong V register,
 * is caught. FPCR and FPSR start at zero (round to nearest, no flags). */
#define HARNESS_VEC_BG_LO(index) (0xA5A5A5A500000000ull | ((uint64_t)(index) * 0x01010101ull))
#define HARNESS_VEC_BG_HI(index) (0x5A5A5A5A00000000ull | (uint64_t)(index))

typedef struct Harness {
  const CPU_Backend *cpu;
  VMM_Context *vmm;
  CPU_State *state;
  CPU_Register_File *regs;
} Harness;

static inline void harness_init(Harness *h) {
  CHECK_OK(layout_create());
  h->vmm = vmm_create();
  CHECK(h->vmm != NULL);
  CHECK_OK(layout_guest_ram_commit(HARNESS_PA_CODE, HARNESS_PA_END));
  CHECK_OK(vmm_map(h->vmm, HARNESS_CODE_BASE, HARNESS_PA_CODE, HARNESS_CODE_PAGES * HARNESS_PAGE,
                   VMM_PERM_ALL));
  CHECK_OK(vmm_map(h->vmm, HARNESS_DATA_BASE, HARNESS_PA_DATA, HARNESS_DATA_BYTES, VMM_PERM_RW));
  CHECK_OK(vmm_map(h->vmm, HARNESS_RODATA_BASE, HARNESS_PA_RODATA,
                   HARNESS_RODATA_PAGES * HARNESS_PAGE, VMM_PERM_R));
  h->cpu = &CPU_BACKEND_INTERPRETER;
  h->state = h->cpu->create(h->vmm, NULL);
  CHECK(h->state != NULL);
  h->regs = h->cpu->get_register_file(h->state);
}

static inline void harness_set_vec(Harness *h, uint8_t index, uint64_t lo, uint64_t hi) {
  uint8_t bytes[CPU_VECTOR_REGISTER_BYTES];
  memcpy(bytes, &lo, sizeof(lo)); /* little-endian hosts only (vmm.h) */
  memcpy(bytes + sizeof(lo), &hi, sizeof(hi));
  h->cpu->set_vector_register(h->state, index, bytes);
}

static inline void harness_get_vec(Harness *h, uint8_t index, uint64_t *lo, uint64_t *hi) {
  uint8_t bytes[CPU_VECTOR_REGISTER_BYTES];
  h->cpu->get_vector_register(h->state, index, bytes);
  memcpy(lo, bytes, sizeof(*lo));
  memcpy(hi, bytes + sizeof(*lo), sizeof(*hi));
}

static inline void harness_destroy(Harness *h) {
  h->cpu->destroy(h->state);
  vmm_destroy(h->vmm);
  layout_destroy();
}

/* Clears the data window and sets every register to its background value. */
static inline void harness_reset(Harness *h) {
  static const uint8_t zeros[HARNESS_PAGE] = {0};
  for (uint32_t page = 0; page < HARNESS_DATA_PAGES; page++) {
    CHECK_OK(vmm_write_block(h->vmm, HARNESS_DATA_BASE + page * HARNESS_PAGE, zeros, HARNESS_PAGE));
  }
  for (uint8_t index = 0; index <= CPU_REG_X30; index++) {
    h->regs->x[index] = HARNESS_BACKGROUND_SEED | index;
  }
  h->regs->sp = HARNESS_INITIAL_SP;
  h->regs->pc = HARNESS_CODE_BASE;
  h->regs->pstate = 0;
  for (uint8_t index = 0; index < CPU_VECTOR_REGISTER_COUNT; index++) {
    harness_set_vec(h, index, HARNESS_VEC_BG_LO(index), HARNESS_VEC_BG_HI(index));
  }
  h->cpu->set_sys_reg(h->state, CPU_SYSREG_FPCR, 0);
  h->cpu->set_sys_reg(h->state, CPU_SYSREG_FPSR, 0);
}

static inline void harness_write_code(Harness *h, uint64_t address, const uint32_t *words,
                                      size_t count) {
  CHECK_OK(vmm_write_block(h->vmm, address, words, count * sizeof(uint32_t)));
}

static inline void harness_write_u64(Harness *h, uint64_t address, uint64_t value) {
  CHECK_OK(vmm_write64(h->vmm, address, value));
}

static inline uint64_t harness_read_u64(Harness *h, uint64_t address) {
  uint64_t value = 0;
  CHECK_OK(vmm_read64(h->vmm, address, &value));
  return value;
}

#endif /* VOLAND_TESTS_A64_HARNESS_H */
