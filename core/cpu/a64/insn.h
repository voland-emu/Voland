/**
 * Predecoded A64 instruction record and per-form metadata (WASM_JIT.md J3).
 *
 * The generated decoder (gen/a64_decode.c, generated from the .forms tables) turns one
 * 32-bit instruction word into one fixed-size A64_Insn. The record is the
 * IR the predecoded interpreter executes and `wasm_jit` lowers (DESIGN.md
 * section 10): both consume the same records, so the JIT can never decode
 * differently from the interpreter.
 *
 * Records are position-independent: PC-relative fields stay offsets, never
 * absolute addresses (the translation cache depends on it, J5.5).
 *
 * What an `aux` word means depends on the form's A64_Family; the layouts
 * are the A64_AUX_* constants below. Every constant is a shift/mask pair or
 * a pack macro, so the forms files, the interpreter and the JIT share one
 * definition instead of repeating numbers.
 */
#ifndef SWITCH_CPU_A64_INSN_H
#define SWITCH_CPU_A64_INSN_H

#include <stdbool.h>
#include <stdint.h>

#include "cpu/a64/gen/a64_op.h"

/* ------------------------------------------------------------------ */
/* The record.                                                         */
/* ------------------------------------------------------------------ */

typedef struct A64_Insn {
  uint16_t op;     /* A64_Op: one value per instruction form */
  uint8_t rd, rn;  /* raw 5-bit register fields; 31 means SP or XZR as A64_Op_Info says */
  uint8_t rm, ra;  /* ra also carries the second transfer register (Rt2) of pair accesses */
  uint16_t aux;    /* small form-specific fields; layout per family, below */
  uint64_t imm;    /* decoded immediate: bitmask immediates expanded, branch offsets
                    * sign-extended, shifted forms pre-shifted */
} A64_Insn;        /* 16 bytes: four records per 64-byte cache line */

/* Register field 31 is the zero register or the stack pointer depending on
 * the instruction and the field (A64_Op_Info.sp_operands). It is never a
 * valid index into the 31-entry register file (DESIGN.md section 8). */
#define A64_REGISTER_FIELD_31 31u

/* ------------------------------------------------------------------ */
/* Per-form metadata (generated table indexed by A64_Op).               */
/* ------------------------------------------------------------------ */

/* How an instruction ends (or does not end) a basic block (J4). */
typedef enum A64_Kind {
  A64_KIND_SEQ = 0,        /* falls through to the next instruction */
  A64_KIND_B,              /* direct unconditional branch */
  A64_KIND_BCOND,          /* direct conditional branch (B.cond, CBZ, TBZ, ...) */
  A64_KIND_CALL,           /* BL: the return site joins the region as an entry */
  A64_KIND_INDIRECT,       /* BR, RET */
  A64_KIND_CALL_INDIRECT,  /* BLR */
  A64_KIND_SVC,
  A64_KIND_EXC,            /* BRK and other synchronous exceptions */
  A64_KIND_SYS,            /* MRS, MSR, SYS: system register and cache maintenance */
  A64_KIND_BARRIER,        /* DMB, DSB, ISB */
  A64_KIND_WAIT,           /* YIELD, WFE, WFI: end the core's quantum early (section 7) */
} A64_Kind;

typedef enum A64_Mem_Kind {
  A64_MEM_NONE = 0,
  A64_MEM_LOAD,
  A64_MEM_STORE,
  A64_MEM_LOADSTORE        /* exclusive read-modify-write pairs (not decoded yet) */
} A64_Mem_Kind;

/* Which of the record's register fields an instruction reads or writes. */
#define A64_GPR_RD 0x01u
#define A64_GPR_RN 0x02u
#define A64_GPR_RM 0x04u
#define A64_GPR_RA 0x08u

/* Which record fields name a SIMD&FP register (V0-V31). In these fields 31
 * is V31, never SP or the zero register. A field appears in the gpr_* masks
 * or the vec_* masks of a form, never both. */
#define A64_VEC_RD 0x01u
#define A64_VEC_RN 0x02u
#define A64_VEC_RM 0x04u
#define A64_VEC_RA 0x08u
/* With A64_VEC_RD: the field starts a list of mem_count consecutive V
 * registers, Vt to Vt + mem_count - 1, wrapping from V31 to V0 (the
 * structure loads and stores, SIMD-3). */
#define A64_VEC_LIST 0x10u
/* With A64_VEC_RN: the field starts a list of consecutive V registers, Vn to
 * Vn + length - 1, wrapping from V31 to V0; the length is in aux (TBL and
 * TBX, A64_AUX_VTBL). */
#define A64_VEC_RN_LIST 0x20u

/* Registers written without a record field. */
#define A64_IMPLICIT_X30 0x01u   /* BL, BLR: the link register */
/* Saturating integer SIMD: may set FPSR.QC (bit 27). It never clears it,
 * and no other FPSR bit changes. */
#define A64_IMPLICIT_FPSR_QC 0x02u

/* NZCV masks, in the order of the architectural nzcv nibble. */
#define A64_FLAG_N 0x8u
#define A64_FLAG_Z 0x4u
#define A64_FLAG_C 0x2u
#define A64_FLAG_V 0x1u

typedef struct A64_Op_Info {
  uint8_t family;            /* A64_Family */
  uint8_t kind;              /* A64_Kind */
  uint8_t datasize;          /* 32 or 64: the width the operation computes in; 0 if n/a.
                              * SIMD&FP forms: the register transfer width, 8 to 128 */
  uint8_t gpr_reads;         /* A64_GPR_* of the fields read */
  uint8_t gpr_writes;        /* A64_GPR_* of the fields written */
  uint8_t sp_operands;       /* A64_GPR_* of the fields where 31 means SP, not XZR */
  uint8_t implicit_writes;   /* A64_IMPLICIT_* */
  uint8_t flags_read;        /* A64_FLAG_* */
  uint8_t flags_written;     /* A64_FLAG_* */
  uint8_t mem_kind;          /* A64_Mem_Kind */
  uint8_t mem_bytes;         /* bytes per element (16 for a Q register); for the
                              * structure loads and stores, bytes per register
                              * (multiple structures) or per lane (single
                              * structure, replicate) */
  uint8_t mem_count;         /* 1, or 2 for load/store pair; for the structure
                              * loads and stores, the registers in the list (1-4).
                              * mem_bytes * mem_count is the whole transfer */
  uint8_t fp_mode_dependent; /* result depends on FPCR's RMode, FZ or DN (J4.5) */
  uint8_t jit_tier;          /* 0 = interpreter only; 1 = translated by tier 1; ... (J4.6) */
  uint8_t vec_reads;         /* A64_VEC_* of the fields read */
  uint8_t vec_writes;        /* A64_VEC_* of the fields written */
} A64_Op_Info;               /* 16 bytes */

