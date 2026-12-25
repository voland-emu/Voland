/**
 * Guest thread scheduler. See scheduler.h for the model; docs/DESIGN.md §7.
 */
#include "hle/kernel/scheduler.h"

#include <string.h>

#define NANOSECONDS_PER_MILLISECOND ((uint64_t)1000000u)

/* ns -> cycles, rounded up so a deadline is never early. */
static uint64_t ns_to_cycles_ceil(uint64_t ns) {
  return (ns * VT_NANOSECONDS_DENOMINATOR + VT_NANOSECONDS_NUMERATOR - 1) / VT_NANOSECONDS_NUMERATOR;
}

/* cycles -> whole milliseconds of wall time, rounded up, at least 1. */
static uint32_t cycles_to_timeout_ms(uint64_t cycles) {
  const uint64_t ns = vt_cycles_to_nanoseconds(cycles);
  const uint64_t ms = (ns + NANOSECONDS_PER_MILLISECOND - 1) / NANOSECONDS_PER_MILLISECOND;
  if (ms == 0) return 1;
  if (ms >= SCHEDULER_SLICE_WAIT_FOREVER) return SCHEDULER_SLICE_WAIT_FOREVER - 1;
  return (uint32_t)ms;
}

static bool core_usable(const Scheduler *sched, uint32_t core) {
  return core < THREAD_CORE_COUNT && ((sched->config.core_mask >> core) & 1u) != 0;
}

static bool in_mask(uint64_t mask, uint32_t core) { return ((mask >> core) & 1u) != 0; }

static int32_t find_thread(const Scheduler *sched, const Guest_Thread *thread) {
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    if (sched->threads[i] == thread) return (int32_t)i;
  }
  return -1;
}

/* Back of its priority's queue. */
static void requeue(Scheduler *sched, Guest_Thread *thread) { thread->queue_seq = ++sched->next_seq; }

/* a runs before b. */
static bool runs_before(const Guest_Thread *a, const Guest_Thread *b) {
  if (a->priority != b->priority) return a->priority < b->priority;
  return a->queue_seq < b->queue_seq;
}

static void wake(Scheduler *sched, Guest_Thread *thread, Thread_Wait_Status status, uint32_t index) {
  thread->run_state = THREAD_RUNNABLE;
  thread->wait_status = status;
  thread->wait_index = index;
  thread->wait_count = 0;
  thread->wake_at_vt = SCHEDULER_NO_DEADLINE;
  requeue(sched, thread);
  if (sched->config.wake_handler) sched->config.wake_handler(sched, thread, sched->config.wake_userdata);
}

static bool is_blocked(const Guest_Thread *t) {
  return t->run_state == THREAD_WAITING || t->run_state == THREAD_SLEEPING;
}

/* Deadlines at or before the round start wake now. */
static void wake_due(Scheduler *sched) {
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    Guest_Thread *t = sched->threads[i];
    if (is_blocked(t) && t->wake_at_vt <= sched->vt) wake(sched, t, THREAD_WAIT_TIMED_OUT, 0);
  }
}

/* Outside work first, so that a signal beats a timeout due at the same
 * moment. */
static void wake_ready(Scheduler *sched) {
  if (sched->config.round_handler) sched->config.round_handler(sched, sched->config.round_userdata);
  wake_due(sched);
}

static uint64_t next_deadline(const Scheduler *sched) {
  uint64_t earliest = SCHEDULER_NO_DEADLINE;
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    const Guest_Thread *t = sched->threads[i];
    if (is_blocked(t) && t->wake_at_vt < earliest) earliest = t->wake_at_vt;
  }
  if (sched->config.deadline_handler) {
    const uint64_t outside = sched->config.deadline_handler(sched, sched->config.round_userdata);
    if (outside < earliest) earliest = outside;
  }
  return earliest;
}

static bool any_runnable(const Scheduler *sched) {
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    if (sched->threads[i]->run_state == THREAD_RUNNABLE) return true;
  }
  return false;
}

/* The best RUNNABLE thread on `core`'s own queue, regardless of rounds. */
static Guest_Thread *queue_head(const Scheduler *sched, uint32_t core) {
  Guest_Thread *best = NULL;
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    Guest_Thread *t = sched->threads[i];
    if (t->run_state != THREAD_RUNNABLE || t->assigned_core != core) continue;
    if (!best || runs_before(t, best)) best = t;
  }
  return best;
}

