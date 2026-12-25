/**
 * core/hle/kernel/scheduler unit test (docs/DESIGN.md §7).
 *
 * Part 1 drives the scheduler with a scripted fake CPU backend: each fake
 * thread follows a script of steps (run N cycles, overrun, make an SVC
 * whose action the test chooses, YIELD, fault), and every run() appends
 * a record (thread, core, clock base, cycles) to a trace. That checks the
 * scheduling rules exactly, on every preset.
 *
 * Part 2, on the interpreter only, runs real A64 threads: a priority-44
 * spinner waiting on a flag a priority-45 thread on another core sets
 * (the §7 livelock that one global queue would cause), and CNTVCT_EL0
 * read on two cores in one round. Encodings from llvm-mc.
 */
#define CHECK_NAME "scheduler_test"
#include "check.h"

#include "common/layout.h"
#include "emulator.h"
#include "hle/kernel/scheduler.h"

#include <stdlib.h>
#include <string.h>

#define Q VT_QUANTUM_CYCLES
#define MAX_STEPS 8
#define MAX_TRACE 4096
#define CORES_0_2 0x7u

/* ------------------------------------------------------------------ */
/* Fake backend.                                                        */
/* ------------------------------------------------------------------ */

typedef enum Step_Kind {
  STEP_RUN,     /* consume `arg` cycles, stopping at the budget */
  STEP_LOOP,    /* run forever */
  STEP_OVERRUN, /* consume `arg` cycles ignoring the budget, then CYCLES_ELAPSED */
  STEP_SVC,     /* 1 cycle; call the SVC handler with `arg`; CPU_EXIT_SVC */
  STEP_YIELD,   /* 1 cycle; CYCLES_ELAPSED (the YIELD hint) */
  STEP_FAULT,   /* CPU_EXIT_FAULT, 0 cycles */
  STEP_HALT,
} Step_Kind;

typedef struct Step {
  Step_Kind kind;
  uint64_t arg;
} Step;

typedef struct Fake_State {
  CPU_Register_File regs;
  Step steps[MAX_STEPS];
  uint32_t step_count;
  uint32_t pc;          /* step index */
  uint64_t partial;     /* cycles already spent on steps[pc] (STEP_RUN) */
  uint64_t consumed;
  uint64_t time;
  int id;
  CPU_SVC_Handler svc;
  void *userdata;
} Fake_State;

typedef struct Trace {
  int id;
  uint32_t core;
  uint64_t base;
  uint64_t cycles;
  uint64_t round;
} Trace;

static Trace g_trace[MAX_TRACE];
static uint32_t g_trace_count;
static Scheduler *g_sched; /* for the trace's core field */

static CPU_State *fake_create(VMM_Context *vmm, void *userdata) {
  (void)vmm;
  Fake_State *s = calloc(1, sizeof(Fake_State));
  CHECK(s != NULL);
  s->userdata = userdata;
  return (CPU_State *)s;
}
static void fake_destroy(CPU_State *state) { free(state); }

static CPU_ExitReason fake_exec(Fake_State *s, uint64_t budget) {
  for (;;) {
    if (s->pc >= s->step_count) return CPU_EXIT_HALT;
    Step *step = &s->steps[s->pc];
    switch (step->kind) {
    case STEP_RUN: {
      const uint64_t left = step->arg - s->partial;
      const uint64_t room = budget > s->consumed ? budget - s->consumed : 0;
      if (left > room) {
        s->partial += room;
        s->consumed += room;
        s->time += room;
        return CPU_EXIT_CYCLES_ELAPSED;
      }
      s->consumed += left;
      s->time += left;
      s->partial = 0;
      s->pc++;
      break;
    }
    case STEP_LOOP: {
      const uint64_t room = budget > s->consumed ? budget - s->consumed : 0;
      s->consumed += room;
      s->time += room;
      return CPU_EXIT_CYCLES_ELAPSED;
    }
    case STEP_OVERRUN:
      s->consumed += step->arg;
      s->time += step->arg;
      s->pc++;
      return CPU_EXIT_CYCLES_ELAPSED;
    case STEP_SVC:
      s->consumed++;
      s->time++;
      s->pc++;
      if (s->svc) s->svc((CPU_State *)s, (uint32_t)step->arg, s->userdata);
      return CPU_EXIT_SVC;
    case STEP_YIELD:
      s->consumed++;
      s->time++;
      s->pc++;
      return CPU_EXIT_CYCLES_ELAPSED;
    case STEP_FAULT: return CPU_EXIT_FAULT;
    case STEP_HALT: return CPU_EXIT_HALT;
    }
  }
}

static CPU_ExitReason fake_run(CPU_State *state, uint64_t budget) {
  Fake_State *s = (Fake_State *)state;
  s->consumed = 0;
  const uint64_t base = s->time;
  const CPU_ExitReason reason = fake_exec(s, budget);
  CHECK(g_trace_count < MAX_TRACE);
  g_trace[g_trace_count++] = (Trace){s->id, g_sched ? g_sched->current_core : 0, base, s->consumed,
                                     g_sched ? g_sched->round : 0};
  return reason;
}
static CPU_ExitReason fake_step(CPU_State *state) { return fake_run(state, 1); }
static uint64_t fake_zero(CPU_State *state) { (void)state; return 0; }
static uint64_t fake_consumed(CPU_State *state) { return ((Fake_State *)state)->consumed; }
static void fake_set_time_base(CPU_State *state, uint64_t cycles) { ((Fake_State *)state)->time = cycles; }
static uint64_t fake_get_reg(CPU_State *state, uint8_t i) { return ((Fake_State *)state)->regs.x[i]; }
static void fake_set_reg(CPU_State *state, uint8_t i, uint64_t v) { ((Fake_State *)state)->regs.x[i] = v; }
static void fake_set_u64(CPU_State *state, uint64_t v) { (void)state; (void)v; }
static uint32_t fake_get_u32(CPU_State *state) { (void)state; return 0; }
static void fake_set_u32(CPU_State *state, uint32_t v) { (void)state; (void)v; }
static CPU_Register_File *fake_regs(CPU_State *state) { return &((Fake_State *)state)->regs; }
static void fake_get_v(CPU_State *s, uint8_t i, uint8_t out[CPU_VECTOR_REGISTER_BYTES]) {
  (void)s; (void)i; memset(out, 0, CPU_VECTOR_REGISTER_BYTES);
}
static void fake_set_v(CPU_State *s, uint8_t i, const uint8_t v[CPU_VECTOR_REGISTER_BYTES]) {
  (void)s; (void)i; (void)v;
}
static uint64_t fake_get_sys(CPU_State *s, uint32_t r) { (void)s; (void)r; return 0; }
static void fake_set_sys(CPU_State *s, uint32_t r, uint64_t v) { (void)s; (void)r; (void)v; }
static void fake_inval(CPU_State *s, uint64_t a, uint64_t b) { (void)s; (void)a; (void)b; }
static void fake_clear(CPU_State *s) { (void)s; }
static void fake_set_svc(CPU_State *s, CPU_SVC_Handler h) { ((Fake_State *)s)->svc = h; }
static void fake_set_undef(CPU_State *s, CPU_Undefined_Handler h) { (void)s; (void)h; }
static void fake_set_bkpt(CPU_State *s, CPU_Breakpoint_Handler h) { (void)s; (void)h; }