/* ------------------------------------------------------------------ */
/* aux layouts, by family. "[hi:lo]" are bit positions within aux.      */
/* ------------------------------------------------------------------ */

#define A64_AUX_FIELD(aux, shift, mask) (((uint32_t)(aux) >> (shift)) & (mask))

/* Single-bit flags that sit at bit 0 of their family's aux word:
 *   ADDSUB_IMM, ADDSUB_CARRY, MUL_ADD   [0] subtract
 *   MUL_HIGH                            [0] unsigned
 *   DIV                                 [0] signed
 *   COMPARE_BRANCH                      [0] branch when non-zero
 *   BRANCH, BRANCH_REG                  [0] link (BL, BLR)
 *   PCREL                               [0] page (ADRP)
 *   FP_MOV_TO_GPR, FP_MOV_FROM_GPR      [0] upper half (Vn.D[1])
 *   PREFETCH, HINT                      unused / hint number */
#define A64_AUX_BIT0 0x1u

/* LOGIC_IMM [1:0] opc: AND, ORR, EOR, ANDS */
#define A64_AUX_LOGIC_OPC_MASK 0x3u
#define A64_LOGIC_AND 0u
#define A64_LOGIC_ORR 1u
#define A64_LOGIC_EOR 2u
#define A64_LOGIC_ANDS 3u

/* MOVE_WIDE [1:0] opc (MOVN 0, MOVZ 2, MOVK 3), [9:4] shift amount */
#define A64_AUX_MOVW_OPC_MASK 0x3u
#define A64_AUX_MOVW_SHIFT_POS 4u
#define A64_AUX_MOVW_SHIFT_MASK 0x3Fu
#define A64_MOVW_MOVN 0u
#define A64_MOVW_MOVZ 2u
#define A64_MOVW_MOVK 3u
#define A64_AUX_MOVE_WIDE(opc, shift) ((uint32_t)(opc) | ((uint32_t)(shift) << A64_AUX_MOVW_SHIFT_POS))

/* BITFIELD [5:0] imms, [11:6] immr, [13:12] opc (SBFM 0, BFM 1, UBFM 2) */
#define A64_AUX_BF_IMMR_POS 6u
#define A64_AUX_BF_OPC_POS 12u
#define A64_AUX_BF_FIELD_MASK 0x3Fu
#define A64_AUX_BF_OPC_MASK 0x3u
#define A64_BF_SBFM 0u
#define A64_BF_BFM 1u
#define A64_BF_UBFM 2u
#define A64_AUX_BITFIELD(opc, immr, imms) \
  ((uint32_t)(imms) | ((uint32_t)(immr) << A64_AUX_BF_IMMR_POS) | ((uint32_t)(opc) << A64_AUX_BF_OPC_POS))

/* Shifted-register operand, shared by ADDSUB_SHIFT and LOGIC_SHIFT:
 * [5:0] amount, [7:6] type (LSL 0, LSR 1, ASR 2, ROR 3).
 *   ADDSUB_SHIFT [8] subtract
 *   LOGIC_SHIFT  [9:8] opc (A64_LOGIC_*), [10] invert the shifted operand */
#define A64_AUX_SHIFT_AMOUNT_MASK 0x3Fu
#define A64_AUX_SHIFT_TYPE_POS 6u
#define A64_AUX_SHIFT_TYPE_MASK 0x3u
#define A64_AUX_ADDSUB_SUBTRACT_POS 8u
#define A64_AUX_LOGIC_OPC_POS 8u
#define A64_AUX_LOGIC_INVERT_POS 10u
#define A64_SHIFT_LSL 0u
#define A64_SHIFT_LSR 1u
#define A64_SHIFT_ASR 2u
#define A64_SHIFT_ROR 3u
#define A64_AUX_ADDSUB_SHIFT(sub, type, amount) \
  ((uint32_t)(amount) | ((uint32_t)(type) << A64_AUX_SHIFT_TYPE_POS) | \
   ((uint32_t)(sub) << A64_AUX_ADDSUB_SUBTRACT_POS))
#define A64_AUX_LOGIC_SHIFT(opc, invert, type, amount) \
  ((uint32_t)(amount) | ((uint32_t)(type) << A64_AUX_SHIFT_TYPE_POS) | \
   ((uint32_t)(opc) << A64_AUX_LOGIC_OPC_POS) | ((uint32_t)(invert) << A64_AUX_LOGIC_INVERT_POS))

/* ADDSUB_EXT [2:0] left-shift amount, [5:3] extend option, [6] subtract */
#define A64_AUX_EXT_AMOUNT_MASK 0x7u
#define A64_AUX_EXT_OPTION_POS 3u
#define A64_AUX_EXT_OPTION_MASK 0x7u
#define A64_AUX_EXT_SUBTRACT_POS 6u
#define A64_AUX_ADDSUB_EXT(sub, option, amount) \
  ((uint32_t)(amount) | ((uint32_t)(option) << A64_AUX_EXT_OPTION_POS) | \
   ((uint32_t)(sub) << A64_AUX_EXT_SUBTRACT_POS))

/* MUL_LONG [0] subtract, [1] unsigned */
#define A64_AUX_MUL_LONG_UNSIGNED_POS 1u
#define A64_AUX_MUL_LONG(unsigned_op, sub) \
  ((uint32_t)(sub) | ((uint32_t)(unsigned_op) << A64_AUX_MUL_LONG_UNSIGNED_POS))

/* SHIFT_VAR [1:0] type (A64_SHIFT_*) */
#define A64_AUX_SHIFT_VAR_TYPE_MASK 0x3u

/* COND_SELECT [3:0] cond, [4] invert, [5] increment */
#define A64_AUX_COND_MASK 0xFu
#define A64_AUX_SELECT_INVERT_POS 4u
#define A64_AUX_SELECT_INCREMENT_POS 5u
#define A64_AUX_COND_SELECT(invert, increment, cond) \
  ((uint32_t)(cond) | ((uint32_t)(invert) << A64_AUX_SELECT_INVERT_POS) | \
   ((uint32_t)(increment) << A64_AUX_SELECT_INCREMENT_POS))

