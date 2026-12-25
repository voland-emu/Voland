/**
 * core/gpu/macro unit test, data-driven: code and parameters in, method
 * writes out. Every case runs four ways, and all must write the same:
 * straight through; with each write refused the first time; one instruction
 * per call; with each parameter delivered only when asked for.
 *
 * Instructions are put together from envytools' table (envydis/macro.c), not
 * from the names in the source.
 */
#define CHECK_NAME "macro_test"
#include "check.h"

#include "gpu/macro.h"

#include <string.h>

/* What to do with the result (bits 4-6), with the destination in 8-10. */
#define FETCH(d) (0x00u | (d) << 8)      /* ignore; d = parameter */
#define MOV(d) (0x10u | (d) << 8)
#define MADDR(d) (0x20u | (d) << 8)
#define SEND_FETCH(d) (0x30u | (d) << 8)
#define SEND(d) (0x40u | (d) << 8)
#define MADDR_FETCH(d) (0x50u | (d) << 8)
#define MADDR_SENDP(d) (0x60u | (d) << 8) /* d = result; sends a parameter */
#define MADDR_SENDB(d) (0x70u | (d) << 8) /* d = result; sends its bits 12-17 */
#define EXIT 0x80u

#define A(r) ((uint32_t)(r) << 11)
#define B(r) ((uint32_t)(r) << 14)
#define ALU(op, a, b) ((uint32_t)(op) << 17 | A(a) | B(b)) /* op as in the table, bits 17-21 */
#define ADDI(a, imm) (0x1u | A(a) | (uint32_t)(imm) << 14)
#define IMM(imm) ADDI(0, imm)
#define INSERT(a, b, from, size, to) \
  (0x2u | A(a) | B(b) | (uint32_t)(from) << 17 | (uint32_t)(size) << 22 | (uint32_t)(to) << 27)
#define EXTRACT_AT(b, a, size, to) (0x3u | A(a) | B(b) | (uint32_t)(size) << 22 | (uint32_t)(to) << 27)
#define EXTRACT_TO(b, from, size, a) (0x4u | A(a) | B(b) | (uint32_t)(from) << 17 | (uint32_t)(size) << 22)
#define READ(a, imm) (0x5u | A(a) | (uint32_t)(imm) << 14)
#define BZ(r, by) (0x07u | A(r) | (uint32_t)(by) << 14)
#define BNZ(r, by) (0x17u | A(r) | (uint32_t)(by) << 14)
#define NO_DELAY 0x20u
#define NOP 0x11u

#define MAX_CODE 28
#define MAX_PARAMETERS 8
#define MAX_WRITES 24

typedef struct Write {
  uint32_t method, value;
} Write;

typedef struct Case {
  const char *name;
  uint32_t code[MAX_CODE];
  uint32_t parameters[MAX_PARAMETERS]; /* the first starts the macro */
  uint32_t parameter_count;
  Write writes[MAX_WRITES];
  uint32_t write_count;
} Case;

/* Sends r<n> to the current address; the last instruction of a macro. */
#define OUT(r) (SEND(0) | ALU(0, r, 0))
#define END (NOP | EXIT), NOP

