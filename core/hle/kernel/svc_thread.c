/**
 * Thread SVCs and CloseHandle. See svc_thread.h for the register ABI,
 * the checks and the lifetime rule.
 */
#include "hle/kernel/svc_thread.h"

#include "common/assert.h"
#include "hle/kernel/handle_table.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/svc_memory.h"
#include "hle/kernel/svc_sync.h"
#include "hle/kernel/thread.h"

static CPU_Register_File *regs_of(const HLE_Context *context, CPU_State *cpu_state) {
  return context->cpu_backend->get_register_file(cpu_state);
}

static Thread_Env thread_env(HLE_Context *context) {
  const Thread_Env env = {
      .backend = context->cpu_backend,
      .vmm = context->vmm,
      .tls = &context->process->tls,
      .hle = context,
  };
  return env;
}

/* The thread `handle` names (the pseudo-handle: the caller) and its pool
 * slot; NULL if none. */
static Guest_Thread *resolve_thread(HLE_Context *context, uint32_t handle, uint32_t *out_slot) {
  if (!context->threads || !context->scheduler) return NULL;
  if (handle == HANDLE_PSEUDO_CURRENT_THREAD) {
    Guest_Thread *self = scheduler_current_thread(context->scheduler);
    const uint32_t slot = thread_pool_slot_of(context->threads, self);
    if (slot == THREAD_POOL_NO_SLOT) return NULL;
    if (out_slot) *out_slot = slot;
    return self;
  }
  uint32_t slot = 0;
  if (!handle_table_get(&context->handles, handle, KERNEL_OBJECT_THREAD, NULL, &slot)) return NULL;
  if (out_slot) *out_slot = slot;
  return thread_pool_get(context->threads, slot);
}

Guest_Thread *svc_thread_resolve(HLE_Context *context, uint32_t handle) {
  return resolve_thread(context, handle, NULL);
}

/* Reclaims dead threads nobody names (svc_thread.h, "Lifetime"). A
 * thread that was never started and that nobody names can never start:
 * it exits first, waking anyone waiting for it. */
static void sweep(HLE_Context *context) {
  for (uint32_t slot = 0; slot < THREAD_POOL_CAPACITY; slot++) {
    Guest_Thread *thread = thread_pool_get(context->threads, slot);
    if (thread && thread->run_state == THREAD_CREATED &&
        context->threads->slots[slot].handle_refs == 0) {
      scheduler_exit_thread(context->scheduler, thread);
      wait_object_signal(context->scheduler, &thread->exit_signal);
    }
  }
  const Thread_Env env = thread_env(context);
  (void)thread_pool_sweep(context->threads, &env, scheduler_current_thread(context->scheduler));
}

static bool priority_allowed(const HLE_Context *context, uint64_t priority) {
  const NPDM_Kernel_Capabilities *caps = &context->process->npdm.capabilities;
  if (priority > THREAD_PRIORITY_LOWEST) return false;
  if (!caps->has_thread_info) return true;
  return priority >= caps->highest_priority && priority <= caps->lowest_priority;
}

static uint64_t process_core_mask(const HLE_Context *context) {
  return context->scheduler->config.core_mask;
}

static bool core_allowed(const HLE_Context *context, int32_t core) {
  return core >= 0 && (uint32_t)core < THREAD_CORE_COUNT &&
         (process_core_mask(context) & ((uint64_t)1 << core)) != 0;
}

static uint32_t lowest_core(uint64_t mask) {
  uint32_t core = 0;
  while (((mask >> core) & 1u) == 0) core++;
  return core;
}

static bool pool_has_free_slot(Thread_Pool *pool) {
  for (uint32_t slot = 0; slot < THREAD_POOL_CAPACITY; slot++) {
    if (!thread_pool_get(pool, slot)) return true;
  }
  return false;
}

/* The scheduler's copy of a registered thread is authoritative; a DEAD
 * (unregistered) thread's fields are only data now. */
static bool registered(const Guest_Thread *thread) {
  return thread->run_state != THREAD_DEAD;
}

