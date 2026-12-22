/**
 * Synchronization SVCs. See svc_sync.h for the register ABI and the
 * semantics.
 */
#include "hle/kernel/svc_sync.h"

#include "common/assert.h"
#include "hle/kernel/event.h"
#include "hle/kernel/handle_table.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/svc_thread.h"
#include "hle/kernel/thread.h"

#define SYNC_WORD_ALIGN 4u

static CPU_Register_File *regs_of(const HLE_Context *context, CPU_State *cpu_state) {
  return context->cpu_backend->get_register_file(cpu_state);
}

static Guest_Thread *current(const HLE_Context *context) {
  return context->scheduler ? scheduler_current_thread(context->scheduler) : NULL;
}

/* A negative timeout waits forever. */
static uint64_t timeout_of(uint64_t reg) {
  const int64_t ns = (int64_t)reg;
  return ns < 0 ? SCHEDULER_TIMEOUT_INFINITE : (uint64_t)ns;
}

/* ------------------------------------------------------------------ */
/* Events                                                               */
/* ------------------------------------------------------------------ */

static bool waited_on(const HLE_Context *context, const Wait_Object *object) {
  const Scheduler *sched = context->scheduler;
  if (!sched) return false;
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    const Guest_Thread *t = sched->threads[i];
    if (t->run_state != THREAD_WAITING) continue;
    for (uint32_t w = 0; w < t->wait_count; w++) {
      if (t->waiting_on[w] == object) return true;
    }
  }
  return false;
}

void svc_sync_sweep_events(HLE_Context *context) {
  for (uint32_t slot = 0; slot < EVENT_POOL_CAPACITY; slot++) {
    const Kernel_Event *event = &context->events.slots[slot];
    if (event->state == EVENT_SLOT_CLOSED && !waited_on(context, &event->signal)) {
      (void)event_pool_free_closed(&context->events, slot);
    }
  }
}

/* The event a handle of `kind` names; KERNEL_OBJECT_NONE accepts either half. */
static Kernel_Event *event_of(HLE_Context *context, uint32_t handle, Kernel_Object_Kind kind) {
  Kernel_Object_Kind found = KERNEL_OBJECT_NONE;
  uint32_t slot = 0;
  if (!handle_table_get(&context->handles, handle, kind, &found, &slot)) return NULL;
  if (found != KERNEL_OBJECT_READABLE_EVENT && found != KERNEL_OBJECT_WRITABLE_EVENT) return NULL;
  return event_pool_get(&context->events, slot);
}

bool hle_event_signal(HLE_Context *context, uint32_t slot) {
  Kernel_Event *event = event_pool_get(&context->events, slot);
  if (!event) return false;
  wait_object_signal(context->scheduler, &event->signal);
  return true;
}

bool hle_event_clear(HLE_Context *context, uint32_t slot) {
  Kernel_Event *event = event_pool_get(&context->events, slot);
  if (!event) return false;
  wait_object_clear(&event->signal);
  return true;
}

void hle_svc_create_event(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  svc_sync_sweep_events(context);
  const uint32_t slot = event_pool_create(&context->events);
  if (slot == EVENT_NO_SLOT) {
    regs->x[0] = HLE_RESULT_LIMIT_REACHED;
    return;
  }
  uint32_t writable = HANDLE_INVALID;
  uint32_t readable = HANDLE_INVALID;
  const bool have_writable = error_is_ok(
      handle_table_add(&context->handles, KERNEL_OBJECT_WRITABLE_EVENT, slot, &writable));
  const bool have_readable =
      have_writable && error_is_ok(handle_table_add(&context->handles,
                                                    KERNEL_OBJECT_READABLE_EVENT, slot, &readable));
  if (!have_readable) {
    if (have_writable) (void)handle_table_remove(&context->handles, writable, NULL, NULL);
    (void)event_pool_release_half(&context->events, slot, false);
    (void)event_pool_release_half(&context->events, slot, true);
    (void)event_pool_free_closed(&context->events, slot);
    regs->x[0] = HLE_RESULT_OUT_OF_HANDLES;
    return;
  }
  regs->x[0] = HLE_RESULT_SUCCESS;
  regs->x[1] = writable;
  regs->x[2] = readable;
}