static const Case k_cases[] = {
    /* Arithmetic: r1 and r2 are parameters. */
    {"logic",
     {FETCH(2), MADDR(0) | IMM(0x1100), OUT(1), SEND(0) | ALU(8, 1, 2), SEND(0) | ALU(9, 1, 2),
      SEND(0) | ALU(10, 1, 2), SEND(0) | ALU(11, 1, 2), SEND(0) | ALU(12, 1, 2), END},
     {0xF0F01234, 0xFF00FF00}, 2,
     {{0x100, 0xF0F01234}, {0x101, 0x0FF0ED34}, {0x102, 0xFFF0FF34}, {0x103, 0xF0001200},
      {0x104, 0x00F00034}, {0x105, 0x0FFFEDFF}}, 6},
    {"64-bit add and subtract", /* {r2,r1} and {r4,r3} */
     {FETCH(2), FETCH(3), FETCH(4), MADDR(0) | IMM(0x1200), SEND(0) | ALU(0, 1, 3),
      SEND(0) | ALU(1, 2, 4), SEND(0) | ALU(2, 1, 3), SEND(0) | ALU(3, 2, 4),
      SEND(0) | ALU(2, 3, 1), SEND(0) | ALU(3, 4, 2), END},
     {0xFFFFFFFF, 5, 2, 1}, 4,
     {{0x200, 1}, {0x201, 7}, {0x202, 0xFFFFFFFD}, {0x203, 4}, {0x204, 3}, {0x205, 0xFFFFFFFB}}, 6},
    {"immediates",
     {MADDR(0) | IMM(0x1300), SEND(0) | IMM(0x1FFFF), SEND(0) | IMM(0x3FFFF), SEND(0) | IMM(0x20000),
      SEND(0) | ADDI(1, 0x3FFFE), END},
     {5}, 1, {{0x300, 0x1FFFF}, {0x301, 0xFFFFFFFF}, {0x302, 0xFFFE0000}, {0x303, 3}}, 4},
    {"fields",
     {FETCH(2), FETCH(3), MADDR(0) | IMM(0x1400), SEND(0) | INSERT(1, 2, 8, 12, 4),
      SEND(0) | INSERT(1, 2, 0, 31, 31), SEND(0) | INSERT(1, 2, 0, 0, 0),
      SEND(0) | EXTRACT_AT(2, 3, 8, 16), SEND(0) | EXTRACT_TO(2, 4, 8, 3), END},
     {0x11111111, 0xABCDEF89, 12}, 3,
     {{0x400, 0x1111DEF1}, {0x401, 0x91111111}, {0x402, 0x11111111}, {0x403, 0x00DE0000},
      {0x404, 0x000F8000}}, 5},
    {"shifts by a register above 31",
     {FETCH(2), MADDR(0) | IMM(0x1400), SEND(0) | EXTRACT_AT(1, 2, 8, 0),
      SEND(0) | EXTRACT_TO(1, 0, 8, 2), END},
     {0xFFFFFFFF, 32}, 2, {{0x400, 0}, {0x401, 0}}, 2},
    {"r0 stays 0", {MOV(0) | IMM(5), MADDR(0) | IMM(0x500), OUT(0), END}, {9}, 1, {{0x500, 0}}, 1},
    {"reading back", /* the host answers 0xA0000000 | method */
     {MOV(2) | READ(0, 0x123), MOV(3) | READ(1, 0x3FFFF), MADDR(0) | IMM(0x1500), OUT(2), OUT(3),
      END},
     {0x200}, 1, {{0x500, 0xA0000123}, {0x501, 0xA00001FF}}, 2},

    /* Every way to use a result. */
    {"result modes",
     {MADDR(2) | IMM(0x2600),            /* address 0x600, step 2; r2 keeps it */
      SEND(3) | IMM(7),                  /* 0x600 = 7; r3 = 7 */
      SEND_FETCH(4) | IMM(8),            /* 0x602 = 8; r4 = 0x44 */
      OUT(3), OUT(4),                    /* 0x604 = 7, 0x606 = 0x44 */
      MADDR_FETCH(5) | IMM(0x700),       /* address 0x700, step 0; r5 = 0x55 */
      OUT(5), OUT(2),                    /* 0x700 = 0x55, then 0x2600 */
      MADDR_SENDP(6) | IMM(0x1710),      /* 0x710 = 0x66; r6 = 0x1710 */
      OUT(6),                            /* 0x711 = 0x1710 */
      MADDR_SENDB(7) | IMM(0x3720),      /* 0x720 = 3; r7 = 0x3720 */
      OUT(7), END},                      /* 0x723 = 0x3720 */
     {1, 0x44, 0x55, 0x66}, 4,
     {{0x600, 7}, {0x602, 8}, {0x604, 7}, {0x606, 0x44}, {0x700, 0x55}, {0x700, 0x2600},
      {0x710, 0x66}, {0x711, 0x1710}, {0x720, 3}, {0x723, 0x3720}}, 10},
    {"addresses wrap", {MADDR(0) | IMM(0x1FFF), OUT(1), OUT(1), END}, {4}, 1,
     {{0xFFF, 4}, {0, 4}}, 2},

    /* Flow. */
    {"a branch acts after the next instruction",
     {MADDR(0) | IMM(0x1100), BZ(0, 3), SEND(0) | IMM(1), SEND(0) | IMM(2), SEND(0) | IMM(3), END},
     {0}, 1, {{0x100, 1}, {0x101, 3}}, 2},
    {"a branch without delay slot",
     {MADDR(0) | IMM(0x1100), BZ(0, 3) | NO_DELAY, SEND(0) | IMM(1), SEND(0) | IMM(2),
      SEND(0) | IMM(3), END},
     {0}, 1, {{0x100, 3}}, 1},
    {"branches not taken",
     {MADDR(0) | IMM(0x1100), BZ(1, 4), SEND(0) | IMM(1), BNZ(0, 2) | NO_DELAY, SEND(0) | IMM(2),
      SEND(0) | IMM(3), END},
     {1}, 1, {{0x100, 1}, {0x101, 2}, {0x102, 3}}, 3},
    {"exit takes one more instruction with it",
     {MADDR(0) | IMM(0x1100), SEND(0) | IMM(1) | EXIT, SEND(0) | IMM(2), SEND(0) | IMM(3)},
     {0}, 1, {{0x100, 1}, {0x101, 2}}, 2},
    {"exit on a branch: only if it is not taken (taken)",
     {MADDR(0) | IMM(0x1100), BNZ(1, 3) | EXIT, SEND(0) | IMM(1), SEND(0) | IMM(2),
      SEND(0) | IMM(3), END},
     {1}, 1, {{0x100, 1}, {0x101, 3}}, 2},
    {"exit on a branch: only if it is not taken (not taken)",
     {MADDR(0) | IMM(0x1100), BNZ(1, 3) | EXIT, SEND(0) | IMM(1), SEND(0) | IMM(2),
      SEND(0) | IMM(3), END},
     {0}, 1, {{0x100, 1}}, 1},
    {"exit in the delay slot of a taken branch does nothing",
     {MADDR(0) | IMM(0x1100), BZ(0, 2), SEND(0) | IMM(1) | EXIT, SEND(0) | IMM(2),
      SEND(0) | IMM(3), END},
     {0}, 1, {{0x100, 1}, {0x101, 2}, {0x102, 3}}, 3},
    {"an ending instruction can wait for a parameter",
     {MADDR(0) | IMM(0x1100), NOP | EXIT, SEND_FETCH(2) | ALU(0, 1, 0)},
     {6, 7}, 2, {{0x100, 6}}, 1},

    /* deko3d's macros (Zlib licence), put together by hand from its source. */
    {"deko3d FillRegisters: 3 writes from 0x340, 2 apart",
     {MADDR_FETCH(2) | ALU(0, 1, 0), FETCH(3),
      MOV(2) | ADDI(2, 0x3FFFF), BNZ(2, 0x3FFFF), SEND(0) | ALU(0, 3, 0) | EXIT, NOP},
     {0x2340, 3, 0xAB}, 3, {{0x340, 0xAB}, {0x342, 0xAB}, {0x344, 0xAB}}, 3},
    {"deko3d ClearColor: every layer of target 2",
     {MOV(2) | INSERT(0, 1, 6, 4, 4),        /* the target's registers */
      MOV(2) | READ(2, 0x206),               /* how many layers */
      BNZ(2, 2) | EXIT, MADDR(0) | IMM(0x674),
      MOV(2) | ADDI(2, 0x3FFFF), SEND(0) | ALU(0, 1, 0),
      BNZ(2, 0x3FFFE) | EXIT, MOV(1) | ADDI(1, 1 << 10)},
     {0x3C | 2 << 6}, 1,
     {{0x674, 0x0BC}, {0x674, 0x4BC}, {0x674, 0x8BC}}, 3},
    {"deko3d WriteHardwareReg: waits for the firmware's answer",
     {MADDR_SENDB(0) | IMM(0x044), MADDR_FETCH(2) | IMM(0x1D00), SEND_FETCH(3) | IMM(0),
      SEND(0) | ALU(0, 2, 0), SEND(0) | ALU(0, 3, 0), MADDR(0) | IMM(0x8C4), SEND(0) | ALU(0, 1, 0),
      MOV(1) | READ(0, 0xD00), MOV(1) | ADDI(1, 0x3FFFF), BNZ(1, 0x3FFFE),
      MADDR_SENDB(0) | IMM(0x040) | EXIT, NOP},
     {0x418800, 1, 3}, 3,
     {{0x044, 0}, {0xD00, 0}, {0xD01, 1}, {0xD02, 3}, {0x8C4, 0x418800}, {0x040, 0}}, 6},
};