static const CPU_Backend FAKE = {
    .create = fake_create, .destroy = fake_destroy, .run = fake_run, .step = fake_step,
    .get_fault_address = fake_zero, .get_cycles_consumed = fake_consumed,
    .set_time_base = fake_set_time_base, .get_reg = fake_get_reg, .set_reg = fake_set_reg,
    .get_pc = fake_zero, .set_pc = fake_set_u64, .get_sp = fake_zero, .set_sp = fake_set_u64,
    .get_pstate = fake_get_u32, .set_pstate = fake_set_u32, .get_register_file = fake_regs,
    .get_vector_register = fake_get_v, .set_vector_register = fake_set_v,
    .get_sys_reg = fake_get_sys, .set_sys_reg = fake_set_sys, .invalidate_cache = fake_inval,
    .clear_cache = fake_clear, .set_svc_handler = fake_set_svc, .set_undefined_handler = fake_set_undef,
    .set_breakpoint_handler = fake_set_bkpt, .name = "fake", .version = "1", .supports_jit = false,
};

/* ------------------------------------------------------------------ */
/* SVC actions the fake scripts call.                                   */
/* ------------------------------------------------------------------ */

enum {
  SVC_SLEEP_3MS = 1,
  SVC_YIELD_0,
  SVC_YIELD_MIGRATE,
  SVC_YIELD_ANY,
  SVC_WAIT_BOTH,      /* wait on g_obj[0], g_obj[1], no timeout */
  SVC_WAIT_O0_2MS,    /* wait on g_obj[0], 2 ms */
  SVC_SIGNAL_O1,
  SVC_EXIT,
  SVC_RECORD_NOW,
  SVC_POLL_O0,        /* wait on g_obj[0], timeout 0 */
  SVC_WAIT_NONE,      /* wait on no objects, no timeout (woken explicitly) */
  SVC_WAIT_NONE_2MS,  /* wait on no objects, 2 ms */
  SVC_EXIT_ALL,
};
#define SLEEP_NS 3000000u
#define WAIT_NS 2000000u

static Wait_Object g_obj[2];
static int32_t g_wait_ret[8];
static uint64_t g_now[8];

static int state_id(CPU_State *state) { return ((Fake_State *)state)->id; }

static void fake_svc(CPU_State *state, uint32_t swi, void *userdata) {
  Scheduler *sched = (Scheduler *)userdata;
  Guest_Thread *self = scheduler_current_thread(sched);
  CHECK(self != NULL && self->cpu_state == state);
  Wait_Object *both[2] = {&g_obj[0], &g_obj[1]};
  Wait_Object *first[1] = {&g_obj[0]};
  switch (swi) {
  case SVC_SLEEP_3MS: scheduler_sleep_current(sched, SLEEP_NS); break;
  case SVC_YIELD_0: scheduler_yield_current(sched, SCHEDULER_YIELD_NO_MIGRATION); break;
  case SVC_YIELD_MIGRATE: scheduler_yield_current(sched, SCHEDULER_YIELD_WITH_MIGRATION); break;
  case SVC_YIELD_ANY: scheduler_yield_current(sched, SCHEDULER_YIELD_TO_ANY_THREAD); break;
  case SVC_WAIT_BOTH: g_wait_ret[state_id(state)] = scheduler_wait_current(sched, both, 2, SCHEDULER_TIMEOUT_INFINITE); break;
  case SVC_WAIT_O0_2MS: g_wait_ret[state_id(state)] = scheduler_wait_current(sched, first, 1, WAIT_NS); break;
  case SVC_SIGNAL_O1: wait_object_signal(sched, &g_obj[1]); break;
  case SVC_EXIT: scheduler_exit_thread(sched, self); break;
  case SVC_EXIT_ALL: scheduler_exit_all(sched); break;
  case SVC_RECORD_NOW: g_now[state_id(state)] = scheduler_now(sched); break;
  case SVC_POLL_O0: g_wait_ret[state_id(state)] = scheduler_wait_current(sched, first, 1, 0); break;
  case SVC_WAIT_NONE: g_wait_ret[state_id(state)] = scheduler_wait_current(sched, NULL, 0, SCHEDULER_TIMEOUT_INFINITE); break;
  case SVC_WAIT_NONE_2MS: g_wait_ret[state_id(state)] = scheduler_wait_current(sched, NULL, 0, WAIT_NS); break;
  default: CHECK(0);
  }
}

static Guest_Thread *g_woken[8];
static uint32_t g_woken_count;
static void on_wake(Scheduler *sched, Guest_Thread *thread, void *userdata) {
  (void)sched;
  (void)userdata;
  CHECK(g_woken_count < 8);
  g_woken[g_woken_count++] = thread;
}

/* ------------------------------------------------------------------ */
/* Harness.                                                             */
/* ------------------------------------------------------------------ */

static Scheduler g_s;
static Guest_Thread g_t[8];
static Scheduler_Round_Handler g_round_handler; /* what setup() configures */
static Scheduler_Deadline_Handler g_deadline_handler;

static void setup(uint64_t core_mask, bool deterministic) {
  g_trace_count = 0;
  g_woken_count = 0;
  memset(g_obj, 0, sizeof(g_obj));
  memset(g_wait_ret, 0, sizeof(g_wait_ret));
  memset(g_now, 0, sizeof(g_now));
  for (int i = 0; i < 8; i++) {
    if (g_t[i].cpu_state) fake_destroy(g_t[i].cpu_state);
  }
  memset(g_t, 0, sizeof(g_t));
  const Scheduler_Config config = {&FAKE, core_mask, deterministic, on_wake, NULL, g_round_handler, NULL,
                                   g_deadline_handler};
  CHECK_OK(scheduler_init(&g_s, &config));
  g_sched = &g_s;
}

/* A started thread with id `id` following `steps`. */
static Guest_Thread *spawn(int id, uint32_t priority, uint32_t core, uint64_t mask, const Step *steps,
                           uint32_t count) {
  Guest_Thread *t = &g_t[id];
  t->cpu_state = fake_create(NULL, &g_s);
  Fake_State *f = (Fake_State *)t->cpu_state;
  f->id = id;
  f->svc = fake_svc;
  memcpy(f->steps, steps, count * sizeof(Step));
  f->step_count = count;
  t->priority = priority;
  t->preferred_core = core;
  t->affinity_mask = mask;
  t->run_state = THREAD_CREATED;
  CHECK_OK(scheduler_add_thread(&g_s, t));
  CHECK_OK(scheduler_start_thread(&g_s, t));
  return t;
}

static const Step LOOP[] = {{STEP_LOOP, 0}};

