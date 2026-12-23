/**
 * Interpreter backend behaviour that the per-instruction vectors cannot
 * express (DESIGN.md sections 7, 8, 10): bounded execution and check
 * events, exit reasons, handlers, precise faults, the exclusive monitor, system
 * registers, virtual time, and SIMD&FP register state and transfers (FP-1). Encodings are LLVM's assembly of the text in the comments.
 */
#define CHECK_NAME "interpreter_test"
#include "check.h"

#include "a64_harness.h"
#include "common/virtual_time.h"
#include "cpu/a64/fp.h"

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
#define INSN_LDXR_X0_X1 0xC85F7C20u           /* ldxr x0, [x1] */
#define INSN_LDAXR_W0_X1 0x885FFC20u          /* ldaxr w0, [x1] */
#define INSN_STXR_W2_X0_X1 0xC8027C20u        /* stxr w2, x0, [x1] */
#define INSN_STXR_W2_X3_X1 0xC8027C23u        /* stxr w2, x3, [x1] */
#define INSN_STXR_W4_X5_X1 0xC8047C25u        /* stxr w4, x5, [x1] */
#define INSN_STXR_W4_X3_X6 0xC8047CC3u        /* stxr w4, x3, [x6] */
#define INSN_STLXR_W2_W0_X1 0x8802FC20u       /* stlxr w2, w0, [x1] */
#define INSN_ADD_W0_W0_1 0x11000400u          /* add w0, w0, #1 */
#define INSN_ADD_X0_X0_1 0x91000400u          /* add x0, x0, #1 */
#define INSN_CLREX 0xD5033F5Fu                /* clrex */
#define INSN_LDXP_X5_X6_X1 0xC87F1825u        /* ldxp x5, x6, [x1] */
#define INSN_LDXP_W5_W6_X1 0x887F1825u        /* ldxp w5, w6, [x1] */
#define INSN_STXP_W4_X7_X8_X1 0xC8242027u     /* stxp w4, x7, x8, [x1] */
#define INSN_LDAR_W0_X1 0x88DFFC20u           /* ldar w0, [x1] */
#define INSN_STLRH_W0_X1 0x489FFC20u          /* stlrh w0, [x1] */
#define INSN_SUBS_X6_X6_1 0xF10004C6u         /* subs x6, x6, #1 */
#define INSN_CBNZ_W2_BACK_12 0x35FFFFA2u      /* cbnz w2, #-12 */
#define INSN_LDR_Q0_X1 0x3DC00020u            /* ldr q0, [x1] */
#define INSN_STR_Q0_X1 0x3D800020u            /* str q0, [x1] */
#define INSN_LDR_Q0_X1_PRE16 0x3CC10C20u      /* ldr q0, [x1, #16]! */
#define INSN_LDP_Q0_Q1_X1_PRE16 0xADC08420u   /* ldp q0, q1, [x1, #16]! */
#define INSN_STP_Q0_Q1_X1 0xAD000420u         /* stp q0, q1, [x1] */
#define INSN_STP_Q0_Q1_X1_PRE_M32 0xADBF0420u /* stp q0, q1, [x1, #-32]! */
#define INSN_LDP_Q0_Q1_X1_POST32 0xACC10420u  /* ldp q0, q1, [x1], #32 */
#define INSN_STP_Q0_Q1_X2_POST32 0xAC810440u  /* stp q0, q1, [x2], #32 */
#define INSN_SUBS_X3_X3_1 0xF1000463u         /* subs x3, x3, #1 */
#define INSN_BNE_BACK_12 0x54FFFFA1u          /* b.ne #-12 */
#define INSN_FMOV_D0_X0 0x9E670000u           /* fmov d0, x0 */
#define INSN_FMOV_V0D1_X1 0x9EAF0020u         /* fmov v0.d[1], x1 */
#define INSN_STR_Q0_X2 0x3D800040u            /* str q0, [x2] */
#define INSN_LDR_Q1_X2 0x3DC00041u            /* ldr q1, [x2] */
#define INSN_FMOV_X3_D1 0x9E660023u           /* fmov x3, d1 */
#define INSN_FMOV_X4_V1D1 0x9EAE0024u         /* fmov x4, v1.d[1] */
#define INSN_FMOV_D0_XZR 0x9E6703E0u          /* fmov d0, xzr */
#define INSN_FMOV_D1_X1 0x9E670021u           /* fmov d1, x1 */
#define INSN_FMOV_D2_X2 0x9E670042u           /* fmov d2, x2 */
#define INSN_FADD_D0_D0_D1 0x1E612800u        /* fadd d0, d0, d1 */
#define INSN_ADD_X3_X3_1 0x91000463u          /* add x3, x3, #1 */
#define INSN_FCMP_D0_D2 0x1E622000u           /* fcmp d0, d2 */
#define INSN_BMI_BACK_12 0x54FFFFA4u          /* b.mi #-12 */
#define INSN_SCVTF_D0_X1 0x9E620020u          /* scvtf d0, x1 */
#define INSN_SCVTF_D1_X2 0x9E620041u          /* scvtf d1, x2 */
#define INSN_FDIV_D2_D0_D1 0x1E611802u        /* fdiv d2, d0, d1 */
#define INSN_FRINTN_D3_D2 0x1E644043u         /* frintn d3, d2 */
#define INSN_FCVT_S4_D2 0x1E624044u           /* fcvt s4, d2 */
#define INSN_FCVT_H5_S4 0x1E23C085u           /* fcvt h5, s4 */
#define INSN_FCVT_D6_H5 0x1EE2C0A6u           /* fcvt d6, h5 */
#define INSN_FCVTZS_X3_D6_4 0x9E58F0C3u       /* fcvtzs x3, d6, #4 */
#define INSN_FCVTZS_W4_D3 0x1E780064u         /* fcvtzs w4, d3 */
#define INSN_UCVTF_S7_W3_4 0x1E03F067u        /* ucvtf s7, w3, #4 */
#define INSN_FMOV_W5_S7 0x1E2600E5u           /* fmov w5, s7 */
#define INSN_DUP_V1_W1 0x4E010C21u            /* dup v1.16b, w1 */
#define INSN_LDR_Q0_X0_POST16 0x3CC10400u     /* ldr q0, [x0], #16 */
#define INSN_CMEQ_V0_V0_V1 0x6E218C00u        /* cmeq v0.16b, v0.16b, v1.16b */
#define INSN_UMAXV_B2_V0 0x6E30A802u          /* umaxv b2, v0.16b */
#define INSN_FMOV_W3_S2 0x1E260043u           /* fmov w3, s2 */
#define INSN_ADD_X2_X2_1 0x91000442u          /* add x2, x2, #1 */
#define INSN_CBZ_W3_BACK_20 0x34FFFF63u       /* cbz w3, #-20 (back to the ldr) */
#define INSN_FMOV_D4_X4 0x9E670084u           /* fmov d4, x4 */
#define INSN_CNT_V4_8B 0x0E205884u            /* cnt v4.8b, v4.8b */
#define INSN_ADDV_B4_V4_8B 0x0E31B884u        /* addv b4, v4.8b */
#define INSN_UMOV_W5_V4_B0 0x0E013C85u        /* umov w5, v4.b[0] */
#define INSN_LD4_16B_V0_X1_POST64 0x4CDF0020u /* ld4 {v0.16b-v3.16b}, [x1], #64 */
#define INSN_LD4_4S_V30_X1 0x4C40083Eu        /* ld4 {v30.4s, v31.4s, v0.4s, v1.4s}, [x1] */
#define INSN_ST4_16B_V0_X1 0x4C000020u        /* st4 {v0.16b-v3.16b}, [x1] */
#define INSN_ST1_16B_V0_X1_POST_X2 0x4C827020u /* st1 {v0.16b}, [x1], x2 */
#define INSN_LD3_S1_V0_X1_POST12 0x0DDFB020u  /* ld3 {v0.s, v1.s, v2.s}[1], [x1], #12 */
#define INSN_LD4R_4H_V0_X1 0x0D60E420u        /* ld4r {v0.4h-v3.4h}, [x1] */
#define INSN_ST1X4_16B_V0_X2 0x4C002040u      /* st1 {v0.16b-v3.16b}, [x2] */
#define INSN_LD1X4_16B_V0_X1_POST64 0x4CDF2020u /* ld1 {v0.16b-v3.16b}, [x1], #64 */
#define INSN_ST1X4_16B_V0_X2_POST64 0x4C9F2040u /* st1 {v0.16b-v3.16b}, [x2], #64 */
#define INSN_SHA512H 0xCE628020u              /* sha512h q0, q1, v2.2d: Armv8.2, not on the A57 */
#define INSN_LD1X2_8H_V0_X1 0x4C40A420u       /* ld1 {v0.8h, v1.8h}, [x1] */
#define INSN_LD1X2_8H_V2_X2 0x4C40A442u       /* ld1 {v2.8h, v3.8h}, [x2] */
#define INSN_SQADD_V0_V0_V2_8H 0x4E620C00u    /* sqadd v0.8h, v0.8h, v2.8h */
#define INSN_SQADD_V1_V1_V3_8H 0x4E630C21u    /* sqadd v1.8h, v1.8h, v3.8h */
#define INSN_ST1X2_8H_V0_X3 0x4C00A460u       /* st1 {v0.8h, v1.8h}, [x3] */
#define INSN_SQXTN_V4_V5_4H 0x0E6148A4u       /* sqxtn v4.4h, v5.4s */
#define INSN_SQXTN2_V4_V6_8H 0x4E6148C4u      /* sqxtn2 v4.8h, v6.4s */
#define INSN_SQADD_V7_V7_V7_8H 0x4E670CE7u    /* sqadd v7.8h, v7.8h, v7.8h */
#define INSN_TBL2_V3_V0_V2 0x4E022003u        /* tbl v3.16b, {v0.16b, v1.16b}, v2.16b */
#define INSN_TBX2_V4_V0_V2 0x4E023004u        /* tbx v4.16b, {v0.16b, v1.16b}, v2.16b */
#define INSN_SMULL_V4_V0_V2_4H 0x0E62C004u    /* smull v4.4s, v0.4h, v2.4h */
#define INSN_SMLAL2_V4_V0_V2_8H 0x4E628004u   /* smlal2 v4.4s, v0.8h, v2.8h */
#define INSN_SMLAL_V4_V1_V3_4H 0x0E638024u    /* smlal v4.4s, v1.4h, v3.4h */
#define INSN_SMLAL2_V4_V1_V3_8H 0x4E638024u   /* smlal2 v4.4s, v1.8h, v3.8h */
#define INSN_ADDV_S4_V4_4S 0x4EB1B884u        /* addv s4, v4.4s */
#define INSN_FMOV_W5_S4 0x1E260085u           /* fmov w5, s4 */
#define INSN_FRECPE_V1_V0_4S 0x4EA1D801u      /* frecpe v1.4s, v0.4s */
#define INSN_FRECPS_V2_V0_V1_4S 0x4E21FC02u   /* frecps v2.4s, v0.4s, v1.4s */
#define INSN_FMUL_V1_V1_V2_4S 0x6E22DC21u     /* fmul v1.4s, v1.4s, v2.4s */
#define INSN_FRSQRTE_V3_V4_2D 0x6EE1D883u     /* frsqrte v3.2d, v4.2d */
#define INSN_FMUL_V5_V3_V3_2D 0x6E63DC65u     /* fmul v5.2d, v3.2d, v3.2d */
#define INSN_FRSQRTS_V5_V4_V5_2D 0x4EE5FC85u  /* frsqrts v5.2d, v4.2d, v5.2d */
#define INSN_FMUL_V3_V3_V5_2D 0x6E65DC63u     /* fmul v3.2d, v3.2d, v5.2d */
#define INSN_FMUL_V6_V7_V8_4S 0x6E28DCE6u     /* fmul v6.4s, v7.4s, v8.4s */
#define INSN_FADDP_V6_V6_V6_4S 0x6E26D4C6u    /* faddp v6.4s, v6.4s, v6.4s */
#define INSN_FADDP_S6_V6_2S 0x7E30D8C6u       /* faddp s6, v6.2s */
/* ldp q0, q0, [x1]: CONSTRAINED UNPREDICTABLE (Rt == Rt2), so LLVM refuses
 * it; hand-packed from the pair encoding (opc 10, V 1, mode 010, L 1). */
