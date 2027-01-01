/**
 * Random programs with jumps, for tests: how to make them, assemble them and
 * run them as the guest's instructions say. Nothing here looks at what
 * decompiler.c makes of them; that is what the result is compared with.
 */
#ifndef VOLAND_TESTS_SHADER_FLOW_H
#define VOLAND_TESTS_SHADER_FLOW_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "shader_assembler.h"

#define FLOW_REGISTERS 4u /* the last one counts the rounds of all loops */
#define FLOW_PREDICATES 3u
#define FLOW_MAX_INSTRUCTIONS 400u
#define FLOW_FULL 150u /* from here on nothing new is nested, which stays below the limit */
#define FLOW_MAX_ROUNDS 12
#define FLOW_ALWAYS 7u

typedef enum Flow_Op {
  FLOW_ADD, /* r[d] = r[a] + value */
  FLOW_SET, /* p[d] = r[a] < value, signed */
  FLOW_BRA, FLOW_EXIT,
  FLOW_SSY, FLOW_PBK, FLOW_PCNT,
  FLOW_SYNC_, FLOW_BRK, FLOW_CONT,
} Flow_Op;

typedef struct Flow_Instruction {
  uint8_t op, d, a;
  uint8_t only_if; /* a predicate, SA_NOT of one, or FLOW_ALWAYS */
  int32_t value;
  uint32_t to; /* an instruction's number */
} Flow_Instruction;

typedef struct Flow_Program {
  uint32_t count;
  Flow_Instruction code[FLOW_MAX_INSTRUCTIONS];
} Flow_Program;

typedef struct Flow_State {
  int32_t r[FLOW_REGISTERS];
  bool p[FLOW_PREDICATES];
} Flow_State;

static inline uint32_t flow_pick(uint64_t *state, uint32_t below) {
  return (uint32_t)(sa_random(state) >> 16) % below;
}

static inline uint32_t flow_add(Flow_Program *program, Flow_Instruction instruction) {
  if (program->count == FLOW_MAX_INSTRUCTIONS) abort();
  program->code[program->count] = instruction;
  return program->count++;
}

static inline void flow_jump(Flow_Program *program, Flow_Op op, uint32_t only_if, uint32_t to) {
  flow_add(program, (Flow_Instruction){.op = (uint8_t)op, .only_if = (uint8_t)only_if, .to = to});
}

/* p0 or p1, or not one of them. */
static inline uint32_t flow_condition(uint64_t *state) {
  return flow_pick(state, 2) | (flow_pick(state, 2) ? 8u : 0u);
}

static inline void flow_arithmetic(Flow_Program *program, uint64_t *state) {
  const bool sets = flow_pick(state, 3) == 0;
  flow_add(program, (Flow_Instruction){
                        .op = sets ? FLOW_SET : FLOW_ADD,
                        .d = (uint8_t)flow_pick(state, sets ? 2 : 3),
                        .a = (uint8_t)flow_pick(state, FLOW_REGISTERS),
                        .only_if = (uint8_t)(flow_pick(state, 4) == 0 ? flow_condition(state) : FLOW_ALWAYS),
                        .value = (int32_t)flow_pick(state, 41) - 20});
}

/* Any jumps at all. It may never end. */
static inline void flow_make_tangle(Flow_Program *program, uint64_t *state) {
  const uint32_t count = 3 + flow_pick(state, 20);
  program->count = 0;
  while (program->count < count) {
    const uint32_t only_if = flow_pick(state, 4) == 0 ? FLOW_ALWAYS : flow_condition(state);
    switch (flow_pick(state, 5)) {
      case 0:
      case 1: flow_jump(program, FLOW_BRA, only_if, flow_pick(state, count + 1)); break;
      case 2:
        if (flow_pick(state, 4) == 0) flow_jump(program, FLOW_EXIT, only_if, 0);
        break;
      default: flow_arithmetic(program, state); break;
    }
  }
  flow_jump(program, FLOW_EXIT, FLOW_ALWAYS, 0);
}

/* What a compiler makes: branches that meet again, and loops, nested.
 * `in_loop`: BRK and CONT have somewhere to go. `in_branch`: SYNC has, too. */
static inline void flow_make_body(Flow_Program *program, uint64_t *state, uint32_t depth,
                                  bool in_loop, bool in_branch) {
  const uint32_t parts = 1 + flow_pick(state, 3);
  if (program->count > FLOW_FULL) depth = 0;
  for (uint32_t i = 0; i < parts; i++) {
    flow_arithmetic(program, state);
    const uint32_t what = flow_pick(state, 6);
    if (what == 0 && in_loop) {
      flow_jump(program, flow_pick(state, 2) ? FLOW_BRK : FLOW_CONT, flow_condition(state), 0);
    } else if (what == 1 && in_branch) {
      flow_jump(program, FLOW_SYNC_, flow_condition(state), 0);
    } else if (what == 2 && flow_pick(state, 4) == 0) {
      flow_jump(program, FLOW_EXIT, flow_condition(state), 0);
    } else if (what == 3 && depth > 0) { /* if, else */
      const uint32_t push = program->count;
      flow_jump(program, FLOW_SSY, FLOW_ALWAYS, 0);
      const uint32_t branch = program->count;
      flow_jump(program, FLOW_BRA, flow_condition(state), 0);
      flow_make_body(program, state, depth - 1, in_loop, true);
      flow_jump(program, FLOW_SYNC_, FLOW_ALWAYS, 0);
      program->code[branch].to = program->count;
      if (flow_pick(state, 2)) flow_make_body(program, state, depth - 1, in_loop, true);
      flow_jump(program, FLOW_SYNC_, FLOW_ALWAYS, 0);
      program->code[push].to = program->count;
    } else if (what >= 4 && depth > 0) { /* a loop that goes on while r3 is small and p2 or so */
      const uint32_t breaks = program->count;
      flow_jump(program, FLOW_PBK, FLOW_ALWAYS, 0);
      const uint32_t top = program->count;
      flow_jump(program, FLOW_PCNT, FLOW_ALWAYS, 0);
      flow_make_body(program, state, depth - 1, true, false);
      flow_jump(program, FLOW_CONT, FLOW_ALWAYS, 0);
      program->code[top].to = program->count;
      flow_add(program, (Flow_Instruction){.op = FLOW_ADD, .d = 3, .a = 3, .only_if = FLOW_ALWAYS, .value = 1});
      flow_add(program, (Flow_Instruction){.op = FLOW_SET, .d = 2, .a = 3, .only_if = FLOW_ALWAYS, .value = FLOW_MAX_ROUNDS});
      flow_jump(program, FLOW_BRA, 2, top);
      flow_jump(program, FLOW_BRK, FLOW_ALWAYS, 0);
      program->code[breaks].to = program->count;
    }
  }
}

