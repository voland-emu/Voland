/**
 * Interpreter backend behaviour that the per-instruction vectors cannot
 * express (DESIGN.md sections 7, 8, 10): bounded execution and check
 * events, exit reasons, handlers, precise faults, system registers and
 * virtual time. Encodings are LLVM's assembly of the text in the comments.
 */
#define CHECK_NAME "interpreter_test"
#include "check.h"

#include "a64_harness.h"
#include "common/virtual_time.h"

#define INSN_SUBS_X0_X0_1 0xF1000400u  /* subs x0, x0, #1 */
#define INSN_BNE_BACK_4 0x54FFFFE1u    /* b.ne #-4 */
#define INSN_B_FWD_8 0x14000002u       /* b #8 */
#define INSN_B_BACK_4 0x17FFFFFFu      /* b #-4 */
#define INSN_B_SELF 0x14000000u        /* b #0 */
#define INSN_BR_X1 0xD61F0020u         /* br x1 */
#define INSN_BLR_X1 0xD63F0020u        /* blr x1 */
#define INSN_RET 0xD65F03C0u           /* ret */
#define INSN_SVC_0X12 0xD4000241u      /* svc #0x12 */
#define INSN_SVC_1 0xD4000021u         /* svc #1 */
#define INSN_BRK_7 0xD42000E0u         /* brk #7 */
#define INSN_YIELD 0xD503203Fu         /* yield */
#define INSN_WFE 0xD503205Fu           /* wfe */
#define INSN_NOP 0xD503201Fu           /* nop */
#define INSN_LDR_X0_X1 0xF9400020u     /* ldr x0, [x1] */
#define INSN_STR_X0_X1 0xF9000020u     /* str x0, [x1] */
#define INSN_LDR_X0_X1_PRE8 0xF8408C20u /* ldr x0, [x1, #8]! */
#define INSN_LDP_X0_X1_X2 0xA9400440u  /* ldp x0, x1, [x2] */
#define INSN_MRS_TPIDRRO 0xD53BD060u   /* mrs x0, tpidrro_el0 */
#define INSN_MRS_CNTVCT 0xD53BE040u    /* mrs x0, cntvct_el0 */
#define INSN_MSR_TPIDR 0xD51BD040u     /* msr tpidr_el0, x0 */
#define INSN_MRS_TPIDR 0xD53BD040u     /* mrs x0, tpidr_el0 */
#define INSN_MSR_TPIDRRO 0xD51BD060u   /* msr tpidrro_el0, x0: read-only at EL0 */
#define INSN_MSR_CNTFRQ 0xD51BE000u    /* msr cntfrq_el0, x0: read-only at EL0 */
#define INSN_UDF 0x00000000u           /* permanently undefined */

#define BUDGET_UNLIMITED ((uint64_t)1 << 40)
#define LOOP_ITERATIONS 10u
#define SVC_IMMEDIATE 0x12u
#define BRK_IMMEDIATE 7u
#define NOPS_PER_COUNTER_TICK_GROUP 425u /* 425 cycles are exactly 8 counter ticks (virtual_time.h) */
#define EXPECTED_COUNTER_TICKS 8u

static Harness h;

static void load(const uint32_t *words, size_t count) {
  harness_reset(&h);
  harness_write_code(&h, HARNESS_CODE_BASE, words, count);
}

/* ---- handler recording ---- */

typedef struct Recorded {
  int svc_calls;
  uint32_t svc_swi;
  uint64_t svc_pc;
  uint64_t svc_x0;
  int undefined_calls;
  uint32_t undefined_word;
  int breakpoint_calls;
  uint64_t breakpoint_address;
  void *userdata_seen;
} Recorded;

static void on_svc(CPU_State *state, uint32_t swi, void *userdata) {
  Recorded *rec = (Recorded *)userdata;
  rec->svc_calls++;
  rec->svc_swi = swi;
  rec->svc_pc = h.cpu->get_pc(state);
  rec->svc_x0 = h.cpu->get_reg(state, 0);
  rec->userdata_seen = userdata;
}
static void on_undefined(CPU_State *state, uint32_t word, void *userdata) {
  (void)state;
  Recorded *rec = (Recorded *)userdata;
  rec->undefined_calls++;
  rec->undefined_word = word;
}
static void on_breakpoint(CPU_State *state, uint64_t address, void *userdata) {
  (void)state;
  Recorded *rec = (Recorded *)userdata;
  rec->breakpoint_calls++;
  rec->breakpoint_address = address;
}