/* A thread runs on at most one core per round. */
static bool ran_elsewhere(const Scheduler *sched, const Guest_Thread *t, uint32_t core) {
  return t->last_round == sched->round && t->current_core != core;
}

static Guest_Thread *pick(Scheduler *sched, uint32_t core) {
  Guest_Thread *best = NULL;
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    Guest_Thread *t = sched->threads[i];
    if (t->run_state != THREAD_RUNNABLE || t->assigned_core != core) continue;
    if (ran_elsewhere(sched, t, core)) continue;
    if (!best || runs_before(t, best)) best = t;
  }
  if (best) return best;
  /* Nothing of its own: take a thread another core will not run first. */
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    Guest_Thread *t = sched->threads[i];
    if (t->run_state != THREAD_RUNNABLE || t->assigned_core == core) continue;
    if (!in_mask(t->affinity_mask, core) || t->last_round == sched->round) continue;
    if (queue_head(sched, t->assigned_core) == t) continue;
    if (!best || runs_before(t, best)) best = t;
  }
  if (best) best->assigned_core = core;
  return best;
}

static uint32_t preemption_priority(uint32_t core) {
  return core == SCHEDULER_SYSTEM_CORE ? SCHEDULER_PREEMPTION_PRIORITY_SYSTEM
                                       : SCHEDULER_PREEMPTION_PRIORITY_APP;
}

static void rotate(Scheduler *sched) {
  for (uint32_t core = 0; core < THREAD_CORE_COUNT; core++) {
    if (!core_usable(sched, core)) continue;
    Guest_Thread *first = NULL;
    for (uint32_t i = 0; i < sched->thread_count; i++) {
      Guest_Thread *t = sched->threads[i];
      if (t->run_state != THREAD_RUNNABLE || t->assigned_core != core) continue;
      if (t->priority != preemption_priority(core)) continue;
      if (!first || t->queue_seq < first->queue_seq) first = t;
    }
    if (first) requeue(sched, first);
  }
}

static void stop(Scheduler *sched, Scheduler_Stop_Reason reason, Guest_Thread *thread) {
  sched->stopped = true;
  sched->stop_reason = reason;
  sched->stop_thread = thread;
}

/* ------------------------------------------------------------------ */

Error scheduler_init(Scheduler *sched, const Scheduler_Config *config) {
  if (!sched || !config || !config->backend) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_init: NULL argument");
  }
  const uint64_t valid_cores = ((uint64_t)1 << THREAD_CORE_COUNT) - 1;
  if ((config->core_mask & valid_cores) == 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_init: no usable core");
  }
  memset(sched, 0, sizeof(*sched));
  sched->config = *config;
  sched->config.core_mask &= valid_cores;
  return OK;
}

void scheduler_reset(Scheduler *sched) {
  if (!sched) return;
  const Scheduler_Config config = sched->config;
  memset(sched, 0, sizeof(*sched));
  sched->config = config;
}

Error scheduler_add_thread(Scheduler *sched, Guest_Thread *thread) {
  if (!sched || !thread || !thread->cpu_state) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_add_thread: NULL argument");
  }
  if (find_thread(sched, thread) >= 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_add_thread: already registered");
  }
  if (thread->run_state != THREAD_CREATED) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_add_thread: thread is not CREATED");
  }
  const uint64_t mask = thread->affinity_mask & sched->config.core_mask;
  if (!core_usable(sched, thread->preferred_core) || !in_mask(mask, thread->preferred_core)) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_add_thread: preferred core not usable");
  }
  if (sched->thread_count >= SCHEDULER_MAX_THREADS) {
    return ERR(RESULT_OUT_OF_MEMORY, "scheduler_add_thread: thread table full");
  }
  thread->affinity_mask = mask;
  thread->assigned_core = thread->preferred_core;
  thread->current_core = thread->preferred_core;
  thread->wake_at_vt = SCHEDULER_NO_DEADLINE;
  thread->wait_count = 0;
  thread->wait_status = THREAD_WAIT_NONE;
  thread->last_round = 0;
  thread->clock_vt = sched->vt;
  sched->threads[sched->thread_count++] = thread;
  return OK;
}