/* COND_COMPARE [3:0] nzcv, [7:4] cond, [8] subtract (CCMP), [9] immediate form */
#define A64_AUX_CMP_NZCV_MASK 0xFu
#define A64_AUX_CMP_COND_POS 4u
#define A64_AUX_CMP_SUBTRACT_POS 8u
#define A64_AUX_CMP_IMMEDIATE_POS 9u
#define A64_AUX_COND_COMPARE(sub, immediate, cond, nzcv) \
  ((uint32_t)(nzcv) | ((uint32_t)(cond) << A64_AUX_CMP_COND_POS) | \
   ((uint32_t)(sub) << A64_AUX_CMP_SUBTRACT_POS) | ((uint32_t)(immediate) << A64_AUX_CMP_IMMEDIATE_POS))

/* BIT_1SRC [2:0] operation */
#define A64_AUX_BITS_OP_MASK 0x7u
#define A64_BITS_RBIT 0u
#define A64_BITS_REV16 1u
#define A64_BITS_REV32 2u
#define A64_BITS_REV64 3u
#define A64_BITS_CLZ 4u
#define A64_BITS_CLS 5u

/* BRANCH_COND [3:0] cond */

/* TEST_BRANCH [5:0] bit number, [6] branch when set */
#define A64_AUX_TB_BIT_MASK 0x3Fu
#define A64_AUX_TB_NONZERO_POS 6u
#define A64_AUX_TEST_BRANCH(nonzero, bit) \
  ((uint32_t)(bit) | ((uint32_t)(nonzero) << A64_AUX_TB_NONZERO_POS))

/* LDST_SINGLE and LDST_PAIR, and their SIMD&FP twins LDST_VEC_SINGLE and
 * LDST_VEC_PAIR (which never sign-extend): [0] sign-extend the loaded value,
 * [2:1] addressing mode, [5:3] register-offset extend option,
 * [6] register-offset amount is scaled by the access size.
 * Pair accesses use the offset, pre and post modes only. */
#define A64_AUX_LS_SIGNEXT_MASK 0x1u
#define A64_AUX_LS_MODE_POS 1u
#define A64_AUX_LS_MODE_MASK 0x3u
#define A64_AUX_LS_OPTION_POS 3u
#define A64_AUX_LS_OPTION_MASK 0x7u
#define A64_AUX_LS_SCALED_POS 6u
#define A64_LS_MODE_OFFSET 0u    /* base + imm; scaled or unscaled is already in imm */
#define A64_LS_MODE_PRE 1u       /* base += imm, then access */
#define A64_LS_MODE_POST 2u      /* access, then base += imm */
#define A64_LS_MODE_REGISTER 3u  /* base + extend(Rm) << (scaled ? log2 size : 0) */
#define A64_AUX_LDST(signext, mode, option, scaled) \
  ((uint32_t)(signext) | ((uint32_t)(mode) << A64_AUX_LS_MODE_POS) | \
   ((uint32_t)(option) << A64_AUX_LS_OPTION_POS) | ((uint32_t)(scaled) << A64_AUX_LS_SCALED_POS))

/* LDST_EXCL: exclusives and the ordered accesses LDAR and STLR.
 * [0] exclusive: a load opens the exclusive monitor on its address, a store
 *     consumes it and reports success or failure in the status register (rm);
 * [1] ordered: acquire (load) or release (store). Ordering is a no-op under
 *     green threading (DESIGN.md section 7), but the JIT and tooling read it.
 * Fields: rd = Rt, rn = Rn (31 = SP), rm = Rs (status register of a
 * store-exclusive), ra = Rt2 (pairs). The required alignment is the natural
 * alignment of the whole transfer, mem_bytes * mem_count (WASM_JIT.md J7.3). */
#define A64_AUX_EXCL_EXCLUSIVE_MASK 0x1u
#define A64_AUX_EXCL_ORDERED_POS 1u
#define A64_AUX_EXCL_ORDERED_MASK 0x1u
#define A64_AUX_LDEXCL(exclusive, ordered) \
  ((uint32_t)(exclusive) | ((uint32_t)(ordered) << A64_AUX_EXCL_ORDERED_POS))

/* VEC_LDST_MULTI, VEC_LDST_LANE and VEC_LD_REPL (SIMD-3): the structure
 * loads and stores LD1-LD4, ST1-ST4 and LD1R-LD4R.
 * [1:0] lane size, log2 bytes; [3:2] addressing mode (A64_VSTRUCT_MODE_*);
 * [6:4] structure elements (1-4: interleave factor; LD1 of four registers
 *       is 1, LD4 is 4); [10:7] lane index (VEC_LDST_LANE).
 * Fields: rd = Vt (the list's first register), rn = Rn (31 = SP), rm = Rm
 * (post-index by register), imm = the post-index immediate (the transfer
 * size). The list is mem_count registers (A64_VEC_LIST). */
#define A64_AUX_VSTRUCT_SIZE_MASK 0x3u
#define A64_AUX_VSTRUCT_MODE_POS 2u
#define A64_AUX_VSTRUCT_MODE_MASK 0x3u
#define A64_AUX_VSTRUCT_SELEM_POS 4u
#define A64_AUX_VSTRUCT_SELEM_MASK 0x7u
#define A64_AUX_VSTRUCT_INDEX_POS 7u
#define A64_AUX_VSTRUCT_INDEX_MASK 0xFu
#define A64_VSTRUCT_MODE_NONE 0u      /* [Xn|SP] */
#define A64_VSTRUCT_MODE_POST_IMM 1u  /* [Xn|SP], #transfer size: base += imm after */
#define A64_VSTRUCT_MODE_POST_REG 2u  /* [Xn|SP], Xm: base += Xm after */
#define A64_AUX_VSTRUCT(size, mode, selem, index) \
  ((uint32_t)(size) | ((uint32_t)(mode) << A64_AUX_VSTRUCT_MODE_POS) | \
   ((uint32_t)(selem) << A64_AUX_VSTRUCT_SELEM_POS) | ((uint32_t)(index) << A64_AUX_VSTRUCT_INDEX_POS))

/* Extend options shared by ADDSUB_EXT and register-offset accesses. */
#define A64_EXTEND_UXTB 0u
#define A64_EXTEND_UXTH 1u
#define A64_EXTEND_UXTW 2u
#define A64_EXTEND_UXTX 3u
#define A64_EXTEND_SXTB 4u
#define A64_EXTEND_SXTH 5u
#define A64_EXTEND_SXTW 6u
#define A64_EXTEND_SXTX 7u

