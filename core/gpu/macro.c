#include "gpu/macro.h"

#include "common/log.h"

/* Instruction fields. */
#define OPERATION_MASK 0x7u
#define RESULT_SHIFT 4u
#define RESULT_MASK 0x7u
#define EXIT_BIT (1u << 7)
#define DESTINATION_SHIFT 8u
#define SOURCE_A_SHIFT 11u
#define SOURCE_B_SHIFT 14u
#define REGISTER_MASK 0x7u
#define ALU_SHIFT 17u
#define ALU_MASK 0x1Fu
#define FIELD_SOURCE_SHIFT 17u
#define FIELD_SIZE_SHIFT 22u
#define FIELD_DESTINATION_SHIFT 27u
#define FIELD_MASK 0x1Fu
#define IMMEDIATE_SHIFT 14u
#define IMMEDIATE_SIGN 0x20000u /* its top bit, of 18 */
#define BRANCH_NOT_ZERO_BIT (1u << 4)
#define BRANCH_NO_DELAY_BIT (1u << 5)

/* What a result means as a method address. */
#define METHOD_MASK 0xFFFu
#define INCREMENT_SHIFT 12u
#define INCREMENT_MASK 0x3Fu

typedef enum Operation {
  OPERATION_ALU = 0,
  OPERATION_ADD_IMMEDIATE = 1,
  OPERATION_INSERT = 2,             /* a field of B into A */
  OPERATION_EXTRACT_SHIFT_LEFT = 3, /* a field of B, from bit A */
  OPERATION_EXTRACT_TO = 4,         /* a field of B, to bit A */
  OPERATION_READ = 5,
  OPERATION_BRANCH = 7,
} Operation;

typedef enum Alu {
  ALU_ADD = 0,
  ALU_ADD_CARRY = 1,
  ALU_SUBTRACT = 2,
  ALU_SUBTRACT_BORROW = 3,
  ALU_XOR = 8,
  ALU_OR = 9,
  ALU_AND = 10,
  ALU_AND_NOT = 11,
  ALU_NAND = 12,
} Alu;

/* What happens to an instruction's result. "Fetch" puts the next parameter
 * into the destination register; the others put the result there. */
typedef enum Result_Mode {
  RESULT_IGNORE_FETCH = 0,
  RESULT_MOVE = 1,
  RESULT_ADDRESS = 2,
  RESULT_SEND_FETCH = 3,
  RESULT_SEND = 4,
  RESULT_ADDRESS_FETCH = 5,
  RESULT_ADDRESS_SEND_PARAMETER = 6,
  RESULT_ADDRESS_SEND_BITS = 7, /* sends the result's increment field */
} Result_Mode;

void macro_load_code(Macro_Memory *memory, uint32_t word) {
  if (memory->code_pointer >= MACRO_CODE_WORDS) {
    log_warn("[macro] upload to word 0x%x, outside code memory", memory->code_pointer);
    return;
  }
  memory->code[memory->code_pointer++] = word;
}

void macro_load_start(Macro_Memory *memory, uint32_t address) {
  if (memory->start_pointer >= MACRO_COUNT) {
    log_warn("[macro] start address for macro %u, which does not exist", memory->start_pointer);
    return;
  }
  memory->start[memory->start_pointer++] = address;
}

void macro_start(Macro_Processor *macro, const Macro_Memory *memory, uint32_t index,
                 uint32_t parameter) {
  const uint32_t pc = memory->start[index % MACRO_COUNT];
  *macro = (Macro_Processor){.status = MACRO_RUNNING, .pc = pc, .next_pc = pc + 1u};
  macro->registers[1] = parameter;
}

void macro_parameter(Macro_Processor *macro, uint32_t value) {
  if (macro->status != MACRO_NEEDS_PARAMETER) {
    log_warn("[macro] parameter 0x%x that no macro asked for", value);
    return;
  }
  macro->parameter = value;
  macro->has_parameter = true;
  macro->status = MACRO_RUNNING;
}

void macro_abort(Macro_Processor *macro) { *macro = (Macro_Processor){.status = MACRO_IDLE}; }