/* Runs in `round` by thread `id` (count) and on which core (last). */
static uint32_t runs_in(uint64_t round, int id, uint32_t *core) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < g_trace_count; i++) {
    if (g_trace[i].round == round && g_trace[i].id == id) {
      n++;
      if (core) *core = g_trace[i].core;
    }
  }
  return n;
}

/* ------------------------------------------------------------------ */
/* Part 1: rules.                                                       */
/* ------------------------------------------------------------------ */

static void test_priority_and_quantum(void) {
  setup(0x1, true);
  spawn(1, 44, 0, 0x1, LOOP, 1);
  spawn(2, 30, 0, 0x1, LOOP, 1);
  for (int r = 0; r < 3; r++) scheduler_tick(&g_s);
  CHECK(g_trace_count == 3);
  for (uint32_t i = 0; i < g_trace_count; i++) {
    CHECK(g_trace[i].id == 2 && g_trace[i].cycles == Q);
    CHECK(g_trace[i].base == (uint64_t)i * Q); /* rounds advance by one quantum */
  }
  CHECK(g_s.vt == 3 * Q);
}

/* Equal priority does not time-slice below the preemption priority; at 59
 * the periodic rotation hands over every SCHEDULER_ROTATION_ROUNDS. */
static void test_rotation(void) {
  setup(0x1, true);
  spawn(1, 44, 0, 0x1, LOOP, 1);
  spawn(2, 44, 0, 0x1, LOOP, 1);
  for (int r = 0; r < 25; r++) scheduler_tick(&g_s);
  for (uint64_t r = 1; r <= 25; r++) CHECK(runs_in(r, 1, NULL) == 1 && runs_in(r, 2, NULL) == 0);

  setup(0x1, true);
  spawn(1, SCHEDULER_PREEMPTION_PRIORITY_APP, 0, 0x1, LOOP, 1);
  spawn(2, SCHEDULER_PREEMPTION_PRIORITY_APP, 0, 0x1, LOOP, 1);
  for (int r = 0; r < 25; r++) scheduler_tick(&g_s);
  for (uint64_t r = 1; r <= 10; r++) CHECK(runs_in(r, 1, NULL) == 1);
  for (uint64_t r = 11; r <= 20; r++) CHECK(runs_in(r, 2, NULL) == 1);
  for (uint64_t r = 21; r <= 25; r++) CHECK(runs_in(r, 1, NULL) == 1);
}

/* Two cores run in the same round whatever the priorities (§7's livelock
 * case), and an idle core takes a thread its mask allows but only one
 * that is not its own core's first. */
static void test_cores_and_stealing(void) {
  setup(CORES_0_2, true);
  spawn(1, 44, 0, 0x1, LOOP, 1);
  spawn(2, 45, 1, 0x2, LOOP, 1);
  scheduler_tick(&g_s);
  uint32_t core = 9;
  CHECK(runs_in(1, 1, &core) == 1 && core == 0);
  CHECK(runs_in(1, 2, &core) == 1 && core == 1);
  /* Both cores' clocks start at the round start. */
  CHECK(g_trace[0].base == 0 && g_trace[1].base == 0);

  setup(CORES_0_2, true);
  spawn(1, 44, 0, CORES_0_2, LOOP, 1);
  spawn(2, 45, 0, CORES_0_2, LOOP, 1);
  spawn(3, 46, 0, 0x1, LOOP, 1); /* mask forbids stealing */
  scheduler_tick(&g_s);
  CHECK(runs_in(1, 1, &core) == 1 && core == 0);
  CHECK(runs_in(1, 2, &core) == 1 && core == 1);
  CHECK(runs_in(1, 3, NULL) == 0);
  CHECK(g_t[2].assigned_core == 1);

  /* A thread alone: core 0 runs it, and no other core runs it again in
   * the same round. */
  setup(CORES_0_2, true);
  spawn(1, 44, 0, CORES_0_2, LOOP, 1);
  scheduler_tick(&g_s);
  CHECK(g_trace_count == 1 && runs_in(1, 1, &core) == 1 && core == 0);
}

/* After a non-blocking SVC the thread goes on in the same quantum; YIELD
 * ends the quantum early. */
static void test_svc_and_yield_hint(void) {
  setup(0x1, true);
  const Step svc_then_loop[] = {{STEP_RUN, 100}, {STEP_SVC, SVC_RECORD_NOW}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, svc_then_loop, 3);
  scheduler_tick(&g_s);
  CHECK(g_trace_count == 2);
  CHECK(g_trace[0].cycles == 101 && g_trace[1].base == 101 && g_trace[1].cycles == Q - 101);
  CHECK(g_now[1] == 101); /* scheduler_now inside the SVC: the thread's clock */

  setup(0x1, true);
  const Step yield_then_loop[] = {{STEP_RUN, 10}, {STEP_YIELD, 0}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, yield_then_loop, 3);
  spawn(2, 44, 0, 0x1, LOOP, 1);
  scheduler_tick(&g_s);
  CHECK(g_trace_count == 1 && g_trace[0].cycles == 11); /* the core's quantum ended */
  scheduler_tick(&g_s);
  CHECK(runs_in(2, 1, NULL) == 1 && g_trace[1].base == Q);
}

static void test_yield_svcs(void) {
  /* 0: back of its priority, same core. */
  setup(0x1, true);
  const Step yield0[] = {{STEP_RUN, 10}, {STEP_SVC, SVC_YIELD_0}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, yield0, 3);
  spawn(2, 44, 0, 0x1, LOOP, 1);
  scheduler_tick(&g_s);
  CHECK(g_trace_count == 2 && g_trace[0].id == 1 && g_trace[1].id == 2);
  CHECK(g_trace[1].base == 11 && g_trace[1].cycles == Q - 11);

  /* -1: to another allowed core with nothing better. */
  setup(CORES_0_2, true);
  const Step migrate[] = {{STEP_SVC, SVC_YIELD_MIGRATE}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, CORES_0_2, migrate, 2);
  spawn(2, 44, 0, 0x1, LOOP, 1);
  spawn(3, 40, 1, 0x2, LOOP, 1); /* core 1 has something better */
  scheduler_tick(&g_s);
  CHECK(g_t[1].assigned_core == 2);
  CHECK(runs_in(1, 1, NULL) == 1); /* not again on core 2 in the same round */
  uint32_t core = 9;
  scheduler_tick(&g_s);
  CHECK(runs_in(2, 1, &core) == 1 && core == 2);
  CHECK(runs_in(2, 2, &core) == 1 && core == 0);

  /* ... and an equal priority is not "nothing better" either. */
  setup(CORES_0_2, true);
  spawn(1, 44, 0, CORES_0_2, migrate, 2);
  spawn(2, 44, 1, 0x2, LOOP, 1);
  scheduler_tick(&g_s);
  CHECK(g_t[1].assigned_core == 2);

  /* -2: to the next allowed core, and not run again this round. */
  setup(CORES_0_2, true);
  const Step any[] = {{STEP_SVC, SVC_YIELD_ANY}, {STEP_LOOP, 0}};
  spawn(1, 44, 1, CORES_0_2, any, 2);
  scheduler_tick(&g_s);
  CHECK(g_t[1].assigned_core == 2);
  CHECK(g_trace_count == 1);
  scheduler_tick(&g_s);
  CHECK(runs_in(2, 1, &core) == 1 && core == 2);
}