/* FMOV. Width is A64_Op_Info.datasize (32 or 64).
 *   FP_MOV_IMM                      imm is the expanded bit pattern (a64_vfp_expand_imm)
 *   FP_MOV_TO_GPR, FP_MOV_FROM_GPR  [0] the upper half, Vn.D[1]
 *   FP_MOV_REG                      no aux */

/* Scalar FP data processing (FP-2). Precision is A64_Op_Info.datasize (32
 * or 64). Every form computes through core/cpu/a64/fp.h.
 *   FP_ARITH1 [1:0] operation (A64_FP1_*: the encoding's opcode field)
 *   FP_ARITH2 [3:0] operation (A64_FP2_*: the encoding's opcode field)
 *   FP_FMA    [0] negate the product operand (FMSUB, FNMADD),
 *             [1] negate the addend (FNMADD, FNMSUB); ra is the addend
 *   FP_CMP    [0] signal on quiet NaNs too (FCMPE), [1] compare with +0.0 (rm unused)
 *   FP_CCMP   [3:0] nzcv, [7:4] cond (as COND_COMPARE), [8] signal on quiet NaNs (FCCMPE)
 *   FP_CSEL   [3:0] cond */
#define A64_AUX_FP1_OP_MASK 0x3u
#define A64_FP1_ABS 1u
#define A64_FP1_NEG 2u
#define A64_FP1_SQRT 3u

#define A64_AUX_FP2_OP_MASK 0xFu
#define A64_FP2_MUL 0u
#define A64_FP2_DIV 1u
#define A64_FP2_ADD 2u
#define A64_FP2_SUB 3u
#define A64_FP2_MAX 4u
#define A64_FP2_MIN 5u
#define A64_FP2_MAXNM 6u
#define A64_FP2_MINNM 7u
#define A64_FP2_NMUL 8u

#define A64_AUX_FMA_NEGATE_ADDEND_POS 1u
#define A64_AUX_FP_FMA(negate_product, negate_addend) \
  ((uint32_t)(negate_product) | ((uint32_t)(negate_addend) << A64_AUX_FMA_NEGATE_ADDEND_POS))

#define A64_AUX_FCMP_WITH_ZERO_POS 1u
#define A64_AUX_FP_CMP(signal, with_zero) \
  ((uint32_t)(signal) | ((uint32_t)(with_zero) << A64_AUX_FCMP_WITH_ZERO_POS))

#define A64_AUX_FCCMP_SIGNAL_POS 8u
#define A64_AUX_FP_CCMP(signal, cond, nzcv) \
  ((uint32_t)(nzcv) | ((uint32_t)(cond) << A64_AUX_CMP_COND_POS) | \
   ((uint32_t)(signal) << A64_AUX_FCCMP_SIGNAL_POS))

/* Scalar FP conversions and rounding to integral (FP-3). datasize is the FP
 * width: the destination for FP_CVT_PREC and FP_FROM_INT, the source for
 * FP_TO_INT, both for FP_ROUND_INT. Rounding fields hold A64_FP_RMODE_*,
 * A64_FP_ROUND_TIES_AWAY (cpu/a64/fp.h) or A64_FP_ROUND_FPCR.
 *   FP_CVT_PREC  [6:0] source width in bits (16, 32 or 64)
 *   FP_ROUND_INT [2:0] rounding, [3] exact: inexact results raise IXC (FRINTX)
 *   FP_TO_INT    [2:0] rounding (never FPCR), [3] unsigned, [4] 64-bit
 *                integer register, [11:5] fraction bits (0 to 64)
 *   FP_FROM_INT  [3] unsigned, [4] 64-bit integer register, [11:5] fraction
 *                bits; the rounding is FPCR's */
#define A64_AUX_FP_CVT_SRC_MASK 0x7Fu

#define A64_FP_ROUND_FPCR 5u /* round as FPCR.RMode says (FRINTX, FRINTI) */
#define A64_AUX_FP_ROUND_MASK 0x7u
#define A64_AUX_FP_EXACT_POS 3u
#define A64_AUX_FP_RINT(rounding, exact) \
  ((uint32_t)(rounding) | ((uint32_t)(exact) << A64_AUX_FP_EXACT_POS))

#define A64_AUX_FP_UNSIGNED_POS 3u
#define A64_AUX_FP_INT64_POS 4u
#define A64_AUX_FP_FBITS_POS 5u
#define A64_AUX_FP_FBITS_MASK 0x7Fu
#define A64_AUX_FP_INT(rounding, is_unsigned, int64, fbits)                 \
  ((uint32_t)(rounding) | ((uint32_t)(is_unsigned) << A64_AUX_FP_UNSIGNED_POS) | \
   ((uint32_t)(int64) << A64_AUX_FP_INT64_POS) | ((uint32_t)(fbits) << A64_AUX_FP_FBITS_POS))

/* Advanced SIMD integer (SIMD-1). datasize is the vector width, 64 or 128
 * (the encoding's Q); UMOV and SMOV give the general register's width, INS
 * 128. Every family keeps the element size in aux [1:0] as log2(bytes):
 * 0 B, 1 H, 2 S, 3 D. Operation codes are the encoding's U:opcode bits.
 *   VEC_ARITH3, VEC_REDUCE  [1:0] size, [7:2] U:opcode (A64_VEC3_*, A64_VREDUCE_*)
 *   VEC_ARITH1              [1:0] size, [7:2] U:opcode (A64_VEC2_*),
 *                           [8] upper half (XTN2)
 *   VEC_SHIFT_IMM           [1:0] size, [7:2] U:opcode (A64_VSHIFT_*), [14:8]
 *                           shift amount (right shifts 1 to 64, left 0 to 63),
 *                           [15] upper half (SHRN2, RSHRN2, SSHLL2, USHLL2).
 *                           size is the destination's for SHRN/RSHRN and the
 *                           source's for SSHLL/USHLL
 *   VEC_LOGIC               [2:0] U:size (A64_VLOGIC_*)
 *   VEC_PERMUTE             [1:0] size, [4:2] opcode (A64_VPERM_*)
 *   VEC_EXT                 imm is the first byte taken
 *   VEC_DUP_ELEM, VEC_DUP_GPR, VEC_INS_ELEM, VEC_INS_GPR, VEC_MOV_TO_GPR
 *                           [1:0] size, [5:2] destination element, [9:6]
 *                           source element, [10] sign-extend (SMOV)
 *   VEC_IMM                 [1:0] operation (A64_VIMM_*); imm is the 64-bit
 *                           pattern, already inverted for MVNI and BIC */
