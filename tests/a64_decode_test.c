/**
 * Tests for the generated A64 decoder (core/cpu/a64, WASM_JIT.md J3).
 *
 *   1. Decode expectations: LLVM-assembled words and the record each must
 *      produce (a64_decode_cases.inc).
 *   2. Per-form metadata: the J3 table facts the JIT will rely on.
 *   3. Unallocated and not-yet-decoded encodings are rejected.
 *   4. Totality: pseudo-random words either decode to a coherent record or
 *      are rejected; the decoder never traps.
 *   5. The bitmask-immediate expansion against known encodings.
 *   6. The FMOV immediate expansion (VFPExpandImm) against known values.
 */
#define CHECK_NAME "a64_decode_test"
#include "check.h"

#include <inttypes.h>

#include "cpu/a64/decode_support.h"
#include "cpu/a64/decoder.h"
#include "cpu/cpu.h"

typedef struct Decode_Case {
  const char *text;
  uint32_t word;
  A64_Op op;
  uint8_t rd, rn, rm, ra;
  uint16_t aux;
  uint64_t imm;
} Decode_Case;

static const Decode_Case DECODE_CASES[] = {
#include "a64_decode_cases.inc"
};

static void fail_case(const Decode_Case *test, const char *what, uint64_t got, uint64_t want) {
  fprintf(stderr, "[" CHECK_NAME "] FAIL `%s` (0x%08X): %s: got 0x%" PRIx64 ", want 0x%" PRIx64 "\n",
          test->text, test->word, what, got, want);
  exit(1);
}

static void test_decode_cases(void) {
  const size_t count = sizeof(DECODE_CASES) / sizeof(DECODE_CASES[0]);
  CHECK(count > 80);
  for (size_t i = 0; i < count; i++) {
    const Decode_Case *test = &DECODE_CASES[i];
    A64_Insn insn;
    if (!a64_decode(test->word, &insn)) fail_case(test, "decoded", 0, 1);
    if (insn.op != test->op) {
      fprintf(stderr, "[" CHECK_NAME "] FAIL `%s`: decoded as %s, want %s\n", test->text,
              a64_op_name(insn.op), a64_op_name((uint16_t)test->op));
      exit(1);
    }
    if (insn.rd != test->rd) fail_case(test, "rd", insn.rd, test->rd);
    if (insn.rn != test->rn) fail_case(test, "rn", insn.rn, test->rn);
    if (insn.rm != test->rm) fail_case(test, "rm", insn.rm, test->rm);
    if (insn.ra != test->ra) fail_case(test, "ra", insn.ra, test->ra);
    if (insn.aux != test->aux) fail_case(test, "aux", insn.aux, test->aux);
    if (insn.imm != test->imm) fail_case(test, "imm", insn.imm, test->imm);
  }
}

static const A64_Op_Info *info_of(A64_Op op) { return a64_op_info((uint16_t)op); }