/* Sleep wakes exactly at the deadline when nothing else runs (idle
 * skipping), never early. */
static void test_sleep_and_idle_skip(void) {
  setup(0x1, true);
  const Step sleeper[] = {{STEP_RUN, 50}, {STEP_SVC, SVC_SLEEP_3MS}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, sleeper, 3);
  const Scheduler_Slice first = scheduler_run_slice(&g_s, 1, 0);
  CHECK(first.kind == SCHEDULER_SLICE_RUNNING);
  CHECK(g_t[1].run_state == THREAD_SLEEPING);
  /* 51 cycles + 3 ms rounded up to whole cycles: 3 ms = 3 060 000 cycles. */
  const uint64_t deadline = 51 + 3060000u;
  CHECK(g_t[1].wake_at_vt == deadline);
  const Scheduler_Slice second = scheduler_run_slice(&g_s, 1, 0);
  CHECK(second.kind == SCHEDULER_SLICE_RUNNING);
  CHECK(g_trace[1].id == 1 && g_trace[1].base == deadline); /* jumped straight there */
  CHECK(g_woken_count == 1 && g_t[1].wait_status == THREAD_WAIT_TIMED_OUT);
  CHECK(g_trace_count == 2);

  /* With another thread busy, the sleeper wakes at the first round start
   * at or after its deadline. */
  setup(CORES_0_2, true);
  spawn(1, 44, 0, 0x1, sleeper, 3);
  spawn(2, 50, 1, 0x2, LOOP, 1);
  for (int r = 0; r < 6; r++) scheduler_tick(&g_s);
  uint64_t woke_round = 0;
  for (uint32_t i = 0; i < g_trace_count; i++) {
    if (g_trace[i].id == 1 && g_trace[i].round > 1 && !woke_round) woke_round = g_trace[i].round;
  }
  CHECK(woke_round == 5); /* round 5 starts at 4 Q >= 51 + 3.06 Q */
}

static void test_wait_objects(void) {
  setup(CORES_0_2, true);
  const Step waiter[] = {{STEP_SVC, SVC_WAIT_BOTH}, {STEP_LOOP, 0}};
  const Step signaller[] = {{STEP_RUN, 500}, {STEP_SVC, SVC_SIGNAL_O1}, {STEP_LOOP, 0}};
  const Step timer[] = {{STEP_SVC, SVC_WAIT_O0_2MS}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, waiter, 2);
  spawn(2, 44, 0, 0x1, waiter, 2);
  spawn(3, 50, 1, 0x2, signaller, 3);
  spawn(4, 44, 2, 0x4, timer, 2);
  scheduler_tick(&g_s);
  CHECK(g_wait_ret[1] == SCHEDULER_WAIT_BLOCKED && g_wait_ret[2] == SCHEDULER_WAIT_BLOCKED);
  CHECK(g_wait_ret[4] == SCHEDULER_WAIT_BLOCKED);
  /* The signal (core 1, round 1) woke both waiters with index 1. */
  CHECK(g_t[1].run_state == THREAD_RUNNABLE && g_t[1].wait_status == THREAD_WAIT_SIGNALED);
  CHECK(g_t[1].wait_index == 1 && g_t[2].wait_index == 1);
  CHECK(g_t[4].run_state == THREAD_WAITING);
  for (int r = 0; r < 3; r++) scheduler_tick(&g_s);
  CHECK(g_t[4].run_state == THREAD_RUNNABLE && g_t[4].wait_status == THREAD_WAIT_TIMED_OUT);
  CHECK(g_woken_count == 3);

  /* Already signaled: no block, index returned; timeout 0: no block. */
  setup(0x1, true);
  const Step poll[] = {{STEP_SVC, SVC_WAIT_O0_2MS}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, poll, 2);
  g_obj[0].signaled = true;
  scheduler_tick(&g_s);
  CHECK(g_wait_ret[1] == 0 && g_t[1].run_state == THREAD_RUNNABLE);
  wait_object_clear(&g_obj[0]);
  CHECK(!g_obj[0].signaled);
  setup(0x1, true);
  const Step poll0[] = {{STEP_SVC, SVC_POLL_O0}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, poll0, 2);
  scheduler_tick(&g_s);
  CHECK(g_wait_ret[1] == SCHEDULER_WAIT_TIMED_OUT && g_t[1].run_state == THREAD_RUNNABLE);
  CHECK(g_trace_count == 2); /* it went on running */
  CHECK(scheduler_wait_current(&g_s, (Wait_Object *const[]){&g_obj[0]}, 1, 0) == SCHEDULER_WAIT_INVALID);
}

/* v3.49: a wait on no objects blocks until scheduler_wake_thread or its
 * timeout; scheduler_wake_thread only wakes a WAITING thread. */
static void test_wait_none_and_wake_thread(void) {
  setup(0x1, true);
  const Step waiter[] = {{STEP_SVC, SVC_WAIT_NONE}, {STEP_LOOP, 0}};
  const Step sleeper[] = {{STEP_SVC, SVC_SLEEP_3MS}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, waiter, 2);
  spawn(2, 44, 0, 0x1, sleeper, 2);
  scheduler_tick(&g_s);
  CHECK(g_wait_ret[1] == SCHEDULER_WAIT_BLOCKED && g_t[1].run_state == THREAD_WAITING);
  CHECK(g_t[2].run_state == THREAD_SLEEPING);
  CHECK(!scheduler_wake_thread(&g_s, &g_t[2], THREAD_WAIT_SIGNALED)); /* sleeping: no */
  CHECK(!scheduler_wake_thread(&g_s, &g_t[1], THREAD_WAIT_NONE));     /* bad status */
  CHECK(g_t[1].run_state == THREAD_WAITING && g_woken_count == 0);
  CHECK(scheduler_wake_thread(&g_s, &g_t[1], THREAD_WAIT_CANCELLED));
  CHECK(g_t[1].run_state == THREAD_RUNNABLE && g_t[1].wait_status == THREAD_WAIT_CANCELLED);
  CHECK(g_woken_count == 1 && g_woken[0] == &g_t[1]);
  CHECK(!scheduler_wake_thread(&g_s, &g_t[1], THREAD_WAIT_SIGNALED)); /* already runnable */
  CHECK(!scheduler_wake_thread(&g_s, NULL, THREAD_WAIT_SIGNALED));

  setup(0x1, true);
  const Step timer[] = {{STEP_SVC, SVC_WAIT_NONE_2MS}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, timer, 2);
  scheduler_tick(&g_s);
  CHECK(g_t[1].run_state == THREAD_WAITING);
  for (int r = 0; r < 3; r++) scheduler_tick(&g_s);
  CHECK(g_t[1].run_state == THREAD_RUNNABLE && g_t[1].wait_status == THREAD_WAIT_TIMED_OUT);
}