#define INSN_LDP_Q0_Q0_X1 0xAD400020u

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

  /* A real instruction the Cortex-A57 does not implement (sha512h, Armv8.2) takes the same
   * path. */
  const uint32_t sha512h[] = {INSN_SHA512H};
  harness_write_code(&h, HARNESS_CODE_BASE, sha512h, 1);
  regs->pc = HARNESS_CODE_BASE;
  CHECK(h.cpu->step(state) == CPU_EXIT_FAULT && rec.undefined_word == INSN_SHA512H);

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

/* ---- exclusives (WASM_JIT.md J7.3/J7.4, DESIGN.md section 7) ---- */

#define EXCL_ADDRESS (HARNESS_DATA_BASE + 0x200) /* 16-byte aligned */
#define EXCL_STXR_OFFSET 0x20u                   /* where the grace-cap test parks a store-exclusive */

/* The status register of a store-exclusive and the stored memory, after a run to the SVC. */
static void run_to_svc(void) { CHECK(h.cpu->run(h.state, BUDGET_UNLIMITED) == CPU_EXIT_SVC); }

static void test_exclusive_increment_loop(void) {
  /* loop: ldaxr w0, [x1] ; add w0, w0, #1 ; stlxr w2, w0, [x1] ; cbnz w2, loop ; svc #1 */
  const uint32_t code[] = {INSN_LDAXR_W0_X1, INSN_ADD_W0_W0_1, INSN_STLXR_W2_W0_X1,
                           INSN_CBNZ_W2_BACK_12, INSN_SVC_1};
  load(code, 5);
  h.regs->x[1] = EXCL_ADDRESS;
  harness_write_u64(&h, EXCL_ADDRESS, 41);
  run_to_svc();
  CHECK(h.regs->x[2] == 0);                          /* the store-exclusive succeeded... */
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 42);   /* ...so the loop ran once */
  CHECK(h.cpu->get_cycles_consumed(h.state) == 5);
}

static void test_store_exclusive_needs_the_monitor(void) {
  /* No load-exclusive first: the store fails, reports 1, and leaves memory alone. */
  const uint32_t lone[] = {INSN_STXR_W2_X3_X1, INSN_SVC_1};
  load(lone, 2);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[3] = 0x1234;
  harness_write_u64(&h, EXCL_ADDRESS, 7);
  run_to_svc();
  CHECK(h.regs->x[2] == 1);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 7);

  /* A store-exclusive consumes the monitor: the second one, to the same address, fails. */
  const uint32_t twice[] = {INSN_LDXR_X0_X1, INSN_STXR_W2_X3_X1, INSN_STXR_W4_X5_X1, INSN_SVC_1};
  load(twice, 4);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[3] = 0xAAAA;
  h.regs->x[5] = 0xBBBB;
  run_to_svc();
  CHECK(h.regs->x[2] == 0 && h.regs->x[4] == 1);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 0xAAAA);
}

static void test_store_exclusive_to_another_address_fails(void) {
  /* ldxr x0, [x1] ; stxr w4, x3, [x6] ; stxr w2, x3, [x1] ; svc #1
   * The monitor is open on x1, so the store to x6 fails. Failing still closes the
   * monitor, so the store to x1 that follows fails as well. */
  const uint32_t code[] = {INSN_LDXR_X0_X1, INSN_STXR_W4_X3_X6, INSN_STXR_W2_X3_X1, INSN_SVC_1};
  load(code, 4);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[6] = EXCL_ADDRESS + 8;
  h.regs->x[3] = 0xCCCC;
  harness_write_u64(&h, EXCL_ADDRESS, 1);
  harness_write_u64(&h, EXCL_ADDRESS + 8, 2);
  run_to_svc();
  CHECK(h.regs->x[4] == 1 && h.regs->x[2] == 1);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 1);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS + 8) == 2);
}

static void test_clrex_closes_the_monitor(void) {
  const uint32_t code[] = {INSN_LDXR_X0_X1, INSN_CLREX, INSN_STXR_W2_X3_X1, INSN_SVC_1};
  load(code, 4);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[3] = 0x5555;
  run_to_svc();
  CHECK(h.regs->x[2] == 1);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 0);
}

static void test_monitor_lifetime(void) {
  /* Entering run() closes the monitor (a context switch does): a load-exclusive in one
   * run is no use to a store-exclusive in the next. */
  const uint32_t split[] = {INSN_LDXR_X0_X1, INSN_SVC_1, INSN_STXR_W2_X3_X1, INSN_SVC_1};
  load(split, 4);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[3] = 0x6666;
  CHECK(h.cpu->run(h.state, BUDGET_UNLIMITED) == CPU_EXIT_SVC);
  CHECK(h.cpu->run(h.state, BUDGET_UNLIMITED) == CPU_EXIT_SVC);
  CHECK(h.regs->x[2] == 1);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 0);

  /* step() does not close it, so a debugger can single-step a load/store-exclusive pair. */
  const uint32_t pair[] = {INSN_LDXR_X0_X1, INSN_STXR_W2_X3_X1};
  load(pair, 2);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[3] = 0x6666;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->x[2] == 0);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 0x6666);
}

static void test_exclusive_window_is_not_preempted(void) {
  /* ldxr x0, [x1] ; subs x6, x6, #1 ; b.ne #-4 ; stxr w2, x3, [x1] ; svc #1
   * The taken backward branch inside the window is a check event, and the budget is 0,
   * but the open monitor defers the preemption, so the store-exclusive still succeeds. */
  const uint32_t window[] = {INSN_LDXR_X0_X1, INSN_SUBS_X6_X6_1, INSN_BNE_BACK_4, INSN_STXR_W2_X3_X1,
                             INSN_SVC_1};
  load(window, 5);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[3] = 0x7777;
  h.regs->x[6] = 3;
  CHECK(h.cpu->run(h.state, 0) == CPU_EXIT_SVC);
  CHECK(h.regs->x[2] == 0 && h.regs->x[6] == 0);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 0x7777);

  /* Control: the same loop without the load-exclusive is preempted at the first check event. */
  const uint32_t control[] = {INSN_NOP, INSN_SUBS_X6_X6_1, INSN_BNE_BACK_4, INSN_STXR_W2_X3_X1,
                              INSN_SVC_1};
  load(control, 5);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[6] = 3;
  CHECK(h.cpu->run(h.state, 0) == CPU_EXIT_CYCLES_ELAPSED);
}