static uint32_t source_a(const Macro_Processor *macro, uint32_t word) {
  return macro->registers[word >> SOURCE_A_SHIFT & REGISTER_MASK];
}

static uint32_t source_b(const Macro_Processor *macro, uint32_t word) {
  return macro->registers[word >> SOURCE_B_SHIFT & REGISTER_MASK];
}

static uint32_t immediate_of(uint32_t word) {
  return ((word >> IMMEDIATE_SHIFT) ^ IMMEDIATE_SIGN) - IMMEDIATE_SIGN;
}

static uint32_t shift_left(uint32_t value, uint32_t by) { return by < 32u ? value << by : 0u; }
static uint32_t shift_right(uint32_t value, uint32_t by) { return by < 32u ? value >> by : 0u; }

/* False for an operation that does not exist. */
static bool run_alu(uint32_t operation, uint32_t a, uint32_t b, bool *carry, uint32_t *out) {
  uint64_t wide = 0;
  switch ((Alu)operation) {
    case ALU_ADD: wide = (uint64_t)a + b; break;
    case ALU_ADD_CARRY: wide = (uint64_t)a + b + (*carry ? 1u : 0u); break;
    /* Carry after a subtraction means "no borrow". */
    case ALU_SUBTRACT: wide = (uint64_t)a + (uint32_t)~b + 1u; break;
    case ALU_SUBTRACT_BORROW: wide = (uint64_t)a + (uint32_t)~b + (*carry ? 1u : 0u); break;
    case ALU_XOR: *out = a ^ b; return true;
    case ALU_OR: *out = a | b; return true;
    case ALU_AND: *out = a & b; return true;
    case ALU_AND_NOT: *out = a & ~b; return true;
    case ALU_NAND: *out = ~(a & b); return true;
    default: return false;
  }
  *out = (uint32_t)wide;
  *carry = (wide >> 32) != 0;
  return true;
}

/* The value of anything but a branch. False: no such instruction. */
static bool compute(const Macro_Processor *macro, const Macro_Host *host, uint32_t word,
                    bool *carry, uint32_t *out) {
  const uint32_t a = source_a(macro, word);
  const uint32_t b = source_b(macro, word);
  const uint32_t from = word >> FIELD_SOURCE_SHIFT & FIELD_MASK;
  const uint32_t mask = (1u << (word >> FIELD_SIZE_SHIFT & FIELD_MASK)) - 1u;
  const uint32_t to = word >> FIELD_DESTINATION_SHIFT & FIELD_MASK;
  switch ((Operation)(word & OPERATION_MASK)) {
    case OPERATION_ALU: return run_alu(word >> ALU_SHIFT & ALU_MASK, a, b, carry, out);
    case OPERATION_ADD_IMMEDIATE: *out = a + immediate_of(word); return true;
    case OPERATION_INSERT: *out = (a & ~(mask << to)) | (b >> from & mask) << to; return true;
    case OPERATION_EXTRACT_SHIFT_LEFT: *out = (shift_right(b, a) & mask) << to; return true;
    case OPERATION_EXTRACT_TO: *out = shift_left(b >> from & mask, a); return true;
    case OPERATION_READ:
      *out = host->read(host->userdata, (a + immediate_of(word)) & METHOD_MASK);
      return true;
    case OPERATION_BRANCH:
    default: return false;
  }
}

static bool mode_fetches(Result_Mode mode) {
  return mode == RESULT_IGNORE_FETCH || mode == RESULT_SEND_FETCH ||
         mode == RESULT_ADDRESS_FETCH || mode == RESULT_ADDRESS_SEND_PARAMETER;
}

typedef enum Outcome {
  OUTCOME_DONE,
  OUTCOME_REFUSED,
  OUTCOME_NEEDS_PARAMETER,
  OUTCOME_ILLEGAL,
} Outcome;