/* ---- bounded execution (section 7) ---- */

static void test_backward_branch_is_check_event(void) {
  /* loop: subs x0, x0, #1 ; b.ne loop ; svc #1 */
  const uint32_t code[] = {INSN_SUBS_X0_X0_1, INSN_BNE_BACK_4, INSN_SVC_1};
  load(code, 3);
  h.regs->x[0] = LOOP_ITERATIONS;
  /* Budget 5: the loop body retires 2 cycles per iteration, and preemption is only
   * possible at the backward branch, so the first stop is after 3 iterations (6 cycles). */
  CHECK(h.cpu->run(h.state, 5) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 6);
  CHECK(h.regs->x[0] == LOOP_ITERATIONS - 3);
  CHECK(h.regs->pc == HARNESS_CODE_BASE); /* stopped on the loop head, resumable */

  /* Resuming with a large budget finishes the loop and reaches the SVC. */
  CHECK(h.cpu->run(h.state, BUDGET_UNLIMITED) == CPU_EXIT_SVC);
  CHECK(h.regs->x[0] == 0);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 2 * (LOOP_ITERATIONS - 3) + 1);
  CHECK(h.regs->pc == HARNESS_CODE_BASE + 12);
}

static void test_budget_is_checked_only_at_check_events(void) {
  /* A forward branch and straight-line code never preempt, even with budget 0. */
  const uint32_t forward[] = {INSN_B_FWD_8, INSN_BRK_7, INSN_NOP, INSN_SVC_1};
  load(forward, 4);
  CHECK(h.cpu->run(h.state, 0) == CPU_EXIT_SVC);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 3); /* b, nop, svc: the brk was skipped */

  /* A backward branch does, and budget 0 stops at the first one. */
  const uint32_t backward[] = {INSN_NOP, INSN_B_BACK_4};
  load(backward, 2);
  CHECK(h.cpu->run(h.state, 0) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 2);
  CHECK(h.regs->pc == HARNESS_CODE_BASE); /* b #-4 from +4 lands on the nop */
}

static void test_branch_to_self_is_check_event(void) {
  const uint32_t code[] = {INSN_B_SELF};
  load(code, 1);
  CHECK(h.cpu->run(h.state, 0) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 1);
  CHECK(h.regs->pc == HARNESS_CODE_BASE);
  /* A spinning guest still advances virtual time, so a waiting thread can be woken. */
  CHECK(h.cpu->run(h.state, 100) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->get_cycles_consumed(h.state) >= 100);
}

static void test_indirect_branches_are_check_events(void) {
  const uint64_t target = HARNESS_CODE_BASE + 0x40;
  const uint32_t br[] = {INSN_BR_X1};
  load(br, 1);
  h.regs->x[1] = target;
  CHECK(h.cpu->run(h.state, 0) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->pc == target && h.cpu->get_cycles_consumed(h.state) == 1);

  const uint32_t blr[] = {INSN_BLR_X1};
  load(blr, 1);
  h.regs->x[1] = target;
  CHECK(h.cpu->run(h.state, 0) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->pc == target && h.regs->x[30] == HARNESS_CODE_BASE + 4);

  const uint32_t ret[] = {INSN_RET};
  load(ret, 1);
  h.regs->x[30] = target;
  CHECK(h.cpu->run(h.state, 0) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->pc == target);
}

static void test_step_retires_one_instruction(void) {
  const uint32_t code[] = {INSN_NOP, INSN_SUBS_X0_X0_1, INSN_BNE_BACK_4};
  load(code, 3);
  h.regs->x[0] = 5;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 1 && h.regs->pc == HARNESS_CODE_BASE + 4);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 1 && h.regs->x[0] == 4);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED); /* the taken backward branch */
  CHECK(h.regs->pc == HARNESS_CODE_BASE + 4);
}

/* ---- exits and handlers ---- */