typedef struct Host {
  Write writes[MAX_WRITES];
  uint32_t write_count;
  bool refuse_each_once;
  bool refused;
  uint32_t scratch; /* register 0xD00 */
} Host;

static bool host_write(void *userdata, uint32_t method, uint32_t value) {
  Host *host = userdata;
  if (host->refuse_each_once && !host->refused) {
    host->refused = true;
    return false;
  }
  host->refused = false;
  CHECK(host->write_count < MAX_WRITES);
  host->writes[host->write_count++] = (Write){method, value};
  if (method == 0xD00) host->scratch = value;
  if (method == 0x8C4) host->scratch = 1; /* the firmware is done */
  return true;
}

static uint32_t host_read(void *userdata, uint32_t method) {
  const Host *host = userdata;
  if (method == 0xD00) return host->scratch;
  if (method == 0x226) return 3; /* layers of target 2 */
  return 0xA0000000u | method;
}

static Macro_Memory g_memory;

static void load(uint32_t index, uint32_t at, const uint32_t *code, uint32_t count) {
  g_memory.code_pointer = at;
  for (uint32_t i = 0; i < count; i++) macro_load_code(&g_memory, code[i]);
  g_memory.start_pointer = index;
  macro_load_start(&g_memory, at);
}

static void run_case(const Case *test, bool refuse, uint32_t chunk) {
  Host host = {.refuse_each_once = refuse};
  const Macro_Host interface = {&host, host_write, host_read};
  Macro_Processor macro = {0};
  uint32_t executed = 0, next = 1, idle_calls = 0;
  macro_start(&macro, &g_memory, 5, test->parameters[0]);
  for (;;) {
    const uint32_t before = executed;
    const Macro_Status status = macro_run(&macro, &g_memory, &interface, chunk, &executed);
    CHECK(status == macro.status);
    if (status == MACRO_IDLE) break;
    if (status == MACRO_NEEDS_PARAMETER) {
      CHECK(next < test->parameter_count);
      macro_parameter(&macro, test->parameters[next++]);
      idle_calls = 0;
      continue;
    }
    idle_calls = executed == before ? idle_calls + 1u : 0u;
    if (idle_calls > 1) fprintf(stderr, "%s (refuse %d, chunk %u): stuck at 0x%x\n", test->name,
                                (int)refuse, chunk, macro.pc);
    CHECK(idle_calls < 2); /* a refusal, at most */
  }
  bool same = host.write_count == test->write_count && next == test->parameter_count;
  for (uint32_t i = 0; same && i < test->write_count; i++) {
    same = host.writes[i].method == test->writes[i].method &&
           host.writes[i].value == test->writes[i].value;
  }
  if (!same) {
    fprintf(stderr, "%s (refuse %d, chunk %u): %u parameters taken, wrote\n", test->name,
            (int)refuse, chunk, next);
    for (uint32_t i = 0; i < host.write_count; i++) {
      fprintf(stderr, "  0x%03x = 0x%08x\n", host.writes[i].method, host.writes[i].value);
    }
  }
  CHECK(same);
}

