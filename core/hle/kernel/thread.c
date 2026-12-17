/**
 * Guest thread objects. See thread.h for the contract; docs/DESIGN.md §7,
 * §8, §12.
 */
#include "hle/kernel/thread.h"

#include <string.h>

Error thread_create(const Thread_Env *env, const Thread_Create_Params *params,
                    Guest_Thread *out) {
  if (!env || !params || !out || !env->backend || !env->vmm || !env->tls || !env->hle) {
    return ERR(RESULT_INVALID_ARGUMENT, "thread_create: NULL argument");
  }
  if (params->priority > THREAD_PRIORITY_LOWEST) {
    return ERR(RESULT_INVALID_ARGUMENT, "thread_create: priority out of range");
  }
  if (params->preferred_core >= THREAD_CORE_COUNT) {
    return ERR(RESULT_INVALID_ARGUMENT, "thread_create: core out of range");
  }
  if ((params->stack_top % THREAD_STACK_ALIGN) != 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "thread_create: stack top not 16-byte aligned");
  }
  memset(out, 0, sizeof(*out));

  uint64_t tls_gva = 0;
  Error err = tls_allocate(env->tls, &tls_gva);
  if (!error_is_ok(err)) return err;

  CPU_State *state = env->backend->create(env->vmm, env->hle);
  if (!state) {
    (void)tls_free(env->tls, tls_gva);
    return ERR(RESULT_OUT_OF_MEMORY, "thread_create: backend could not create a state");
  }
  env->backend->set_svc_handler(state, hle_on_svc);
  env->backend->set_undefined_handler(state, hle_on_undefined);

  /* Start state: X0 = argument, everything else clean. */
  for (uint8_t reg = CPU_REG_X0; reg <= CPU_REG_X30; reg++) {
    env->backend->set_reg(state, reg, 0);
  }
  env->backend->set_reg(state, CPU_REG_X0, params->argument);
  env->backend->set_sp(state, params->stack_top);
  env->backend->set_pc(state, params->entry_point);
  env->backend->set_pstate(state, 0);
  /* The tpidrro_el0 plumbing (§12): written once per thread, read by
   * the backend on every `mrs tpidrro_el0` and by IPC via tls_gva. */
  env->backend->set_sys_reg(state, CPU_SYSREG_TPIDRRO_EL0, tls_gva);

  out->cpu_state = state;
  out->tls_gva = tls_gva;
  out->entry_point = params->entry_point;
  out->stack_top = params->stack_top;
  out->priority = params->priority;
  out->preferred_core = params->preferred_core;
  out->affinity_mask = (uint64_t)1 << params->preferred_core;
  out->assigned_core = params->preferred_core;
  out->current_core = params->preferred_core;
  out->run_state = THREAD_CREATED;
  out->wake_at_vt = UINT64_MAX;
  return OK;
}

void thread_destroy(const Thread_Env *env, Guest_Thread *thread) {
  if (!env || !thread) return;
  if (thread->cpu_state && env->backend) {
    env->backend->destroy(thread->cpu_state);
  }
  if (thread->cpu_state && env->tls) {
    (void)tls_free(env->tls, thread->tls_gva);
  }
  memset(thread, 0, sizeof(*thread));
}

/* ------------------------------------------------------------------ */
/* Thread pool                                                          */
/* ------------------------------------------------------------------ */

void thread_pool_init(Thread_Pool *pool) {
  if (!pool) return;
  memset(pool, 0, sizeof(*pool));
  pool->next_thread_id = THREAD_ID_FIRST;
}

static uint32_t free_slot(const Thread_Pool *pool) {
  for (uint32_t i = 0; i < THREAD_POOL_CAPACITY; i++) {
    if (!pool->slots[i].thread) return i;
  }
  return THREAD_POOL_NO_SLOT;
}

static void take_slot(Thread_Pool *pool, uint32_t slot, Guest_Thread *thread) {
  Thread_Pool_Slot *s = &pool->slots[slot];
  s->thread = thread;
  s->handle_refs = 0;
  thread->thread_id = pool->next_thread_id++;
  thread->exit_signal.signaled = false;
}

Error thread_pool_adopt(Thread_Pool *pool, Guest_Thread *thread, uint32_t *out_slot) {
  if (!pool || !thread || !out_slot) {
    return ERR(RESULT_INVALID_ARGUMENT, "thread_pool_adopt: NULL argument");
  }
  const uint32_t slot = free_slot(pool);
  if (slot == THREAD_POOL_NO_SLOT) return ERR(RESULT_OUT_OF_MEMORY, "thread_pool_adopt: pool full");
  take_slot(pool, slot, thread);
  *out_slot = slot;
  return OK;
}

Error thread_pool_create(Thread_Pool *pool, const Thread_Env *env,
                         const Thread_Create_Params *params, uint32_t *out_slot) {
  if (!pool || !out_slot) return ERR(RESULT_INVALID_ARGUMENT, "thread_pool_create: NULL argument");
  const uint32_t slot = free_slot(pool);
  if (slot == THREAD_POOL_NO_SLOT) return ERR(RESULT_OUT_OF_MEMORY, "thread_pool_create: pool full");
  Thread_Pool_Slot *s = &pool->slots[slot];
  const Error err = thread_create(env, params, &s->storage);
  if (!error_is_ok(err)) return err;
  take_slot(pool, slot, &s->storage);
  *out_slot = slot;
  return OK;
}

Guest_Thread *thread_pool_get(Thread_Pool *pool, uint32_t slot) {
  if (!pool || slot >= THREAD_POOL_CAPACITY) return NULL;
  return pool->slots[slot].thread;
}

uint32_t thread_pool_slot_of(const Thread_Pool *pool, const Guest_Thread *thread) {
  if (!pool || !thread) return THREAD_POOL_NO_SLOT;
  for (uint32_t i = 0; i < THREAD_POOL_CAPACITY; i++) {
    if (pool->slots[i].thread == thread) return i;
  }
  return THREAD_POOL_NO_SLOT;
}

void thread_pool_ref(Thread_Pool *pool, uint32_t slot) {
  if (thread_pool_get(pool, slot)) pool->slots[slot].handle_refs++;
}

void thread_pool_unref(Thread_Pool *pool, uint32_t slot) {
  if (thread_pool_get(pool, slot) && pool->slots[slot].handle_refs > 0) {
    pool->slots[slot].handle_refs--;
  }
}

static void release(Thread_Pool *pool, const Thread_Env *env, uint32_t slot) {
  Thread_Pool_Slot *s = &pool->slots[slot];
  /* An adopted thread's storage is zeroed: destroying it is a no-op. */
  thread_destroy(env, &s->storage);
  memset(s, 0, sizeof(*s));
}

uint32_t thread_pool_sweep(Thread_Pool *pool, const Thread_Env *env, const Guest_Thread *running) {
  if (!pool) return 0;
  uint32_t reclaimed = 0;
  for (uint32_t i = 0; i < THREAD_POOL_CAPACITY; i++) {
    const Thread_Pool_Slot *s = &pool->slots[i];
    if (!s->thread || s->thread == running) continue;
    if (s->thread->run_state != THREAD_DEAD || s->handle_refs > 0) continue;
    release(pool, env, i);
    reclaimed++;
  }
  return reclaimed;
}

void thread_pool_reset(Thread_Pool *pool, const Thread_Env *env) {
  if (!pool) return;
  for (uint32_t i = 0; i < THREAD_POOL_CAPACITY; i++) {
    if (pool->slots[i].thread) release(pool, env, i);
  }
  thread_pool_init(pool);
}