static void test_wait_hints_end_the_quantum(void) {
  const uint32_t code[] = {INSN_NOP, INSN_YIELD, INSN_NOP, INSN_WFE, INSN_NOP};
  load(code, 5);
  CHECK(h.cpu->run(h.state, BUDGET_UNLIMITED) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 2 && h.regs->pc == HARNESS_CODE_BASE + 8);
  CHECK(h.cpu->run(h.state, BUDGET_UNLIMITED) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 2 && h.regs->pc == HARNESS_CODE_BASE + 16);
}

static void test_svc(void) {
  Recorded rec = {0};
  CPU_State *state = h.cpu->create(h.vmm, &rec);
  CHECK(state != NULL);
  CPU_Register_File *regs = h.cpu->get_register_file(state);
  h.cpu->set_svc_handler(state, on_svc);

  const uint32_t code[] = {INSN_NOP, INSN_SVC_0X12, INSN_NOP};
  harness_reset(&h);
  harness_write_code(&h, HARNESS_CODE_BASE, code, 3);
  regs->pc = HARNESS_CODE_BASE;
  regs->x[0] = 0x1234;

  CHECK(h.cpu->run(state, BUDGET_UNLIMITED) == CPU_EXIT_SVC);
  CHECK(rec.svc_calls == 1 && rec.svc_swi == SVC_IMMEDIATE);
  CHECK(rec.svc_pc == HARNESS_CODE_BASE + 8); /* the handler sees PC past the SVC */
  CHECK(rec.svc_x0 == 0x1234);
  CHECK(rec.userdata_seen == &rec);
  CHECK(regs->pc == HARNESS_CODE_BASE + 8);
  CHECK(h.cpu->get_cycles_consumed(state) == 2); /* the SVC retires */

  /* Execution resumes after the SVC. */
  CHECK(h.cpu->step(state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(rec.svc_calls == 1);
  h.cpu->destroy(state);

  /* Without a handler the exit is still reported. */
  load(code, 3);
  CHECK(h.cpu->run(h.state, BUDGET_UNLIMITED) == CPU_EXIT_SVC);
}

static void test_breakpoint_and_undefined(void) {
  Recorded rec = {0};
  CPU_State *state = h.cpu->create(h.vmm, &rec);
  CPU_Register_File *regs = h.cpu->get_register_file(state);
  h.cpu->set_breakpoint_handler(state, on_breakpoint);
  h.cpu->set_undefined_handler(state, on_undefined);

  const uint32_t brk[] = {INSN_NOP, INSN_BRK_7};
  harness_reset(&h);
  harness_write_code(&h, HARNESS_CODE_BASE, brk, 2);
  regs->pc = HARNESS_CODE_BASE;
  CHECK(h.cpu->run(state, BUDGET_UNLIMITED) == CPU_EXIT_BREAKPOINT);
  CHECK(rec.breakpoint_calls == 1 && rec.breakpoint_address == HARNESS_CODE_BASE + 4);
  CHECK(regs->pc == HARNESS_CODE_BASE + 4); /* BRK does not advance: a debugger resumes past it */
  CHECK(h.cpu->get_fault_address(state) == HARNESS_CODE_BASE + 4);
  CHECK(h.cpu->get_cycles_consumed(state) == 1);

  const uint32_t undefined[] = {INSN_UDF};
  harness_write_code(&h, HARNESS_CODE_BASE, undefined, 1);
  regs->pc = HARNESS_CODE_BASE;
  CHECK(h.cpu->run(state, BUDGET_UNLIMITED) == CPU_EXIT_FAULT);
  CHECK(rec.undefined_calls == 1 && rec.undefined_word == INSN_UDF);
  CHECK(regs->pc == HARNESS_CODE_BASE);
  CHECK(h.cpu->get_fault_address(state) == HARNESS_CODE_BASE);
  CHECK(h.cpu->get_cycles_consumed(state) == 0); /* an undefined instruction does not retire */

  /* A real instruction that the decoder does not cover yet (fadd d0, d1, d2) takes the same path. */
  const uint32_t fadd[] = {0x1E622820u};
  harness_write_code(&h, HARNESS_CODE_BASE, fadd, 1);
  regs->pc = HARNESS_CODE_BASE;
  CHECK(h.cpu->step(state) == CPU_EXIT_FAULT && rec.undefined_word == 0x1E622820u);

  /* Writing a read-only system register is undefined at EL0, not silently ignored. */
  const uint32_t msr_ro[] = {INSN_MSR_TPIDRRO};
  harness_write_code(&h, HARNESS_CODE_BASE, msr_ro, 1);
  regs->pc = HARNESS_CODE_BASE;
  CHECK(h.cpu->step(state) == CPU_EXIT_FAULT && rec.undefined_word == INSN_MSR_TPIDRRO);
  const uint32_t msr_freq[] = {INSN_MSR_CNTFRQ};
  harness_write_code(&h, HARNESS_CODE_BASE, msr_freq, 1);
  regs->pc = HARNESS_CODE_BASE;
  CHECK(h.cpu->step(state) == CPU_EXIT_FAULT);
  CHECK(rec.undefined_calls == 4);
  h.cpu->destroy(state);

  /* No handler installed: the exit reason still tells the scheduler. */
  load(undefined, 1);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
}

/* ---- precise faults (section 5) ---- */

static void test_fetch_faults(void) {
  /* Last word of the code window, then the page past it. */
  const uint64_t last = HARNESS_CODE_BASE + HARNESS_CODE_PAGES * HARNESS_PAGE - 4;
  const uint32_t nop = INSN_NOP;
  harness_reset(&h);
  harness_write_code(&h, last, &nop, 1);
  h.regs->pc = last;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.regs->pc == last + 4 && h.cpu->get_fault_address(h.state) == last + 4);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 0);

  /* Data pages are not executable. */
  h.regs->pc = HARNESS_DATA_BASE;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == HARNESS_DATA_BASE);

  /* A misaligned PC faults at the PC itself. */
  h.regs->pc = HARNESS_CODE_BASE + 2;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == HARNESS_CODE_BASE + 2);
  CHECK(h.regs->pc == HARNESS_CODE_BASE + 2);
}