#define A64_AUX_VEC_SIZE_MASK 0x3u
#define A64_AUX_VEC_OP_POS 2u
#define A64_AUX_VEC_OP_MASK 0x3Fu
#define A64_AUX_VEC_UPPER_MISC_POS 8u
#define A64_AUX_VEC_SHIFT_POS 8u
#define A64_AUX_VEC_SHIFT_MASK 0x7Fu
#define A64_AUX_VEC_UPPER_SHIFT_POS 15u
#define A64_VEC_U_POS 5u
#define A64_VEC_U_OP(u, opcode) (((uint32_t)(u) << A64_VEC_U_POS) | (uint32_t)(opcode))

#define A64_AUX_VEC(size, op) ((uint32_t)(size) | ((uint32_t)(op) << A64_AUX_VEC_OP_POS))
#define A64_AUX_VEC_MISC(size, op, upper) \
  (A64_AUX_VEC(size, op) | ((uint32_t)(upper) << A64_AUX_VEC_UPPER_MISC_POS))
#define A64_AUX_VEC_SHIFT(size, op, shift, upper)                         \
  (A64_AUX_VEC(size, op) | ((uint32_t)(shift) << A64_AUX_VEC_SHIFT_POS) | \
   ((uint32_t)(upper) << A64_AUX_VEC_UPPER_SHIFT_POS))

/* Three registers, same arrangement. */
#define A64_VEC3_SHADD 0x00u
#define A64_VEC3_SRHADD 0x02u
#define A64_VEC3_SHSUB 0x04u
#define A64_VEC3_CMGT 0x06u
#define A64_VEC3_CMGE 0x07u
#define A64_VEC3_SSHL 0x08u
#define A64_VEC3_SRSHL 0x0Au
#define A64_VEC3_SMAX 0x0Cu
#define A64_VEC3_SMIN 0x0Du
#define A64_VEC3_SABD 0x0Eu
#define A64_VEC3_SABA 0x0Fu
#define A64_VEC3_ADD 0x10u
#define A64_VEC3_CMTST 0x11u
#define A64_VEC3_MLA 0x12u
#define A64_VEC3_MUL 0x13u
#define A64_VEC3_SMAXP 0x14u
#define A64_VEC3_SMINP 0x15u
#define A64_VEC3_ADDP 0x17u
#define A64_VEC3_UHADD 0x20u
#define A64_VEC3_URHADD 0x22u
#define A64_VEC3_UHSUB 0x24u
#define A64_VEC3_CMHI 0x26u
#define A64_VEC3_CMHS 0x27u
#define A64_VEC3_USHL 0x28u
#define A64_VEC3_URSHL 0x2Au
#define A64_VEC3_UMAX 0x2Cu
#define A64_VEC3_UMIN 0x2Du
#define A64_VEC3_UABD 0x2Eu
#define A64_VEC3_UABA 0x2Fu
#define A64_VEC3_SUB 0x30u
#define A64_VEC3_CMEQ 0x31u
#define A64_VEC3_MLS 0x32u
#define A64_VEC3_UMAXP 0x34u
#define A64_VEC3_UMINP 0x35u

/* Two registers, miscellaneous. NOT and RBIT share a code: size 0 is NOT. */
#define A64_VEC2_REV64 0x00u
#define A64_VEC2_REV16 0x01u
#define A64_VEC2_CLS 0x04u
#define A64_VEC2_CNT 0x05u
#define A64_VEC2_CMGT_ZERO 0x08u
#define A64_VEC2_CMEQ_ZERO 0x09u
#define A64_VEC2_CMLT_ZERO 0x0Au
#define A64_VEC2_ABS 0x0Bu
#define A64_VEC2_XTN 0x12u
#define A64_VEC2_REV32 0x20u
#define A64_VEC2_CLZ 0x24u
#define A64_VEC2_NOT_RBIT 0x25u
#define A64_VEC2_CMGE_ZERO 0x28u
#define A64_VEC2_CMLE_ZERO 0x29u
#define A64_VEC2_NEG 0x2Bu

/* Shift by immediate. */
#define A64_VSHIFT_SSHR 0x00u
#define A64_VSHIFT_SSRA 0x02u
#define A64_VSHIFT_SRSHR 0x04u
#define A64_VSHIFT_SRSRA 0x06u
#define A64_VSHIFT_SHL 0x0Au
#define A64_VSHIFT_SHRN 0x10u
#define A64_VSHIFT_RSHRN 0x11u
#define A64_VSHIFT_SSHLL 0x14u
#define A64_VSHIFT_USHR 0x20u
#define A64_VSHIFT_USRA 0x22u
#define A64_VSHIFT_URSHR 0x24u
#define A64_VSHIFT_URSRA 0x26u
#define A64_VSHIFT_SRI 0x28u
#define A64_VSHIFT_SLI 0x2Au
#define A64_VSHIFT_USHLL 0x34u

/* Across lanes. */
#define A64_VREDUCE_SADDLV 0x03u
#define A64_VREDUCE_SMAXV 0x0Au
#define A64_VREDUCE_SMINV 0x1Au
#define A64_VREDUCE_ADDV 0x1Bu
#define A64_VREDUCE_UADDLV 0x23u
#define A64_VREDUCE_UMAXV 0x2Au
#define A64_VREDUCE_UMINV 0x3Au

/* Logic: U:size of the three-same encoding with opcode 00011. */
#define A64_AUX_VLOGIC_MASK 0x7u
#define A64_VLOGIC_AND 0u
#define A64_VLOGIC_BIC 1u
#define A64_VLOGIC_ORR 2u
#define A64_VLOGIC_ORN 3u
#define A64_VLOGIC_EOR 4u
#define A64_VLOGIC_BSL 5u
#define A64_VLOGIC_BIT 6u
#define A64_VLOGIC_BIF 7u

/* Permutes: the opcode field; bit 2 picks the second half / odd elements. */
#define A64_AUX_VPERM_POS 2u
#define A64_AUX_VPERM_MASK 0x7u
#define A64_AUX_VEC_PERM(size, opcode) ((uint32_t)(size) | ((uint32_t)(opcode) << A64_AUX_VPERM_POS))
#define A64_VPERM_KIND_MASK 0x3u
#define A64_VPERM_SECOND 0x4u
#define A64_VPERM_UZP 1u
#define A64_VPERM_TRN 2u
#define A64_VPERM_ZIP 3u

