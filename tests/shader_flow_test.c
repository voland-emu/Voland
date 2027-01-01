/**
 * Control flow without a GPU: random programs run twice, as the guest's
 * instructions say and as decompiler.h's blocks and loops say, must go through
 * the same states. The second interpreter does what backends/wgsl.c writes.
 */
#define CHECK_NAME "shader_flow_test"
#include "check.h"

#include "gpu/shader/decompiler.h"
#include "shader_flow.h"

#define PROGRAMS 150000u
#define LIMIT 300u
#define AGAIN 0x80000000u

static Shader_Program g_program;

typedef struct Run {
  Flow_State state;
  uint32_t next, steps;
  uint64_t hash;
} Run;

static bool predicate_holds(const Flow_State *state, Shader_Predicate predicate) {
  return (predicate.number == SHADER_PREDICATE_TRUE || state->p[predicate.number]) != predicate.negate;
}

/* False: the limit is reached. */
static bool run_block(Run *run, uint32_t block) {
  const Shader_Block *at = &g_program.blocks[block];
  if (run->next > block) {
    CHECK(at->guarded); /* or it would run although a jump passes it */
    return true;
  }
  for (uint32_t i = 0; i < at->operation_count; i++) {
    const Shader_Operation *operation = &g_program.operations[at->first_operation + i];
    const bool holds = predicate_holds(&run->state, operation->only_if);
    if (operation->op == SHADER_OP_JUMP) {
      CHECK(i + 1u == at->operation_count);
      if (holds) run->next = operation->offset <= block ? operation->offset | AGAIN : operation->offset;
      continue;
    }
    if (run->steps == LIMIT) return false;
    const uint32_t a = (uint32_t)run->state.r[operation->sources[0].value];
    const uint32_t b = operation->sources[1].value;
    if (operation->op == SHADER_OP_INTEGER_ADD) {
      if (holds) run->state.r[operation->destination] = (int32_t)(a + b);
    } else {
      CHECK(operation->op == SHADER_OP_INTEGER_COMPARE_SIGNED && operation->compare == SHADER_COMPARE_LESS);
      if (holds) run->state.p[operation->predicate_destination] = (int32_t)a < (int32_t)b;
    }
    run->hash = flow_hash(run->hash, &run->state);
    run->steps++;
  }
  return true;
}

/* Blocks `first` to `last`, with the loops from number `loop` on. */
static bool run_blocks(Run *run, uint32_t first, uint32_t last, uint32_t loop) {
  for (uint32_t block = first; block <= last; block++) {
    while (loop < g_program.loop_count && g_program.loops[loop].first < block) loop++;
    if (loop == g_program.loop_count || g_program.loops[loop].first != block) {
      if (!run_block(run, block)) return false;
      continue;
    }
    const Shader_Loop inner = g_program.loops[loop++];
    CHECK(inner.last <= last);
    for (;;) {
      /* The block that starts the loop, then the rest with what is in there. */
      if (!run_block(run, block) ||
          (inner.last > block && !run_blocks(run, block + 1, inner.last, loop))) {
        return false;
      }
      if (run->next != (inner.first | AGAIN)) break;
      run->next = 0;
      if (run->steps == LIMIT) return false;
    }
    block = inner.last;
  }
  return true;
}

static void test_random_flow(void) {
  static Flow_Program program;
  static Assembled assembled;
  uint64_t random = 0x9E3779B97F4A7C15ull;
  uint32_t loops = 0, endless = 0, cut = 0, spinning = 0, longest = 0;
  for (uint32_t i = 0; i < PROGRAMS; i++) {
    const bool structured = i % 3 == 0;
    if (structured) {
      flow_make_structured(&program, &random);
    } else {
      flow_make_tangle(&program, &random);
    }
    if (program.count > longest) longest = program.count;
    sa_begin_vertex(&assembled);
    flow_assemble(&program, &assembled);
    CHECK(assembled.size <= sizeof assembled.bytes);
    const Error error = shader_decompile(SHADER_STAGE_VERTEX, assembled.bytes, assembled.size, &g_program);
    if (!error_is_ok(error)) { /* only what never ends */
      if (structured || error.code != RESULT_NOT_IMPLEMENTED || !strstr(error.message, "without an end")) {
        fprintf(stderr, "program %u: %s at 0x%x\n", i, error.message, g_program.failed_offset);
        CHECK(false);
      }
      endless++;
      continue;
    }
    loops += g_program.loop_count > 0;
    Flow_State start = {{0}, {0}};
    for (uint32_t k = 0; k < 3; k++) start.r[k] = (int32_t)flow_pick(&random, 40) - 20;
    Flow_State state = start;
    uint64_t hash;
    const uint32_t steps = flow_run(&program, &state, LIMIT, &hash);
    spinning += steps == FLOW_SPINS;
    if (steps == FLOW_SPINS) continue;
    cut += steps == LIMIT;
    Run run = {.state = start, .hash = 0xCBF29CE484222325ull};
    (void)run_blocks(&run, 0, g_program.block_count - 1, 0);
    if (run.steps != steps || run.hash != hash) {
      fprintf(stderr, "program %u: %u steps, not %u\n", i, run.steps, steps);
      CHECK(false);
    }
  }
  printf("[" CHECK_NAME "] %u programs, up to %u instructions: %u with loops, %u refused as endless, "
         "%u cut off, %u spinning\n", PROGRAMS, longest, loops, endless, cut, spinning);
  CHECK(spinning < PROGRAMS / 5);
  CHECK(loops > PROGRAMS / 4 && endless < PROGRAMS / 3);
}

int main(void) {
  test_random_flow();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