static inline void flow_make_structured(Flow_Program *program, uint64_t *state) {
  program->count = 0;
  flow_make_body(program, state, 3, false, false);
  flow_jump(program, FLOW_EXIT, FLOW_ALWAYS, 0);
}

/* As microcode, behind what is already in `out`. */
static inline void flow_assemble(const Flow_Program *program, Assembled *out) {
  const uint32_t first = out->instructions;
  for (uint32_t i = 0; i < program->count; i++) {
    const Flow_Instruction *at = &program->code[i];
    uint64_t word = 0;
    /* Either way to name an instruction that starts a group. */
    const uint64_t to = i % 2 == 0 ? sa_to(out, first + at->to) : sa_to_hints(out, first + at->to);
    switch ((Flow_Op)at->op) {
      case FLOW_ADD: word = SA_IADD_I(at->d, at->a, at->value); break;
      case FLOW_SET: word = SA_ISETP_I(at->d, 7, at->a, SA_LT, at->value) | SA_ISETP_SIGNED; break;
      case FLOW_BRA: word = SA_BRA | to; break;
      case FLOW_EXIT: word = SA_EXIT; break;
      case FLOW_SSY: word = SA_SSY | to; break;
      case FLOW_PBK: word = SA_PBK | to; break;
      case FLOW_PCNT: word = SA_PCNT | to; break;
      case FLOW_SYNC_: word = SA_SYNC; break;
      case FLOW_BRK: word = SA_BRK; break;
      case FLOW_CONT: word = SA_CONT; break;
    }
    const bool pushes = at->op == FLOW_SSY || at->op == FLOW_PBK || at->op == FLOW_PCNT;
    sa_op(out, pushes ? word : SA_IF(at->only_if, word));
  }
}

static inline bool flow_holds(const Flow_State *state, uint32_t predicate) {
  return predicate == FLOW_ALWAYS || state->p[predicate & 7u] != ((predicate & 8u) != 0);
}

/* A number for the states so far. */
static inline uint64_t flow_hash(uint64_t hash, const Flow_State *state) {
  for (uint32_t i = 0; i < FLOW_REGISTERS; i++) hash = (hash ^ (uint32_t)state->r[i]) * 0x100000001B3ull;
  for (uint32_t i = 0; i < FLOW_PREDICATES; i++) hash = (hash ^ state->p[i]) * 0x100000001B3ull;
  return hash;
}

#define FLOW_SPINS UINT32_MAX

/* Runs the guest's instructions, at most `limit` that calculate; returns how
 * many did, and in *hash all the states they went through. FLOW_SPINS if it
 * hardly does anything but jump. */
static inline uint32_t flow_run(const Flow_Program *program, Flow_State *state, uint32_t limit,
                                uint64_t *hash) {
  struct { uint8_t op; uint32_t to; } stack[64];
  uint32_t depth = 0, steps = 0, jumps = 0, at = 0;
  *hash = 0xCBF29CE484222325ull;
  while (steps < limit && jumps < 64 * limit) {
    const Flow_Instruction *now = &program->code[at++];
    const bool holds = flow_holds(state, now->only_if);
    jumps++;
    switch ((Flow_Op)now->op) {
      case FLOW_ADD:
      case FLOW_SET:
        if (holds && now->op == FLOW_ADD) {
          state->r[now->d] = (int32_t)((uint32_t)state->r[now->a] + (uint32_t)now->value);
        } else if (holds) {
          state->p[now->d] = state->r[now->a] < now->value;
        }
        *hash = flow_hash(*hash, state);
        steps++;
        break;
      case FLOW_BRA:
        if (holds) at = now->to;
        break;
      case FLOW_EXIT:
        if (holds) return steps;
        break;
      case FLOW_SSY:
      case FLOW_PBK:
      case FLOW_PCNT:
        stack[depth].op = now->op;
        stack[depth++].to = now->to;
        break;
      case FLOW_SYNC_:
      case FLOW_BRK:
      case FLOW_CONT:
        if (!holds) break;
        while (stack[--depth].op != now->op - FLOW_SYNC_ + FLOW_SSY) {}
        at = stack[depth].to;
        break;
    }
  }
  return steps == limit ? limit : FLOW_SPINS;
}

#endif /* VOLAND_TESTS_SHADER_FLOW_H */