/* Element copies. */
#define A64_AUX_VCOPY_DST_POS 2u
#define A64_AUX_VCOPY_SRC_POS 6u
#define A64_AUX_VCOPY_INDEX_MASK 0xFu
#define A64_AUX_VCOPY_SIGNED_POS 10u
#define A64_AUX_VEC_COPY(size, dst, src, is_signed)                                         \
  ((uint32_t)(size) | ((uint32_t)(dst) << A64_AUX_VCOPY_DST_POS) |                          \
   ((uint32_t)(src) << A64_AUX_VCOPY_SRC_POS) | ((uint32_t)(is_signed) << A64_AUX_VCOPY_SIGNED_POS))

/* Modified immediate. */
#define A64_AUX_VIMM_MASK 0x3u
#define A64_VIMM_SET 0u /* MOVI, MVNI, FMOV */
#define A64_VIMM_ORR 1u /* ORR (vector, immediate) */
#define A64_VIMM_AND 2u /* BIC (vector, immediate), with the pattern inverted */

/* Advanced SIMD floating point (SIMD-2). Lanes are single (is_double 0) or
 * double (1) precision. datasize is the register width for a vector form
 * (64 or 128), the element width for a scalar form (one lane), and the
 * source width for a reduction (VEC_FP_REDUCE) and for the narrow side of
 * VEC_FP_CVT_PREC.
 *
 *   VEC_FP_ARITH3, VEC_FP_ARITH1, VEC_FP_REDUCE: aux = A64_AUX_VFP(is_double, op),
 *     op one of the A64_VFP3_*, A64_VFP2_* or A64_VFPRED_* codes below.
 *   VEC_FP_ELEM: A64_AUX_VFP_ELEM(is_double, op, index), op an A64_VFPE_* code;
 *     rm is the full M:Rm register number.
 *   VEC_FP_ROUND_INT, VEC_FP_TO_INT, VEC_FP_FROM_INT: the scalar layouts
 *     (A64_AUX_FP_RINT, A64_AUX_FP_INT, whose 64-bit integer bit equals the
 *     lane width here) widened by A64_AUX_VFP_WIDE with the lane width.
 *   VEC_FP_CVT_PREC: A64_AUX_VFP_CVT(kind, wide_is_double, upper). */
#define A64_AUX_VFP_DOUBLE_MASK 0x1u
#define A64_AUX_VFP_OP_POS 1u
#define A64_AUX_VFP_OP_MASK 0x7Fu
#define A64_AUX_VFP_INDEX_POS 8u
#define A64_AUX_VFP_INDEX_MASK 0x3u
#define A64_AUX_VFP_DOUBLE_POS 15u
#define A64_AUX_VFP(is_double, op) ((uint32_t)(is_double) | ((uint32_t)(op) << A64_AUX_VFP_OP_POS))
#define A64_AUX_VFP_ELEM(is_double, op, index) \
  (A64_AUX_VFP(is_double, op) | ((uint32_t)(index) << A64_AUX_VFP_INDEX_POS))
#define A64_AUX_VFP_WIDE(aux, is_double) ((uint32_t)(aux) | ((uint32_t)(is_double) << A64_AUX_VFP_DOUBLE_POS))

/* Operation codes: the encodings' U, a (size<1>) and opcode bits. */
#define A64_VFP_OP3(u, a, opc) (((uint32_t)(u) << 4) | ((uint32_t)(a) << 3) | (uint32_t)(opc))
#define A64_VFP_OP2(u, a, opc) (((uint32_t)(u) << 6) | ((uint32_t)(a) << 5) | (uint32_t)(opc))
#define A64_VFP_OPE(u, opc) (((uint32_t)(u) << 4) | (uint32_t)(opc))

/* Three-same (opcode 11xxx, its low three bits here). */
#define A64_VFP3_FMAXNM A64_VFP_OP3(0, 0, 0)
#define A64_VFP3_FMLA A64_VFP_OP3(0, 0, 1)
#define A64_VFP3_FADD A64_VFP_OP3(0, 0, 2)
#define A64_VFP3_FMULX A64_VFP_OP3(0, 0, 3)
#define A64_VFP3_FCMEQ A64_VFP_OP3(0, 0, 4)
#define A64_VFP3_FMAX A64_VFP_OP3(0, 0, 6)
#define A64_VFP3_FRECPS A64_VFP_OP3(0, 0, 7)
#define A64_VFP3_FMINNM A64_VFP_OP3(0, 1, 0)
#define A64_VFP3_FMLS A64_VFP_OP3(0, 1, 1)
#define A64_VFP3_FSUB A64_VFP_OP3(0, 1, 2)
#define A64_VFP3_FMIN A64_VFP_OP3(0, 1, 6)
#define A64_VFP3_FRSQRTS A64_VFP_OP3(0, 1, 7)
#define A64_VFP3_FMAXNMP A64_VFP_OP3(1, 0, 0)
#define A64_VFP3_FADDP A64_VFP_OP3(1, 0, 2)
#define A64_VFP3_FMUL A64_VFP_OP3(1, 0, 3)
#define A64_VFP3_FCMGE A64_VFP_OP3(1, 0, 4)
#define A64_VFP3_FACGE A64_VFP_OP3(1, 0, 5)
#define A64_VFP3_FMAXP A64_VFP_OP3(1, 0, 6)
#define A64_VFP3_FDIV A64_VFP_OP3(1, 0, 7)
#define A64_VFP3_FMINNMP A64_VFP_OP3(1, 1, 0)
#define A64_VFP3_FABD A64_VFP_OP3(1, 1, 2)
#define A64_VFP3_FCMGT A64_VFP_OP3(1, 1, 4)
#define A64_VFP3_FACGT A64_VFP_OP3(1, 1, 5)
#define A64_VFP3_FMINP A64_VFP_OP3(1, 1, 6)

/* Two-register miscellaneous, other than rounding and conversions. */
#define A64_VFP2_FCMGT_ZERO A64_VFP_OP2(0, 1, 12)
#define A64_VFP2_FCMEQ_ZERO A64_VFP_OP2(0, 1, 13)
#define A64_VFP2_FCMLT_ZERO A64_VFP_OP2(0, 1, 14)
#define A64_VFP2_FABS A64_VFP_OP2(0, 1, 15)
#define A64_VFP2_URECPE A64_VFP_OP2(0, 1, 28)
#define A64_VFP2_FRECPE A64_VFP_OP2(0, 1, 29)
#define A64_VFP2_FRECPX A64_VFP_OP2(0, 1, 31)
#define A64_VFP2_FCMGE_ZERO A64_VFP_OP2(1, 1, 12)
#define A64_VFP2_FCMLE_ZERO A64_VFP_OP2(1, 1, 13)
#define A64_VFP2_FNEG A64_VFP_OP2(1, 1, 15)
#define A64_VFP2_URSQRTE A64_VFP_OP2(1, 1, 28)
#define A64_VFP2_FRSQRTE A64_VFP_OP2(1, 1, 29)
#define A64_VFP2_FSQRT A64_VFP_OP2(1, 1, 31)