Error scheduler_start_thread(Scheduler *sched, Guest_Thread *thread) {
  if (!sched || !thread || find_thread(sched, thread) < 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_start_thread: thread not registered");
  }
  if (thread->run_state != THREAD_CREATED) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_start_thread: thread is not CREATED");
  }
  thread->run_state = THREAD_RUNNABLE;
  requeue(sched, thread);
  return OK;
}

void scheduler_exit_thread(Scheduler *sched, Guest_Thread *thread) {
  if (!sched || !thread) return;
  thread->run_state = THREAD_DEAD;
  const int32_t index = find_thread(sched, thread);
  if (index < 0) return;
  for (uint32_t i = (uint32_t)index; i + 1 < sched->thread_count; i++) {
    sched->threads[i] = sched->threads[i + 1];
  }
  sched->thread_count--;
}

void scheduler_exit_all(Scheduler *sched) {
  if (!sched) return;
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    Guest_Thread *t = sched->threads[i];
    t->run_state = THREAD_DEAD;
    t->wait_count = 0;
    t->wake_at_vt = SCHEDULER_NO_DEADLINE;
    sched->threads[i] = NULL;
  }
  sched->thread_count = 0;
}

/* Runs `core`'s quantum. Returns false if a thread stopped the scheduler. */
static bool run_core(Scheduler *sched, uint32_t core) {
  const CPU_Backend *cpu = sched->config.backend;
  sched->current_core = core;
  sched->core_used = sched->core_carry[core];
  while (sched->core_used < VT_QUANTUM_CYCLES) {
    Guest_Thread *t = pick(sched, core);
    if (!t) break;
    t->last_round = sched->round;
    t->current_core = core;
    uint64_t base = sched->vt + sched->core_used;
    if (t->clock_vt > base) base = t->clock_vt;
    cpu->set_time_base(t->cpu_state, base);
    sched->current = t;
    sched->current_base = base;
    const CPU_ExitReason reason = cpu->run(t->cpu_state, VT_QUANTUM_CYCLES - sched->core_used);
    const uint64_t consumed = cpu->get_cycles_consumed(t->cpu_state);
    sched->current = NULL;
    t->clock_vt = base + consumed;
    sched->core_used += consumed;
    switch (reason) {
    case CPU_EXIT_CYCLES_ELAPSED:
      break; /* budget spent, or YIELD/WFE/WFI: either way the quantum ends */
    case CPU_EXIT_SVC:
      if (consumed == 0) sched->core_used++; /* an SVC retires; never spin in place */
      continue;
    case CPU_EXIT_HALT: stop(sched, SCHEDULER_STOP_HALT, t); return false;
    case CPU_EXIT_BREAKPOINT: stop(sched, SCHEDULER_STOP_BREAKPOINT, t); return false;
    case CPU_EXIT_FAULT:
    default: stop(sched, SCHEDULER_STOP_FAULT, t); return false;
    }
    break;
  }
  sched->core_carry[core] =
      sched->core_used > VT_QUANTUM_CYCLES ? sched->core_used - VT_QUANTUM_CYCLES : 0;
  return true;
}

void scheduler_tick(Scheduler *sched) {
  if (!sched || sched->stopped) return;
  sched->round++;
  if (sched->round > 1 && (sched->round - 1) % SCHEDULER_ROTATION_ROUNDS == 0) rotate(sched);
  wake_ready(sched);
  for (uint32_t core = 0; core < THREAD_CORE_COUNT; core++) {
    if (!core_usable(sched, core)) continue;
    if (!run_core(sched, core)) break;
  }
  sched->current_core = 0;
  sched->core_used = 0;
  sched->vt += VT_QUANTUM_CYCLES;
}

/* Latest vt the pacer allows at host_now_ns. */
static uint64_t pacing_limit(const Scheduler *sched, uint64_t host_now_ns) {
  const uint64_t elapsed_ns =
      host_now_ns > sched->pace_host_ns ? host_now_ns - sched->pace_host_ns : 0;
  return sched->pace_vt + ns_to_cycles_ceil(elapsed_ns) + SCHEDULER_PACING_LEAD_CYCLES;
}