void hle_svc_create_thread(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  if (!context->threads || !context->scheduler) {
    regs->x[0] = HLE_RESULT_NOT_IMPLEMENTED;
    return;
  }
  const uint64_t entry = regs->x[1];
  const uint64_t argument = regs->x[2];
  const uint64_t stack_top = regs->x[3];
  const uint64_t priority = (uint32_t)regs->x[4];
  int32_t core = (int32_t)(uint32_t)regs->x[5];
  if (core == SVC_CORE_USE_PROCESS_VALUE) {
    core = (int32_t)context->process->npdm.main_thread_core_number;
  }

  if (!core_allowed(context, core)) {
    regs->x[0] = HLE_RESULT_INVALID_CORE_ID;
    return;
  }
  if (!priority_allowed(context, priority)) {
    regs->x[0] = HLE_RESULT_INVALID_PRIORITY;
    return;
  }
  if ((stack_top % THREAD_STACK_ALIGN) != 0) {
    regs->x[0] = HLE_RESULT_INVALID_POINTER;
    return;
  }

  sweep(context);
  if (!pool_has_free_slot(context->threads)) {
    regs->x[0] = HLE_RESULT_LIMIT_REACHED;
    return;
  }
  const Thread_Env env = thread_env(context);
  const Thread_Create_Params params = {
      .entry_point = entry,
      .argument = argument,
      .stack_top = stack_top,
      .priority = (uint32_t)priority,
      .preferred_core = (uint32_t)core,
  };
  uint32_t slot = 0;
  const Error create_err = thread_pool_create(context->threads, &env, &params, &slot);
  if (!error_is_ok(create_err)) {
    /* A TLS block or a CPU state could not be had. */
    regs->x[0] = HLE_RESULT_OUT_OF_MEMORY;
    return;
  }
  Guest_Thread *thread = thread_pool_get(context->threads, slot);
  uint32_t handle = HANDLE_INVALID;
  const Error handle_err = handle_table_add(&context->handles, KERNEL_OBJECT_THREAD, slot, &handle);
  if (!error_is_ok(handle_err)) {
    /* Never registered, no handle: the sweep reclaims it now. */
    thread->run_state = THREAD_DEAD;
    sweep(context);
    regs->x[0] = HLE_RESULT_OUT_OF_HANDLES;
    return;
  }
  /* The scheduler's table holds one entry per pool slot, and the core
   * and priority were checked above: this cannot fail. */
  const Error add_err = scheduler_add_thread(context->scheduler, thread);
  SWITCH_ASSERT_ALWAYS(error_is_ok(add_err), "CreateThread: the scheduler refused a checked thread");
  thread_pool_ref(context->threads, slot);
  regs->x[0] = HLE_RESULT_SUCCESS;
  regs->x[1] = handle;
}

void hle_svc_start_thread(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Guest_Thread *thread = resolve_thread(context, (uint32_t)regs->x[0], NULL);
  if (!thread) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  if (thread->run_state != THREAD_CREATED) {
    regs->x[0] = HLE_RESULT_INVALID_STATE;
    return;
  }
  const Error err = scheduler_start_thread(context->scheduler, thread);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "StartThread: a CREATED thread was not registered");
  regs->x[0] = HLE_RESULT_SUCCESS;
}

void hle_svc_exit_thread(HLE_Context *context, CPU_State *cpu_state) {
  (void)cpu_state;
  if (!context->scheduler) return;
  Guest_Thread *self = scheduler_current_thread(context->scheduler);
  if (!self) return;
  scheduler_exit_thread(context->scheduler, self);
  wait_object_signal(context->scheduler, &self->exit_signal);
}

void hle_svc_exit_process(HLE_Context *context, CPU_State *cpu_state) {
  (void)cpu_state;
  if (!context->scheduler || !context->threads) return;
  /* Everyone is dead before any exit object is signaled, so a thread
   * joining another is not woken by it. */
  scheduler_exit_all(context->scheduler);
  for (uint32_t slot = 0; slot < THREAD_POOL_CAPACITY; slot++) {
    Guest_Thread *thread = thread_pool_get(context->threads, slot);
    if (thread) wait_object_signal(context->scheduler, &thread->exit_signal);
  }
}

void hle_svc_sleep_thread(HLE_Context *context, CPU_State *cpu_state) {
  const CPU_Register_File *regs = regs_of(context, cpu_state);
  if (!context->scheduler || !scheduler_current_thread(context->scheduler)) return;
  const int64_t ns = (int64_t)regs->x[0];
  if (ns > 0) {
    scheduler_sleep_current(context->scheduler, (uint64_t)ns);
  } else if (ns == SVC_SLEEP_YIELD_NO_MIGRATION) {
    scheduler_yield_current(context->scheduler, SCHEDULER_YIELD_NO_MIGRATION);
  } else if (ns == SVC_SLEEP_YIELD_WITH_MIGRATION) {
    scheduler_yield_current(context->scheduler, SCHEDULER_YIELD_WITH_MIGRATION);
  } else if (ns == SVC_SLEEP_YIELD_TO_ANY_THREAD) {
    scheduler_yield_current(context->scheduler, SCHEDULER_YIELD_TO_ANY_THREAD);
  }
}

void hle_svc_get_thread_priority(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  const Guest_Thread *thread = resolve_thread(context, (uint32_t)regs->x[1], NULL);
  if (!thread) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  regs->x[0] = HLE_RESULT_SUCCESS;
  regs->x[1] = thread->priority;
}

void hle_svc_set_thread_priority(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Guest_Thread *thread = resolve_thread(context, (uint32_t)regs->x[0], NULL);
  if (!thread) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  const uint64_t priority = (uint32_t)regs->x[1];
  if (!priority_allowed(context, priority)) {
    regs->x[0] = HLE_RESULT_INVALID_PRIORITY;
    return;
  }
  if (registered(thread)) {
    const Error err = scheduler_set_priority(context->scheduler, thread, (uint32_t)priority);
    SWITCH_ASSERT_ALWAYS(error_is_ok(err), "SetThreadPriority: a live thread was not registered");
  } else {
    thread->priority = (uint32_t)priority;
  }
  regs->x[0] = HLE_RESULT_SUCCESS;
}