/* Reductions: across lanes (FMAXNMV ...) and scalar pairwise (FADDP ...),
 * which share their operation. */
#define A64_VFPRED_MAXNUM A64_VFP_OP2(1, 0, 12)
#define A64_VFPRED_ADD A64_VFP_OP2(1, 0, 13)
#define A64_VFPRED_MAX A64_VFP_OP2(1, 0, 15)
#define A64_VFPRED_MINNUM A64_VFP_OP2(1, 1, 12)
#define A64_VFPRED_MIN A64_VFP_OP2(1, 1, 15)

/* By element. */
#define A64_VFPE_FMLA A64_VFP_OPE(0, 1)
#define A64_VFPE_FMLS A64_VFP_OPE(0, 5)
#define A64_VFPE_FMUL A64_VFP_OPE(0, 9)
#define A64_VFPE_FMULX A64_VFP_OPE(1, 9)

/* VEC_FP_CVT_PREC: FCVTL(2) widens the lower (upper) half's lanes; FCVTN(2)
 * and FCVTXN(2) narrow into the lower half, zeroing the upper, or into the
 * upper half, keeping the lower. wide_is_double: S<->D, else H<->S. */
#define A64_VFPCVT_LONG 0u
#define A64_VFPCVT_NARROW 1u
#define A64_VFPCVT_NARROW_ODD 2u
#define A64_AUX_VFPCVT_KIND_MASK 0x3u
#define A64_AUX_VFPCVT_DOUBLE_POS 2u
#define A64_AUX_VFPCVT_UPPER_POS 3u
#define A64_AUX_VFP_CVT(kind, wide_is_double, upper)                                \
  ((uint32_t)(kind) | ((uint32_t)(wide_is_double) << A64_AUX_VFPCVT_DOUBLE_POS) | \
   ((uint32_t)(upper) << A64_AUX_VFPCVT_UPPER_POS))

/* Advanced SIMD integer, second part (SIMD-4): saturating arithmetic,
 * long, wide and narrow ("three different") forms, by-element forms, the
 * scalar integer forms and the table lookups. Vector forms keep datasize as
 * the vector width (the encoding's Q); scalar forms give the width of the
 * scalar result. Every form that can saturate has A64_IMPLICIT_FPSR_QC.
 *   VEC_ARITH3, VEC_ARITH1, VEC_SHIFT_IMM, VEC_REDUCE gain the codes below,
 *                           in their SIMD-1 layouts. ADDP (scalar) is
 *                           VEC_REDUCE with A64_VREDUCE_ADDV over 2D, and
 *                           DUP (element, scalar) is VEC_DUP_ELEM with
 *                           datasize the element width.
 *   VEC_ARITH3_SCALAR       A64_AUX_VEC(size, op), op an A64_VEC3_* code
 *   VEC_ARITH1_SCALAR       A64_AUX_VEC_MISC(size, op, 0), op an A64_VEC2_*
 *                           code; for SQXTN, UQXTN and SQXTUN size is the
 *                           destination's
 *   VEC_SHIFT_IMM_SCALAR    A64_AUX_VEC_SHIFT(size, op, shift, 0); for the
 *                           narrowing shifts size is the destination's
 *   VEC_ARITH3_DIFF         A64_AUX_VEC_LONG: [1:0] size of the narrow
 *                           elements, [7:2] U:opcode (A64_VEC3D_*), [8]
 *                           upper half (the "2" forms), [9] scalar
 *   VEC_ELEM                A64_AUX_VEC_ELEM: [1:0] size (1 H, 2 S) of the
 *                           multiplied elements, [7:2] U:opcode (A64_VELEM_*),
 *                           [8] upper half, [9] scalar, [12:10] index of the
 *                           Vm element. With H elements Vm is V0-V15.
 *   VEC_TABLE               A64_AUX_VTBL: [1:0] table registers - 1, [2] TBX */

/* Three registers, same arrangement (VEC_ARITH3, VEC_ARITH3_SCALAR). */
#define A64_VEC3_SQADD 0x01u
#define A64_VEC3_SQSUB 0x05u
#define A64_VEC3_SQSHL 0x09u
#define A64_VEC3_SQRSHL 0x0Bu
#define A64_VEC3_SQDMULH 0x16u
#define A64_VEC3_UQADD 0x21u
#define A64_VEC3_UQSUB 0x25u
#define A64_VEC3_UQSHL 0x29u
#define A64_VEC3_UQRSHL 0x2Bu
#define A64_VEC3_PMUL 0x33u
#define A64_VEC3_SQRDMULH 0x36u

/* Two registers, miscellaneous (VEC_ARITH1, VEC_ARITH1_SCALAR). SQXTN,
 * UQXTN, SQXTUN and SHLL keep the upper-half bit of A64_AUX_VEC_MISC. */
#define A64_VEC2_SADDLP 0x02u
#define A64_VEC2_SUQADD 0x03u
#define A64_VEC2_SADALP 0x06u
#define A64_VEC2_SQABS 0x07u
#define A64_VEC2_SQXTN 0x14u
#define A64_VEC2_UADDLP 0x22u
#define A64_VEC2_USQADD 0x23u
#define A64_VEC2_UADALP 0x26u
#define A64_VEC2_SQNEG 0x27u
#define A64_VEC2_SQXTUN 0x32u
#define A64_VEC2_SHLL 0x33u
#define A64_VEC2_UQXTN 0x34u

/* Shift by immediate (VEC_SHIFT_IMM, VEC_SHIFT_IMM_SCALAR). */
#define A64_VSHIFT_SQSHL 0x0Eu
#define A64_VSHIFT_SQSHRN 0x12u
#define A64_VSHIFT_SQRSHRN 0x13u
#define A64_VSHIFT_SQSHLU 0x2Cu
#define A64_VSHIFT_UQSHL 0x2Eu
#define A64_VSHIFT_SQSHRUN 0x30u
#define A64_VSHIFT_SQRSHRUN 0x31u
#define A64_VSHIFT_UQSHRN 0x32u
#define A64_VSHIFT_UQRSHRN 0x33u