static void test_cases(void) {
  for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
    load(5, 0x40, k_cases[c].code, MAX_CODE);
    run_case(&k_cases[c], false, UINT32_MAX);
    run_case(&k_cases[c], true, UINT32_MAX);
    run_case(&k_cases[c], false, 1);
    run_case(&k_cases[c], true, 1);
  }
}

static Macro_Status run(Macro_Processor *macro, Host *host, uint32_t max, uint32_t *executed) {
  const Macro_Host interface = {host, host_write, host_read};
  return macro_run(macro, &g_memory, &interface, max, executed);
}

static void test_errors(void) {
  Host host = {0};
  Macro_Processor macro = {0};
  uint32_t executed = 0;
  CHECK(run(&macro, &host, 100, &executed) == MACRO_IDLE && executed == 0);
  macro_parameter(&macro, 1); /* nobody asked */
  CHECK(macro.status == MACRO_IDLE && !macro.has_parameter);

  /* Endless: stopped after the most a macro may run, over several calls. */
  const uint32_t endless[] = {BZ(0, 0) | NO_DELAY};
  load(1, 0x10, endless, 1);
  macro_start(&macro, &g_memory, 1, 0);
  CHECK(run(&macro, &host, 1000, &executed) == MACRO_RUNNING && executed == 1000);
  CHECK(run(&macro, &host, UINT32_MAX, &executed) == MACRO_IDLE);
  CHECK(executed == MACRO_MAX_INSTRUCTIONS);

  /* Unknown instructions: ALU operation 31, and operation 6. */
  const uint32_t unknown[] = {SEND(0) | ALU(31, 0, 0), 0x16, SEND(0) | IMM(1)};
  load(2, 0x20, unknown, 3);
  load(3, 0x21, unknown + 1, 2);
  for (uint32_t index = 2; index < 4; index++) {
    macro_start(&macro, &g_memory, index, 0);
    executed = 0;
    CHECK(run(&macro, &host, 100, &executed) == MACRO_IDLE && executed == 0);
  }
  CHECK(host.write_count == 0);

  /* Off the end of the code, by running, by jumping, and by its start. */
  const uint32_t nop = NOP;
  load(4, MACRO_CODE_WORDS - 1u, &nop, 1);
  const uint32_t back[] = {BZ(0, 0x3FFF0) | NO_DELAY};
  load(6, 0x0, back, 1);
  g_memory.start[7] = 0xFFFFFFFFu;
  static const uint32_t k_starts[] = {4, 6, 7};
  for (uint32_t i = 0; i < 3; i++) {
    macro_start(&macro, &g_memory, k_starts[i], 0);
    CHECK(run(&macro, &host, 100, &executed) == MACRO_IDLE);
  }

  /* Uploads past the end change nothing. */
  Macro_Memory before = g_memory;
  before.code_pointer = g_memory.code_pointer = MACRO_CODE_WORDS;
  before.start_pointer = g_memory.start_pointer = MACRO_COUNT;
  macro_load_code(&g_memory, 1);
  macro_load_start(&g_memory, 1);
  g_memory.code_pointer = 0xFFFFFFFFu;
  macro_load_code(&g_memory, 1);
  g_memory.code_pointer = MACRO_CODE_WORDS;
  CHECK(memcmp(&before, &g_memory, sizeof before) == 0);

  /* Dropped while it waits. */
  const uint32_t waits[] = {FETCH(2), SEND(0) | ALU(0, 2, 0), END};
  load(5, 0x40, waits, 4);
  macro_start(&macro, &g_memory, 5, 0);
  CHECK(run(&macro, &host, 100, &executed) == MACRO_NEEDS_PARAMETER);
  CHECK(run(&macro, &host, 100, &executed) == MACRO_NEEDS_PARAMETER);
  macro_abort(&macro);
  CHECK(macro.status == MACRO_IDLE && host.write_count == 0);
}

int main(void) {
  test_cases();
  test_errors();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
