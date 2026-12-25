/**
 * The 3D engine's macro processor (MME). See docs/DESIGN.md section 13.
 *
 * Programs upload small programs to it at start-up and call them through
 * registers 0xE00 and up: writing 0xE00 + 2n starts macro n with one
 * parameter, each write to 0xE01 + 2n passes another. A macro computes,
 * reads back registers and writes methods. It is not optional: in deko3d
 * even a plain color clear and the whole engine set-up go through macros.
 *
 * A macro that needs a parameter which has not come yet stops there and goes
 * on when it does, as on hardware. The same mechanism covers a method that
 * cannot be carried out now: an instruction happens in full or not at all,
 * and macro_run picks up at the same one.
 *
 * The machine: 32-bit instructions, eight registers (r0 reads as 0), a carry
 * flag, a method address with an increment. Taken branches and `exit` act
 * after the next instruction (the delay slot), except branches marked as
 * having none. An `exit` on a branch counts only if the branch is not taken,
 * and one in the delay slot of a taken branch does not count: deko3d's fill
 * loop is written that way and runs on hardware.
 *
 * Instruction encodings and rules from envytools (envydis/macro.c, MIT),
 * written for Fermi. deko3d's assembler sources, which run on this GPU, use
 * the same operations. Not confirmed for this GPU: how much code memory it
 * has, and what happens to parameters left over when a macro ends (envytools
 * says hardware raises an error; they are logged and dropped here).
 */
#ifndef SWITCH_GPU_MACRO_H
#define SWITCH_GPU_MACRO_H

#include <stdbool.h>
#include <stdint.h>

#define MACRO_REGISTER_COUNT 8u
/* What the method numbers have room for: (0x1000 - 0xE00) / 2. */
#define MACRO_COUNT 256u
/* envytools: 0x800 words on Fermi. Twice that, as this GPU's is not known. */
#define MACRO_CODE_WORDS 0x1000u
/* Per macro call. A macro that runs longer is taken to be in an endless loop:
 * it is logged and stopped. */
#define MACRO_MAX_INSTRUCTIONS (1u << 20)

/* What a channel uploaded. */
typedef struct Macro_Memory {
  uint32_t code[MACRO_CODE_WORDS];
  uint32_t start[MACRO_COUNT]; /* word index into code */
  uint32_t code_pointer;       /* the next upload goes here */
  uint32_t start_pointer;
} Macro_Memory;

/* Uploads: registers 0x45 to 0x48. A write past the end is logged and
 * dropped. */
void macro_load_code(Macro_Memory *memory, uint32_t word);
void macro_load_start(Macro_Memory *memory, uint32_t address);

/* A macro's view of the engine. */
typedef struct Macro_Host {
  void *userdata;
  /* Carries out a method write. False: not now, and nothing was changed. */
  bool (*write)(void *userdata, uint32_t method, uint32_t value);
  uint32_t (*read)(void *userdata, uint32_t method);
} Macro_Host;

typedef enum Macro_Status {
  MACRO_IDLE = 0,
  MACRO_RUNNING,         /* stopped by the host or by max_instructions: call macro_run again */
  MACRO_NEEDS_PARAMETER, /* macro_parameter, then macro_run */
} Macro_Status;

/* All zero: idle. */
typedef struct Macro_Processor {
  Macro_Status status;
  uint32_t registers[MACRO_REGISTER_COUNT];
  bool carry;
  uint32_t pc;
  uint32_t next_pc; /* pc + 1, or a branch target during its delay slot */
  bool branching;   /* this instruction is a taken branch's delay slot */
  bool exiting;     /* this instruction is the last */
  uint32_t method_address;
  uint32_t method_increment;
  uint32_t parameter;
  bool has_parameter;
  uint32_t executed;
} Macro_Processor;

/* Starts macro `index` with its first parameter in r1. The processor must be
 * idle. */
void macro_start(Macro_Processor *macro, const Macro_Memory *memory, uint32_t index,
                 uint32_t parameter);
/* The parameter MACRO_NEEDS_PARAMETER asks for. */
void macro_parameter(Macro_Processor *macro, uint32_t value);
/* Runs until the macro ends, needs a parameter, is refused a write, or has
 * done max_instructions. An unknown instruction or a pc outside the code
 * ends it, logged. Adds what it executed to *executed. */
Macro_Status macro_run(Macro_Processor *macro, const Macro_Memory *memory,
                       const Macro_Host *host, uint32_t max_instructions, uint32_t *executed);
/* Drops a macro that is still waiting. */
void macro_abort(Macro_Processor *macro);

#endif /* SWITCH_GPU_MACRO_H */