/* Three registers, different arrangements: U:opcode. */
#define A64_AUX_VEC_UPPER_POS 8u
#define A64_AUX_VEC_SCALAR_POS 9u
#define A64_AUX_VEC_LONG(size, op, upper, scalar)                               \
  (A64_AUX_VEC(size, op) | ((uint32_t)(upper) << A64_AUX_VEC_UPPER_POS) | \
   ((uint32_t)(scalar) << A64_AUX_VEC_SCALAR_POS))
#define A64_VEC3D_SADDL 0x00u
#define A64_VEC3D_SADDW 0x01u
#define A64_VEC3D_SSUBL 0x02u
#define A64_VEC3D_SSUBW 0x03u
#define A64_VEC3D_ADDHN 0x04u
#define A64_VEC3D_SABAL 0x05u
#define A64_VEC3D_SUBHN 0x06u
#define A64_VEC3D_SABDL 0x07u
#define A64_VEC3D_SMLAL 0x08u
#define A64_VEC3D_SQDMLAL 0x09u
#define A64_VEC3D_SMLSL 0x0Au
#define A64_VEC3D_SQDMLSL 0x0Bu
#define A64_VEC3D_SMULL 0x0Cu
#define A64_VEC3D_SQDMULL 0x0Du
#define A64_VEC3D_PMULL 0x0Eu
#define A64_VEC3D_UADDL 0x20u
#define A64_VEC3D_UADDW 0x21u
#define A64_VEC3D_USUBL 0x22u
#define A64_VEC3D_USUBW 0x23u
#define A64_VEC3D_RADDHN 0x24u
#define A64_VEC3D_UABAL 0x25u
#define A64_VEC3D_RSUBHN 0x26u
#define A64_VEC3D_UABDL 0x27u
#define A64_VEC3D_UMLAL 0x28u
#define A64_VEC3D_UMLSL 0x2Au
#define A64_VEC3D_UMULL 0x2Cu

/* By element: U:opcode. */
#define A64_AUX_VELEM_INDEX_POS 10u
#define A64_AUX_VELEM_INDEX_MASK 0x7u
#define A64_AUX_VEC_ELEM(size, op, upper, scalar, index) \
  (A64_AUX_VEC_LONG(size, op, upper, scalar) | ((uint32_t)(index) << A64_AUX_VELEM_INDEX_POS))
#define A64_VELEM_SMLAL 0x02u
#define A64_VELEM_SQDMLAL 0x03u
#define A64_VELEM_SMLSL 0x06u
#define A64_VELEM_SQDMLSL 0x07u
#define A64_VELEM_MUL 0x08u
#define A64_VELEM_SMULL 0x0Au
#define A64_VELEM_SQDMULL 0x0Bu
#define A64_VELEM_SQDMULH 0x0Cu
#define A64_VELEM_SQRDMULH 0x0Du
#define A64_VELEM_MLA 0x20u
#define A64_VELEM_UMLAL 0x22u
#define A64_VELEM_MLS 0x24u
#define A64_VELEM_UMLSL 0x26u
#define A64_VELEM_UMULL 0x2Au

/* TBL, TBX. */
#define A64_AUX_VTBL_LEN_MASK 0x3u
#define A64_AUX_VTBL_TBX_POS 2u
#define A64_AUX_VTBL(length, is_tbx) \
  ((uint32_t)((length) - 1u) | ((uint32_t)(is_tbx) << A64_AUX_VTBL_TBX_POS))

/* ---- Cryptographic Extension and CRC32 (crypto_ext.h; DESIGN.md 1.6) ----
 *
 * Family                  aux
 *   CRYPTO_AES              A64_CRYPTO_AES*: AESE, AESD, AESMC, AESIMC (the
 *                           opcode field [16:12] minus 4). Vd is read by
 *                           AESE and AESD (the state), Vn is the key or the
 *                           input.
 *   CRYPTO_SHA3             A64_CRYPTO_SHA3_*: the opcode field [14:12] of
 *                           SHA1C, SHA1P, SHA1M, SHA1SU0, SHA256H, SHA256H2,
 *                           SHA256SU1 (three registers; every form reads Vd).
 *   CRYPTO_SHA2             A64_CRYPTO_SHA2_*: the opcode field [16:12] of
 *                           SHA1H, SHA1SU1, SHA256SU0 (two registers; the
 *                           SU forms read Vd).
 *   CRC32                   A64_AUX_CRC32: [1:0] log2 of the bytes taken
 *                           from Rm, [2] CRC32C (Castagnoli polynomial).
 * PMULL and PMULL2 of 64-bit elements are VEC_ARITH3_DIFF with size 3 and
 * A64_VEC3D_PMULL: one 128-bit product. Every form here is interpreter-only
 * (jit_tier 0; WASM_JIT.md J7.9 gives them no helper). */
#define A64_CRYPTO_AESE 0u
#define A64_CRYPTO_AESD 1u
#define A64_CRYPTO_AESMC 2u
#define A64_CRYPTO_AESIMC 3u
#define A64_CRYPTO_SHA3_SHA1C 0u
#define A64_CRYPTO_SHA3_SHA1P 1u
#define A64_CRYPTO_SHA3_SHA1M 2u
#define A64_CRYPTO_SHA3_SHA1SU0 3u
#define A64_CRYPTO_SHA3_SHA256H 4u
#define A64_CRYPTO_SHA3_SHA256H2 5u
#define A64_CRYPTO_SHA3_SHA256SU1 6u
#define A64_CRYPTO_SHA2_SHA1H 0u
#define A64_CRYPTO_SHA2_SHA1SU1 1u
#define A64_CRYPTO_SHA2_SHA256SU0 2u
#define A64_AUX_CRC32_SIZE_MASK 0x3u
#define A64_AUX_CRC32_C_POS 2u
#define A64_AUX_CRC32(sz, c) ((uint32_t)(sz) | ((uint32_t)(c) << A64_AUX_CRC32_C_POS))

/* SVC, BRK: aux is the 16-bit immediate. HINT: aux is CRm:op2 (7 bits).
 * BARRIER: aux is CRm. MRS, MSR: imm is the system register's encoding
 * (instruction bits [20:5], as CPU_SYSREG_ENCODE in cpu.h). SYSTEM_OP:
 * imm is op1:CRn:CRm:op2 (instruction bits [18:5] shifted down). */

#endif /* SWITCH_CPU_A64_INSN_H */