void hle_svc_get_thread_core_mask(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  const Guest_Thread *thread = resolve_thread(context, (uint32_t)regs->x[2], NULL);
  if (!thread) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  regs->x[0] = HLE_RESULT_SUCCESS;
  regs->x[1] = thread->preferred_core;
  regs->x[2] = thread->affinity_mask;
}

void hle_svc_set_thread_core_mask(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  Guest_Thread *thread = resolve_thread(context, (uint32_t)regs->x[0], NULL);
  if (!thread) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  int32_t core = (int32_t)(uint32_t)regs->x[1];
  uint64_t mask = regs->x[2];

  if (core == SVC_CORE_USE_PROCESS_VALUE) {
    core = (int32_t)context->process->npdm.main_thread_core_number;
    mask = (uint64_t)1 << core;
  } else {
    if ((mask & ~process_core_mask(context)) != 0) {
      regs->x[0] = HLE_RESULT_INVALID_CORE_ID;
      return;
    }
    if (mask == 0) {
      regs->x[0] = HLE_RESULT_INVALID_COMBINATION;
      return;
    }
    if (core >= 0) {
      if ((uint32_t)core >= THREAD_CORE_COUNT) {
        regs->x[0] = HLE_RESULT_INVALID_CORE_ID;
        return;
      }
      if ((mask & ((uint64_t)1 << core)) == 0) {
        regs->x[0] = HLE_RESULT_INVALID_COMBINATION;
        return;
      }
    } else if (core == SVC_CORE_DONT_CARE) {
      core = (int32_t)lowest_core(mask);
    } else if (core == SVC_CORE_NO_UPDATE) {
      core = (int32_t)thread->preferred_core;
      if ((mask & ((uint64_t)1 << core)) == 0) {
        regs->x[0] = HLE_RESULT_INVALID_COMBINATION;
        return;
      }
    } else {
      regs->x[0] = HLE_RESULT_INVALID_CORE_ID;
      return;
    }
  }

  if (registered(thread)) {
    const Error err = scheduler_set_core_mask(context->scheduler, thread, (uint32_t)core, mask);
    SWITCH_ASSERT_ALWAYS(error_is_ok(err), "SetThreadCoreMask: a checked mask was refused");
  } else {
    thread->preferred_core = (uint32_t)core;
    thread->affinity_mask = mask;
  }
  regs->x[0] = HLE_RESULT_SUCCESS;
}

void hle_svc_get_current_processor_number(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  regs->x[0] = context->scheduler ? scheduler_current_core(context->scheduler) : 0;
}

bool svc_close_handle(HLE_Context *context, uint32_t handle) {
  Kernel_Object_Kind kind = KERNEL_OBJECT_NONE;
  uint32_t object = 0;
  if (!handle_table_remove(&context->handles, handle, &kind, &object)) return false;
  switch (kind) {
  case KERNEL_OBJECT_SESSION: {
    const bool freed = ipc_session_free(&context->sessions, object);
    SWITCH_ASSERT_ALWAYS(freed, "CloseHandle: a session handle named a free slot");
    break;
  }
  case KERNEL_OBJECT_THREAD:
    thread_pool_unref(context->threads, object);
    sweep(context);
    break;
  case KERNEL_OBJECT_READABLE_EVENT:
  case KERNEL_OBJECT_WRITABLE_EVENT: {
    const bool released =
        event_pool_release_half(&context->events, object, kind == KERNEL_OBJECT_READABLE_EVENT);
    SWITCH_ASSERT_ALWAYS(released, "CloseHandle: an event handle named a closed half");
    svc_sync_sweep_events(context);
    break;
  }
  case KERNEL_OBJECT_TRANSFER_MEMORY: {
    const bool released = svc_release_transfer_memory(context, object);
    SWITCH_ASSERT_ALWAYS(released, "CloseHandle: a transfer memory handle named a free slot");
    break;
  }
  case KERNEL_OBJECT_SHARED_MEMORY:
    break; /* lives until unload, as do its mappings (shared_memory.h) */
  default:
    SWITCH_ASSERT_ALWAYS(false, "CloseHandle: a handle of no known kind");
    break;
  }
  return true;
}

void hle_svc_close_handle(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  regs->x[0] = svc_close_handle(context, (uint32_t)regs->x[0]) ? HLE_RESULT_SUCCESS
                                                              : HLE_RESULT_INVALID_HANDLE;
}

void hle_svc_get_thread_id(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = regs_of(context, cpu_state);
  const Guest_Thread *thread = resolve_thread(context, (uint32_t)regs->x[1], NULL);
  if (!thread) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  regs->x[0] = HLE_RESULT_SUCCESS;
  regs->x[1] = thread->thread_id;
}