static Scheduler_Slice idle_slice(uint32_t timeout_ms) {
  Scheduler_Slice slice;
  memset(&slice, 0, sizeof(slice));
  slice.kind = SCHEDULER_SLICE_IDLE;
  slice.timeout_ms = timeout_ms;
  return slice;
}

Scheduler_Slice scheduler_run_slice(Scheduler *sched, uint32_t slice_ms, uint64_t host_now_ns) {
  Scheduler_Slice slice;
  memset(&slice, 0, sizeof(slice));
  if (!sched) {
    slice.kind = SCHEDULER_SLICE_STOPPED;
    return slice;
  }
  const bool paced = !sched->config.deterministic;
  if (paced && !sched->pace_started) {
    sched->pace_started = true;
    sched->pace_host_ns = host_now_ns;
    sched->pace_vt = sched->vt;
  }
  const uint64_t start_vt = sched->vt;
  const uint64_t budget = (uint64_t)(slice_ms ? slice_ms : 1u) * VT_CYCLES_PER_MILLISECOND;
  for (;;) {
    if (sched->stopped) {
      slice.kind = SCHEDULER_SLICE_STOPPED;
      slice.stop_reason = sched->stop_reason;
      slice.stop_thread = sched->stop_thread;
      return slice;
    }
    if (sched->thread_count == 0) {
      stop(sched, SCHEDULER_STOP_ALL_EXITED, NULL);
      continue;
    }
    wake_ready(sched);
    const uint64_t limit = paced ? pacing_limit(sched, host_now_ns) : UINT64_MAX;
    if (!any_runnable(sched)) {
      /* Outside deadlines can follow one another with no thread to wake. */
      if (sched->vt - start_vt >= budget) {
        slice.kind = SCHEDULER_SLICE_RUNNING;
        return slice;
      }
      const uint64_t deadline = next_deadline(sched);
      if (deadline == SCHEDULER_NO_DEADLINE) return idle_slice(SCHEDULER_SLICE_WAIT_FOREVER);
      if (deadline > limit) return idle_slice(cycles_to_timeout_ms(deadline - limit));
      /* Idle skipping: nothing runs until the deadline. */
      if (deadline > sched->vt) sched->vt = deadline;
      memset(sched->core_carry, 0, sizeof(sched->core_carry));
      continue;
    }
    if (sched->vt >= limit) return idle_slice(cycles_to_timeout_ms(sched->vt - limit + 1));
    scheduler_tick(sched);
    if (!sched->stopped && sched->vt - start_vt >= budget) {
      slice.kind = SCHEDULER_SLICE_RUNNING;
      return slice;
    }
  }
}

void scheduler_resume(Scheduler *sched) {
  if (sched) sched->pace_started = false;
}

Guest_Thread *scheduler_current_thread(const Scheduler *sched) { return sched ? sched->current : NULL; }

uint32_t scheduler_current_core(const Scheduler *sched) {
  return sched && sched->current ? sched->current_core : 0;
}

uint64_t scheduler_now(const Scheduler *sched) {
  if (!sched) return 0;
  if (!sched->current) return sched->vt;
  /* The backend's count is live inside an SVC handler. */
  return sched->current_base + sched->config.backend->get_cycles_consumed(sched->current->cpu_state);
}

static uint64_t deadline_after(const Scheduler *sched, uint64_t ns) {
  if (ns == SCHEDULER_TIMEOUT_INFINITE) return SCHEDULER_NO_DEADLINE;
  const uint64_t now = scheduler_now(sched);
  const uint64_t cycles = ns_to_cycles_ceil(ns);
  return cycles > SCHEDULER_NO_DEADLINE - 1 - now ? SCHEDULER_NO_DEADLINE - 1 : now + cycles;
}

void scheduler_sleep_current(Scheduler *sched, uint64_t ns) {
  if (!sched || !sched->current || ns == 0) return;
  Guest_Thread *t = sched->current;
  t->run_state = THREAD_SLEEPING;
  t->wait_count = 0;
  t->wait_status = THREAD_WAIT_NONE;
  t->wake_at_vt = deadline_after(sched, ns);
}

