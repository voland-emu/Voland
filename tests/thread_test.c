/**
 * core/hle/kernel/thread unit test: thread_create/thread_destroy over
 * the noop backend, asserting the armed register file and tpidrro_el0
 * through the CPU backend interface (§8) and the TLS block through the
 * allocator (tls.h). The SVC path is exercised the way smoke_phase0
 * does: the thread's state is handed to hle_on_svc and the result
 * register is read back.
 */
#define CHECK_NAME "thread_test"
#include "check.h"

#include "common/layout.h"
#include "common/vmm.h"
#include "hle/hle.h"
#include "hle/kernel/thread.h"
#include "hle/kernel/tls.h"

#include <string.h>

#define PAGE VMM_PAGE_SIZE
#define TLS_REGION_BASE ((uint64_t)0x20000000)
#define ENTRY ((uint64_t)0x8001000)
#define STACK_TOP ((uint64_t)0x9000000)
#define ARGUMENT ((uint64_t)0xC0FFEE0000000042ull)

static void expect_armed(const CPU_Backend *cpu, const Guest_Thread *thread,
                         const Thread_Create_Params *params) {
  CPU_State *state = thread->cpu_state;
  CHECK(state != NULL);
  CHECK(cpu->get_reg(state, CPU_REG_X0) == params->argument);
  for (uint8_t reg = CPU_REG_X0 + 1; reg <= CPU_REG_X30; reg++) {
    CHECK(cpu->get_reg(state, reg) == 0);
  }
  CHECK(cpu->get_sp(state) == params->stack_top);
  CHECK(cpu->get_pc(state) == params->entry_point);
  CHECK(cpu->get_pstate(state) == 0);
  CHECK(cpu->get_sys_reg(state, CPU_SYSREG_TPIDRRO_EL0) == thread->tls_gva);
  CHECK(thread->entry_point == params->entry_point);
  CHECK(thread->stack_top == params->stack_top);
  CHECK(thread->priority == params->priority);
  CHECK(thread->preferred_core == params->preferred_core);
  /* Scheduler fields: CREATED, on its ideal core only, no deadline. */
  CHECK(thread->run_state == THREAD_CREATED);
  CHECK(thread->affinity_mask == (uint64_t)1 << params->preferred_core);
  CHECK(thread->assigned_core == params->preferred_core);
  CHECK(thread->current_core == params->preferred_core);
  CHECK(thread->wake_at_vt == UINT64_MAX);
}

/* The thread pool (v3.49): adoption, ids, refs, and when a slot is
 * reclaimed. */
static Thread_Pool g_pool;