/* Everything but flow control. Only OUTCOME_DONE changes the processor. */
static Outcome run_operation(Macro_Processor *macro, const Macro_Host *host, uint32_t word) {
  const Result_Mode mode = (Result_Mode)(word >> RESULT_SHIFT & RESULT_MASK);
  if (mode_fetches(mode) && !macro->has_parameter) return OUTCOME_NEEDS_PARAMETER;
  bool carry = macro->carry;
  uint32_t result = 0;
  if (!compute(macro, host, word, &carry, &result)) return OUTCOME_ILLEGAL;

  uint32_t address = macro->method_address;
  uint32_t increment = macro->method_increment;
  if (mode == RESULT_ADDRESS || mode == RESULT_ADDRESS_FETCH ||
      mode == RESULT_ADDRESS_SEND_PARAMETER || mode == RESULT_ADDRESS_SEND_BITS) {
    address = result & METHOD_MASK;
    increment = result >> INCREMENT_SHIFT & INCREMENT_MASK;
  }
  if (mode == RESULT_SEND || mode == RESULT_SEND_FETCH || mode == RESULT_ADDRESS_SEND_PARAMETER ||
      mode == RESULT_ADDRESS_SEND_BITS) {
    const uint32_t value = mode == RESULT_ADDRESS_SEND_PARAMETER ? macro->parameter
                           : mode == RESULT_ADDRESS_SEND_BITS   ? increment
                                                                : result;
    if (!host->write(host->userdata, address, value)) return OUTCOME_REFUSED;
    address = (address + increment) & METHOD_MASK;
  }

  const bool loads_parameter = mode_fetches(mode) && mode != RESULT_ADDRESS_SEND_PARAMETER;
  const uint32_t destination = word >> DESTINATION_SHIFT & REGISTER_MASK;
  if (destination != 0) {
    macro->registers[destination] = loads_parameter ? macro->parameter : result;
  }
  if (mode_fetches(mode)) macro->has_parameter = false;
  macro->carry = carry;
  macro->method_address = address;
  macro->method_increment = increment;
  return OUTCOME_DONE;
}

static bool branch_taken(const Macro_Processor *macro, uint32_t word) {
  return (source_a(macro, word) != 0) == ((word & BRANCH_NOT_ZERO_BIT) != 0);
}

Macro_Status macro_run(Macro_Processor *macro, const Macro_Memory *memory, const Macro_Host *host,
                       uint32_t max_instructions, uint32_t *executed) {
  for (uint32_t done = 0; macro->status == MACRO_RUNNING && done < max_instructions; done++) {
    if (macro->pc >= MACRO_CODE_WORDS || macro->executed >= MACRO_MAX_INSTRUCTIONS) {
      log_warn("[macro] stopped at word 0x%x after %u instructions", macro->pc, macro->executed);
      macro_abort(macro);
      break;
    }
    const uint32_t word = memory->code[macro->pc];
    const uint32_t pc = macro->pc;
    const bool last = macro->exiting;
    bool taken = false;
    if ((word & OPERATION_MASK) == OPERATION_BRANCH) {
      taken = branch_taken(macro, word);
    } else {
      const Outcome outcome = run_operation(macro, host, word);
      if (outcome == OUTCOME_REFUSED) break;
      if (outcome == OUTCOME_NEEDS_PARAMETER) {
        macro->status = MACRO_NEEDS_PARAMETER;
        break;
      }
      if (outcome == OUTCOME_ILLEGAL) {
        log_warn("[macro] unknown instruction 0x%08x at word 0x%x", word, pc);
        macro_abort(macro);
        break;
      }
    }
    (*executed)++;
    macro->executed++;
    if (last) {
      macro_abort(macro);
      break;
    }
    macro->exiting = (word & EXIT_BIT) != 0 && !taken && !macro->branching;
    macro->branching = taken && (word & BRANCH_NO_DELAY_BIT) == 0;
    macro->pc = macro->next_pc;
    macro->next_pc = macro->pc + 1u;
    if (taken) {
      const uint32_t target = pc + immediate_of(word);
      if (word & BRANCH_NO_DELAY_BIT) {
        macro->pc = target;
        macro->next_pc = target + 1u;
      } else {
        macro->next_pc = target;
      }
    }
  }
  return macro->status;
}