static void test_load_store_faults_are_precise(void) {
  const uint64_t end = HARNESS_DATA_BASE + HARNESS_DATA_BYTES;

  /* Unmapped load: no register changes, PC stays on the instruction. */
  const uint32_t ldr[] = {INSN_LDR_X0_X1};
  load(ldr, 1);
  h.regs->x[1] = end;
  const uint64_t x0_before = h.regs->x[0];
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == end);
  CHECK(h.regs->pc == HARNESS_CODE_BASE && h.regs->x[0] == x0_before);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 0);

  /* Store to a read-only page. */
  const uint32_t str[] = {INSN_STR_X0_X1};
  load(str, 1);
  h.regs->x[1] = HARNESS_RODATA_BASE;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == HARNESS_RODATA_BASE);
  CHECK(harness_read_u64(&h, HARNESS_RODATA_BASE) == 0);

  /* An access straddling into an unmapped page faults at the first unmapped byte,
   * and the bytes on the mapped side are not written. */
  load(str, 1);
  h.regs->x[0] = ~(uint64_t)0;
  h.regs->x[1] = end - 4;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == end);
  uint32_t tail = 1;
  CHECK_OK(vmm_read32(h.vmm, end - 4, &tail));
  CHECK(tail == 0);

  /* A pre-indexed load that faults must not write back the base register. */
  const uint32_t pre[] = {INSN_LDR_X0_X1_PRE8};
  load(pre, 1);
  h.regs->x[1] = end - 8; /* base + 8 == end */
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.regs->x[1] == end - 8);

  /* LDP whose second half faults leaves both destinations untouched. */
  const uint32_t ldp[] = {INSN_LDP_X0_X1_X2};
  load(ldp, 1);
  h.regs->x[2] = end - 8;
  harness_write_u64(&h, end - 8, 0x1122334455667788ull);
  const uint64_t x1_before = h.regs->x[1];
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == end);
  CHECK(h.regs->x[0] == x0_before && h.regs->x[1] == x1_before);
}

/* ---- system registers and virtual time ---- */