static void test_metadata(void) {
  /* Flags and register classes. Rd = 31 is SP only where the form says so. */
  const A64_Op_Info *add = info_of(A64_OP_ADD_IMM_X);
  CHECK(add->datasize == 64 && add->kind == A64_KIND_SEQ);
  CHECK(add->flags_written == 0 && add->flags_read == 0);
  CHECK(add->gpr_reads == A64_GPR_RN && add->gpr_writes == A64_GPR_RD);
  CHECK(add->sp_operands == (A64_GPR_RD | A64_GPR_RN));

  const A64_Op_Info *adds = info_of(A64_OP_ADDS_IMM_W);
  CHECK(adds->datasize == 32);
  CHECK(adds->flags_written == (A64_FLAG_N | A64_FLAG_Z | A64_FLAG_C | A64_FLAG_V));
  CHECK(adds->sp_operands == A64_GPR_RN); /* ADDS writes XZR, not SP */

  CHECK(info_of(A64_OP_ADC_X)->flags_read == A64_FLAG_C);
  CHECK(info_of(A64_OP_ADCS_X)->flags_written == (A64_FLAG_N | A64_FLAG_Z | A64_FLAG_C | A64_FLAG_V));
  CHECK(info_of(A64_OP_CSEL_X)->flags_read == (A64_FLAG_N | A64_FLAG_Z | A64_FLAG_C | A64_FLAG_V));
  CHECK(info_of(A64_OP_CCMP_REG_X)->flags_read != 0 && info_of(A64_OP_CCMP_REG_X)->flags_written != 0);
  CHECK(info_of(A64_OP_ANDS_IMM_X)->flags_written != 0 && info_of(A64_OP_AND_IMM_X)->flags_written == 0);
  CHECK(info_of(A64_OP_MOVK_X)->gpr_reads == A64_GPR_RD); /* MOVK keeps the other bits */
  CHECK(info_of(A64_OP_MOVZ_X)->gpr_reads == 0);

  /* Block structure (J4). */
  CHECK(info_of(A64_OP_B)->kind == A64_KIND_B);
  CHECK(info_of(A64_OP_B_COND)->kind == A64_KIND_BCOND && info_of(A64_OP_B_COND)->flags_read != 0);
  CHECK(info_of(A64_OP_CBZ_X)->kind == A64_KIND_BCOND && info_of(A64_OP_TBZ)->kind == A64_KIND_BCOND);
  CHECK(info_of(A64_OP_BL)->kind == A64_KIND_CALL && info_of(A64_OP_BL)->implicit_writes == A64_IMPLICIT_X30);
  CHECK(info_of(A64_OP_BLR)->kind == A64_KIND_CALL_INDIRECT &&
        info_of(A64_OP_BLR)->implicit_writes == A64_IMPLICIT_X30);
  CHECK(info_of(A64_OP_BR)->kind == A64_KIND_INDIRECT && info_of(A64_OP_RET)->kind == A64_KIND_INDIRECT);
  CHECK(info_of(A64_OP_RET)->implicit_writes == 0);
  CHECK(info_of(A64_OP_SVC)->kind == A64_KIND_SVC && info_of(A64_OP_BRK)->kind == A64_KIND_EXC);
  CHECK(info_of(A64_OP_YIELD)->kind == A64_KIND_WAIT && info_of(A64_OP_WFE)->kind == A64_KIND_WAIT &&
        info_of(A64_OP_WFI)->kind == A64_KIND_WAIT);
  CHECK(info_of(A64_OP_NOP)->kind == A64_KIND_SEQ && info_of(A64_OP_HINT)->kind == A64_KIND_SEQ);
  CHECK(info_of(A64_OP_DMB)->kind == A64_KIND_BARRIER && info_of(A64_OP_ISB)->kind == A64_KIND_BARRIER);
  CHECK(info_of(A64_OP_MRS)->kind == A64_KIND_SYS && info_of(A64_OP_SYS)->kind == A64_KIND_SYS);

  /* Memory access shape (softmmu lowering, precise faults). */
  const A64_Op_Info *ldr = info_of(A64_OP_LDRX_UIMM);
  CHECK(ldr->mem_kind == A64_MEM_LOAD && ldr->mem_bytes == 8 && ldr->mem_count == 1);
  CHECK(ldr->gpr_writes == A64_GPR_RD && ldr->gpr_reads == A64_GPR_RN && ldr->sp_operands == A64_GPR_RN);
  const A64_Op_Info *strb = info_of(A64_OP_STRB_UIMM);
  CHECK(strb->mem_kind == A64_MEM_STORE && strb->mem_bytes == 1);
  CHECK(strb->gpr_reads == (A64_GPR_RD | A64_GPR_RN) && strb->gpr_writes == 0);
  const A64_Op_Info *ldp_pre = info_of(A64_OP_LDPX_PRE);
  CHECK(ldp_pre->mem_kind == A64_MEM_LOAD && ldp_pre->mem_bytes == 8 && ldp_pre->mem_count == 2);
  CHECK(ldp_pre->gpr_writes == (A64_GPR_RD | A64_GPR_RA | A64_GPR_RN)); /* writeback */
  CHECK(info_of(A64_OP_LDRX_REG)->gpr_reads == (A64_GPR_RN | A64_GPR_RM));
  CHECK(info_of(A64_OP_LDRSW_UIMM)->mem_bytes == 4 && info_of(A64_OP_LDRSW_UIMM)->datasize == 64);
  CHECK(info_of(A64_OP_PRFM_UIMM)->mem_kind == A64_MEM_NONE); /* prefetch never accesses memory */
  /* Non-temporal pairs: a pair access with no writeback. */
  const A64_Op_Info *ldnp = info_of(A64_OP_LDNPX);
  CHECK(ldnp->family == A64_FAMILY_LDST_PAIR && ldnp->mem_kind == A64_MEM_LOAD);
  CHECK(ldnp->mem_bytes == 8 && ldnp->mem_count == 2 && ldnp->datasize == 64);
  CHECK(ldnp->gpr_writes == (A64_GPR_RD | A64_GPR_RA) && ldnp->gpr_reads == A64_GPR_RN);
  CHECK(info_of(A64_OP_STNPW)->gpr_reads == (A64_GPR_RD | A64_GPR_RA | A64_GPR_RN));
  CHECK(info_of(A64_OP_STNPW)->gpr_writes == 0 && info_of(A64_OP_STNPW)->mem_bytes == 4);
  /* Cryptographic Extension and CRC32. AESE/AESD and every three-register
   * SHA form read Vd; AESMC/AESIMC and SHA1H do not. SHA1H writes a scalar
   * S result. CRC32 reads Wn and Rm and writes Wd (zero register, not SP). */
  CHECK(info_of(A64_OP_AESE)->vec_reads == (A64_VEC_RD | A64_VEC_RN));
  CHECK(info_of(A64_OP_AESD)->vec_reads == (A64_VEC_RD | A64_VEC_RN));
  CHECK(info_of(A64_OP_AESMC)->vec_reads == A64_VEC_RN && info_of(A64_OP_AESIMC)->vec_reads == A64_VEC_RN);
  CHECK(info_of(A64_OP_AESE)->family == A64_FAMILY_CRYPTO_AES && info_of(A64_OP_AESE)->datasize == 128);
  static const A64_Op sha3_ops[] = {A64_OP_SHA1C, A64_OP_SHA1P, A64_OP_SHA1M, A64_OP_SHA1SU0,
                                    A64_OP_SHA256H, A64_OP_SHA256H2, A64_OP_SHA256SU1};
  for (size_t i = 0; i < sizeof(sha3_ops) / sizeof(sha3_ops[0]); i++) {
    const A64_Op_Info *sha = info_of(sha3_ops[i]);
    CHECK(sha->family == A64_FAMILY_CRYPTO_SHA3 && sha->datasize == 128);
    CHECK(sha->vec_reads == (A64_VEC_RD | A64_VEC_RN | A64_VEC_RM) && sha->vec_writes == A64_VEC_RD);
    CHECK(sha->gpr_reads == 0 && sha->gpr_writes == 0 && sha->jit_tier == 0);
  }
  CHECK(info_of(A64_OP_SHA1H)->vec_reads == A64_VEC_RN && info_of(A64_OP_SHA1H)->datasize == 32);
  CHECK(info_of(A64_OP_SHA1SU1)->vec_reads == (A64_VEC_RD | A64_VEC_RN));
  CHECK(info_of(A64_OP_SHA256SU0)->vec_reads == (A64_VEC_RD | A64_VEC_RN));
  CHECK(info_of(A64_OP_SHA256SU0)->family == A64_FAMILY_CRYPTO_SHA2);
  CHECK(info_of(A64_OP_PMULL_1Q_V128)->family == A64_FAMILY_VEC_ARITH3_DIFF);
  CHECK(info_of(A64_OP_PMULL_1Q_V64)->vec_reads == (A64_VEC_RN | A64_VEC_RM));
  static const A64_Op crc_ops[] = {A64_OP_CRC32B, A64_OP_CRC32H, A64_OP_CRC32W, A64_OP_CRC32X,
                                   A64_OP_CRC32CB, A64_OP_CRC32CH, A64_OP_CRC32CW, A64_OP_CRC32CX};
  for (size_t i = 0; i < sizeof(crc_ops) / sizeof(crc_ops[0]); i++) {
    const A64_Op_Info *crc = info_of(crc_ops[i]);
    CHECK(crc->family == A64_FAMILY_CRC32 && crc->datasize == 32 && crc->sp_operands == 0);
    CHECK(crc->gpr_reads == (A64_GPR_RN | A64_GPR_RM) && crc->gpr_writes == A64_GPR_RD);
    CHECK(crc->vec_reads == 0 && crc->vec_writes == 0 && crc->mem_kind == A64_MEM_NONE);
  }

  /* LDTR/STTR run as the unscaled offset at EL0: same metadata as LDUR/STUR. */
  const A64_Op_Info *ldtrsw = info_of(A64_OP_LDRSW_UNPRIV);
  const A64_Op_Info *ldursw = info_of(A64_OP_LDRSW_UNSC);
  CHECK(ldtrsw->family == ldursw->family && ldtrsw->mem_kind == ldursw->mem_kind);
  CHECK(ldtrsw->mem_bytes == 4 && ldtrsw->datasize == 64);
  CHECK(ldtrsw->gpr_reads == ldursw->gpr_reads && ldtrsw->gpr_writes == ldursw->gpr_writes);
  const A64_Op_Info *sttrh = info_of(A64_OP_STRH_UNPRIV);
  CHECK(sttrh->mem_kind == A64_MEM_STORE && sttrh->mem_bytes == 2);
  CHECK(sttrh->gpr_reads == info_of(A64_OP_STRH_UNSC)->gpr_reads && sttrh->gpr_writes == 0);
  const A64_Op_Info *ldnp_q = info_of(A64_OP_LDNP_Q);
  CHECK(ldnp_q->family == A64_FAMILY_LDST_VEC_PAIR && ldnp_q->mem_bytes == 16 && ldnp_q->mem_count == 2);
  CHECK(ldnp_q->vec_writes == (A64_VEC_RD | A64_VEC_RA) && ldnp_q->gpr_writes == 0);
  CHECK(info_of(A64_OP_STNP_S)->vec_reads == (A64_VEC_RD | A64_VEC_RA));

  /* SIMD&FP transfers (FP-1): Vt is a vector register, the base a GPR. */
  const A64_Op_Info *str_q = info_of(A64_OP_STR_Q_UIMM);
  CHECK(str_q->mem_kind == A64_MEM_STORE && str_q->mem_bytes == 16 && str_q->mem_count == 1);
  CHECK(str_q->datasize == 128 && str_q->family == A64_FAMILY_LDST_VEC_SINGLE);
  CHECK(str_q->gpr_reads == A64_GPR_RN && str_q->gpr_writes == 0 && str_q->sp_operands == A64_GPR_RN);
  CHECK(str_q->vec_reads == A64_VEC_RD && str_q->vec_writes == 0);
  const A64_Op_Info *ldr_d_pre = info_of(A64_OP_LDR_D_PRE);
  CHECK(ldr_d_pre->gpr_reads == A64_GPR_RN && ldr_d_pre->gpr_writes == A64_GPR_RN); /* writeback */
  CHECK(ldr_d_pre->vec_reads == 0 && ldr_d_pre->vec_writes == A64_VEC_RD && ldr_d_pre->mem_bytes == 8);
  CHECK(info_of(A64_OP_LDR_B_UIMM)->mem_bytes == 1 && info_of(A64_OP_LDR_B_UIMM)->datasize == 8);
  CHECK(info_of(A64_OP_LDR_S_REG)->gpr_reads == (A64_GPR_RN | A64_GPR_RM));
  const A64_Op_Info *ldp_q = info_of(A64_OP_LDP_Q_POST);
  CHECK(ldp_q->mem_kind == A64_MEM_LOAD && ldp_q->mem_bytes == 16 && ldp_q->mem_count == 2);
  CHECK(ldp_q->vec_writes == (A64_VEC_RD | A64_VEC_RA) && ldp_q->gpr_writes == A64_GPR_RN);
  CHECK(info_of(A64_OP_STP_S_OFF)->vec_reads == (A64_VEC_RD | A64_VEC_RA));
  CHECK(info_of(A64_OP_STP_S_OFF)->gpr_writes == 0 && info_of(A64_OP_STP_S_OFF)->mem_bytes == 4);
  const A64_Op_Info *lit_q = info_of(A64_OP_LDR_LIT_Q);
  CHECK(lit_q->gpr_reads == 0 && lit_q->vec_writes == A64_VEC_RD && lit_q->mem_bytes == 16);
  /* FMOV: register classes per direction; D[1] keeps the lower half, so it reads Vd. */
  const A64_Op_Info *to_gpr = info_of(A64_OP_FMOV_TO_GPR_X_D);
  CHECK(to_gpr->gpr_writes == A64_GPR_RD && to_gpr->vec_reads == A64_VEC_RN && to_gpr->sp_operands == 0);
  CHECK(to_gpr->gpr_reads == 0 && to_gpr->vec_writes == 0 && to_gpr->datasize == 64);
  const A64_Op_Info *to_d1 = info_of(A64_OP_FMOV_FROM_GPR_X_D1);
  CHECK(to_d1->gpr_reads == A64_GPR_RN && to_d1->vec_reads == A64_VEC_RD && to_d1->vec_writes == A64_VEC_RD);
  CHECK(info_of(A64_OP_FMOV_FROM_GPR_X_D)->vec_reads == 0); /* a full scalar write */
  CHECK(info_of(A64_OP_FMOV_REG_S)->vec_reads == A64_VEC_RN && info_of(A64_OP_FMOV_REG_S)->datasize == 32);
  CHECK(info_of(A64_OP_FMOV_IMM_D)->vec_reads == 0 && info_of(A64_OP_FMOV_IMM_D)->vec_writes == A64_VEC_RD);
  CHECK(info_of(A64_OP_FMOV_IMM_D)->mem_kind == A64_MEM_NONE);
  /* Integer forms name no vector register. */
  CHECK(info_of(A64_OP_LDRX_UIMM)->vec_reads == 0 && info_of(A64_OP_LDRX_UIMM)->vec_writes == 0);
  CHECK(info_of(A64_OP_ADD_IMM_X)->vec_reads == 0 && info_of(A64_OP_ADD_IMM_X)->vec_writes == 0);

  /* FP-2 metadata. */
  const A64_Op_Info *fadd_d = info_of(A64_OP_FADD_D);
  CHECK(fadd_d->family == A64_FAMILY_FP_ARITH2 && fadd_d->datasize == 64);
  CHECK(fadd_d->vec_reads == (A64_VEC_RN | A64_VEC_RM) && fadd_d->vec_writes == A64_VEC_RD);
  CHECK(fadd_d->gpr_reads == 0 && fadd_d->gpr_writes == 0 && fadd_d->flags_written == 0);
  CHECK(fadd_d->fp_mode_dependent == 1 && fadd_d->mem_kind == A64_MEM_NONE);
  CHECK(info_of(A64_OP_FABS_S)->fp_mode_dependent == 0 && info_of(A64_OP_FNEG_D)->fp_mode_dependent == 0);
  CHECK(info_of(A64_OP_FSQRT_D)->fp_mode_dependent == 1 && info_of(A64_OP_FSQRT_D)->vec_reads == A64_VEC_RN);
  CHECK(info_of(A64_OP_FMADD_S)->vec_reads == (A64_VEC_RN | A64_VEC_RM | A64_VEC_RA));
  CHECK(info_of(A64_OP_FNMSUB_D)->vec_writes == A64_VEC_RD && info_of(A64_OP_FNMSUB_D)->datasize == 64);
  const A64_Op_Info *fcmp_s = info_of(A64_OP_FCMP_S);
  CHECK(fcmp_s->vec_reads == (A64_VEC_RN | A64_VEC_RM) && fcmp_s->vec_writes == 0);
  CHECK(fcmp_s->flags_written == (A64_FLAG_N | A64_FLAG_Z | A64_FLAG_C | A64_FLAG_V) && fcmp_s->flags_read == 0);
  CHECK(info_of(A64_OP_FCMPE_ZERO_D)->vec_reads == A64_VEC_RN && info_of(A64_OP_FCMPE_ZERO_D)->fp_mode_dependent == 1);
  CHECK(info_of(A64_OP_FCCMP_D)->flags_read == 0xFu && info_of(A64_OP_FCCMP_D)->flags_written == 0xFu);
  const A64_Op_Info *fcsel_s = info_of(A64_OP_FCSEL_S);
  CHECK(fcsel_s->flags_read == 0xFu && fcsel_s->flags_written == 0 && fcsel_s->fp_mode_dependent == 0);
  CHECK(fcsel_s->vec_reads == (A64_VEC_RN | A64_VEC_RM) && fcsel_s->vec_writes == A64_VEC_RD);
  /* FP-3: datasize is the FP width; GPR fields read or write the zero register, never SP. */
  const A64_Op_Info *fcvt_h_d = info_of(A64_OP_FCVT_H_D);
  CHECK(fcvt_h_d->datasize == 16 && fcvt_h_d->vec_reads == A64_VEC_RN && fcvt_h_d->vec_writes == A64_VEC_RD);
  CHECK(fcvt_h_d->fp_mode_dependent == 1 && fcvt_h_d->gpr_reads == 0 && fcvt_h_d->gpr_writes == 0);
  CHECK(info_of(A64_OP_FCVT_D_H)->datasize == 64);
  CHECK(info_of(A64_OP_FRINTX_D)->fp_mode_dependent == 1 && info_of(A64_OP_FRINTX_D)->datasize == 64);
  const A64_Op_Info *fcvtzs = info_of(A64_OP_FCVTZS_X_S);
  CHECK(fcvtzs->datasize == 32 && fcvtzs->vec_reads == A64_VEC_RN && fcvtzs->vec_writes == 0);
  CHECK(fcvtzs->gpr_writes == A64_GPR_RD && fcvtzs->gpr_reads == 0 && fcvtzs->sp_operands == 0);
  CHECK(fcvtzs->fp_mode_dependent == 0 && info_of(A64_OP_FCVTZU_FIX_W_D)->fp_mode_dependent == 0);
  CHECK(info_of(A64_OP_FCVTMS_W_D)->fp_mode_dependent == 1);
  const A64_Op_Info *scvtf = info_of(A64_OP_UCVTF_FIX_W_D);
  CHECK(scvtf->datasize == 64 && scvtf->gpr_reads == A64_GPR_RN && scvtf->gpr_writes == 0);
  CHECK(scvtf->vec_writes == A64_VEC_RD && scvtf->vec_reads == 0 && scvtf->sp_operands == 0);
  CHECK(scvtf->fp_mode_dependent == 1 && scvtf->flags_written == 0 && scvtf->mem_kind == A64_MEM_NONE);
  /* SIMD-1: register use per family. Forms that keep part of Vd read it. */
  CHECK(info_of(A64_OP_ADD_V128)->vec_reads == (A64_VEC_RN | A64_VEC_RM) && info_of(A64_OP_ADD_V64)->datasize == 64);
  CHECK(info_of(A64_OP_ADD_V128)->datasize == 128 && info_of(A64_OP_ADD_V128)->vec_writes == A64_VEC_RD);
  static const A64_Op reads_vd[] = {A64_OP_MLA_V64,     A64_OP_MLS_V128,     A64_OP_SABA_V64,   A64_OP_UABA_V128,
                                    A64_OP_BSL_V64,     A64_OP_BIT_V128,     A64_OP_BIF_V64,    A64_OP_SSRA_V128,
                                    A64_OP_USRA_V64,    A64_OP_SRSRA_V128,   A64_OP_URSRA_V64,  A64_OP_SRI_V128,
                                    A64_OP_SLI_V64,     A64_OP_XTN_V128,     A64_OP_SHRN_V128,  A64_OP_RSHRN_V128,
                                    A64_OP_INS_GPR,     A64_OP_INS_ELEM,     A64_OP_ORR32_LSL8_V64, A64_OP_BIC16_LSL0_V128};
  for (size_t i = 0; i < sizeof(reads_vd) / sizeof(reads_vd[0]); i++) {
    CHECK(info_of(reads_vd[i])->vec_reads & A64_VEC_RD);
  }
  static const A64_Op keeps_no_vd[] = {A64_OP_MUL_V128, A64_OP_XTN_V64, A64_OP_SHRN_V64, A64_OP_SSHLL_V128,
                                       A64_OP_MOVI32_LSL0_V128, A64_OP_MVNI_MSL8_V64, A64_OP_DUP_ELEM_V128,
                                       A64_OP_ADDV_V128, A64_OP_EXT_V64, A64_OP_ZIP2_V128};
  for (size_t i = 0; i < sizeof(keeps_no_vd) / sizeof(keeps_no_vd[0]); i++) {
    CHECK(!(info_of(keeps_no_vd[i])->vec_reads & A64_VEC_RD));
  }
  CHECK(info_of(A64_OP_DUP_GPR_V128)->gpr_reads == A64_GPR_RN && info_of(A64_OP_DUP_GPR_V128)->vec_reads == 0);
  CHECK(info_of(A64_OP_INS_GPR)->gpr_reads == A64_GPR_RN && info_of(A64_OP_INS_GPR)->datasize == 128);
  CHECK(info_of(A64_OP_UMOV_W)->gpr_writes == A64_GPR_RD && info_of(A64_OP_UMOV_W)->datasize == 32);
  CHECK(info_of(A64_OP_SMOV_X)->vec_reads == A64_VEC_RN && info_of(A64_OP_SMOV_X)->datasize == 64);
  for (uint32_t op = 1; op < A64_OP_COUNT; op++) {
    const A64_Op_Info *info = info_of((A64_Op)op);
    if (info->family < A64_FAMILY_VEC_ARITH3 || info->family > A64_FAMILY_VEC_EXT) continue;
    CHECK(info->sp_operands == 0 && info->flags_read == 0 && info->flags_written == 0);
    CHECK(info->mem_kind == A64_MEM_NONE && info->kind == A64_KIND_SEQ && !info->fp_mode_dependent);
    if (info->family == A64_FAMILY_VEC_MOV_TO_GPR) {
      CHECK(info->vec_writes == 0 && info->gpr_writes == A64_GPR_RD);
    } else {
      CHECK(info->vec_writes == A64_VEC_RD && info->gpr_writes == 0);
    }
  }
  /* SIMD-2: forms that accumulate or keep half of Vd read it; the rest do not. */
  static const A64_Op vfp_reads_vd[] = {A64_OP_FMLA_V2S,         A64_OP_FMLS_V2D,          A64_OP_FMLA_ELEM_V4S,
                                        A64_OP_FMLS_ELEM_SCALAR_D, A64_OP_FCVTN2_8H,       A64_OP_FCVTXN2_4S,
                                        A64_OP_FMLA_ELEM_V2D,      A64_OP_FCVTN2_4S};
  for (size_t i = 0; i < sizeof(vfp_reads_vd) / sizeof(vfp_reads_vd[0]); i++) {
    CHECK(info_of(vfp_reads_vd[i])->vec_reads & A64_VEC_RD);
  }
  static const A64_Op vfp_keeps_no_vd[] = {A64_OP_FADD_V4S,  A64_OP_FCVTN_4H,       A64_OP_FCVTL2_4S,
                                           A64_OP_FMUL_ELEM_V2D, A64_OP_FMAXNMV_V4S, A64_OP_FCVTXN_SCALAR,
                                           A64_OP_FRECPS_SCALAR_D, A64_OP_FADDP_SCALAR_S};
  for (size_t i = 0; i < sizeof(vfp_keeps_no_vd) / sizeof(vfp_keeps_no_vd[0]); i++) {
    CHECK(!(info_of(vfp_keeps_no_vd[i])->vec_reads & A64_VEC_RD));
  }
  CHECK(info_of(A64_OP_FMLA_ELEM_V4S)->vec_reads == (A64_VEC_RN | A64_VEC_RM | A64_VEC_RD));
  CHECK(info_of(A64_OP_FADD_V2S)->datasize == 64 && info_of(A64_OP_FADD_V2D)->datasize == 128);
  CHECK(info_of(A64_OP_FABD_SCALAR_S)->datasize == 32 && info_of(A64_OP_FCVTXN_SCALAR)->datasize == 32);
  CHECK(info_of(A64_OP_FADDP_SCALAR_D)->datasize == 128 && info_of(A64_OP_FCVTL2_2D)->datasize == 64);
  /* Only bit operations, the unsigned estimates and round-toward-zero
   * conversions ignore FPCR's mode bits. */
  static const A64_Op vfp_mode_free[] = {A64_OP_FABS_V2S, A64_OP_FNEG_V2D, A64_OP_URECPE_V4S, A64_OP_URSQRTE_V2S,
                                         A64_OP_FCVTZS_V4S, A64_OP_FCVTZU_SCALAR_D, A64_OP_FCVTZS_FIXED_V2D,
                                         A64_OP_FCVTZU_FIXED_SCALAR_S};
  for (size_t i = 0; i < sizeof(vfp_mode_free) / sizeof(vfp_mode_free[0]); i++) {
    CHECK(!info_of(vfp_mode_free[i])->fp_mode_dependent);
  }
  CHECK(info_of(A64_OP_FCVTNS_SCALAR_S)->fp_mode_dependent && info_of(A64_OP_SCVTF_FIXED_V2S)->fp_mode_dependent);
  CHECK(info_of(A64_OP_FRECPE_V4S)->fp_mode_dependent && info_of(A64_OP_FCVTL_4S)->fp_mode_dependent);
  for (uint32_t op = 1; op < A64_OP_COUNT; op++) {
    const A64_Op_Info *info = info_of((A64_Op)op);
    if (info->family < A64_FAMILY_VEC_FP_ARITH3 || info->family > A64_FAMILY_VEC_FP_ELEM) continue;
    CHECK(info->sp_operands == 0 && info->flags_read == 0 && info->flags_written == 0);
    CHECK(info->mem_kind == A64_MEM_NONE && info->kind == A64_KIND_SEQ);
    CHECK(info->gpr_reads == 0 && info->gpr_writes == 0);
    CHECK(info->vec_writes == A64_VEC_RD && (info->vec_reads & A64_VEC_RN));
    const bool two_sources = info->family == A64_FAMILY_VEC_FP_ARITH3 || info->family == A64_FAMILY_VEC_FP_ELEM;
    CHECK(((info->vec_reads & A64_VEC_RM) != 0) == two_sources);
  }
  /* Every FP-3 form: one FP operand and one result, no SP, no flags, no memory. */
  for (uint32_t op = 1; op < A64_OP_COUNT; op++) {
    const A64_Op_Info *info = info_of((A64_Op)op);
    const bool v_to_v = info->family == A64_FAMILY_FP_CVT_PREC || info->family == A64_FAMILY_FP_ROUND_INT;
    const bool to_int = info->family == A64_FAMILY_FP_TO_INT;
    const bool from_int = info->family == A64_FAMILY_FP_FROM_INT;
    if (!v_to_v && !to_int && !from_int) continue;
    CHECK(info->sp_operands == 0 && info->flags_read == 0 && info->flags_written == 0);
    CHECK(info->mem_kind == A64_MEM_NONE && info->kind == A64_KIND_SEQ);
    CHECK(info->vec_reads == (from_int ? 0u : A64_VEC_RN));
    CHECK(info->vec_writes == (to_int ? 0u : A64_VEC_RD));
    CHECK(info->gpr_reads == (from_int ? A64_GPR_RN : 0u));
    CHECK(info->gpr_writes == (to_int ? A64_GPR_RD : 0u));
  }

  /* Every SIMD-3 form: a register list (A64_VEC_LIST) of mem_count registers
   * from rd, a base that may be SP, a transfer of at most four Q registers;
   * post-index forms write the base back, by register forms read Rm. Lane
   * loads keep the other lanes, so they read the list too. */
  for (uint32_t op = 1; op < A64_OP_COUNT; op++) {
    const A64_Op_Info *info = info_of((A64_Op)op);
    const bool multi = info->family == A64_FAMILY_VEC_LDST_MULTI;
    const bool lane = info->family == A64_FAMILY_VEC_LDST_LANE;
    const bool repl = info->family == A64_FAMILY_VEC_LD_REPL;
    if (!multi && !lane && !repl) {
      CHECK(!((info->vec_reads | info->vec_writes) & A64_VEC_LIST));
      continue;
    }
    const bool load = info->mem_kind == A64_MEM_LOAD;
    CHECK(load || info->mem_kind == A64_MEM_STORE);
    CHECK(!repl || load);
    CHECK(info->mem_count >= 1 && info->mem_count <= 4);
    CHECK(info->mem_bytes * info->mem_count <= 4u * 16u);
    CHECK(multi ? (info->mem_bytes == 8 || info->mem_bytes == 16) : (info->mem_bytes <= 8));
    CHECK(info->sp_operands == A64_GPR_RN && (info->gpr_reads & A64_GPR_RN));
    CHECK((info->gpr_writes & ~A64_GPR_RN) == 0 && (info->gpr_reads & ~(A64_GPR_RN | A64_GPR_RM)) == 0);
    const uint8_t list = A64_VEC_RD | A64_VEC_LIST;
    CHECK(info->vec_writes == (load ? list : 0u));
    CHECK(info->vec_reads == ((!load || lane) ? list : 0u));
    CHECK(info->kind == A64_KIND_SEQ && !info->fp_mode_dependent && info->flags_written == 0);
    /* Post-index forms (named _POST or _POSTREG) write the base back; only
     * the by-register ones read Rm. */
    const char *name = a64_op_name((uint16_t)op);
    const bool post = strstr(name, "_POST") != NULL, by_register = strstr(name, "_POSTREG") != NULL;
    CHECK(((info->gpr_writes & A64_GPR_RN) != 0) == post);
    CHECK(((info->gpr_reads & A64_GPR_RM) != 0) == by_register);
  }
  CHECK(info_of(A64_OP_LD4_Q)->mem_count == 4 && info_of(A64_OP_LD4_Q)->mem_bytes == 16);
  CHECK(info_of(A64_OP_LD1X3_D)->mem_count == 3 && info_of(A64_OP_LD1X3_D)->mem_bytes == 8);
  CHECK(info_of(A64_OP_LD3_H_LANE)->mem_count == 3 && info_of(A64_OP_LD3_H_LANE)->mem_bytes == 2);
  CHECK(info_of(A64_OP_LD2R_S_Q)->mem_count == 2 && info_of(A64_OP_LD2R_S_Q)->mem_bytes == 4);
  CHECK(info_of(A64_OP_LD2R_S_Q)->datasize == 128 && info_of(A64_OP_LD2R_S_D)->datasize == 64);
  CHECK(info_of(A64_OP_ST4_D_LANE_POSTREG)->gpr_reads == (A64_GPR_RN | A64_GPR_RM));
  CHECK(info_of(A64_OP_ST4_D_LANE_POSTREG)->gpr_writes == A64_GPR_RN);
  CHECK(info_of(A64_OP_ST1X1_Q_POST)->gpr_reads == A64_GPR_RN && info_of(A64_OP_ST1X1_Q_POST)->gpr_writes == A64_GPR_RN);
  CHECK(info_of(A64_OP_LD1X1_Q)->gpr_writes == 0);

  /* SIMD-4: exactly the saturating forms (named SQ..., UQ..., SUQADD,
   * USQADD) may set FPSR.QC; only TBL and TBX read a list from Vn. */
  for (uint32_t op = 1; op < A64_OP_COUNT; op++) {
    const A64_Op_Info *info = info_of((A64_Op)op);
    const char *name = a64_op_name((uint16_t)op);
    const bool saturating = strncmp(name, "SQ", 2) == 0 || strncmp(name, "UQ", 2) == 0 ||
                            strncmp(name, "SUQADD", 6) == 0 || strncmp(name, "USQADD", 6) == 0;
    CHECK(((info->implicit_writes & A64_IMPLICIT_FPSR_QC) != 0) == saturating);
    CHECK(((info->vec_reads & A64_VEC_RN_LIST) != 0) == (info->family == A64_FAMILY_VEC_TABLE));
    CHECK(!(info->vec_writes & A64_VEC_RN_LIST));
    const bool simd4 = info->family == A64_FAMILY_VEC_ARITH3_SCALAR || info->family == A64_FAMILY_VEC_ARITH1_SCALAR ||
                       info->family == A64_FAMILY_VEC_SHIFT_IMM_SCALAR || info->family == A64_FAMILY_VEC_ARITH3_DIFF ||
                       info->family == A64_FAMILY_VEC_ELEM || info->family == A64_FAMILY_VEC_TABLE;
    if (!simd4) continue;
    CHECK(info->sp_operands == 0 && info->flags_read == 0 && info->flags_written == 0);
    CHECK(info->mem_kind == A64_MEM_NONE && info->kind == A64_KIND_SEQ && !info->fp_mode_dependent);
    CHECK(info->gpr_reads == 0 && info->gpr_writes == 0);
    CHECK(info->vec_writes == A64_VEC_RD && (info->vec_reads & A64_VEC_RN));
    const bool scalar = info->family == A64_FAMILY_VEC_ARITH3_SCALAR || info->family == A64_FAMILY_VEC_ARITH1_SCALAR ||
                        info->family == A64_FAMILY_VEC_SHIFT_IMM_SCALAR;
    CHECK(scalar ? (info->datasize >= 8 && info->datasize <= 64) : (info->datasize == 64 || info->datasize == 128 ||
                                                                     strstr(name, "_S_") != NULL));
  }
  static const A64_Op simd4_reads_vd[] = {
      A64_OP_SUQADD_V64,       A64_OP_USQADD_S_D,      A64_OP_SADALP_V128,       A64_OP_UADALP_V64,
      A64_OP_SQXTN_V128,       A64_OP_UQXTN_V128,      A64_OP_SQXTUN_V128,       A64_OP_SQSHRN_V128,
      A64_OP_SQRSHRUN_V128,    A64_OP_ADDHN_V128,      A64_OP_RSUBHN_V128,       A64_OP_SABAL_V64,
      A64_OP_UMLAL_V128,       A64_OP_SMLSL_V64,       A64_OP_SQDMLAL_V64,       A64_OP_SQDMLSL_S_S,
      A64_OP_MLA_ELEM_H_V64,   A64_OP_MLS_ELEM_S_V128, A64_OP_SMLAL_ELEM_S_V128, A64_OP_SQDMLAL_ELEM_S_H,
      A64_OP_TBX1_V64,         A64_OP_TBX4_V128,       A64_OP_SSRA_S_D,          A64_OP_SLI_S_D,
      A64_OP_SRI_S_D,          A64_OP_URSRA_S_D};
  for (size_t i = 0; i < sizeof(simd4_reads_vd) / sizeof(simd4_reads_vd[0]); i++) {
    CHECK(info_of(simd4_reads_vd[i])->vec_reads & A64_VEC_RD);
  }
  static const A64_Op simd4_keeps_no_vd[] = {
      A64_OP_SQADD_V128,          A64_OP_SQXTN_V64,      A64_OP_SQXTN_S_B,         A64_OP_ADDHN_V64,
      A64_OP_SADDL_V128,          A64_OP_SMULL_V64,      A64_OP_SQDMULL_V128,      A64_OP_PMULL_V128,
      A64_OP_MUL_ELEM_H_V128,     A64_OP_SQDMULH_ELEM_S_S, A64_OP_SMULL_ELEM_H_V128, A64_OP_TBL2_V128,
      A64_OP_SHLL_V128,           A64_OP_SADDLP_V64,     A64_OP_SQSHL_IMM_S_B,     A64_OP_SSHR_S_D,
      A64_OP_SHL_S_D,             A64_OP_DUP_ELEM_S_B,   A64_OP_ADDP_S_D,          A64_OP_SQABS_S_H,
      A64_OP_SQSHRN_V64,          A64_OP_PMUL_V64};
  for (size_t i = 0; i < sizeof(simd4_keeps_no_vd) / sizeof(simd4_keeps_no_vd[0]); i++) {
    CHECK(!(info_of(simd4_keeps_no_vd[i])->vec_reads & A64_VEC_RD));
  }
  CHECK(info_of(A64_OP_SQADD_S_B)->datasize == 8 && info_of(A64_OP_SQDMULL_S_H)->datasize == 32);
  CHECK(info_of(A64_OP_SQDMULL_ELEM_S_S)->datasize == 64 && info_of(A64_OP_SQDMULH_ELEM_S_H)->datasize == 16);
  CHECK(info_of(A64_OP_SQSHRN_S_H)->datasize == 16 && info_of(A64_OP_ADDP_S_D)->datasize == 128);
  CHECK(info_of(A64_OP_DUP_ELEM_S_H)->datasize == 16 && info_of(A64_OP_SADDL_V64)->datasize == 64);
  CHECK(info_of(A64_OP_TBL1_V128)->vec_reads == (A64_VEC_RN | A64_VEC_RN_LIST | A64_VEC_RM));
  CHECK(info_of(A64_OP_TBX3_V64)->vec_reads == (A64_VEC_RN | A64_VEC_RN_LIST | A64_VEC_RM | A64_VEC_RD));
  CHECK(info_of(A64_OP_SQDMLAL_ELEM_S_V128)->vec_reads == (A64_VEC_RN | A64_VEC_RM | A64_VEC_RD));
  CHECK(info_of(A64_OP_BL)->implicit_writes == A64_IMPLICIT_X30);

  /* Every form is interpreter-only for now (J4.6), has a name, and a family.
   * Only FP data processing depends on FPCR's mode bits. */
  for (uint32_t op = 1; op < A64_OP_COUNT; op++) {
    const A64_Op_Info *info = info_of((A64_Op)op);
    CHECK(info->family != A64_FAMILY_NONE && info->family < A64_FAMILY_COUNT);
    CHECK(info->jit_tier == 0);
    CHECK(!info->fp_mode_dependent ||
          (info->family >= A64_FAMILY_FP_ARITH1 && info->family <= A64_FAMILY_FP_CCMP) ||
          (info->family >= A64_FAMILY_FP_CVT_PREC && info->family <= A64_FAMILY_FP_FROM_INT) ||
          (info->family >= A64_FAMILY_VEC_FP_ARITH3 && info->family <= A64_FAMILY_VEC_FP_ELEM));
    CHECK(info->kind <= A64_KIND_WAIT);
    CHECK(a64_op_name((uint16_t)op) != NULL && a64_op_name((uint16_t)op)[0] != '\0');
    CHECK(info->mem_kind == A64_MEM_NONE ? info->mem_count == 0 : info->mem_count >= 1);
    /* A field is a GPR or a vector register, never both (a64gen enforces it). */
    CHECK(((info->gpr_reads | info->gpr_writes) & (info->vec_reads | info->vec_writes)) == 0);
    CHECK((info->sp_operands & (info->vec_reads | info->vec_writes)) == 0);
  }
  CHECK(strcmp(a64_op_name(A64_OP_INVALID), "INVALID") == 0);
  CHECK(strcmp(a64_op_name(A64_OP_ADD_IMM_X), "ADD_IMM_X") == 0);
  CHECK(a64_op_info(0xFFFF) == a64_op_info(A64_OP_INVALID)); /* out-of-range op is safe */
}