static void test_exclusive_grace_cap(void) {
  /* ldxr x0, [x1] ; nop ; b #-4: opens the monitor and spins without ever storing.
   * A check event comes every 2 cycles, odd-numbered from 3. With an odd budget the
   * overshoot is even, so the cap being strict (more than the grace, not at it) shows. */
  const uint64_t budget = 9;
  const uint32_t spin[] = {INSN_LDXR_X0_X1, INSN_NOP, INSN_B_BACK_4};
  load(spin, 3);
  const uint32_t store = INSN_STXR_W2_X3_X1;
  harness_write_code(&h, HARNESS_CODE_BASE + EXCL_STXR_OFFSET, &store, 1);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[3] = 0x8888;
  CHECK(h.cpu->run(h.state, budget) == CPU_EXIT_CYCLES_ELAPSED);
  const uint64_t consumed = h.cpu->get_cycles_consumed(h.state);
  CHECK(consumed > budget + CPU_EXCLUSIVE_GRACE_CYCLES);
  CHECK(consumed <= budget + CPU_EXCLUSIVE_GRACE_CYCLES + 2u);

  /* The preemption closed the monitor: a store-exclusive now fails. */
  h.cpu->set_pc(h.state, HARNESS_CODE_BASE + EXCL_STXR_OFFSET);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->x[2] == 1);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 0);
}

static void expect_fault_at(uint64_t address) {
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == address);
  CHECK(h.regs->pc == HARNESS_CODE_BASE); /* precise: the instruction is not retired */
  CHECK(h.cpu->get_cycles_consumed(h.state) == 0);
}

static void test_exclusive_alignment_faults(void) {
  /* Natural alignment over the whole transfer is mandatory (WASM_JIT.md J7.3). */
  const uint32_t ldxr[] = {INSN_LDXR_X0_X1};
  load(ldxr, 1);
  h.regs->x[1] = EXCL_ADDRESS + 1;
  uint64_t x0_before = h.regs->x[0];
  expect_fault_at(EXCL_ADDRESS + 1);
  CHECK(h.regs->x[0] == x0_before);

  const uint32_t ldar[] = {INSN_LDAR_W0_X1};
  load(ldar, 1);
  h.regs->x[1] = EXCL_ADDRESS + 2;
  expect_fault_at(EXCL_ADDRESS + 2);

  const uint32_t stlrh[] = {INSN_STLRH_W0_X1};
  load(stlrh, 1);
  h.regs->x[1] = EXCL_ADDRESS + 1;
  expect_fault_at(EXCL_ADDRESS + 1);
  load(stlrh, 1);
  h.regs->x[0] = 0xBEEF;
  h.regs->x[1] = EXCL_ADDRESS + 2;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);

  /* A pair of X registers needs 16 bytes, a pair of W registers needs 8. */
  const uint32_t ldxp_x[] = {INSN_LDXP_X5_X6_X1};
  load(ldxp_x, 1);
  h.regs->x[1] = EXCL_ADDRESS + 8;
  expect_fault_at(EXCL_ADDRESS + 8);
  const uint32_t ldxp_w[] = {INSN_LDXP_W5_W6_X1};
  load(ldxp_w, 1);
  h.regs->x[1] = EXCL_ADDRESS + 8;
  harness_write_u64(&h, EXCL_ADDRESS + 8, 0x2222222211111111ull);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->x[5] == 0x11111111u && h.regs->x[6] == 0x22222222u);

  /* The alignment check comes before the monitor is consulted, so even a store-exclusive
   * that would fail faults, and leaves its status register alone. */
  const uint32_t stxr[] = {INSN_STXR_W2_X3_X1};
  load(stxr, 1);
  h.regs->x[1] = EXCL_ADDRESS + 4;
  const uint64_t x2_before = h.regs->x[2];
  expect_fault_at(EXCL_ADDRESS + 4);
  CHECK(h.regs->x[2] == x2_before);
}

static void test_store_exclusive_memory_faults(void) {
  /* A store-exclusive that fails never touches memory, so it cannot fault on it. */
  const uint32_t lone[] = {INSN_STXR_W2_X3_X1, INSN_SVC_1};
  load(lone, 2);
  h.regs->x[1] = HARNESS_RODATA_BASE;
  run_to_svc();
  CHECK(h.regs->x[2] == 1);

  /* One that would succeed does touch memory, and faults precisely: its status register is
   * not written and only the load-exclusive before it retired. */
  const uint32_t armed[] = {INSN_LDXR_X0_X1, INSN_STXR_W2_X3_X1};
  load(armed, 2);
  h.regs->x[1] = HARNESS_RODATA_BASE;
  const uint64_t x2_before = h.regs->x[2];
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == HARNESS_RODATA_BASE);
  CHECK(h.regs->pc == HARNESS_CODE_BASE + 4);
  CHECK(h.regs->x[2] == x2_before);
  CHECK(h.cpu->get_cycles_consumed(h.state) == 0);

  /* A load-exclusive from unmapped memory faults at the access address. */
  const uint32_t ldxr[] = {INSN_LDXR_X0_X1};
  load(ldxr, 1);
  const uint64_t end = HARNESS_DATA_BASE + HARNESS_DATA_BYTES;
  h.regs->x[1] = end;
  expect_fault_at(end);
}

static void test_exclusive_pair(void) {
  /* ldxp x5, x6, [x1] ; stxp w4, x7, x8, [x1] ; svc #1: both elements move as one access. */
  const uint32_t code[] = {INSN_LDXP_X5_X6_X1, INSN_STXP_W4_X7_X8_X1, INSN_SVC_1};
  load(code, 3);
  h.regs->x[1] = EXCL_ADDRESS;
  h.regs->x[7] = 0x7777777777777777ull;
  h.regs->x[8] = 0x8888888888888888ull;
  harness_write_u64(&h, EXCL_ADDRESS, 0x1111111111111111ull);
  harness_write_u64(&h, EXCL_ADDRESS + 8, 0x2222222222222222ull);
  run_to_svc();
  CHECK(h.regs->x[5] == 0x1111111111111111ull && h.regs->x[6] == 0x2222222222222222ull);
  CHECK(h.regs->x[4] == 0);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS) == 0x7777777777777777ull);
  CHECK(harness_read_u64(&h, EXCL_ADDRESS + 8) == 0x8888888888888888ull);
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

/* ---- SIMD&FP registers and transfers (FP-1) ---- */

#define VEC_PATTERN_LO 0x0807060504030201ull
#define VEC_PATTERN_HI 0x100F0E0D0C0B0A09ull
#define VEC_OTHER_LO 0x1111111111111111ull
#define VEC_OTHER_HI 0x2222222222222222ull
#define MEMCPY_CHUNKS 4u           /* 32 bytes each */
#define MEMCPY_SRC (HARNESS_DATA_BASE + 0x400)
#define MEMCPY_DST (HARNESS_DATA_BASE + 0x800)

static void check_vec(uint8_t index, uint64_t lo, uint64_t hi) {
  uint64_t got_lo, got_hi;
  harness_get_vec(&h, index, &got_lo, &got_hi);
  CHECK(got_lo == lo && got_hi == hi);
}

static void check_vec_background(uint8_t index) {
  check_vec(index, HARNESS_VEC_BG_LO(index), HARNESS_VEC_BG_HI(index));
}

/* Accessors on one backend: round trip, V31 is a real register, an
 * out-of-range index reads zero and its write is ignored, FPCR/FPSR keep
 * 32 bits. */
static void check_vector_accessors(const CPU_Backend *cpu, CPU_State *state) {
  uint8_t in[CPU_VECTOR_REGISTER_BYTES], out[CPU_VECTOR_REGISTER_BYTES];
  for (uint8_t i = 0; i < CPU_VECTOR_REGISTER_BYTES; i++) in[i] = (uint8_t)(0xC0u + i);
  cpu->set_vector_register(state, 0, in);
  cpu->set_vector_register(state, 31, in);
  cpu->get_vector_register(state, 31, out);
  CHECK(memcmp(in, out, sizeof(in)) == 0);
  memset(out, 0xEE, sizeof(out));
  cpu->get_vector_register(state, 0, out);
  CHECK(memcmp(in, out, sizeof(in)) == 0);

  uint8_t ignored[CPU_VECTOR_REGISTER_BYTES];
  memset(ignored, 0x77, sizeof(ignored));
  cpu->set_vector_register(state, CPU_VECTOR_REGISTER_COUNT, ignored);
  cpu->set_vector_register(state, 0xFF, ignored);
  cpu->get_vector_register(state, 31, out); /* the neighbour is intact */
  CHECK(memcmp(in, out, sizeof(in)) == 0);
  memset(out, 0xEE, sizeof(out));
  cpu->get_vector_register(state, CPU_VECTOR_REGISTER_COUNT, out);
  for (uint8_t i = 0; i < CPU_VECTOR_REGISTER_BYTES; i++) CHECK(out[i] == 0);

  cpu->set_sys_reg(state, CPU_SYSREG_FPCR, 0xFFFFFFFF03C00000ull);
  cpu->set_sys_reg(state, CPU_SYSREG_FPSR, 0x8000000000000001ull);
  CHECK(cpu->get_sys_reg(state, CPU_SYSREG_FPCR) == 0x03C00000u);
  CHECK(cpu->get_sys_reg(state, CPU_SYSREG_FPSR) == 0x1u);

  /* Only the implemented bits stick: no trap enables, no FZ16 (fp.h). */
  cpu->set_sys_reg(state, CPU_SYSREG_FPCR, ~0ull);
  cpu->set_sys_reg(state, CPU_SYSREG_FPSR, ~0ull);
  CHECK(cpu->get_sys_reg(state, CPU_SYSREG_FPCR) == A64_FPCR_WRITE_MASK);
  CHECK(cpu->get_sys_reg(state, CPU_SYSREG_FPSR) == A64_FPSR_WRITE_MASK);
  CHECK(A64_FPCR_WRITE_MASK == 0x07F70000u && A64_FPSR_WRITE_MASK == 0xF800009Fu);
  cpu->set_sys_reg(state, CPU_SYSREG_FPCR, 0);
  cpu->set_sys_reg(state, CPU_SYSREG_FPSR, 0);
}