static void test_idle_and_stop(void) {
  setup(0x1, true);
  const Step waiter[] = {{STEP_SVC, SVC_WAIT_BOTH}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, waiter, 2);
  Scheduler_Slice slice = scheduler_run_slice(&g_s, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_IDLE && slice.timeout_ms == SCHEDULER_SLICE_WAIT_FOREVER);
  const uint64_t vt_at_idle = g_s.vt;
  slice = scheduler_run_slice(&g_s, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_IDLE && g_s.vt == vt_at_idle);
  wait_object_signal(&g_s, &g_obj[0]);
  CHECK(scheduler_run_slice(&g_s, 4, 0).kind == SCHEDULER_SLICE_RUNNING);

  setup(0x1, true);
  const Step exiter[] = {{STEP_SVC, SVC_EXIT}};
  spawn(1, 44, 0, 0x1, exiter, 1);
  slice = scheduler_run_slice(&g_s, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_STOPPED && slice.stop_reason == SCHEDULER_STOP_ALL_EXITED);
  CHECK(g_t[1].run_state == THREAD_DEAD && g_s.thread_count == 0);

  setup(0x1, true);
  const Step faulter[] = {{STEP_RUN, 7}, {STEP_FAULT, 0}};
  spawn(1, 44, 0, 0x1, faulter, 2);
  spawn(2, 50, 0, 0x1, LOOP, 1);
  slice = scheduler_run_slice(&g_s, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_STOPPED && slice.stop_reason == SCHEDULER_STOP_FAULT);
  CHECK(slice.stop_thread == &g_t[1]);
  const uint32_t traced = g_trace_count;
  scheduler_tick(&g_s);
  CHECK(g_trace_count == traced); /* stopped: nothing runs */
  CHECK(scheduler_run_slice(&g_s, 4, 0).kind == SCHEDULER_SLICE_STOPPED);

  setup(0x1, true);
  const Step halter[] = {{STEP_HALT, 0}};
  spawn(1, 44, 0, 0x1, halter, 1);
  CHECK(scheduler_run_slice(&g_s, 4, 0).stop_reason == SCHEDULER_STOP_HALT);
}

/* Pacing: virtual time never runs more than one frame ahead of the host
 * clock; sleeping past the limit reports the wall time to wait. */
static void test_pacing(void) {
  setup(0x1, false);
  spawn(1, 44, 0, 0x1, LOOP, 1);
  const uint64_t host0 = 5000000000ull;
  Scheduler_Slice slice;
  uint32_t slices = 0;
  do {
    slice = scheduler_run_slice(&g_s, 4, host0);
    slices++;
    CHECK(slices < 100);
  } while (slice.kind == SCHEDULER_SLICE_RUNNING);
  CHECK(slice.kind == SCHEDULER_SLICE_IDLE && slice.timeout_ms >= 1);
  CHECK(g_s.vt >= SCHEDULER_PACING_LEAD_CYCLES);
  CHECK(g_s.vt < SCHEDULER_PACING_LEAD_CYCLES + Q);
  const uint64_t held = g_s.vt;
  /* 10 ms of host time lets about 10 ms of virtual time through. */
  do {
    slice = scheduler_run_slice(&g_s, 4, host0 + 10000000u);
  } while (slice.kind == SCHEDULER_SLICE_RUNNING);
  CHECK(g_s.vt >= held + 9 * Q && g_s.vt < held + 11 * Q);
  /* Resume restarts the origin: the next slice may lead by a frame again. */
  scheduler_resume(&g_s);
  const uint64_t before = g_s.vt;
  do {
    slice = scheduler_run_slice(&g_s, 4, host0 + 20000000000ull);
  } while (slice.kind == SCHEDULER_SLICE_RUNNING);
  CHECK(g_s.vt - before >= SCHEDULER_PACING_LEAD_CYCLES && g_s.vt - before < SCHEDULER_PACING_LEAD_CYCLES + Q);

  /* A sleeper whose deadline is past the limit: IDLE with the wait. */
  setup(0x1, false);
  const Step sleeper[] = {{STEP_SVC, SVC_SLEEP_3MS}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, sleeper, 2);
  CHECK(scheduler_run_slice(&g_s, 1, 0).kind == SCHEDULER_SLICE_RUNNING); /* sleeps */
  /* 3 ms < one frame: idle skipping may jump there now. */
  CHECK(scheduler_run_slice(&g_s, 1, 0).kind == SCHEDULER_SLICE_RUNNING);
  setup(0x1, false);
  const Step long_sleeper[] = {{STEP_SVC, SVC_SLEEP_3MS}, {STEP_SVC, SVC_SLEEP_3MS},
                               {STEP_SVC, SVC_SLEEP_3MS}, {STEP_SVC, SVC_SLEEP_3MS},
                               {STEP_SVC, SVC_SLEEP_3MS}, {STEP_SVC, SVC_SLEEP_3MS},
                               {STEP_SVC, SVC_SLEEP_3MS}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, long_sleeper, 8);
  uint32_t idle_seen = 0;
  for (int i = 0; i < 20; i++) {
    slice = scheduler_run_slice(&g_s, 1, 0);
    if (slice.kind == SCHEDULER_SLICE_IDLE) {
      idle_seen++;
      CHECK(slice.timeout_ms >= 1 && slice.timeout_ms <= 4);
    }
  }
  CHECK(idle_seen > 0);
  CHECK(g_s.vt <= SCHEDULER_PACING_LEAD_CYCLES + Q);
}

/* The overrun is charged to the core's next quantum, and a thread's clock
 * never goes back, even when it moves to another core. */
static void test_carry_and_clock(void) {
  setup(CORES_0_2, true);
  const Step over[] = {{STEP_OVERRUN, Q + 300}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, 0x1, over, 2);
  scheduler_tick(&g_s);
  scheduler_tick(&g_s);
  CHECK(g_trace[1].base == Q + 300 && g_trace[1].cycles == Q - 300);

  /* Moved to a core whose round starts before its clock: the clock wins. */
  setup(CORES_0_2, true);
  spawn(1, 44, 0, CORES_0_2, over, 2);
  scheduler_tick(&g_s);
  CHECK_OK(scheduler_set_core_mask(&g_s, &g_t[1], 1, 0x2));
  scheduler_tick(&g_s);
  CHECK(g_trace[1].core == 1 && g_trace[1].base == Q + 300);

  setup(CORES_0_2, true);
  const Step over_then_move[] = {{STEP_OVERRUN, Q + 300}, {STEP_SVC, SVC_YIELD_ANY}, {STEP_LOOP, 0}};
  spawn(1, 44, 0, CORES_0_2, over_then_move, 3);
  for (int r = 0; r < 3; r++) scheduler_tick(&g_s);
  uint64_t last_end = 0;
  for (uint32_t i = 0; i < g_trace_count; i++) {
    CHECK(g_trace[i].base >= last_end);
    last_end = g_trace[i].base + g_trace[i].cycles;
  }
}