static void test_pool(const Thread_Env *env, const Thread_Create_Params *params) {
  Thread_Pool *pool = &g_pool;
  thread_pool_init(pool);
  const uint32_t blocks_before = env->tls->blocks_in_use;

  /* Adoption takes slot 0 and id 1 and owns nothing. */
  Guest_Thread main_thread;
  memset(&main_thread, 0, sizeof(main_thread));
  main_thread.run_state = THREAD_RUNNABLE;
  main_thread.exit_signal.signaled = true;
  uint32_t slot = 99;
  CHECK_OK(thread_pool_adopt(pool, &main_thread, &slot));
  CHECK(slot == 0 && thread_pool_get(pool, 0) == &main_thread);
  CHECK(main_thread.thread_id == THREAD_ID_FIRST && !main_thread.exit_signal.signaled);

  /* Created threads: lowest free slot, next id, a TLS block each. */
  uint32_t s1 = 0, s2 = 0;
  CHECK_OK(thread_pool_create(pool, env, params, &s1));
  CHECK_OK(thread_pool_create(pool, env, params, &s2));
  CHECK(s1 == 1 && s2 == 2);
  Guest_Thread *t1 = thread_pool_get(pool, s1);
  Guest_Thread *t2 = thread_pool_get(pool, s2);
  CHECK(t1 == &pool->slots[1].storage && t1->thread_id == THREAD_ID_FIRST + 1);
  CHECK(t2->thread_id == THREAD_ID_FIRST + 2 && t2->run_state == THREAD_CREATED);
  CHECK(env->tls->blocks_in_use == blocks_before + 2);
  CHECK(thread_pool_slot_of(pool, t2) == s2);
  CHECK(thread_pool_slot_of(pool, NULL) == THREAD_POOL_NO_SLOT);
  CHECK(thread_pool_get(pool, THREAD_POOL_CAPACITY) == NULL);
  CHECK(thread_pool_get(pool, 3) == NULL);

  /* Sweep: only DEAD, unreferenced, not running. */
  thread_pool_ref(pool, s1);
  thread_pool_ref(pool, s1);
  t1->run_state = THREAD_DEAD;
  t2->run_state = THREAD_DEAD;
  CHECK(thread_pool_sweep(pool, env, t2) == 0); /* t1 referenced, t2 running */
  thread_pool_unref(pool, s1);
  CHECK(thread_pool_sweep(pool, env, NULL) == 1); /* t2 */
  CHECK(thread_pool_get(pool, s2) == NULL && thread_pool_get(pool, s1) == t1);
  CHECK(env->tls->blocks_in_use == blocks_before + 1);
  thread_pool_unref(pool, s1);
  thread_pool_unref(pool, s1); /* never below zero */
  CHECK(pool->slots[s1].handle_refs == 0);
  main_thread.run_state = THREAD_DEAD; /* adopted: reclaimed, never destroyed */
  CHECK(thread_pool_sweep(pool, env, NULL) == 2);
  CHECK(env->tls->blocks_in_use == blocks_before);
  CHECK(main_thread.thread_id == THREAD_ID_FIRST);

  /* Ids keep counting across reuse; reset restarts them. */
  CHECK_OK(thread_pool_create(pool, env, params, &s1));
  CHECK(s1 == 0 && thread_pool_get(pool, 0)->thread_id == THREAD_ID_FIRST + 3);

  /* Full pool: the error, and no TLS block taken. */
  for (uint32_t i = 1; i < THREAD_POOL_CAPACITY; i++) {
    uint32_t s = 0;
    if (i == 64) { /* adopt one in the middle */
      CHECK_OK(thread_pool_adopt(pool, &main_thread, &s));
    } else {
      CHECK_OK(thread_pool_create(pool, env, params, &s));
    }
    CHECK(s == i);
  }
  const uint32_t blocks_full = env->tls->blocks_in_use;
  CHECK_CODE(thread_pool_create(pool, env, params, &slot), RESULT_OUT_OF_MEMORY);
  CHECK_CODE(thread_pool_adopt(pool, &main_thread, &slot), RESULT_OUT_OF_MEMORY);
  CHECK(env->tls->blocks_in_use == blocks_full);

  thread_pool_reset(pool, env);
  CHECK(env->tls->blocks_in_use == blocks_before);
  for (uint32_t i = 0; i < THREAD_POOL_CAPACITY; i++) CHECK(thread_pool_get(pool, i) == NULL);
  CHECK_OK(thread_pool_adopt(pool, &main_thread, &slot));
  CHECK(slot == 0 && main_thread.thread_id == THREAD_ID_FIRST);
  thread_pool_reset(pool, env);

  CHECK_CODE(thread_pool_adopt(NULL, &main_thread, &slot), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(thread_pool_create(pool, env, params, NULL), RESULT_INVALID_ARGUMENT);
}

int main(void) {
  CHECK_OK(layout_create());
  VMM_Context *vmm = vmm_create();
  CHECK(vmm != NULL);
  Page_Allocator pages;
  CHECK_OK(page_allocator_init(&pages, 0, 48 * PAGE));
  const CPU_Backend *cpu = cpu_get_active_backend();
  CHECK(cpu != NULL);
  HLE_Context hle;
  memset(&hle, 0xAB, sizeof(hle)); /* init must not rely on zeroed memory */
  /* No Process/pages here - this test only exercises SVC dispatch
   * generically (below), never a memory SVC, so NULL is fine (hle_on_svc
   * guards its borrow-scope calls on `vmm` being non-NULL too). */
  hle_context_init(&hle, cpu, vmm, NULL, NULL);
  CHECK(hle.scheduler == NULL); /* bound later by the owner */
  TLS_Allocator tls;
  const Address_Region region = {TLS_REGION_BASE, 2 * PAGE};
  CHECK_OK(tls_allocator_init(&tls, vmm, &pages, region));
  const Thread_Env env = {cpu, vmm, &tls, &hle};

  const Thread_Create_Params params = {
      .entry_point = ENTRY,
      .argument = ARGUMENT,
      .stack_top = STACK_TOP,
      .priority = 44,
      .preferred_core = 1,
  };

  /* Create: TLS block owned, register file armed, tpidrro_el0 plumbed. */
  Guest_Thread a;
  CHECK_OK(thread_create(&env, &params, &a));
  expect_armed(cpu, &a, &params);
  CHECK(a.tls_gva == TLS_REGION_BASE);
  CHECK(tls_is_allocated(&tls, a.tls_gva));
  CHECK(tls.blocks_in_use == 1);

  /* A second thread: distinct state, distinct block, distinct tpidrro. */
  Thread_Create_Params params_b = params;
  params_b.argument = 7;
  params_b.stack_top = STACK_TOP - 0x10000;
  params_b.priority = THREAD_PRIORITY_LOWEST;
  params_b.preferred_core = THREAD_CORE_COUNT - 1;
  Guest_Thread b;
  CHECK_OK(thread_create(&env, &params_b, &b));
  expect_armed(cpu, &b, &params_b);
  CHECK(b.cpu_state != a.cpu_state);
  CHECK(b.tls_gva == a.tls_gva + TLS_BLOCK_BYTES);
  CHECK(cpu->get_sys_reg(a.cpu_state, CPU_SYSREG_TPIDRRO_EL0) !=
        cpu->get_sys_reg(b.cpu_state, CPU_SYSREG_TPIDRRO_EL0));
  CHECK(tls.blocks_in_use == 2);

  /* The state works with the HLE dispatcher: an SVC on the thread's
   * state is counted and answers in X0, as the emulator's state does.
   * 0x02 (SetMemoryPermission) rather than 0x01: this test has no
   * Process, and 0x01 (SetHeapSize) is a real handler now (svc_memory.h)
   * that would dereference one - 0x02 is still genuinely unimplemented. */
  const uint64_t svc_before = hle.svc_call_count;
  hle_on_svc(b.cpu_state, 0x02, &hle);
  CHECK(hle.svc_call_count == svc_before + 1);
  CHECK(cpu->get_reg(b.cpu_state, CPU_REG_X0) == HLE_RESULT_NOT_IMPLEMENTED);
  CHECK(cpu->get_reg(a.cpu_state, CPU_REG_X0) == ARGUMENT); /* a untouched */
  /* And obeys the bounded-run contract (§9): the noop backend always burns
   * the budget; a real backend runs the thread's code, and this one's entry
   * point holds no instructions, so it faults rather than overrunning. */
  const CPU_ExitReason bounded = cpu->run(b.cpu_state, 100);
  if (strcmp(cpu->name, "noop") == 0) {
    CHECK(bounded == CPU_EXIT_CYCLES_ELAPSED);
  } else {
    CHECK(bounded == CPU_EXIT_FAULT || bounded == CPU_EXIT_CYCLES_ELAPSED);
    CHECK(cpu->get_cycles_consumed(b.cpu_state) <= 100);
  }

  /* Rejections leave the pool untouched. */
  Guest_Thread rejected;
  Thread_Create_Params bad = params;
  bad.priority = THREAD_PRIORITY_LOWEST + 1;
  CHECK_CODE(thread_create(&env, &bad, &rejected), RESULT_INVALID_ARGUMENT);
  bad = params;
  bad.preferred_core = THREAD_CORE_COUNT;
  CHECK_CODE(thread_create(&env, &bad, &rejected), RESULT_INVALID_ARGUMENT);
  bad = params;
  bad.stack_top = STACK_TOP + 8;
  CHECK_CODE(thread_create(&env, &bad, &rejected), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(thread_create(NULL, &params, &rejected), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(thread_create(&env, NULL, &rejected), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(thread_create(&env, &params, NULL), RESULT_INVALID_ARGUMENT);
  Thread_Env no_hle = env;
  no_hle.hle = NULL;
  CHECK_CODE(thread_create(&no_hle, &params, &rejected), RESULT_INVALID_ARGUMENT);
  CHECK(tls.blocks_in_use == 2);

  /* TLS exhaustion propagates and leaks no state: fill the two-page
   * region, then one more. */
  Guest_Thread filler[2 * TLS_BLOCKS_PER_PAGE];
  uint32_t filled = 0;
  for (; filled < 2 * TLS_BLOCKS_PER_PAGE - 2; filled++) {
    CHECK_OK(thread_create(&env, &params, &filler[filled]));
  }
  CHECK(tls.blocks_in_use == 2 * TLS_BLOCKS_PER_PAGE);
  CHECK_CODE(thread_create(&env, &params, &rejected), RESULT_OUT_OF_MEMORY);
  CHECK(rejected.cpu_state == NULL);
  CHECK(tls.blocks_in_use == 2 * TLS_BLOCKS_PER_PAGE);

  /* Destroy frees the block; the next create reuses it. */
  const uint64_t a_tls = a.tls_gva;
  thread_destroy(&env, &a);
  CHECK(a.cpu_state == NULL && a.tls_gva == 0);
  CHECK(!tls_is_allocated(&tls, a_tls));
  CHECK(tls.blocks_in_use == 2 * TLS_BLOCKS_PER_PAGE - 1);
  Guest_Thread c;
  CHECK_OK(thread_create(&env, &params, &c));
  CHECK(c.tls_gva == a_tls);
  thread_destroy(&env, &c);
  thread_destroy(&env, &a); /* safe on a zeroed thread */
  thread_destroy(&env, &b);
  for (uint32_t i = 0; i < filled; i++) thread_destroy(&env, &filler[i]);
  CHECK(tls.blocks_in_use == 0);

  /* The pool test needs THREAD_POOL_CAPACITY blocks: its own region. */
  TLS_Allocator pool_tls;
  const Address_Region pool_region = {TLS_REGION_BASE + 0x1000000,
                                      (THREAD_POOL_CAPACITY / TLS_BLOCKS_PER_PAGE) * PAGE};
  CHECK_OK(tls_allocator_init(&pool_tls, vmm, &pages, pool_region));
  const Thread_Env pool_env = {cpu, vmm, &pool_tls, &hle};
  test_pool(&pool_env, &params);
  tls_allocator_teardown(&pool_tls);

  tls_allocator_teardown(&tls);
  vmm_destroy(vmm);
  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