static void expect_rejected(uint32_t word, const char *why) {
  A64_Insn insn;
  memset(&insn, 0x5A, sizeof(insn));
  if (a64_decode(word, &insn)) {
    fprintf(stderr, "[" CHECK_NAME "] FAIL 0x%08X (%s) decoded as %s, want rejected\n", word, why,
            a64_op_name(insn.op));
    exit(1);
  }
  CHECK(insn.op == 0x5A5A); /* untouched on failure */
}

static void expect_decoded(uint32_t word, A64_Op op, const char *why) {
  A64_Insn insn;
  if (!a64_decode(word, &insn) || insn.op != op) {
    fprintf(stderr, "[" CHECK_NAME "] FAIL 0x%08X (%s): want %s\n", word, why, a64_op_name((uint16_t)op));
    exit(1);
  }
}

static void test_rejections(void) {
  expect_rejected(0x00000000u, "UDF #0");
  expect_rejected(0xFFFFFFFFu, "all ones");
  expect_rejected(0x0B028420u, "add w, shifted by 32 or more");
  expect_rejected(0x0BC20420u, "add, shift type 3");
  expect_rejected(0xF8620820u, "ldr, register offset with option UXTB");
  expect_rejected(0x12400020u, "and w, logical immediate with N set");
  expect_rejected(0x9240FC20u, "and x, all-ones logical immediate");
  expect_rejected(0x52C00020u, "movz w, hw = 2");
  expect_rejected(0x1300FC20u, "sbfm w, imms >= 32");
  expect_rejected(0xFA420034u, "ccmp with bit 4 set");
  expect_rejected(0xD5204BABu, "mrs with op0 < 2");
  /* Not decoded yet: each is a Phase 2 follow-up and must reach the undefined exit. */
  /* Cryptographic Extension and CRC32: reserved sizes and opcodes, the sf/size
   * pairings, and the Armv8.2 SHA512/SHA3/SM4 instructions the A57 lacks. */
  expect_rejected(0x4E684820u, "aese: size 01");
  expect_rejected(0x4E288820u, "aes: opcode 01000 unallocated");
  expect_rejected(0x5E027020u, "sha three-register: opcode 7 unallocated");
  expect_rejected(0x5E420020u, "sha1c: size 01");
  expect_rejected(0x5E283820u, "sha two-register: opcode 00011 unallocated");
  expect_rejected(0x5E680820u, "sha1h: size 01");
  expect_rejected(0x0EA2E020u, "pmull: S elements (size 10)");
  expect_rejected(0x4EA2E020u, "pmull2: S elements (size 10)");
  expect_rejected(0x1AC24C20u, "crc32x with sf = 0");
  expect_rejected(0x9AC24020u, "crc32b with sf = 1");
  expect_rejected(0x9AC25820u, "crc32cw with sf = 1");
  expect_rejected(0x1AC25C20u, "crc32cx with sf = 0");
  expect_rejected(0x1AC26020u, "data-processing 2-source opcode 011000 (next to CRC32)");
  expect_rejected(0xCE628020u, "sha512h (Armv8.2)");
  expect_rejected(0xCEC08420u, "sm4e (Armv8.2)");
  expect_rejected(0xCE020020u, "eor3 (SHA3, Armv8.2)");
  expect_rejected(0x4F03FE00u, "fmov v0.8h, #1.0: ARMv8.2 FP16");
  expect_rejected(0x4E829420u, "sdot v0.4s, v1.16b, v2.16b: ARMv8.2 dot product");
  /* Advanced SIMD integer (SIMD-1): reserved arrangements and fields. */
  expect_rejected(0x0EE28420u, "add with 64-bit lanes and Q = 0");
  expect_rejected(0x4EE29C20u, "mul with 64-bit lanes");
  expect_rejected(0x4EE20420u, "shadd with 64-bit lanes");
  expect_rejected(0x4EE00820u, "rev64 with 64-bit lanes");
  expect_rejected(0x6EA00820u, "rev32 with 32-bit lanes");
  expect_rejected(0x4E601820u, "rev16 with 16-bit lanes");
  expect_rejected(0x4E605820u, "cnt with 16-bit lanes");
  expect_rejected(0x6EA05820u, "not/rbit with size 10");
  expect_rejected(0x0EE0B820u, "abs with 64-bit lanes and Q = 0");
  expect_rejected(0x0EE12820u, "xtn from 128-bit lanes (size 11)");
  expect_rejected(0x0EB1B820u, "addv of 2S (size 10, Q = 0)");
  expect_rejected(0x4EF1B820u, "addv of 64-bit lanes");
  expect_rejected(0x0F400420u, "sshr with 64-bit lanes and Q = 0");
  expect_rejected(0x4F408420u, "shrn with immh = 1xxx");
  expect_rejected(0x4F40A420u, "sshll with immh = 1xxx");
  expect_rejected(0x2F03F600u, "fmov v0.2d with Q = 0");
  expect_rejected(0x4E000420u, "dup element with imm5 = 0");
  expect_rejected(0x4E100420u, "dup element with imm5 = 10000");
  expect_rejected(0x0E080420u, "dup of a D lane with Q = 0");
  expect_rejected(0x0E080C20u, "dup general of a D lane with Q = 0");
  expect_rejected(0x0E083C20u, "umov w from a D lane");
  expect_rejected(0x4E043C20u, "umov x from an S lane");
  expect_rejected(0x0E042C20u, "smov w from an S lane");
  expect_rejected(0x4E082C20u, "smov x from a D lane");
  expect_rejected(0x4E001C20u, "ins general with imm5 = 0");
  expect_rejected(0x0E041C20u, "ins general with Q = 0");
  expect_rejected(0x4E041420u, "copy class with imm4 = 0010");
  expect_rejected(0x0EC23820u, "zip1 with 64-bit lanes and Q = 0");
  expect_rejected(0x4E020820u, "permute opcode 000");
  expect_rejected(0x2E024020u, "ext with Q = 0 and imm4 = 8");
  /* Advanced SIMD floating point (SIMD-2): reserved arrangements, unallocated
   * opcodes, and the half-precision and later-architecture neighbours. */
  expect_rejected(0x0E62D420u, "fadd with sz = 1 and Q = 0 (.1d)");
  expect_rejected(0x4EA2DC20u, "fp three-same, U 0, a 1, opcode 11011 (unallocated)");
  expect_rejected(0x0E22EC20u, "fmlal v0.2s, v1.2h, v2.2h: ARMv8.2 FHM");
  expect_rejected(0x4E421420u, "fadd v0.8h, v1.8h, v2.8h: ARMv8.2 FP16");
  expect_rejected(0x0EE1D820u, "frecpe with sz = 1 and Q = 0");
  expect_rejected(0x2E216820u, "fcvtxn with sz = 0");
  expect_rejected(0x4EE1C820u, "urecpe with sz = 1");
  expect_rejected(0x4EA1F820u, "frecpx v0.4s: scalar only");
  expect_rejected(0x5EA0F820u, "fabs in the AdvSIMD scalar class");
  expect_rejected(0x2E30C820u, "fmaxnmv with Q = 0");
  expect_rejected(0x6E70C820u, "fmaxnmv with sz = 1");
  expect_rejected(0x4E30C820u, "fmaxnmv h0, v1.8h: ARMv8.2 FP16");
  expect_rejected(0x5E30D820u, "faddp h0, v1.2h: ARMv8.2 FP16");
  expect_rejected(0x4FE21020u, "fmla v0.2d by element with L = 1");
  expect_rejected(0x0FC21020u, "fmla .2d by element with Q = 0");
  expect_rejected(0x4F021020u, "fmla v0.8h, v1.8h, v2.h[0]: ARMv8.2 FP16");
  expect_rejected(0x4F15FC20u, "fcvtzs v0.8h, v1.8h, #11: ARMv8.2 FP16");
  expect_rejected(0x4F08FC20u, "fcvtzs fixed point with immh = 0001");
  expect_rejected(0x0F40E420u, "scvtf fixed point .2d with Q = 0");
  expect_rejected(0x6E82C420u, "fcmla v0.4s, v1.4s, v2.4s, #0: ARMv8.3");
  expect_rejected(0x6E21E820u, "frint32x v0.4s, v1.4s: ARMv8.5");
  /* SIMD&FP loads/stores (FP-1): unallocated members of the classes. */
  expect_rejected(0xEC400440u, "ldnp with opc 3 and V = 1");
  expect_rejected(0xEC000440u, "stnp with opc 3 and V = 1");
  /* Unprivileged: no PRFM form, and no SIMD&FP form. */
  expect_rejected(0xF8800820u, "ldtr slot with size 3, opc 2 (no PRFM form)");
  expect_rejected(0xF8C00820u, "ldtr slot with size 3, opc 3");
  expect_rejected(0x3C400820u, "ldtr slot with V = 1 (no SIMD&FP form)");
  expect_rejected(0x3CC00820u, "ldtr slot with V = 1, opc 3");
  /* Non-temporal pairs: there is no LDNPSW, and opc 3 is unallocated. */
  expect_rejected(0x68400440u, "ldnp with opc 01 and V = 0 (no LDNPSW)");
  expect_rejected(0x68000440u, "stnp with opc 01 and V = 0");
  expect_rejected(0xE8400440u, "ldnp with opc 3 and V = 0");
  expect_rejected(0xDC000000u, "ldr literal with opc 3 and V = 1");
  expect_rejected(0x7D800020u, "ldr, size 01 with opc 1x and V = 1");
  expect_rejected(0xFDC00020u, "ldr, size 11 with opc 1x and V = 1");
  expect_rejected(0x3CE20820u, "ldr q0, register offset with option UXTB");
  expect_rejected(0x3C622820u, "ldr b0, register offset with option UXTH");
  expect_rejected(0x3C628820u, "ldr b0, register offset with option SXTB");
  /* FMOV (FP-1): half precision is ARMv8.2 (not on the Cortex-A57); the rest are unallocated. */
  expect_rejected(0x1EE04020u, "fmov h0, h1: ARMv8.2 FP16");
  expect_rejected(0x1EE60020u, "fmov w0, h1: ARMv8.2 FP16");
  expect_rejected(0x1EEE1000u, "fmov h0, #1.0: ARMv8.2 FP16");
  expect_rejected(0x1E660020u, "fmov general, sf = 0 with type 01");
  expect_rejected(0x9E260020u, "fmov general, sf = 1 with type 00");
  expect_rejected(0x1EAE0020u, "fmov to D[1] with sf = 0");
  expect_rejected(0x9EA60020u, "fmov general, type 10 with rmode 00");
  expect_rejected(0x1E201020u, "fmov s0, #2.0 with imm5 != 0");
  expect_rejected(0x9E204020u, "fmov s0, s1 with M = 1");
  expect_rejected(0x3E204020u, "fmov s0, s1 with S = 1");
  /* Conversions (FP-3): FP16 arithmetic and later extensions are not on the
   * Cortex-A57; the rest are unallocated. */
  expect_rejected(0x1E224020u, "fcvt with opc == type (single to single)");
  expect_rejected(0x1E234020u, "fcvt with opc 10");
  expect_rejected(0x1EA2C020u, "fcvt from type 10");
  expect_rejected(0x1E26C020u, "frint with rmode 101");
  expect_rejected(0x1EE44020u, "frintn h0, h1: ARMv8.2 FP16");
  expect_rejected(0x1E284020u, "frint32z s0, s1: ARMv8.5");
  expect_rejected(0x1EF80020u, "fcvtzs w0, h1: ARMv8.2 FP16");
  expect_rejected(0x1EE20020u, "scvtf h0, w1: ARMv8.2 FP16");
  expect_rejected(0x1E7E0020u, "fjcvtzs w0, d1: ARMv8.3");
  expect_rejected(0x1EB80020u, "fcvtzs from type 10");
  expect_rejected(0x1E2A0020u, "scvtf encoding with rmode 01");
  expect_rejected(0x1E187C20u, "fcvtzs w0, s1, #33 (scale < 32 with sf = 0)");
  expect_rejected(0x1E027C20u, "scvtf s0, w1, #33 (scale < 32 with sf = 0)");
  expect_rejected(0x1E088020u, "fcvtps with a fixed-point scale (rmode 01, opcode 000)");
  /* FP data processing (FP-2): FP16 is ARMv8.2; the rest are unallocated. */
  expect_rejected(0x1EE22820u, "fadd h0, h1, h2: ARMv8.2 FP16");
  expect_rejected(0x1FC20C20u, "fmadd h0, h1, h2, h3: ARMv8.2 FP16");
  expect_rejected(0x1EE20C20u, "fcsel h0, h1, h2, eq: ARMv8.2 FP16");
  expect_rejected(0x1EA22820u, "fadd with type 10");
  expect_rejected(0x1E229820u, "fp 2-source opcode 9");
  expect_rejected(0x1E22F820u, "fp 2-source opcode 15");
  expect_rejected(0x9E622820u, "fadd d0, d1, d2 with M = 1");
  expect_rejected(0x3E622820u, "fadd d0, d1, d2 with S = 1");
  expect_rejected(0x9F420C20u, "fmadd d0, d1, d2, d3 with M = 1");
  expect_rejected(0x1E212008u, "fcmp s0, #0.0 with Rm != 0");
  expect_rejected(0x1E212001u, "fcmp with opcode2 low bits set");
  expect_rejected(0x1E216000u, "fcmp with op = 01");

  /* The rest of the load/store-exclusive class: ARMv8.1 (not on the Cortex-A57) or unallocated. */
  expect_rejected(0xC8A07C41u, "cas x0, x1, [x2]: ARMv8.1 LSE");
  expect_rejected(0xC8E0FC41u, "casal x0, x1, [x2]: ARMv8.1 LSE");
  expect_rejected(0xC8DF7C20u, "ldlar x0, [x1]: ARMv8.1 LORegion");
  expect_rejected(0xC89F7C20u, "stllr x0, [x1]: ARMv8.1 LORegion");
  expect_rejected(0x087F7C20u, "ldxp with size 00: a CASP encoding, ARMv8.1");
  expect_rejected(0x4822FC20u, "stlxp with size 01: a CASP encoding, ARMv8.1");
  expect_rejected(0x0C5F7C20u, "exclusive class with bit 26 set: ld1 multiple, no offset with Rm = 31");

  /* SIMD-4 (each checked invalid with the llvm-mc disassembler, Armv8.0). */
  expect_rejected(0x0EE20C20u, "sqadd: 1D");
  expect_rejected(0x4E22B420u, "sqdmulh: B elements");
  expect_rejected(0x6EE2B420u, "sqrdmulh: D elements");
  expect_rejected(0x6E629C20u, "pmul: H elements");
  expect_rejected(0x5E22B420u, "sqdmulh (scalar): B");
  expect_rejected(0x5EA28420u, "add (scalar): S");
  expect_rejected(0x7E223420u, "cmhi (scalar): B");
  expect_rejected(0x0EE07820u, "sqabs: 1D");
  expect_rejected(0x4EE14820u, "sqxtn2: D destination");
  expect_rejected(0x6EE02820u, "uaddlp: D source");
  expect_rejected(0x6EE13820u, "shll2: D source");
  expect_rejected(0x5EA0B820u, "abs (scalar): S");
  expect_rejected(0x7EE14820u, "uqxtn (scalar): D destination");
  expect_rejected(0x0F437420u, "sqshl #imm: 1D");
  expect_rejected(0x4F439420u, "sqshrn2: D source too wide");
  expect_rejected(0x5F230420u, "sshr (scalar): S");
  expect_rejected(0x7F439C20u, "uqrshrn (scalar): D destination");
  expect_rejected(0x4EE20020u, "saddl2: D elements");
  expect_rejected(0x0E22D020u, "sqdmull: B elements");
  expect_rejected(0x0E62E020u, "pmull: H elements");
  expect_rejected(0x5E229020u, "sqdmlal (scalar): B");
  expect_rejected(0x5E62C020u, "smull (scalar)");
  expect_rejected(0x4F028020u, "mul (by element): B");
  expect_rejected(0x4FC28020u, "mul (by element): D");
  expect_rejected(0x5F428020u, "mul (by element, scalar)");
  expect_rejected(0x5EB1B820u, "addp (scalar): S");
  expect_rejected(0x5E100420u, "dup (scalar): imm5 = 10000");
  /* SIMD-3 (each checked invalid with the llvm-mc disassembler, Armv8.0). */
  expect_rejected(0x0C408C00u, "ld2 {v0.1d, v1.1d}, [x0]: no .1D for LD2-LD4");
  expect_rejected(0x0CDF0C00u, "ld4 .1d, post-index: no .1D for LD2-LD4");
  expect_rejected(0x4C401000u, "multiple structures, opcode 0001");
  expect_rejected(0x4C417000u, "ld1 multiple, no offset with Rm != 0");
  expect_rejected(0x0D404400u, "ld1 h lane with size<0> = 1");
  expect_rejected(0x0D408800u, "ld1 s lane with size = 10");
  expect_rejected(0x0D408C00u, "ld1 s lane with size = 11");
  expect_rejected(0x0D409400u, "ld1 d lane with S = 1");
  expect_rejected(0x0D00C000u, "st1r: replicate has no store");
  expect_rejected(0x0D40D000u, "ld1r with S = 1");
  expect_rejected(0x0D410000u, "ld1 lane, no offset with Rm != 0");

  /* Accepted by hardware, so accepted here. */
  expect_decoded(0x4D60E000u, A64_OP_LD4R_B_Q, "ld4r {v0.16b-v3.16b}, [x0]");
  expect_decoded(0x0C407C00u, A64_OP_LD1X1_D, "ld1 {v0.1d}, [x0]: .1D allowed for LD1");
  expect_decoded(0x9B420020u, A64_OP_SMULH, "smulh ignores Ra");
  expect_decoded(0x3DC00000u, A64_OP_LDR_Q_UIMM, "ldr q0, [x0]");
  expect_decoded(0xAC400440u, A64_OP_LDNP_Q, "ldnp q0, q1, [x2]");
  expect_decoded(0x9E670000u, A64_OP_FMOV_FROM_GPR_X_D, "fmov d0, x0");
  expect_decoded(0x9EAF0020u, A64_OP_FMOV_FROM_GPR_X_D1, "fmov v0.d[1], x1");
  expect_decoded(0xD5033FDFu, A64_OP_ISB, "isb");
  expect_decoded(0xD503201Fu | (127u << 5), A64_OP_HINT, "hint #127 is a NOP");
}