void scheduler_yield_current(Scheduler *sched, Scheduler_Yield kind) {
  if (!sched || !sched->current) return;
  Guest_Thread *t = sched->current;
  requeue(sched, t);
  const uint32_t from = t->assigned_core;
  if (kind == SCHEDULER_YIELD_WITH_MIGRATION) {
    for (uint32_t core = 0; core < THREAD_CORE_COUNT; core++) {
      if (core == from || !core_usable(sched, core) || !in_mask(t->affinity_mask, core)) continue;
      const Guest_Thread *head = queue_head(sched, core);
      if (!head || head->priority > t->priority) {
        t->assigned_core = core;
        return;
      }
    }
  } else if (kind == SCHEDULER_YIELD_TO_ANY_THREAD) {
    for (uint32_t step = 1; step < THREAD_CORE_COUNT; step++) {
      const uint32_t core = (from + step) % THREAD_CORE_COUNT;
      if (core_usable(sched, core) && in_mask(t->affinity_mask, core)) {
        t->assigned_core = core;
        return;
      }
    }
  }
}

int32_t scheduler_wait_current(Scheduler *sched, Wait_Object *const *objects, uint32_t count,
                               uint64_t timeout_ns) {
  if (!sched || !sched->current || (!objects && count > 0) || count > THREAD_MAX_WAIT_OBJECTS) {
    return SCHEDULER_WAIT_INVALID;
  }
  for (uint32_t i = 0; i < count; i++) {
    if (!objects[i]) return SCHEDULER_WAIT_INVALID;
  }
  for (uint32_t i = 0; i < count; i++) {
    if (objects[i]->signaled) return (int32_t)i;
  }
  if (timeout_ns == 0) return SCHEDULER_WAIT_TIMED_OUT;
  Guest_Thread *t = sched->current;
  for (uint32_t i = 0; i < count; i++) t->waiting_on[i] = objects[i];
  t->wait_count = count;
  t->wait_status = THREAD_WAIT_NONE;
  t->run_state = THREAD_WAITING;
  t->wake_at_vt = deadline_after(sched, timeout_ns);
  return SCHEDULER_WAIT_BLOCKED;
}

void wait_object_signal(Scheduler *sched, Wait_Object *object) {
  if (!sched || !object) return;
  object->signaled = true;
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    Guest_Thread *t = sched->threads[i];
    if (t->run_state != THREAD_WAITING) continue;
    for (uint32_t w = 0; w < t->wait_count; w++) {
      if (t->waiting_on[w] == object) {
        wake(sched, t, THREAD_WAIT_SIGNALED, w);
        break;
      }
    }
  }
}

bool scheduler_wake_thread(Scheduler *sched, Guest_Thread *thread, Thread_Wait_Status status) {
  if (!sched || !thread || thread->run_state != THREAD_WAITING || status == THREAD_WAIT_NONE) {
    return false;
  }
  wake(sched, thread, status, 0);
  return true;
}

void wait_object_clear(Wait_Object *object) {
  if (object) object->signaled = false;
}

Error scheduler_set_priority(Scheduler *sched, Guest_Thread *thread, uint32_t priority) {
  if (!sched || !thread || find_thread(sched, thread) < 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_set_priority: thread not registered");
  }
  if (priority > THREAD_PRIORITY_LOWEST) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_set_priority: priority out of range");
  }
  thread->priority = priority;
  requeue(sched, thread);
  return OK;
}

Error scheduler_set_core_mask(Scheduler *sched, Guest_Thread *thread, uint32_t preferred_core,
                              uint64_t affinity_mask) {
  if (!sched || !thread || find_thread(sched, thread) < 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_set_core_mask: thread not registered");
  }
  const uint64_t mask = affinity_mask & sched->config.core_mask;
  if (mask != affinity_mask || !core_usable(sched, preferred_core) || !in_mask(mask, preferred_core)) {
    return ERR(RESULT_INVALID_ARGUMENT, "scheduler_set_core_mask: core outside the usable mask");
  }
  thread->preferred_core = preferred_core;
  thread->affinity_mask = mask;
  if (!in_mask(mask, thread->assigned_core)) thread->assigned_core = preferred_core;
  requeue(sched, thread);
  return OK;
}