static void test_determinism(void) {
  static Trace first[MAX_TRACE];
  uint32_t first_count = 0;
  for (int pass = 0; pass < 2; pass++) {
    setup(CORES_0_2, true);
    const Step a[] = {{STEP_RUN, 1234}, {STEP_SVC, SVC_YIELD_ANY}, {STEP_RUN, 99999}, {STEP_SVC, SVC_SLEEP_3MS}, {STEP_LOOP, 0}};
    const Step b[] = {{STEP_RUN, 777}, {STEP_SVC, SVC_WAIT_BOTH}, {STEP_LOOP, 0}};
    const Step c[] = {{STEP_RUN, 5000000}, {STEP_SVC, SVC_SIGNAL_O1}, {STEP_LOOP, 0}};
    spawn(1, 44, 0, CORES_0_2, a, 5);
    spawn(2, 44, 0, CORES_0_2, b, 3);
    spawn(3, 59, 1, CORES_0_2, c, 3);
    for (int i = 0; i < 6; i++) (void)scheduler_run_slice(&g_s, 4, (uint64_t)i * 977);
    if (pass == 0) {
      memcpy(first, g_trace, sizeof(Trace) * g_trace_count);
      first_count = g_trace_count;
    } else {
      CHECK(g_trace_count == first_count && first_count > 10);
      CHECK(memcmp(first, g_trace, sizeof(Trace) * g_trace_count) == 0);
    }
  }
}

/* Outside work: signals g_obj[0] once virtual time reaches g_signal_vt. */
static uint64_t g_signal_vt;
static uint32_t g_round_calls;
static void signal_when_due(Scheduler *sched, void *userdata) {
  CHECK(userdata == NULL && scheduler_current_thread(sched) == NULL);
  g_round_calls++;
  if (sched->vt >= g_signal_vt && !g_obj[0].signaled) wait_object_signal(sched, &g_obj[0]);
}

static void test_round_handler(void) {
  const Step waiter[] = {{STEP_SVC, SVC_WAIT_O0_2MS}, {STEP_LOOP, 0}};
  g_round_handler = signal_when_due;

  /* Runs at the start of a round: the thread it wakes runs in that round. */
  g_signal_vt = Q;
  g_round_calls = 0;
  setup(0x1, true);
  spawn(1, 44, 0, 0x1, waiter, 2);
  scheduler_tick(&g_s);
  CHECK(g_round_calls == 1 && g_t[1].run_state == THREAD_WAITING);
  scheduler_tick(&g_s);
  CHECK(g_round_calls == 2 && runs_in(2, 1, NULL) == 1);
  CHECK(g_t[1].wait_status == THREAD_WAIT_SIGNALED);

  /* Due in the same round as the timeout: the signal wins. */
  setup(0x1, true);
  g_signal_vt = UINT64_MAX;
  spawn(1, 44, 0, 0x1, waiter, 2);
  scheduler_tick(&g_s);
  g_s.vt = g_t[1].wake_at_vt;
  g_signal_vt = g_s.vt;
  scheduler_tick(&g_s);
  CHECK(g_t[1].wait_status == THREAD_WAIT_SIGNALED);

  /* Nothing runnable: asked before idle time is skipped to the timeout. */
  setup(0x1, true);
  g_signal_vt = 1;
  spawn(1, 44, 0, 0x1, waiter, 2);
  scheduler_tick(&g_s);
  CHECK(scheduler_run_slice(&g_s, 1, 0).kind == SCHEDULER_SLICE_RUNNING);
  CHECK(g_t[1].wait_status == THREAD_WAIT_SIGNALED && runs_in(2, 1, NULL) == 1);

  /* And before a slice reports IDLE, with no deadline at all. */
  const Step forever[] = {{STEP_SVC, SVC_WAIT_BOTH}, {STEP_LOOP, 0}};
  setup(0x1, true);
  g_signal_vt = UINT64_MAX;
  spawn(1, 44, 0, 0x1, forever, 2);
  CHECK(scheduler_run_slice(&g_s, 4, 0).kind == SCHEDULER_SLICE_IDLE);
  g_signal_vt = 0;
  CHECK(scheduler_run_slice(&g_s, 1, 0).kind == SCHEDULER_SLICE_RUNNING);

  /* Deterministic runs stay identical with one installed. */
  g_signal_vt = 3 * Q;
  test_determinism();
  g_round_handler = NULL;
}

static uint64_t g_deadline; /* the outside deadline, moved on once passed */
static uint64_t g_deadline_period;
static uint64_t next_outside_deadline(const Scheduler *sched, void *userdata) {
  CHECK(userdata == NULL);
  while (g_deadline_period && g_deadline <= sched->vt) g_deadline += g_deadline_period;
  return g_deadline;
}

static void test_deadline_handler(void) {
  const Step waiter[] = {{STEP_SVC, SVC_WAIT_O0_2MS}, {STEP_LOOP, 0}};
  const Step forever[] = {{STEP_SVC, SVC_WAIT_BOTH}, {STEP_LOOP, 0}};
  g_round_handler = signal_when_due;
  g_deadline_handler = next_outside_deadline;
  g_deadline_period = 0;

  /* A thread with no timeout is woken by outside work, at its own time. */
  setup(0x1, true);
  g_signal_vt = g_deadline = 5 * Q + 7;
  spawn(1, 44, 0, 0x1, forever, 2);
  CHECK(scheduler_run_slice(&g_s, 20, 0).kind == SCHEDULER_SLICE_RUNNING);
  CHECK(g_t[1].wait_status == THREAD_WAIT_SIGNALED && g_s.vt % Q == 7);

  /* The thread's own deadline comes first. */
  setup(0x1, true);
  g_signal_vt = g_deadline = 50 * Q;
  spawn(1, 44, 0, 0x1, waiter, 2);
  CHECK(scheduler_run_slice(&g_s, 4, 0).kind == SCHEDULER_SLICE_RUNNING);
  CHECK(g_t[1].wait_status == THREAD_WAIT_TIMED_OUT);

  /* No outside deadline: idle until the host wakes it. */
  setup(0x1, true);
  g_signal_vt = g_deadline = UINT64_MAX;
  spawn(1, 44, 0, 0x1, forever, 2);
  const Scheduler_Slice idle = scheduler_run_slice(&g_s, 4, 0);
  CHECK(idle.kind == SCHEDULER_SLICE_IDLE && idle.timeout_ms == SCHEDULER_SLICE_WAIT_FOREVER);

  /* Paced: the idle slice's timeout reaches to it. */
  setup(0x1, false);
  g_deadline = 200 * Q;
  spawn(1, 44, 0, 0x1, forever, 2);
  const Scheduler_Slice paced = scheduler_run_slice(&g_s, 4, 0);
  CHECK(paced.kind == SCHEDULER_SLICE_IDLE);
  CHECK(paced.timeout_ms >= 183 && paced.timeout_ms <= 184); /* 200 less the 16.7 ms lead */

  /* Deadlines that wake nobody, one after another: the slice still ends. */
  setup(0x1, true);
  g_deadline = g_deadline_period = 3 * Q;
  spawn(1, 44, 0, 0x1, forever, 2);
  CHECK(scheduler_run_slice(&g_s, 10, 0).kind == SCHEDULER_SLICE_RUNNING);
  CHECK(g_s.vt >= 10 * Q && g_s.vt <= 14 * Q);

  g_round_handler = NULL;
  g_deadline_handler = NULL;
}