static void test_fp_immediates(void) {
  CHECK(a64_vfp_expand_imm(0x70u, 32) == 0x3F800000u);                 /* 1.0 */
  CHECK(a64_vfp_expand_imm(0x00u, 32) == 0x40000000u);                 /* 2.0 */
  CHECK(a64_vfp_expand_imm(0xC0u, 32) == 0xBE000000u);                 /* -0.125, the smallest magnitude */
  CHECK(a64_vfp_expand_imm(0x3Fu, 32) == 0x41F80000u);                 /* 31.0, the largest */
  CHECK(a64_vfp_expand_imm(0x70u, 64) == 0x3FF0000000000000ull);       /* 1.0 */
  CHECK(a64_vfp_expand_imm(0xF0u, 64) == 0xBFF0000000000000ull);       /* -1.0 */
  CHECK(a64_vfp_expand_imm(0x3Fu, 64) == 0x403F000000000000ull);       /* 31.0 */
  CHECK(a64_vfp_expand_imm(0x4Fu, 64) == 0x3FCF000000000000ull);       /* 0.2421875 */
  CHECK(a64_vfp_expand_imm(0xFFu, 32) == 0xBFF80000u);                 /* -1.9375 */
}

static void test_totality(void) {
  /* xorshift32: deterministic, covers the space well enough to find a trap or a bad field. */
  uint32_t state = 0x2545F491u;
  uint32_t accepted = 0;
  const uint32_t trials = 3000000u;
  for (uint32_t i = 0; i < trials; i++) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    A64_Insn insn;
    if (!a64_decode(state, &insn)) continue;
    accepted++;
    CHECK(insn.op > A64_OP_INVALID && insn.op < A64_OP_COUNT);
    CHECK(insn.rd <= 31 && insn.rn <= 31 && insn.rm <= 31 && insn.ra <= 31);
    const A64_Op_Info *info = a64_op_info(insn.op);
    CHECK(info->family != A64_FAMILY_NONE);
    A64_Insn again;
    CHECK(a64_decode(state, &again) && memcmp(&insn, &again, sizeof(insn)) == 0);
  }
  CHECK(accepted > trials / 10); /* about a fifth of the space is integer A64: catches a broken tree */
}