static void test_thread_pointer_registers(void) {
  const uint32_t code[] = {INSN_MRS_TPIDRRO, INSN_MSR_TPIDR, INSN_MRS_TPIDR};
  load(code, 3);
  h.cpu->set_sys_reg(h.state, CPU_SYSREG_TPIDRRO_EL0, 0xABCDEF000ull);
  CHECK(h.cpu->get_sys_reg(h.state, CPU_SYSREG_TPIDRRO_EL0) == 0xABCDEF000ull);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->x[0] == 0xABCDEF000ull); /* guest TLS reads see what the kernel set */

  h.regs->x[0] = 0x5555;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED); /* msr tpidr_el0, x0 */
  CHECK(h.cpu->get_sys_reg(h.state, CPU_SYSREG_TPIDR_EL0) == 0x5555);
  h.regs->x[0] = 0;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->x[0] == 0x5555);

  /* The host can set TPIDR_EL0 too (thread creation), but a fresh state starts at zero. */
  CPU_State *fresh = h.cpu->create(h.vmm, NULL);
  CHECK(h.cpu->get_sys_reg(fresh, CPU_SYSREG_TPIDR_EL0) == 0);
  CHECK(h.cpu->get_sys_reg(fresh, CPU_SYSREG_TPIDRRO_EL0) == 0);
  h.cpu->destroy(fresh);
}

static void test_nzcv_accessors(void) {
  h.cpu->set_pstate(h.state, 0xFFFFFFFFu);
  CHECK(h.cpu->get_pstate(h.state) == CPU_PSTATE_NZCV_MASK); /* only NZCV is architectural here */
  CHECK(h.cpu->get_sys_reg(h.state, CPU_SYSREG_NZCV) == CPU_PSTATE_NZCV_MASK);
  h.cpu->set_pstate(h.state, 0);
  CHECK(h.cpu->get_pstate(h.state) == 0);
}

static void test_virtual_time(void) {
  /* 425 retired instructions are exactly 8 counter ticks at 19.2 MHz from a 1.02 GHz core. */
  uint32_t code[NOPS_PER_COUNTER_TICK_GROUP + 1];
  for (uint32_t i = 0; i < NOPS_PER_COUNTER_TICK_GROUP; i++) code[i] = INSN_NOP;
  code[NOPS_PER_COUNTER_TICK_GROUP] = INSN_MRS_CNTVCT;
  CPU_State *state = h.cpu->create(h.vmm, NULL);
  CPU_Register_File *regs = h.cpu->get_register_file(state);
  harness_reset(&h);
  harness_write_code(&h, HARNESS_CODE_BASE, code, NOPS_PER_COUNTER_TICK_GROUP + 1);
  regs->pc = HARNESS_CODE_BASE;
  for (uint32_t i = 0; i < NOPS_PER_COUNTER_TICK_GROUP + 1; i++) {
    CHECK(h.cpu->step(state) == CPU_EXIT_CYCLES_ELAPSED);
  }
  CHECK(regs->x[0] == EXPECTED_COUNTER_TICKS);
  CHECK(h.cpu->get_sys_reg(state, CPU_SYSREG_CNTVCT_EL0) ==
        vt_cycles_to_counter(NOPS_PER_COUNTER_TICK_GROUP + 1));
  CHECK(h.cpu->get_sys_reg(state, CPU_SYSREG_CNTPCT_EL0) ==
        h.cpu->get_sys_reg(state, CPU_SYSREG_CNTVCT_EL0));
  CHECK(h.cpu->get_sys_reg(state, CPU_SYSREG_CNTFRQ_EL0) == VT_COUNTER_HZ);
  h.cpu->destroy(state);
}

static void test_backend_identity(void) {
  CHECK(strcmp(h.cpu->name, "interpreter") == 0);
  CHECK(!h.cpu->supports_jit);
  CHECK(h.cpu->set_svc_handler && h.cpu->set_undefined_handler && h.cpu->set_breakpoint_handler);
  CHECK(h.cpu->invalidate_cache && h.cpu->clear_cache);
  h.cpu->invalidate_cache(h.state, HARNESS_CODE_BASE, HARNESS_PAGE); /* safe no-ops */
  h.cpu->clear_cache(h.state);
}

int main(void) {
  harness_init(&h);
  test_backward_branch_is_check_event();
  test_budget_is_checked_only_at_check_events();
  test_branch_to_self_is_check_event();
  test_indirect_branches_are_check_events();
  test_step_retires_one_instruction();
  test_wait_hints_end_the_quantum();
  test_svc();
  test_breakpoint_and_undefined();
  test_fetch_faults();
  test_load_store_faults_are_precise();
  test_thread_pointer_registers();
  test_nzcv_accessors();
  test_virtual_time();
  test_backend_identity();
  harness_destroy(&h);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