static void test_vector_register_accessors(void) {
  harness_reset(&h);
  check_vector_accessors(h.cpu, h.state);
  CPU_State *noop = CPU_BACKEND_NOOP.create(h.vmm, NULL);
  CHECK(noop != NULL);
  check_vector_accessors(&CPU_BACKEND_NOOP, noop);
  CPU_BACKEND_NOOP.destroy(noop);
}

static void test_vector_faults_are_precise(void) {
  const uint64_t end = HARNESS_DATA_BASE + HARNESS_DATA_BYTES;

  /* A Q load straddling into the unmapped page: nothing changes. */
  const uint32_t ldr[] = {INSN_LDR_Q0_X1};
  load(ldr, 1);
  h.regs->x[1] = end - 8;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == end);
  CHECK(h.regs->pc == HARNESS_CODE_BASE && h.cpu->get_cycles_consumed(h.state) == 0);
  check_vec_background(0);

  /* A pre-indexed Q load that faults does not write back. */
  const uint32_t ldr_pre[] = {INSN_LDR_Q0_X1_PRE16};
  load(ldr_pre, 1);
  h.regs->x[1] = end - 16; /* base + 16 == end */
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.regs->x[1] == end - 16);
  check_vec_background(0);

  /* A Q pair is one 32-byte access: a fault in the second element leaves
   * both destinations and the base untouched, though the first is mapped. */
  const uint32_t ldp[] = {INSN_LDP_Q0_Q1_X1_PRE16};
  load(ldp, 1);
  h.regs->x[1] = end - 32; /* access [end - 16, end + 16) */
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == end);
  CHECK(h.regs->x[1] == end - 32);
  check_vec_background(0);
  check_vec_background(1);

  /* A Q pair store straddling the end writes none of its mapped half. */
  const uint32_t stp[] = {INSN_STP_Q0_Q1_X1};
  load(stp, 1);
  harness_set_vec(&h, 0, VEC_PATTERN_LO, VEC_PATTERN_HI);
  h.regs->x[1] = end - 16;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == end);
  CHECK(harness_read_u64(&h, end - 16) == 0 && harness_read_u64(&h, end - 8) == 0);

  /* A pre-indexed pair store that faults neither writes nor writes back. */
  const uint32_t stp_pre[] = {INSN_STP_Q0_Q1_X1_PRE_M32};
  load(stp_pre, 1);
  harness_set_vec(&h, 0, VEC_PATTERN_LO, VEC_PATTERN_HI);
  h.regs->x[1] = HARNESS_RODATA_BASE + 32;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == HARNESS_RODATA_BASE);
  CHECK(h.regs->x[1] == HARNESS_RODATA_BASE + 32);
  CHECK(harness_read_u64(&h, HARNESS_RODATA_BASE) == 0);

  /* A Q store to a read-only page. */
  const uint32_t str[] = {INSN_STR_Q0_X1};
  load(str, 1);
  harness_set_vec(&h, 0, VEC_PATTERN_LO, VEC_PATTERN_HI);
  h.regs->x[1] = HARNESS_RODATA_BASE + 8;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == HARNESS_RODATA_BASE + 8);
  CHECK(harness_read_u64(&h, HARNESS_RODATA_BASE + 8) == 0);
}

/* Structure loads and stores (SIMD-3) are one access: a fault anywhere in
 * the transfer changes no register of the list, no base and no memory. */
#define VSTRUCT_Q4_BYTES 64u /* four Q registers */

static void test_vstruct_faults_are_precise(void) {
  const uint64_t end = HARNESS_DATA_BASE + HARNESS_DATA_BYTES;

  /* LD4 of four Q registers straddling into the unmapped page: the first
   * 32 bytes are mapped, yet no register and no base changes. */
  const uint32_t ld4[] = {INSN_LD4_16B_V0_X1_POST64};
  load(ld4, 1);
  h.regs->x[1] = end - VSTRUCT_Q4_BYTES / 2u;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == end);
  CHECK(h.regs->pc == HARNESS_CODE_BASE && h.cpu->get_cycles_consumed(h.state) == 0);
  CHECK(h.regs->x[1] == end - VSTRUCT_Q4_BYTES / 2u);
  for (uint8_t i = 0; i < 4; i++) check_vec_background(i);

  /* A list that wraps past V31 (V30, V31, V0, V1) faults just as cleanly. */
  const uint32_t ld4_wrap[] = {INSN_LD4_4S_V30_X1};
  load(ld4_wrap, 1);
  h.regs->x[1] = end - 8;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  check_vec_background(30);
  check_vec_background(31);
  check_vec_background(0);
  check_vec_background(1);

  /* ST4 straddling the end writes none of its mapped part. */
  const uint32_t st4[] = {INSN_ST4_16B_V0_X1};
  load(st4, 1);
  h.regs->x[1] = end - 48;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == end);
  for (uint64_t a = end - 48; a < end; a += 8) CHECK(harness_read_u64(&h, a) == 0);

  /* A post-indexed store to a read-only page neither writes nor writes back. */
  const uint32_t st1[] = {INSN_ST1_16B_V0_X1_POST_X2};
  load(st1, 1);
  h.regs->x[1] = HARNESS_RODATA_BASE;
  h.regs->x[2] = CPU_VECTOR_REGISTER_BYTES;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.cpu->get_fault_address(h.state) == HARNESS_RODATA_BASE);
  CHECK(h.regs->x[1] == HARNESS_RODATA_BASE);
  CHECK(harness_read_u64(&h, HARNESS_RODATA_BASE) == 0);

  /* A lane load whose third element is unmapped changes no lane. */
  const uint32_t ld3[] = {INSN_LD3_S1_V0_X1_POST12};
  load(ld3, 1);
  h.regs->x[1] = end - 8;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  CHECK(h.regs->x[1] == end - 8);
  for (uint8_t i = 0; i < 3; i++) check_vec_background(i);

  /* So does a replicating load. */
  const uint32_t ld4r[] = {INSN_LD4R_4H_V0_X1};
  load(ld4r, 1);
  h.regs->x[1] = end - 6;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_FAULT);
  for (uint8_t i = 0; i < 4; i++) check_vec_background(i);
}

/* Interleaved RGBA pixels to planes: LD4 splits the channels, ST1 of four
 * registers writes them out one plane after another. Both transfers cross
 * a page boundary between two mapped pages, at odd addresses. */
#define RGBA_PIXELS 16u
#define RGBA_CHANNELS 4u
#define RGBA_SRC (HARNESS_DATA_BASE + HARNESS_PAGE - 21u)
#define RGBA_DST (HARNESS_DATA_BASE + 2u * HARNESS_PAGE - 37u)