static void test_bitmask_immediates(void) {
  CHECK(a64_decode_bitmask(1, 0, 0, 64) == 1);                        /* one bit set */
  CHECK(a64_decode_bitmask(1, 62, 0, 64) == 0x7FFFFFFFFFFFFFFFull);   /* 63 ones */
  CHECK(a64_decode_bitmask(1, 0, 1, 64) == 0x8000000000000000ull);    /* rotated */
  CHECK(a64_decode_bitmask(0, 0x30, 0, 64) == 0x0101010101010101ull); /* 8-bit element, one bit */
  CHECK(a64_decode_bitmask(0, 0x32, 0, 64) == 0x0707070707070707ull); /* 8-bit element, three bits */
  CHECK(a64_decode_bitmask(0, 0x20, 0, 32) == 0x00010001u);           /* 16-bit element, one bit */
  CHECK(a64_decode_bitmask(0, 0x00, 0, 64) == 0x0000000100000001ull); /* 32-bit element, one bit */
  CHECK(a64_decode_bitmask(0, 0x3F, 0, 64) == A64_BITMASK_INVALID);   /* reserved: all ones */
  CHECK(a64_decode_bitmask(1, 0x3F, 0, 64) == A64_BITMASK_INVALID);
  CHECK(a64_decode_bitmask(1, 0, 0, 32) == A64_BITMASK_INVALID);      /* 64-bit element, 32-bit op */

  uint64_t wmask, tmask;
  a64_decode_bitfield_masks(1, 59, 60, 64, &wmask, &tmask); /* lsl x, #4 */
  CHECK(wmask == 0xFFFFFFFFFFFFFFF0ull); /* 60 ones, rotated right by 60 */
  CHECK(tmask == 0xFFFFFFFFFFFFFFFFull);
}

int main(void) {
  test_decode_cases();
  test_metadata();
  test_rejections();
  test_totality();
  test_bitmask_immediates();
  test_fp_immediates();
  printf("[" CHECK_NAME "] ok (%zu decode cases, %u forms)\n",
         sizeof(DECODE_CASES) / sizeof(DECODE_CASES[0]), (unsigned)(A64_OP_COUNT - 1));
  return 0;
}