static void test_validation(void) {
  setup(CORES_0_2, true);
  Scheduler other;
  const Scheduler_Config bad = {&FAKE, 0x10, true, NULL, NULL, NULL, NULL, NULL};
  CHECK_CODE(scheduler_init(&other, &bad), RESULT_INVALID_ARGUMENT);
  const Scheduler_Config no_backend = {NULL, 0x1, true, NULL, NULL, NULL, NULL, NULL};
  CHECK_CODE(scheduler_init(&other, &no_backend), RESULT_INVALID_ARGUMENT);

  Guest_Thread *t = spawn(1, 44, 0, 0xF, LOOP, 1);
  CHECK(t->affinity_mask == CORES_0_2); /* narrowed to the usable cores */
  CHECK_CODE(scheduler_add_thread(&g_s, t), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(scheduler_start_thread(&g_s, t), RESULT_INVALID_ARGUMENT);
  Guest_Thread core3 = {0};
  core3.cpu_state = g_t[1].cpu_state;
  core3.preferred_core = 3;
  core3.affinity_mask = 0x8;
  CHECK_CODE(scheduler_add_thread(&g_s, &core3), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(scheduler_set_priority(&g_s, t, 64), RESULT_INVALID_ARGUMENT);
  CHECK_OK(scheduler_set_priority(&g_s, t, 10));
  CHECK(t->priority == 10);
  CHECK_CODE(scheduler_set_core_mask(&g_s, t, 3, 0x8), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(scheduler_set_core_mask(&g_s, t, 1, 0x1), RESULT_INVALID_ARGUMENT);
  CHECK_OK(scheduler_set_core_mask(&g_s, t, 2, 0x4));
  CHECK(t->assigned_core == 2 && t->affinity_mask == 0x4);
  CHECK(scheduler_current_thread(&g_s) == NULL && scheduler_now(&g_s) == g_s.vt);
  scheduler_exit_thread(&g_s, t);
  CHECK_CODE(scheduler_set_priority(&g_s, t, 1), RESULT_INVALID_ARGUMENT);
  scheduler_reset(&g_s);
  CHECK(g_s.thread_count == 0 && g_s.vt == 0 && g_s.config.backend == &FAKE);
}

/* scheduler_exit_all from a thread's SVC on the middle core: every other
 * thread ends in whatever state it is, nobody is woken, and no pending
 * deadline delays the stop. */
static void test_exit_all(void) {
  setup(CORES_0_2, true);
  const Step sleeper[] = {{STEP_SVC, SVC_SLEEP_3MS}, {STEP_LOOP, 0}};
  const Step waiter[] = {{STEP_SVC, SVC_WAIT_BOTH}, {STEP_LOOP, 0}};
  const Step timed[] = {{STEP_SVC, SVC_WAIT_O0_2MS}, {STEP_LOOP, 0}};
  const Step exiter[] = {{STEP_RUN, Q + Q / 2}, {STEP_SVC, SVC_EXIT_ALL}, {STEP_LOOP, 0}};
  spawn(1, 30, 0, 0x1, sleeper, 2);
  spawn(2, 30, 0, 0x1, waiter, 2);
  spawn(3, 30, 0, 0x1, timed, 2);
  spawn(4, 44, 1, 0x2, exiter, 3);
  spawn(5, 50, 1, 0x2, LOOP, 1); /* next on the exiting thread's own core */
  spawn(6, 44, 2, 0x4, LOOP, 1);
  Guest_Thread *created = &g_t[7];
  created->cpu_state = fake_create(NULL, &g_s);
  created->affinity_mask = 0x1;
  created->run_state = THREAD_CREATED;
  CHECK_OK(scheduler_add_thread(&g_s, created));

  scheduler_tick(&g_s);
  CHECK(g_t[1].run_state == THREAD_SLEEPING && g_t[2].run_state == THREAD_WAITING);
  CHECK(g_t[3].run_state == THREAD_WAITING && created->run_state == THREAD_CREATED);
  CHECK(g_t[6].run_state == THREAD_RUNNABLE && g_s.thread_count == 7);

  const Scheduler_Slice slice = scheduler_run_slice(&g_s, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_STOPPED);
  CHECK(slice.stop_reason == SCHEDULER_STOP_ALL_EXITED && slice.stop_thread == NULL);
  CHECK(g_s.round == 2 && g_s.vt == 2 * Q); /* stopped in the exit's own round */
  CHECK(g_s.thread_count == 0 && g_woken_count == 0);
  for (int i = 1; i <= 7; i++) CHECK(g_t[i].run_state == THREAD_DEAD);
  CHECK(runs_in(2, 4, NULL) == 1); /* the caller did not resume */
  CHECK(runs_in(1, 5, NULL) == 0 && runs_in(2, 5, NULL) == 0);
  CHECK(runs_in(1, 6, NULL) == 1 && runs_in(2, 6, NULL) == 0);
  /* Signals reach nobody any more. */
  wait_object_signal(&g_s, &g_obj[0]);
  CHECK(g_woken_count == 0 && g_t[2].run_state == THREAD_DEAD);

  scheduler_exit_all(NULL);
  setup(0x1, true);
  scheduler_exit_all(&g_s);
  CHECK(g_s.thread_count == 0);
}

/* ------------------------------------------------------------------ */
/* Part 2: real A64 on the interpreter.                                 */
/* ------------------------------------------------------------------ */

#define CODE_GVA 0x10000000ull
#define DATA_GVA 0x10010000ull
#define REGION_BYTES 0x10000ull
#define FLAG_OFFSET 0x0u
#define DONE_OFFSET 0x8u
#define CNT_OFFSET 0x100u

static Emulator g_emu;
static int g_done_threads;

static void real_svc(CPU_State *state, uint32_t swi, void *userdata) {
  (void)state;
  (void)swi;
  Scheduler *sched = (Scheduler *)userdata;
  g_done_threads++;
  scheduler_exit_thread(sched, scheduler_current_thread(sched));
}

static void put_words(uint64_t gva, const uint32_t *words, size_t count) {
  CHECK_OK(vmm_write_block(g_emu.vmm, gva, words, count * sizeof(uint32_t)));
}

static Guest_Thread *real_thread(int id, uint64_t pc, uint32_t priority, uint32_t core, uint64_t mask,
                                 uint64_t x0) {
  const CPU_Backend *cpu = g_emu.cpu_backend;
  Guest_Thread *t = &g_t[id];
  memset(t, 0, sizeof(*t));
  t->cpu_state = cpu->create(g_emu.vmm, &g_s);
  CHECK(t->cpu_state != NULL);
  cpu->set_svc_handler(t->cpu_state, real_svc);
  cpu->set_pc(t->cpu_state, pc);
  cpu->set_reg(t->cpu_state, 0, x0);
  t->priority = priority;
  t->preferred_core = core;
  t->affinity_mask = mask;
  t->run_state = THREAD_CREATED;
  CHECK_OK(scheduler_add_thread(&g_s, t));
  CHECK_OK(scheduler_start_thread(&g_s, t));
  return t;
}

static void test_real_threads(void) {
  const CPU_Backend *cpu = g_emu.cpu_backend;
  CHECK_OK(layout_guest_ram_commit(0, 2 * REGION_BYTES));
  CHECK_OK(vmm_map(g_emu.vmm, CODE_GVA, 0, REGION_BYTES, VMM_PERM_RW));
  CHECK_OK(vmm_map(g_emu.vmm, DATA_GVA, REGION_BYTES, REGION_BYTES, VMM_PERM_RW));

  /* Spinner (0x000): ldr w1,[x0]; cbz w1,-4; svc #0.
   * Setter  (0x100): mov w1,#1; str w1,[x0]; svc #0.
   * Counter (0x200): mrs x1,cntvct_el0; str x1,[x0]; b -8 (a backward
   * branch: a check event, so the budget ends the run). */
  const uint32_t spinner[] = {0xB9400001u, 0x34FFFFE1u, 0xD4000001u};
  const uint32_t setter[] = {0x52800021u, 0xB9000001u, 0xD4000001u};
  const uint32_t counter[] = {0xD53BE041u, 0xF9000001u, 0x17FFFFFEu};
  put_words(CODE_GVA, spinner, 3);
  put_words(CODE_GVA + 0x100, setter, 3);
  put_words(CODE_GVA + 0x200, counter, 3);
  CHECK_OK(vmm_reprotect(g_emu.vmm, CODE_GVA, REGION_BYTES, VMM_PERM_RX));

  /* §7's case: the higher-priority spinner on core 0 must not starve the
   * setter on core 1. */
  const Scheduler_Config config = {cpu, CORES_0_2, true, NULL, NULL, NULL, NULL, NULL};
  CHECK_OK(scheduler_init(&g_s, &config));
  g_done_threads = 0;
  real_thread(1, CODE_GVA, 44, 0, 0x1, DATA_GVA + FLAG_OFFSET);
  real_thread(2, CODE_GVA + 0x100, 45, 1, 0x2, DATA_GVA + FLAG_OFFSET);
  Scheduler_Slice slice = scheduler_run_slice(&g_s, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_STOPPED && slice.stop_reason == SCHEDULER_STOP_ALL_EXITED);
  CHECK(g_done_threads == 2);
  CHECK(g_s.round <= 2);
  for (int i = 1; i <= 2; i++) cpu->destroy(g_t[i].cpu_state);
  memset(g_t, 0, sizeof(g_t));

  /* The same pair on one core under one queue would livelock; with both
   * allowed on cores 0-2 the setter moves to an idle core. */
  const uint32_t zero = 0;
  CHECK_OK(vmm_write_block(g_emu.vmm, DATA_GVA + FLAG_OFFSET, &zero, sizeof(zero)));
  CHECK_OK(scheduler_init(&g_s, &config));
  g_done_threads = 0;
  real_thread(1, CODE_GVA, 44, 0, CORES_0_2, DATA_GVA + FLAG_OFFSET);
  real_thread(2, CODE_GVA + 0x100, 45, 0, CORES_0_2, DATA_GVA + FLAG_OFFSET);
  slice = scheduler_run_slice(&g_s, 4, 0);
  CHECK(slice.stop_reason == SCHEDULER_STOP_ALL_EXITED && g_done_threads == 2);
  for (int i = 1; i <= 2; i++) cpu->destroy(g_t[i].cpu_state);
  memset(g_t, 0, sizeof(g_t));

  /* CNTVCT_EL0 on cores 0 and 1 in the same round: both within one
   * quantum of the round start, and increasing round over round. */
  CHECK_OK(scheduler_init(&g_s, &config));
  real_thread(1, CODE_GVA + 0x200, 44, 0, 0x1, DATA_GVA + CNT_OFFSET);
  real_thread(2, CODE_GVA + 0x200, 44, 1, 0x2, DATA_GVA + CNT_OFFSET + 8);
  uint64_t previous[2] = {0, 0};
  for (int round = 0; round < 3; round++) {
    const uint64_t round_start = g_s.vt;
    scheduler_tick(&g_s);
    for (int c = 0; c < 2; c++) {
      uint64_t value = 0;
      CHECK_OK(vmm_read_block(g_emu.vmm, DATA_GVA + CNT_OFFSET + 8u * (uint64_t)c, &value, sizeof(value)));
      CHECK(value >= vt_cycles_to_counter(round_start));
      CHECK(value <= vt_cycles_to_counter(round_start + Q));
      CHECK(value >= previous[c]);
      previous[c] = value;
    }
  }
  for (int i = 1; i <= 2; i++) cpu->destroy(g_t[i].cpu_state);
  memset(g_t, 0, sizeof(g_t));
}

/* set_time_base round trip on the active backend. */
static void test_time_base(void) {
  const CPU_Backend *cpu = g_emu.cpu_backend;
  CPU_State *state = cpu->create(g_emu.vmm, NULL);
  CHECK(state != NULL);
  const uint64_t base = 425u * 1000u;
  cpu->set_time_base(state, base);
  CHECK(cpu->get_sys_reg(state, CPU_SYSREG_CNTVCT_EL0) == vt_cycles_to_counter(base));
  CHECK(cpu->get_sys_reg(state, CPU_SYSREG_CNTVCT_EL0) == 8000u);
  cpu->set_time_base(state, 0);
  CHECK(cpu->get_sys_reg(state, CPU_SYSREG_CNTVCT_EL0) == 0);
  cpu->destroy(state);
}

int main(void) {
  test_priority_and_quantum();
  test_rotation();
  test_cores_and_stealing();
  test_svc_and_yield_hint();
  test_yield_svcs();
  test_sleep_and_idle_skip();
  test_wait_objects();
  test_wait_none_and_wake_thread();
  test_idle_and_stop();
  test_pacing();
  test_carry_and_clock();
  test_determinism();
  test_round_handler();
  test_deadline_handler();
  test_validation();
  test_exit_all();
  setup(0x1, true);
  g_sched = NULL;

  CHECK_OK(emulator_create(&g_emu));
  test_time_base();
  if (strcmp(g_emu.cpu_backend->name, "interpreter") == 0) test_real_threads();
  emulator_destroy(&g_emu);
  printf("[scheduler_test] passed\n");
  return 0;
}