static void test_vstruct_rgba_planes(void) {
  const uint32_t code[] = {INSN_LD4_16B_V0_X1_POST64, INSN_ST1X4_16B_V0_X2, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  uint8_t pixels[RGBA_PIXELS * RGBA_CHANNELS];
  for (uint32_t i = 0; i < sizeof(pixels); i++) pixels[i] = (uint8_t)(i * 13u + 5u);
  CHECK_OK(vmm_write_block(h.vmm, RGBA_SRC, pixels, sizeof(pixels)));
  h.regs->x[1] = RGBA_SRC;
  h.regs->x[2] = RGBA_DST;
  run_to_svc();
  CHECK(h.regs->x[1] == RGBA_SRC + sizeof(pixels));
  CHECK(h.regs->x[2] == RGBA_DST);
  uint8_t planes[sizeof(pixels)];
  CHECK_OK(vmm_read_block(h.vmm, RGBA_DST, planes, sizeof(planes)));
  for (uint32_t c = 0; c < RGBA_CHANNELS; c++) {
    for (uint32_t p = 0; p < RGBA_PIXELS; p++) CHECK(planes[c * RGBA_PIXELS + p] == pixels[p * RGBA_CHANNELS + c]);
  }
}

/* A copy loop on LD1/ST1 of four Q registers with post-increment. */
#define VSTRUCT_COPY_CHUNKS 3u

static void test_vstruct_copy_loop(void) {
  const uint32_t code[] = {INSN_LD1X4_16B_V0_X1_POST64, INSN_ST1X4_16B_V0_X2_POST64, INSN_SUBS_X3_X3_1,
                           INSN_BNE_BACK_12, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  uint8_t source[VSTRUCT_COPY_CHUNKS * VSTRUCT_Q4_BYTES];
  for (uint32_t i = 0; i < sizeof(source); i++) source[i] = (uint8_t)(i * 11u + 1u);
  CHECK_OK(vmm_write_block(h.vmm, MEMCPY_SRC, source, sizeof(source)));
  h.regs->x[1] = MEMCPY_SRC;
  h.regs->x[2] = MEMCPY_DST;
  h.regs->x[3] = VSTRUCT_COPY_CHUNKS;
  run_to_svc();
  uint8_t copied[sizeof(source)];
  CHECK_OK(vmm_read_block(h.vmm, MEMCPY_DST, copied, sizeof(copied)));
  CHECK(memcmp(copied, source, sizeof(source)) == 0);
  CHECK(h.regs->x[1] == MEMCPY_SRC + sizeof(source) && h.regs->x[2] == MEMCPY_DST + sizeof(source));
  CHECK(harness_read_u64(&h, MEMCPY_DST + sizeof(source)) == 0); /* nothing past the end */
}

/* Unaligned and page-crossing accesses between two mapped pages succeed. */
static void test_vector_page_crossing(void) {
  const uint64_t boundary = HARNESS_DATA_BASE + HARNESS_PAGE;
  const uint32_t str[] = {INSN_STR_Q0_X1};
  load(str, 1);
  harness_set_vec(&h, 0, VEC_PATTERN_LO, VEC_PATTERN_HI);
  h.regs->x[1] = boundary - 5;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  uint8_t bytes[CPU_VECTOR_REGISTER_BYTES];
  CHECK_OK(vmm_read_block(h.vmm, boundary - 5, bytes, sizeof(bytes)));
  for (uint8_t i = 0; i < CPU_VECTOR_REGISTER_BYTES; i++) CHECK(bytes[i] == i + 1u);

  const uint32_t ldp[] = {INSN_LDP_Q0_Q1_X1_PRE16};
  load(ldp, 1);
  harness_write_u64(&h, boundary - 3, VEC_PATTERN_LO);
  harness_write_u64(&h, boundary + 5, VEC_PATTERN_HI);
  harness_write_u64(&h, boundary + 13, VEC_OTHER_LO);
  harness_write_u64(&h, boundary + 21, VEC_OTHER_HI);
  h.regs->x[1] = boundary - 19;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  CHECK(h.regs->x[1] == boundary - 3);
  check_vec(0, VEC_PATTERN_LO, VEC_PATTERN_HI);
  check_vec(1, VEC_OTHER_LO, VEC_OTHER_HI);
}

/* The memcpy shape the toolchain emits: Q pairs with post-increment. */
static void test_vector_copy_loop(void) {
  const uint32_t code[] = {INSN_LDP_Q0_Q1_X1_POST32, INSN_STP_Q0_Q1_X2_POST32, INSN_SUBS_X3_X3_1,
                           INSN_BNE_BACK_12, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  const uint32_t total = MEMCPY_CHUNKS * 2u * CPU_VECTOR_REGISTER_BYTES;
  uint8_t source[MEMCPY_CHUNKS * 2u * CPU_VECTOR_REGISTER_BYTES];
  for (uint32_t i = 0; i < total; i++) source[i] = (uint8_t)(i * 7u + 3u);
  CHECK_OK(vmm_write_block(h.vmm, MEMCPY_SRC, source, total));
  h.regs->x[1] = MEMCPY_SRC;
  h.regs->x[2] = MEMCPY_DST;
  h.regs->x[3] = MEMCPY_CHUNKS;
  run_to_svc();
  uint8_t copied[sizeof(source)];
  CHECK_OK(vmm_read_block(h.vmm, MEMCPY_DST, copied, total));
  CHECK(memcmp(source, copied, total) == 0);
  CHECK(h.regs->x[1] == MEMCPY_SRC + total && h.regs->x[2] == MEMCPY_DST + total && h.regs->x[3] == 0);
  uint64_t tail = 0;
  CHECK_OK(vmm_read64(h.vmm, MEMCPY_DST + total, &tail));
  CHECK(tail == 0); /* nothing past the end */
}

/* Adds 0.1 until the sum is no longer below 1.0: in binary64 ten steps
 * give 0.9999999999999999, so it takes eleven. Every add is inexact, yet
 * FPSR stays 0: the cumulative bits are never set (DESIGN.md section 9). */
#define FP_STEP_TENTH 0x3FB999999999999Aull
#define FP_ONE 0x3FF0000000000000ull
#define FP_LOOP_SUM 0x3FF1999999999999ull
#define FP_LOOP_STEPS 11u

static void test_fp_accumulate_loop(void) {
  const uint32_t code[] = {INSN_FMOV_D0_XZR, INSN_FMOV_D1_X1, INSN_FMOV_D2_X2, INSN_FADD_D0_D0_D1,
                           INSN_ADD_X3_X3_1, INSN_FCMP_D0_D2, INSN_BMI_BACK_12, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  h.regs->x[1] = FP_STEP_TENTH;
  h.regs->x[2] = FP_ONE;
  h.regs->x[3] = 0;
  run_to_svc();
  CHECK(h.regs->x[3] == FP_LOOP_STEPS);
  check_vec(0, FP_LOOP_SUM, 0);
  CHECK((h.regs->pstate >> CPU_PSTATE_NZCV_SHIFT) == A64_FP_NZCV_GREATER);
  CHECK(h.cpu->get_sys_reg(h.state, CPU_SYSREG_FPSR) == 0);
}

/* 7 / 2 = 3.5 through every FP-3 path: integer to double, FRINTN (a tie, to
 * even: 4), double -> single -> half -> double (3.5 is exact in each), to
 * fixed point with 4 fraction bits (56) and back to single. */
#define CVT_DIVIDEND 7u
#define CVT_DIVISOR 2u
#define CVT_HALF_3_5 0x4300ull          /* 3.5 in binary16 */
#define CVT_DOUBLE_3_5 0x400C000000000000ull
#define CVT_DOUBLE_4 0x4010000000000000ull
#define CVT_SINGLE_3_5 0x40600000u
#define CVT_FIXED_3_5 56u               /* 3.5 * 2^4 */
#define CVT_ROUNDED 4u
#define CVT_JUNK 0xFFFFFFFF00000000ull  /* must not survive a W write */

static void test_fp_conversion_chain(void) {
  const uint32_t code[] = {INSN_SCVTF_D0_X1,   INSN_SCVTF_D1_X2,    INSN_FDIV_D2_D0_D1, INSN_FRINTN_D3_D2,
                           INSN_FCVT_S4_D2,    INSN_FCVT_H5_S4,     INSN_FCVT_D6_H5,    INSN_FCVTZS_X3_D6_4,
                           INSN_FCVTZS_W4_D3,  INSN_UCVTF_S7_W3_4,  INSN_FMOV_W5_S7,    INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  h.regs->x[1] = CVT_DIVIDEND;
  h.regs->x[2] = CVT_DIVISOR;
  h.regs->x[4] = CVT_JUNK;
  h.regs->x[5] = CVT_JUNK;
  run_to_svc();
  check_vec(2, CVT_DOUBLE_3_5, 0);
  check_vec(3, CVT_DOUBLE_4, 0);
  check_vec(4, CVT_SINGLE_3_5, 0);
  check_vec(5, CVT_HALF_3_5, 0);
  check_vec(6, CVT_DOUBLE_3_5, 0);
  CHECK(h.regs->x[3] == CVT_FIXED_3_5);
  CHECK(h.regs->x[4] == CVT_ROUNDED);
  CHECK(h.regs->x[5] == CVT_SINGLE_3_5);
  CHECK(h.cpu->get_sys_reg(h.state, CPU_SYSREG_FPSR) == 0);
}

/* memchr's inner loop: compare 16 bytes against a broadcast byte, reduce
 * with UMAXV, and stop at the first block holding a match. */
#define SEARCH_BASE (HARNESS_DATA_BASE + 0x400)
#define SEARCH_BLOCKS 5u
#define SEARCH_BLOCK_BYTES 16u
#define SEARCH_FILL 0x41u
#define SEARCH_TARGET 0x7Au
#define SEARCH_HIT_OFFSET (3u * SEARCH_BLOCK_BYTES + 9u) /* in the fourth block */
#define SEARCH_MATCH_LO 0ull                /* byte 9 of the block is in the high half */
#define SEARCH_MATCH_HI 0x000000000000FF00ull

static void test_simd_byte_search(void) {
  const uint32_t code[] = {INSN_DUP_V1_W1,     INSN_LDR_Q0_X0_POST16, INSN_CMEQ_V0_V0_V1, INSN_UMAXV_B2_V0,
                           INSN_FMOV_W3_S2,    INSN_ADD_X2_X2_1,      INSN_CBZ_W3_BACK_20, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  for (uint32_t i = 0; i < SEARCH_BLOCKS * SEARCH_BLOCK_BYTES; i++) {
    CHECK_OK(vmm_write8(h.vmm, SEARCH_BASE + i, i == SEARCH_HIT_OFFSET ? SEARCH_TARGET : SEARCH_FILL));
  }
  h.regs->x[0] = SEARCH_BASE;
  h.regs->x[1] = SEARCH_TARGET;
  h.regs->x[2] = 0;
  run_to_svc();
  CHECK(h.regs->x[2] == SEARCH_HIT_OFFSET / SEARCH_BLOCK_BYTES + 1u); /* blocks loaded */
  CHECK(h.regs->x[0] == SEARCH_BASE + h.regs->x[2] * SEARCH_BLOCK_BYTES);
  CHECK(h.regs->x[3] == 0xFFu);
  /* The match mask: all ones in the matching byte only. */
  check_vec(0, SEARCH_MATCH_LO, SEARCH_MATCH_HI);
}

/* __builtin_popcountll as compilers emit it: CNT per byte, then ADDV. */
#define POPCOUNT_INPUT 0xF0F0000100FF8001ull
#define POPCOUNT_EXPECTED 19u

static void test_simd_popcount(void) {
  const uint32_t code[] = {INSN_FMOV_D4_X4, INSN_CNT_V4_8B, INSN_ADDV_B4_V4_8B, INSN_UMOV_W5_V4_B0, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  h.regs->x[4] = POPCOUNT_INPUT;
  h.regs->x[5] = ~(uint64_t)0;
  run_to_svc();
  CHECK(h.regs->x[5] == POPCOUNT_EXPECTED);
  check_vec(4, POPCOUNT_EXPECTED, 0); /* ADDV writes a scalar and zeros the rest */
}

/* Newton-Raphson reciprocals as compilers emit them for x / y under fast
 * math: FRECPE's 8-bit estimate, two FRECPS steps for single precision; one
 * FRSQRTE/FRSQRTS step for double. The expected bits come from an
 * independent model of the Arm pseudocode (two steps already give the
 * correctly rounded reciprocals here); they are also checked against the
 * true values to a step's precision. */
#define RECIP_IN_LO 0x40E0000040400000ull   /* {3.0f, 7.0f} */
#define RECIP_IN_HI 0xC12000003F000000ull   /* {0.5f, -10.0f} */
#define RECIP_OUT_LO 0x3E1249253EAAAAABull  /* {1/3, 1/7} */
#define RECIP_OUT_HI 0xBDCCCCCD40000000ull  /* {2.0, -0.1} */
#define RSQRT_IN_LO 0x4000000000000000ull   /* 2.0 */
#define RSQRT_IN_HI 0x3FD0000000000000ull   /* 0.25 */
#define RSQRT_OUT_LO 0x3FE6A08C1C000000ull  /* 0.70709806, 1/sqrt(2) to about 2^-16 */
#define RSQRT_OUT_HI 0x3FFFFFF402000000ull  /* 1.99998856 */

static void test_simd_fp_newton(void) {
  const uint32_t code[] = {INSN_FRECPE_V1_V0_4S, INSN_FRECPS_V2_V0_V1_4S, INSN_FMUL_V1_V1_V2_4S,
                           INSN_FRECPS_V2_V0_V1_4S, INSN_FMUL_V1_V1_V2_4S, INSN_FRSQRTE_V3_V4_2D,
                           INSN_FMUL_V5_V3_V3_2D,   INSN_FRSQRTS_V5_V4_V5_2D, INSN_FMUL_V3_V3_V5_2D,
                           INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  harness_set_vec(&h, 0, RECIP_IN_LO, RECIP_IN_HI);
  harness_set_vec(&h, 4, RSQRT_IN_LO, RSQRT_IN_HI);
  run_to_svc();
  check_vec(1, RECIP_OUT_LO, RECIP_OUT_HI);
  check_vec(3, RSQRT_OUT_LO, RSQRT_OUT_HI);
  check_vec(0, RECIP_IN_LO, RECIP_IN_HI); /* sources unchanged */
}

/* A vec4 dot product: FMUL, then two pairwise adds. */
#define DOT_A_LO 0x400000003FC00000ull  /* {1.5, 2.0} */
#define DOT_A_HI 0x3E800000C0400000ull  /* {-3.0, 0.25} */
#define DOT_B_LO 0x3F00000040800000ull  /* {4.0, 0.5} */
#define DOT_B_HI 0x4100000040000000ull  /* {2.0, 8.0} */
#define DOT_RESULT 0x40400000ull        /* 6 + 1 - 6 + 2 = 3.0 */

static void test_simd_fp_dot(void) {
  const uint32_t code[] = {INSN_FMUL_V6_V7_V8_4S, INSN_FADDP_V6_V6_V6_4S, INSN_FADDP_S6_V6_2S, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  harness_set_vec(&h, 7, DOT_A_LO, DOT_A_HI);
  harness_set_vec(&h, 8, DOT_B_LO, DOT_B_HI);
  run_to_svc();
  check_vec(6, DOT_RESULT, 0); /* the scalar FADDP zeros the rest of V6 */
}

/* ---- SIMD-4 sequences ---- */

#define MIX_SAMPLES 16u
#define MIX_A (HARNESS_DATA_BASE + 0x400)
#define MIX_B (HARNESS_DATA_BASE + 0x440)
#define MIX_OUT (HARNESS_DATA_BASE + 0x480)
#define I16_MAX 32767
#define I16_MIN (-32768)

static int16_t clamp16(int32_t value) {
  return (int16_t)(value > I16_MAX ? I16_MAX : value < I16_MIN ? I16_MIN : value);
}

static uint64_t fpsr(void) { return h.cpu->get_sys_reg(h.state, CPU_SYSREG_FPSR); }

/* Mixing two 16-bit audio buffers with SQADD clamps instead of wrapping
 * and sets FPSR.QC; a mix that fits leaves QC alone, and nothing clears it.
 * SQXTN narrows 32-bit accumulators the same way. */
static void test_simd_saturating_mix(void) {
  static const int16_t quiet_a[MIX_SAMPLES] = {1, -2, 300, -400, 5000, -6000, 70, -8,
                                               9, 10, -11, 12, 1300, -1400, 15, 16};
  static const int16_t loud_a[MIX_SAMPLES] = {30000, -30000, 32767, -32768, 100, -100, 20000, -20000,
                                              1, 2, 3, 4, 16384, -16384, 0, -1};
  static const int16_t loud_b[MIX_SAMPLES] = {5000, -5000, 1, -1, -100, 100, 12767, -12768,
                                              5, 6, 7, 8, 16384, -16385, 0, -1};
  const uint32_t code[] = {INSN_LD1X2_8H_V0_X1, INSN_LD1X2_8H_V2_X2, INSN_SQADD_V0_V0_V2_8H,
                           INSN_SQADD_V1_V1_V3_8H, INSN_ST1X2_8H_V0_X3, INSN_SVC_1};
  for (uint32_t pass = 0; pass < 2; pass++) {
    const int16_t *a = pass ? loud_a : quiet_a, *b = pass ? loud_b : quiet_a;
    load(code, sizeof(code) / sizeof(code[0]));
    h.cpu->set_sys_reg(h.state, CPU_SYSREG_FPSR, 0);
    CHECK_OK(vmm_write_block(h.vmm, MIX_A, a, MIX_SAMPLES * sizeof(int16_t)));
    CHECK_OK(vmm_write_block(h.vmm, MIX_B, b, MIX_SAMPLES * sizeof(int16_t)));
    h.regs->x[1] = MIX_A;
    h.regs->x[2] = MIX_B;
    h.regs->x[3] = MIX_OUT;
    run_to_svc();
    int16_t mixed[MIX_SAMPLES];
    CHECK_OK(vmm_read_block(h.vmm, MIX_OUT, mixed, sizeof(mixed)));
    for (uint32_t i = 0; i < MIX_SAMPLES; i++) CHECK(mixed[i] == clamp16((int32_t)a[i] + b[i]));
    CHECK(fpsr() == (pass ? A64_FPSR_QC : 0u));
  }
  /* QC is sticky: a SQADD that does not saturate leaves it set. */
  const uint32_t again[] = {INSN_SQADD_V7_V7_V7_8H, INSN_SVC_1};
  load(again, 2);
  harness_set_vec(&h, 7, 0x0001000200030004ull, 0x0005000600070008ull);
  h.cpu->set_sys_reg(h.state, CPU_SYSREG_FPSR, A64_FPSR_QC);
  run_to_svc();
  check_vec(7, 0x0002000400060008ull, 0x000A000C000E0010ull);
  CHECK(fpsr() == A64_FPSR_QC);
  /* SQXTN, SQXTN2: 32-bit lanes clamped to 16 bits, the second into the upper half. */
  const uint32_t narrow[] = {INSN_SQXTN_V4_V5_4H, INSN_SQXTN2_V4_V6_8H, INSN_SVC_1};
  load(narrow, 3);
  h.cpu->set_sys_reg(h.state, CPU_SYSREG_FPSR, 0);
  harness_set_vec(&h, 5, 0xFFFF800000007FFFull, 0x0001000000000001ull); /* {32767, -32768, 1, 65536} */
  harness_set_vec(&h, 6, 0xFFFFFFFF80000000ull, 0x7FFFFFFF00001234ull); /* {INT32_MIN, -1, 0x1234, INT32_MAX} */
  run_to_svc();
  check_vec(4, 0x7FFF000180007FFFull, 0x7FFF1234FFFF8000ull);
  CHECK(fpsr() == A64_FPSR_QC);
}

/* TBL with a two-register table gathers bytes; an index past the table
 * gives 0 (TBL) or keeps the destination's byte (TBX). */
#define TBL_TABLE_BYTES 32u
#define TBL_OUT_OF_RANGE 0x40u
#define TBX_BACKGROUND 0xEEu

static void test_simd_table_shuffle(void) {
  const uint32_t code[] = {INSN_TBL2_V3_V0_V2, INSN_TBX2_V4_V0_V2, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  uint8_t table[TBL_TABLE_BYTES], index[CPU_VECTOR_REGISTER_BYTES], background[CPU_VECTOR_REGISTER_BYTES];
  for (uint32_t i = 0; i < TBL_TABLE_BYTES; i++) table[i] = (uint8_t)(0xA0u + i);
  for (uint32_t i = 0; i < CPU_VECTOR_REGISTER_BYTES; i++) {
    index[i] = (uint8_t)(i % 4u == 3u ? TBL_OUT_OF_RANGE + i : TBL_TABLE_BYTES - 1u - 2u * i);
    background[i] = TBX_BACKGROUND;
  }
  h.cpu->set_vector_register(h.state, 0, table);
  h.cpu->set_vector_register(h.state, 1, table + CPU_VECTOR_REGISTER_BYTES);
  h.cpu->set_vector_register(h.state, 2, index);
  h.cpu->set_vector_register(h.state, 4, background);
  run_to_svc();
  uint8_t tbl[CPU_VECTOR_REGISTER_BYTES], tbx[CPU_VECTOR_REGISTER_BYTES];
  h.cpu->get_vector_register(h.state, 3, tbl);
  h.cpu->get_vector_register(h.state, 4, tbx);
  for (uint32_t i = 0; i < CPU_VECTOR_REGISTER_BYTES; i++) {
    const bool in_range = index[i] < TBL_TABLE_BYTES;
    CHECK(tbl[i] == (in_range ? table[index[i]] : 0u));
    CHECK(tbx[i] == (in_range ? table[index[i]] : TBX_BACKGROUND));
  }
}

/* A 16-element int16 dot product as compilers vectorise it: SMULL, SMLAL2,
 * SMLAL, SMLAL2 into 32-bit accumulators, then ADDV. */
#define DOT_ELEMENTS 16u

static void test_simd_long_dot(void) {
  const uint32_t code[] = {INSN_LD1X2_8H_V0_X1,     INSN_LD1X2_8H_V2_X2,   INSN_SMULL_V4_V0_V2_4H,
                           INSN_SMLAL2_V4_V0_V2_8H, INSN_SMLAL_V4_V1_V3_4H, INSN_SMLAL2_V4_V1_V3_8H,
                           INSN_ADDV_S4_V4_4S,      INSN_FMOV_W5_S4,        INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  int16_t a[DOT_ELEMENTS], b[DOT_ELEMENTS];
  int32_t expected = 0;
  for (uint32_t i = 0; i < DOT_ELEMENTS; i++) {
    a[i] = (int16_t)(i % 3u == 0 ? -(int32_t)(i * 997u) : (int32_t)(i * 1201u));
    b[i] = (int16_t)(i % 2u == 0 ? (int32_t)(i * 503u + 7u) : -(int32_t)(i * 311u));
    expected += (int32_t)a[i] * b[i];
  }
  CHECK_OK(vmm_write_block(h.vmm, MIX_A, a, sizeof(a)));
  CHECK_OK(vmm_write_block(h.vmm, MIX_B, b, sizeof(b)));
  h.regs->x[1] = MIX_A;
  h.regs->x[2] = MIX_B;
  h.cpu->set_sys_reg(h.state, CPU_SYSREG_FPSR, 0);
  run_to_svc();
  CHECK((int32_t)(uint32_t)h.regs->x[5] == expected);
  CHECK(fpsr() == 0); /* SMLAL wraps, it never saturates */
}

/* General registers through a Q register and memory, and back. */
static void test_vector_fmov_round_trip(void) {
  const uint32_t code[] = {INSN_FMOV_D0_X0, INSN_FMOV_V0D1_X1, INSN_STR_Q0_X2, INSN_LDR_Q1_X2,
                           INSN_FMOV_X3_D1, INSN_FMOV_X4_V1D1, INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  h.regs->x[0] = VEC_PATTERN_LO;
  h.regs->x[1] = VEC_PATTERN_HI;
  h.regs->x[2] = HARNESS_DATA_BASE + 0x300;
  run_to_svc();
  CHECK(h.regs->x[3] == VEC_PATTERN_LO && h.regs->x[4] == VEC_PATTERN_HI);
  CHECK(harness_read_u64(&h, HARNESS_DATA_BASE + 0x300) == VEC_PATTERN_LO);
  CHECK(harness_read_u64(&h, HARNESS_DATA_BASE + 0x308) == VEC_PATTERN_HI);
  check_vec(1, VEC_PATTERN_LO, VEC_PATTERN_HI);
}

/* LDP with Vt == Vt2 is CONSTRAINED UNPREDICTABLE; Voland's choice (documented
 * in interpreter.c) is that the second element wins. */
static void test_vector_pair_same_register(void) {
  const uint32_t ldp[] = {INSN_LDP_Q0_Q0_X1};
  load(ldp, 1);
  harness_write_u64(&h, HARNESS_DATA_BASE + 0x100, VEC_PATTERN_LO);
  harness_write_u64(&h, HARNESS_DATA_BASE + 0x108, VEC_PATTERN_HI);
  harness_write_u64(&h, HARNESS_DATA_BASE + 0x110, VEC_OTHER_LO);
  harness_write_u64(&h, HARNESS_DATA_BASE + 0x118, VEC_OTHER_HI);
  h.regs->x[1] = HARNESS_DATA_BASE + 0x100;
  CHECK(h.cpu->step(h.state) == CPU_EXIT_CYCLES_ELAPSED);
  check_vec(0, VEC_OTHER_LO, VEC_OTHER_HI);
}

/* ---- Cryptographic Extension and CRC32 sequences ------------------- */

/* Encoders for the unrolled SHA-256 sequence (each checked against llvm-mc). */
static uint32_t enc_ld1_4s_post16(uint32_t rt, uint32_t rn) { return 0x4CDF7800u | (rn << 5) | rt; }
static uint32_t enc_add_4s(uint32_t rd, uint32_t rn, uint32_t rm) { return 0x4EA08400u | (rm << 16) | (rn << 5) | rd; }
static uint32_t enc_mov_16b(uint32_t rd, uint32_t rn) { return 0x4EA01C00u | (rn << 16) | (rn << 5) | rd; }
static uint32_t enc_sha3(uint32_t opc, uint32_t rd, uint32_t rn, uint32_t rm) {
  return 0x5E000000u | (rm << 16) | (opc << 12) | (rn << 5) | rd;
}
static uint32_t enc_sha2(uint32_t opc, uint32_t rd, uint32_t rn) { return 0x5E280800u | (opc << 12) | (rn << 5) | rd; }

#define INSN_LD1X2_4S_V0_X2 0x4C40A840u    /* ld1 {v0.4s, v1.4s}, [x2] */
#define INSN_LD1X4_4S_V4_X3 0x4C402864u    /* ld1 {v4.4s-v7.4s}, [x3] */
#define INSN_ADD_V0_V0_V2_4S 0x4EA28400u   /* add v0.4s, v0.4s, v2.4s */
#define INSN_ADD_V1_V1_V3_4S 0x4EA38421u   /* add v1.4s, v1.4s, v3.4s */
#define INSN_MOV_V2_V0 0x4EA01C02u         /* mov v2.16b, v0.16b */
#define INSN_MOV_V3_V1 0x4EA11C23u         /* mov v3.16b, v1.16b */
#define INSN_ST1X2_4S_V0_X2 0x4C00A840u    /* st1 {v0.4s, v1.4s}, [x2] */
#define SHA_OPC_SHA256H 4u                 /* opcode fields from the encoding tables */
#define SHA_OPC_SHA256H2 5u
#define SHA_OPC_SHA256SU1 6u
#define SHA_OPC_SHA256SU0 2u
#define SHA_WK 17u                         /* v17: message words plus constants */
#define SHA_K 16u                          /* v16: four round constants */
#define SHA_ABCD_COPY 18u                  /* v18: abcd before SHA256H */
#define SHA_MSG 4u                         /* v4-v7: the message schedule */
#define SHA_ROUND_GROUPS 16u
#define SHA_SCHEDULE_GROUPS 12u
#define SHA_CODE_MAX 128u
#define SHA_K_TABLE (HARNESS_DATA_BASE + 0x400)
#define SHA_STATE (HARNESS_DATA_BASE + 0x600)
#define SHA_MESSAGE (HARNESS_DATA_BASE + 0x700)

/* One SHA-256 block of "abc" computed entirely by guest SHA256H, SHA256H2,
 * SHA256SU0 and SHA256SU1, as library code does it; the digest is FIPS 180-4's. */
static void test_crypto_sha256_abc(void) {
  static const uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  static const uint32_t h0[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  /* The padded message as big-endian words, stored as words (no REV32 needed). */
  static const uint32_t message[16] = {0x61626380u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x18u};
  static const uint32_t digest[8] = {0xba7816bfu, 0x8f01cfeau, 0x414140deu, 0x5dae2223u,
                                     0xb00361a3u, 0x96177a9cu, 0xb410ff61u, 0xf20015adu};
  uint32_t code[SHA_CODE_MAX];
  size_t n = 0;
  code[n++] = INSN_LD1X2_4S_V0_X2;
  code[n++] = INSN_LD1X4_4S_V4_X3;
  code[n++] = INSN_MOV_V2_V0;
  code[n++] = INSN_MOV_V3_V1;
  for (uint32_t r = 0; r < SHA_ROUND_GROUPS; r++) {
    const uint32_t w = SHA_MSG + r % 4u;
    code[n++] = enc_ld1_4s_post16(SHA_K, 1);
    code[n++] = enc_add_4s(SHA_WK, w, SHA_K);
    code[n++] = enc_mov_16b(SHA_ABCD_COPY, 0);
    code[n++] = enc_sha3(SHA_OPC_SHA256H, 0, 1, SHA_WK);
    code[n++] = enc_sha3(SHA_OPC_SHA256H2, 1, SHA_ABCD_COPY, SHA_WK);
    if (r < SHA_SCHEDULE_GROUPS) {
      code[n++] = enc_sha2(SHA_OPC_SHA256SU0, w, SHA_MSG + (r + 1u) % 4u);
      code[n++] = enc_sha3(SHA_OPC_SHA256SU1, w, SHA_MSG + (r + 2u) % 4u, SHA_MSG + (r + 3u) % 4u);
    }
  }
  code[n++] = INSN_ADD_V0_V0_V2_4S;
  code[n++] = INSN_ADD_V1_V1_V3_4S;
  code[n++] = INSN_ST1X2_4S_V0_X2;
  code[n++] = INSN_SVC_1;
  CHECK(n <= SHA_CODE_MAX);
  load(code, n);
  CHECK_OK(vmm_write_block(h.vmm, SHA_K_TABLE, k, sizeof(k)));
  CHECK_OK(vmm_write_block(h.vmm, SHA_STATE, h0, sizeof(h0)));
  CHECK_OK(vmm_write_block(h.vmm, SHA_MESSAGE, message, sizeof(message)));
  h.regs->x[1] = SHA_K_TABLE;
  h.regs->x[2] = SHA_STATE;
  h.regs->x[3] = SHA_MESSAGE;
  run_to_svc();
  uint32_t out[8];
  CHECK_OK(vmm_read_block(h.vmm, SHA_STATE, out, sizeof(out)));
  CHECK(memcmp(out, digest, sizeof(out)) == 0);
  CHECK(h.regs->x[1] == SHA_K_TABLE + sizeof(k)); /* every constant consumed */
}

#define INSN_LD1_16B_V0_X1 0x4C407020u     /* ld1 {v0.16b}, [x1] */
#define INSN_LD1X4_16B_V16_X2P 0x4CDF2050u /* ld1 {v16.16b-v19.16b}, [x2], #64 */
#define INSN_LD1X4_16B_V20_X2P 0x4CDF2054u /* ld1 {v20.16b-v23.16b}, [x2], #64 */
#define INSN_LD1X3_16B_V24_X2 0x4C406058u  /* ld1 {v24.16b-v26.16b}, [x2] */
#define INSN_AESMC_V0_V0 0x4E286800u       /* aesmc v0.16b, v0.16b */
#define INSN_AESE_V0_BASE 0x4E284A00u      /* aese v0.16b, v16.16b; + (k << 5) for v(16 + k) */
#define INSN_EOR_V0_V0_V26 0x6E3A1C00u     /* eor v0.16b, v0.16b, v26.16b */
#define INSN_ST1_16B_V0_X3 0x4C007060u     /* st1 {v0.16b}, [x3] */
#define AES128_ROUNDS 10u
#define AES_KEYS (HARNESS_DATA_BASE + 0x400)
#define AES_BLOCK_IN (HARNESS_DATA_BASE + 0x600)
#define AES_BLOCK_OUT (HARNESS_DATA_BASE + 0x700)

/* The FIPS-197 Appendix C.1 known answer, run forward with guest AESE and
 * AESMC. The round keys are the standard's own expansion of key 00..0F, given
 * as data: Voland implements the instructions, never a key schedule. */
static void test_crypto_aes128_known_answer(void) {
  static const uint8_t round_keys[AES128_ROUNDS + 1u][16] = {
    {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F},
    {0xD6, 0xAA, 0x74, 0xFD, 0xD2, 0xAF, 0x72, 0xFA, 0xDA, 0xA6, 0x78, 0xF1, 0xD6, 0xAB, 0x76, 0xFE},
    {0xB6, 0x92, 0xCF, 0x0B, 0x64, 0x3D, 0xBD, 0xF1, 0xBE, 0x9B, 0xC5, 0x00, 0x68, 0x30, 0xB3, 0xFE},
    {0xB6, 0xFF, 0x74, 0x4E, 0xD2, 0xC2, 0xC9, 0xBF, 0x6C, 0x59, 0x0C, 0xBF, 0x04, 0x69, 0xBF, 0x41},
    {0x47, 0xF7, 0xF7, 0xBC, 0x95, 0x35, 0x3E, 0x03, 0xF9, 0x6C, 0x32, 0xBC, 0xFD, 0x05, 0x8D, 0xFD},
    {0x3C, 0xAA, 0xA3, 0xE8, 0xA9, 0x9F, 0x9D, 0xEB, 0x50, 0xF3, 0xAF, 0x57, 0xAD, 0xF6, 0x22, 0xAA},
    {0x5E, 0x39, 0x0F, 0x7D, 0xF7, 0xA6, 0x92, 0x96, 0xA7, 0x55, 0x3D, 0xC1, 0x0A, 0xA3, 0x1F, 0x6B},
    {0x14, 0xF9, 0x70, 0x1A, 0xE3, 0x5F, 0xE2, 0x8C, 0x44, 0x0A, 0xDF, 0x4D, 0x4E, 0xA9, 0xC0, 0x26},
    {0x47, 0x43, 0x87, 0x35, 0xA4, 0x1C, 0x65, 0xB9, 0xE0, 0x16, 0xBA, 0xF4, 0xAE, 0xBF, 0x7A, 0xD2},
    {0x54, 0x99, 0x32, 0xD1, 0xF0, 0x85, 0x57, 0x68, 0x10, 0x93, 0xED, 0x9C, 0xBE, 0x2C, 0x97, 0x4E},
    {0x13, 0x11, 0x1D, 0x7F, 0xE3, 0x94, 0x4A, 0x17, 0xF3, 0x07, 0xA7, 0x8B, 0x4D, 0x2B, 0x30, 0xC5},
  };
  static const uint8_t plaintext[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                        0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
  static const uint8_t ciphertext[16] = {0x69, 0xC4, 0xE0, 0xD8, 0x6A, 0x7B, 0x04, 0x30,
                                         0xD8, 0xCD, 0xB7, 0x80, 0x70, 0xB4, 0xC5, 0x5A};
  uint32_t code[32];
  size_t n = 0;
  code[n++] = INSN_LD1_16B_V0_X1;
  code[n++] = INSN_LD1X4_16B_V16_X2P;
  code[n++] = INSN_LD1X4_16B_V20_X2P;
  code[n++] = INSN_LD1X3_16B_V24_X2;
  for (uint32_t r = 0; r + 1u < AES128_ROUNDS; r++) {
    code[n++] = INSN_AESE_V0_BASE | (r << 5);
    code[n++] = INSN_AESMC_V0_V0;
  }
  code[n++] = INSN_AESE_V0_BASE | ((AES128_ROUNDS - 1u) << 5); /* the last round has no MixColumns */
  code[n++] = INSN_EOR_V0_V0_V26;
  code[n++] = INSN_ST1_16B_V0_X3;
  code[n++] = INSN_SVC_1;
  load(code, n);
  CHECK_OK(vmm_write_block(h.vmm, AES_KEYS, round_keys, sizeof(round_keys)));
  CHECK_OK(vmm_write_block(h.vmm, AES_BLOCK_IN, plaintext, sizeof(plaintext)));
  h.regs->x[1] = AES_BLOCK_IN;
  h.regs->x[2] = AES_KEYS;
  h.regs->x[3] = AES_BLOCK_OUT;
  run_to_svc();
  uint8_t out[16];
  CHECK_OK(vmm_read_block(h.vmm, AES_BLOCK_OUT, out, sizeof(out)));
  CHECK(memcmp(out, ciphertext, sizeof(out)) == 0);
}

#define INSN_LDRB_W3_X1_POST1 0x38401423u  /* ldrb w3, [x1], #1 */
#define INSN_CRC32B_W0_W0_W3 0x1AC34000u   /* crc32b w0, w0, w3 */
#define INSN_SUBS_X2_X2_1 0xF1000442u      /* subs x2, x2, #1 */
#define INSN_BNE_BACK_12 0x54FFFFA1u       /* b.ne .-12 */
#define INSN_MVN_W0_W0 0x2A2003E0u         /* mvn w0, w0 */
#define INSN_LDR_X3_X4_POST8 0xF8408483u   /* ldr x3, [x4], #8 */
#define INSN_CRC32CX_W5_W5_X3 0x9AC35CA5u  /* crc32cx w5, w5, x3 */
#define INSN_LDRB_W3_X4 0x39400083u        /* ldrb w3, [x4] */
#define INSN_CRC32CB_W5_W5_W3 0x1AC350A5u  /* crc32cb w5, w5, w3 */
#define INSN_MVN_W5_W5 0x2A2503E5u         /* mvn w5, w5 */
#define CRC_TEXT (HARNESS_DATA_BASE + 0x400)
#define CRC_CHECK_INPUT "123456789"
#define CRC_CHECK_LENGTH 9u
#define CRC32_CHECK 0xCBF43926u   /* CRC-32 (zlib) of "123456789" */
#define CRC32C_CHECK 0xE3069283u  /* CRC-32C of "123456789" */

/* CRC-32 one byte at a time in a loop, and CRC-32C eight bytes then one, over
 * "123456789", with the pre- and post-inversion done by guest code. */
static void test_crypto_crc_check_values(void) {
  const uint32_t code[] = {INSN_LDRB_W3_X1_POST1, INSN_CRC32B_W0_W0_W3, INSN_SUBS_X2_X2_1, INSN_BNE_BACK_12,
                           INSN_MVN_W0_W0,        INSN_LDR_X3_X4_POST8, INSN_CRC32CX_W5_W5_X3, INSN_LDRB_W3_X4,
                           INSN_CRC32CB_W5_W5_W3, INSN_MVN_W5_W5,       INSN_SVC_1};
  load(code, sizeof(code) / sizeof(code[0]));
  CHECK_OK(vmm_write_block(h.vmm, CRC_TEXT, CRC_CHECK_INPUT, CRC_CHECK_LENGTH));
  h.regs->x[0] = 0xFFFFFFFFFFFFFFFFull; /* bits 63:32 must not leak into the W result */
  h.regs->x[1] = CRC_TEXT;
  h.regs->x[2] = CRC_CHECK_LENGTH;
  h.regs->x[4] = CRC_TEXT;
  h.regs->x[5] = 0xFFFFFFFFu;
  run_to_svc();
  CHECK(h.regs->x[0] == CRC32_CHECK);
  CHECK(h.regs->x[5] == CRC32C_CHECK);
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
  test_exclusive_increment_loop();
  test_store_exclusive_needs_the_monitor();
  test_store_exclusive_to_another_address_fails();
  test_clrex_closes_the_monitor();
  test_monitor_lifetime();
  test_exclusive_window_is_not_preempted();
  test_exclusive_grace_cap();
  test_exclusive_alignment_faults();
  test_store_exclusive_memory_faults();
  test_exclusive_pair();
  test_thread_pointer_registers();
  test_nzcv_accessors();
  test_virtual_time();
  test_vector_register_accessors();
  test_vector_faults_are_precise();
  test_vector_page_crossing();
  test_vstruct_faults_are_precise();
  test_vstruct_rgba_planes();
  test_vstruct_copy_loop();
  test_vector_copy_loop();
  test_vector_fmov_round_trip();
  test_fp_accumulate_loop();
  test_fp_conversion_chain();
  test_simd_byte_search();
  test_simd_popcount();
  test_simd_fp_newton();
  test_simd_fp_dot();
  test_simd_saturating_mix();
  test_simd_table_shuffle();
  test_simd_long_dot();
  test_crypto_sha256_abc();
  test_crypto_aes128_known_answer();
  test_crypto_crc_check_values();
  test_vector_pair_same_register();
  test_backend_identity();
  harness_destroy(&h);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