void hle_svc_signal_event(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Kernel_Event *event = event_of(context, (uint32_t)regs->x[0], KERNEL_OBJECT_WRITABLE_EVENT);
  if (!event) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  wait_object_signal(context->scheduler, &event->signal);
  regs->x[0] = HLE_RESULT_SUCCESS;
}

void hle_svc_clear_event(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Kernel_Event *event = event_of(context, (uint32_t)regs->x[0], KERNEL_OBJECT_NONE);
  if (!event) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  wait_object_clear(&event->signal);
  regs->x[0] = HLE_RESULT_SUCCESS;
}

void hle_svc_reset_signal(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Kernel_Event *event = event_of(context, (uint32_t)regs->x[0], KERNEL_OBJECT_READABLE_EVENT);
  if (!event) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  if (!event->signal.signaled) {
    regs->x[0] = HLE_RESULT_INVALID_STATE;
    return;
  }
  wait_object_clear(&event->signal);
  regs->x[0] = HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* WaitSynchronization / CancelSynchronization                          */
/* ------------------------------------------------------------------ */

/* What `handle` lets a thread wait on; NULL if nothing. */
static Wait_Object *waitable_of(HLE_Context *context, uint32_t handle) {
  Kernel_Event *event = event_of(context, handle, KERNEL_OBJECT_READABLE_EVENT);
  if (event) return &event->signal;
  Guest_Thread *thread = svc_thread_resolve(context, handle);
  return thread ? &thread->exit_signal : NULL;
}

void hle_svc_wait_synchronization(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Guest_Thread *self = current(context);
  if (!self) {
    regs->x[0] = HLE_RESULT_INVALID_STATE;
    return;
  }
  const uint64_t handles_gva = regs->x[1];
  const uint32_t count = (uint32_t)regs->x[2];
  const uint64_t timeout = timeout_of(regs->x[3]);
  if (count > THREAD_MAX_WAIT_OBJECTS) {
    regs->x[0] = HLE_RESULT_OUT_OF_RANGE;
    return;
  }
  uint32_t handles[THREAD_MAX_WAIT_OBJECTS];
  if (count > 0 &&
      !error_is_ok(vmm_read_block(context->vmm, handles_gva, handles, count * sizeof(handles[0])))) {
    regs->x[0] = HLE_RESULT_INVALID_USER_BUFFER;
    return;
  }
  Wait_Object *objects[THREAD_MAX_WAIT_OBJECTS];
  for (uint32_t i = 0; i < count; i++) {
    objects[i] = waitable_of(context, handles[i]);
    if (!objects[i]) {
      regs->x[0] = HLE_RESULT_INVALID_HANDLE;
      return;
    }
  }
  /* A remembered cancel ends only a wait that would block: a signaled
   * object or a zero timeout comes first and leaves it pending. */
  const bool cancelled = self->cancel_pending && timeout != 0;
  const int32_t result =
      scheduler_wait_current(context->scheduler, objects, count, cancelled ? 0 : timeout);
  if (result >= 0) {
    regs->x[0] = HLE_RESULT_SUCCESS;
    regs->x[1] = (uint32_t)result;
  } else if (result == SCHEDULER_WAIT_TIMED_OUT && cancelled) {
    self->cancel_pending = false;
    regs->x[0] = HLE_RESULT_CANCELLED;
  } else if (result == SCHEDULER_WAIT_TIMED_OUT) {
    regs->x[0] = HLE_RESULT_TIMED_OUT;
  } else {
    SWITCH_ASSERT_ALWAYS(result == SCHEDULER_WAIT_BLOCKED, "WaitSynchronization: a checked wait");
    self->sync_wait = THREAD_SYNC_WAIT_SYNCHRONIZATION;
  }
}

void hle_svc_cancel_synchronization(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Guest_Thread *thread = svc_thread_resolve(context, (uint32_t)regs->x[0]);
  if (!thread) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  if (thread->run_state == THREAD_WAITING && thread->sync_wait == THREAD_SYNC_WAIT_SYNCHRONIZATION) {
    (void)scheduler_wake_thread(context->scheduler, thread, THREAD_WAIT_CANCELLED);
  } else {
    thread->cancel_pending = true;
  }
  regs->x[0] = HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Mutexes and condition variables                                      */
/* ------------------------------------------------------------------ */

static bool read_word(HLE_Context *context, uint64_t gva, uint32_t *out) {
  return error_is_ok(vmm_read_block(context->vmm, gva, out, sizeof(*out)));
}

static bool write_word(HLE_Context *context, uint64_t gva, uint32_t value) {
  return error_is_ok(vmm_write_block(context->vmm, gva, &value, sizeof(value)));
}

/* HLE_RESULT_SUCCESS if `gva` can hold a sync word: aligned and mapped
 * readable and writable. */
static uint32_t check_word(HLE_Context *context, uint64_t gva) {
  if (gva % SYNC_WORD_ALIGN != 0) return HLE_RESULT_INVALID_POINTER;
  uint32_t value = 0;
  if (!read_word(context, gva, &value) || !write_word(context, gva, value)) {
    return HLE_RESULT_INVALID_MEMORY_STATE;
  }
  return HLE_RESULT_SUCCESS;
}

/* a is woken before b. */
static bool wakes_before(const Guest_Thread *a, const Guest_Thread *b) {
  if (a->priority != b->priority) return a->priority < b->priority;
  return a->sync_seq < b->sync_seq;
}

/* The best WAITING thread blocked in `kind` that `match` accepts. */
typedef bool (*Waiter_Match)(const Guest_Thread *t, uint64_t addr, const Guest_Thread *owner);

static bool mutex_waiter(const Guest_Thread *t, uint64_t addr, const Guest_Thread *owner) {
  return t->sync_wait == THREAD_SYNC_MUTEX && t->sync_addr == addr && t->sync_owner == owner;
}

static bool key_waiter(const Guest_Thread *t, uint64_t key, const Guest_Thread *owner) {
  (void)owner;
  return t->sync_wait == THREAD_SYNC_CONDVAR && t->sync_key == key;
}

static Guest_Thread *best_waiter(HLE_Context *context, Waiter_Match match, uint64_t addr,
                                 const Guest_Thread *owner, const Guest_Thread *skip) {
  Scheduler *sched = context->scheduler;
  Guest_Thread *best = NULL;
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    Guest_Thread *t = sched->threads[i];
    if (t == skip || t->run_state != THREAD_WAITING || !match(t, addr, owner)) continue;
    if (!best || wakes_before(t, best)) best = t;
  }
  return best;
}

static void wake_with(HLE_Context *context, Guest_Thread *thread, uint32_t result) {
  thread->sync_result = result;
  const bool woken = scheduler_wake_thread(context->scheduler, thread, THREAD_WAIT_SIGNALED);
  SWITCH_ASSERT_ALWAYS(woken, "svc_sync: waking a thread that was not waiting");
}

/* `owner` releases the mutex at `addr` (svc_sync.h). The word was
 * checked writable. */
static void release_mutex(HLE_Context *context, const Guest_Thread *owner, uint64_t addr) {
  Guest_Thread *next = best_waiter(context, mutex_waiter, addr, owner, NULL);
  if (!next) {
    (void)write_word(context, addr, 0);
    return;
  }
  /* The others now wait behind the new owner. */
  bool others = false;
  Scheduler *sched = context->scheduler;
  for (uint32_t i = 0; i < sched->thread_count; i++) {
    Guest_Thread *t = sched->threads[i];
    if (t == next || t->run_state != THREAD_WAITING || !mutex_waiter(t, addr, owner)) continue;
    t->sync_owner = next;
    others = true;
  }
  (void)write_word(context, addr, next->sync_tag | (others ? SVC_SYNC_MUTEX_WAITERS : 0));
  wake_with(context, next, HLE_RESULT_SUCCESS);
}

/* The thread a mutex word names. Only a real handle can own a mutex: the
 * pseudo-handle is no thread here. */
static const Guest_Thread *mutex_owner(HLE_Context *context, uint32_t handle) {
  if (handle == HANDLE_PSEUDO_CURRENT_THREAD) return NULL;
  return svc_thread_resolve(context, handle);
}

static void wait_for_mutex(HLE_Context *context, Guest_Thread *thread, uint64_t addr,
                           const Guest_Thread *owner) {
  thread->sync_wait = THREAD_SYNC_MUTEX;
  thread->sync_addr = addr;
  thread->sync_owner = owner;
}

void hle_svc_arbitrate_lock(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Guest_Thread *self = current(context);
  if (!self) {
    regs->x[0] = HLE_RESULT_INVALID_STATE;
    return;
  }
  const uint32_t owner_handle = (uint32_t)regs->x[0];
  const uint64_t addr = regs->x[1];
  const uint32_t tag = (uint32_t)regs->x[2];
  const uint32_t checked = check_word(context, addr);
  if (checked != HLE_RESULT_SUCCESS) {
    regs->x[0] = checked;
    return;
  }
  uint32_t word = 0;
  (void)read_word(context, addr, &word);
  if (word != (owner_handle | SVC_SYNC_MUTEX_WAITERS)) {
    regs->x[0] = HLE_RESULT_SUCCESS; /* it changed hands meanwhile: try again */
    return;
  }
  const Guest_Thread *owner = mutex_owner(context, owner_handle);
  if (!owner) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  const int32_t result =
      scheduler_wait_current(context->scheduler, NULL, 0, SCHEDULER_TIMEOUT_INFINITE);
  SWITCH_ASSERT_ALWAYS(result == SCHEDULER_WAIT_BLOCKED, "ArbitrateLock: a checked wait");
  self->sync_tag = tag;
  self->sync_seq = ++context->next_sync_seq;
  wait_for_mutex(context, self, addr, owner);
}

void hle_svc_arbitrate_unlock(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Guest_Thread *self = current(context);
  if (!self) {
    regs->x[0] = HLE_RESULT_INVALID_STATE;
    return;
  }
  const uint64_t addr = regs->x[0];
  const uint32_t checked = check_word(context, addr);
  if (checked != HLE_RESULT_SUCCESS) {
    regs->x[0] = checked;
    return;
  }
  release_mutex(context, self, addr);
  regs->x[0] = HLE_RESULT_SUCCESS;
}

void hle_svc_wait_process_wide_key_atomic(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Guest_Thread *self = current(context);
  if (!self) {
    regs->x[0] = HLE_RESULT_INVALID_STATE;
    return;
  }
  const uint64_t mutex = regs->x[0];
  const uint64_t key = regs->x[1];
  const uint32_t tag = (uint32_t)regs->x[2];
  const uint64_t timeout = timeout_of(regs->x[3]);
  uint32_t checked = check_word(context, mutex);
  if (checked == HLE_RESULT_SUCCESS) checked = check_word(context, key);
  if (checked != HLE_RESULT_SUCCESS) {
    regs->x[0] = checked;
    return;
  }
  release_mutex(context, self, mutex);
  (void)write_word(context, key, 1);
  const int32_t result = scheduler_wait_current(context->scheduler, NULL, 0, timeout);
  if (result == SCHEDULER_WAIT_TIMED_OUT) {
    regs->x[0] = HLE_RESULT_TIMED_OUT;
    return;
  }
  SWITCH_ASSERT_ALWAYS(result == SCHEDULER_WAIT_BLOCKED, "WaitProcessWideKeyAtomic: a checked wait");
  self->sync_wait = THREAD_SYNC_CONDVAR;
  self->sync_addr = mutex;
  self->sync_key = key;
  self->sync_tag = tag;
  self->sync_seq = ++context->next_sync_seq;
}

/* A signaled key waiter goes for its mutex (svc_sync.h). */
static void acquire_for(HLE_Context *context, Guest_Thread *waiter) {
  uint32_t word = 0;
  if (!read_word(context, waiter->sync_addr, &word)) {
    wake_with(context, waiter, HLE_RESULT_INVALID_MEMORY_STATE);
    return;
  }
  if (word == 0) {
    const bool written = write_word(context, waiter->sync_addr, waiter->sync_tag);
    wake_with(context, waiter, written ? HLE_RESULT_SUCCESS : HLE_RESULT_INVALID_MEMORY_STATE);
    return;
  }
  if (!write_word(context, waiter->sync_addr, word | SVC_SYNC_MUTEX_WAITERS)) {
    wake_with(context, waiter, HLE_RESULT_INVALID_MEMORY_STATE);
    return;
  }
  const Guest_Thread *owner = mutex_owner(context, word & ~SVC_SYNC_MUTEX_WAITERS);
  if (!owner) {
    wake_with(context, waiter, HLE_RESULT_INVALID_STATE);
    return;
  }
  /* Waiting for a mutex has no deadline: the condvar timeout is over. */
  waiter->wake_at_vt = SCHEDULER_NO_DEADLINE;
  wait_for_mutex(context, waiter, waiter->sync_addr, owner);
}

void hle_svc_signal_process_wide_key(HLE_Context *context, CPU_State *cpu_state) {
  const CPU_Register_File *regs = regs_of(context, cpu_state);
  if (!context->scheduler) return;
  const uint64_t key = regs->x[0];
  const int32_t count = (int32_t)(uint32_t)regs->x[1];
  for (int32_t woken = 0; count <= 0 || woken < count; woken++) {
    Guest_Thread *waiter = best_waiter(context, key_waiter, key, NULL, NULL);
    if (!waiter) break;
    acquire_for(context, waiter);
  }
  if (!best_waiter(context, key_waiter, key, NULL, NULL)) (void)write_word(context, key, 0);
}

/* ------------------------------------------------------------------ */
/* Wake handler                                                         */
/* ------------------------------------------------------------------ */

void hle_on_thread_wake(Scheduler *sched, Guest_Thread *thread, void *userdata) {
  (void)sched;
  const HLE_Context *context = (const HLE_Context *)userdata;
  if (!context || !thread || thread->sync_wait == THREAD_SYNC_NONE) return; /* a sleep */
  CPU_Register_File *regs = context->cpu_backend->get_register_file(thread->cpu_state);
  switch (thread->wait_status) {
  case THREAD_WAIT_SIGNALED:
    if (thread->sync_wait == THREAD_SYNC_WAIT_SYNCHRONIZATION) {
      regs->x[0] = HLE_RESULT_SUCCESS;
      regs->x[1] = thread->wait_index;
    } else {
      regs->x[0] = thread->sync_result;
    }
    break;
  case THREAD_WAIT_TIMED_OUT:
    regs->x[0] = HLE_RESULT_TIMED_OUT;
    break;
  case THREAD_WAIT_CANCELLED:
    regs->x[0] = HLE_RESULT_CANCELLED;
    break;
  default:
    SWITCH_ASSERT_ALWAYS(false, "hle_on_thread_wake: a wake with no status");
    break;
  }
  thread->sync_wait = THREAD_SYNC_NONE;
  thread->sync_owner = NULL;
}
