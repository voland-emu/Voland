/**
 * Thread SVCs and CloseHandle (svc_thread.h, v3.49), driven through
 * hle_on_svc like svc_ipc_test.c: set registers, invoke the handler,
 * assert registers and the kernel objects behind the handles.
 *
 * SVCs that act on "the caller" need a current thread, which outside
 * backend->run() there is none; `as_thread` stands in for the scheduler
 * by setting its current thread and core for the one call.
 *
 * The program's npdm allows priorities 28..44 and cores 0..2.
 */
#define CHECK_NAME "svc_thread_test"
#include "check.h"

#include "common/arena.h"
#include "emulator.h"
#include "hle/hle.h"
#include "hle/kernel/handle_table.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/svc_thread.h"
#include "hle/kernel/thread.h"
#include "hle/loader/nca_parse.h"
#include "loader_fixtures.h"

#include <string.h>

#define PAGE VMM_PAGE_SIZE
#define STACK_BYTES 0x80000u
#define PROGRAM_ID 0x0100000000045000ull
#define MAIN_PRIORITY 44u
#define PRIORITY_HIGHEST 28u
#define PROCESS_CORE_MASK 0x7u /* cores 0..2 */

/* SVC ids, libnx svc.s. */
#define SVC_EXIT_PROCESS 0x07u
#define SVC_CREATE_THREAD 0x08u
#define SVC_START_THREAD 0x09u
#define SVC_EXIT_THREAD 0x0Au
#define SVC_SLEEP_THREAD 0x0Bu
#define SVC_GET_THREAD_PRIORITY 0x0Cu
#define SVC_SET_THREAD_PRIORITY 0x0Du
#define SVC_GET_THREAD_CORE_MASK 0x0Eu
#define SVC_SET_THREAD_CORE_MASK 0x0Fu
#define SVC_GET_CURRENT_PROCESSOR_NUMBER 0x10u
#define SVC_CLOSE_HANDLE 0x16u
#define SVC_CONNECT_TO_NAMED_PORT 0x1Fu
#define SVC_GET_THREAD_ID 0x25u
#define SVC_CREATE_EVENT 0x45u

/* (description << 9) | 1, descriptions from libnx result.h. */
#define EXPECT_INVALID_ADDRESS 0xCC01u     /* 102 */
#define EXPECT_OUT_OF_HANDLES 0xD201u      /* 105 */
#define EXPECT_INVALID_PRIORITY 0xE001u    /* 112 */
#define EXPECT_INVALID_CORE_ID 0xE201u     /* 113 */
#define EXPECT_INVALID_HANDLE 0xE401u      /* 114 */
#define EXPECT_INVALID_COMBINATION 0xE801u /* 116 */
#define EXPECT_INVALID_STATE 0xFA01u       /* 125 */
#define EXPECT_LIMIT_REACHED 0x10801u      /* 132 */

#define PSEUDO_THREAD 0xFFFF8000u
#define PSEUDO_PROCESS 0xFFFF8001u
#define SECOND_HANDLE ((2u << 15) | 1u)

#define ENTRY 0x1234560ull
#define ARGUMENT 0xA5A5A5A5DEADBEEFull
#define STACK_TOP 0x7000000ull

static const uint32_t k_caps[] = {
    0x7u | (MAIN_PRIORITY << 4) | (PRIORITY_HIGHEST << 10) | (0u << 16) | (2u << 24),
    0xFu | (0xFFu << 5)};

static Fixture_Buffer build_program_nca(void) {
  static uint8_t text[PAGE];
  memset(text, 0xC3, sizeof(text));
  Fixture_NSO_Params nso_params;
  memset(&nso_params, 0, sizeof(nso_params));
  nso_params.text = (Fixture_NSO_Segment){text, sizeof(text), 0, false, false};
  static const uint8_t empty_segment[1] = {0};
  nso_params.rodata = (Fixture_NSO_Segment){empty_segment, 0, (uint32_t)sizeof(text), false, false};
  nso_params.data = (Fixture_NSO_Segment){empty_segment, 0, (uint32_t)sizeof(text), false, false};
  uint8_t module_id[0x20];
  memset(module_id, 0xCE, sizeof(module_id));
  nso_params.module_id = module_id;
  Fixture_Buffer nso_image;
  fixture_buffer_init(&nso_image);
  fixture_build_nso(&nso_params, &nso_image);

  Fixture_NPDM_Params npdm_params;
  memset(&npdm_params, 0, sizeof(npdm_params));
  npdm_params.flags = (uint8_t)(0x01 | (3u << 1));
  npdm_params.main_thread_priority = MAIN_PRIORITY;
  npdm_params.main_thread_stack_size = STACK_BYTES;
  npdm_params.name = "SvcThreadTest";
  npdm_params.program_id_min = PROGRAM_ID;
  npdm_params.program_id_max = PROGRAM_ID;
  npdm_params.acid_capabilities = k_caps;
  npdm_params.acid_capability_count = 2;
  npdm_params.program_id = PROGRAM_ID;
  npdm_params.aci0_capabilities = k_caps;
  npdm_params.aci0_capability_count = 2;
  Fixture_Buffer npdm_image;
  fixture_buffer_init(&npdm_image);
  fixture_build_npdm(&npdm_params, &npdm_image);

  Fixture_File files[2] = {
      {EXEFS_FILE_NPDM, npdm_image.bytes, npdm_image.size},
      {EXEFS_FILE_MAIN, nso_image.bytes, nso_image.size},
  };
  Fixture_Buffer exefs_image;
  fixture_buffer_init(&exefs_image);
  fixture_build_pfs0(files, 2, &exefs_image);

  Fixture_NCA_Section sections[4];
  memset(sections, 0, sizeof(sections));
  sections[0] = (Fixture_NCA_Section){true, FIXTURE_NCA_FS_TYPE_PFS0, FIXTURE_NCA_HASH_SHA256, 3,
                                      &exefs_image, 0x200};
  Fixture_Buffer nca_image;
  fixture_buffer_init(&nca_image);
  fixture_build_nca(NCA_MAGIC_NCA3, 0, PROGRAM_ID, sections, &nca_image);

  fixture_buffer_free(&nso_image);
  fixture_buffer_free(&npdm_image);
  fixture_buffer_free(&exefs_image);
  return nca_image;
}

typedef struct Test_Env {
  Emulator emu;
  CPU_Register_File *regs;
  const Byte_Source *nca;
} Test_Env;

static Test_Env g_env;

static void reload(Test_Env *env) {
  emulator_unload_program(&env->emu);
  CHECK_OK(emulator_load_program(&env->emu, env->nca, 0));
}

static void svc(Test_Env *env, uint32_t id) { hle_on_svc(env->emu.cpu_state, id, &env->emu.hle); }

/* `id` as if `thread` were running on `core` (see the file comment). */
static void svc_as(Test_Env *env, Guest_Thread *thread, uint32_t core, uint32_t id) {
  env->emu.scheduler.current = thread;
  env->emu.scheduler.current_core = core;
  svc(env, id);
  env->emu.scheduler.current = NULL;
  env->emu.scheduler.current_core = 0;
}

static uint32_t create_thread(Test_Env *env, uint64_t stack_top, uint32_t priority, int32_t core) {
  env->regs->x[1] = ENTRY;
  env->regs->x[2] = ARGUMENT;
  env->regs->x[3] = stack_top;
  env->regs->x[4] = priority;
  env->regs->x[5] = (uint32_t)core;
  svc(env, SVC_CREATE_THREAD);
  return (uint32_t)env->regs->x[0];
}

static uint32_t create_ok(Test_Env *env, uint32_t priority, int32_t core) {
  CHECK(create_thread(env, STACK_TOP, priority, core) == 0);
  return (uint32_t)env->regs->x[1];
}

static uint32_t one_arg(Test_Env *env, uint32_t id, uint32_t reg, uint64_t value) {
  env->regs->x[reg] = value;
  svc(env, id);
  return (uint32_t)env->regs->x[0];
}

static Guest_Thread *thread_of(Test_Env *env, uint32_t handle) {
  uint32_t slot = 0;
  if (!handle_table_get(&env->emu.hle.handles, handle, KERNEL_OBJECT_THREAD, NULL, &slot)) {
    return NULL;
  }
  return thread_pool_get(&env->emu.threads, slot);
}

static uint32_t threads_in_pool(const Test_Env *env) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < THREAD_POOL_CAPACITY; i++) {
    count += env->emu.threads.slots[i].thread ? 1u : 0u;
  }
  return count;
}

/* --- The main thread is a kernel object --- */

static void test_main_thread_handle(Test_Env *env) {
  CHECK(thread_of(env, PROCESS_MAIN_THREAD_HANDLE) == &env->emu.main_thread);
  CHECK(env->emu.threads.slots[0].thread == &env->emu.main_thread);
  CHECK(env->emu.threads.slots[0].handle_refs == 1);
  CHECK(threads_in_pool(env) == 1);

  CHECK(one_arg(env, SVC_GET_THREAD_ID, 1, PROCESS_MAIN_THREAD_HANDLE) == 0);
  CHECK(env->regs->x[1] == THREAD_ID_FIRST);
  CHECK(one_arg(env, SVC_GET_THREAD_PRIORITY, 1, PROCESS_MAIN_THREAD_HANDLE) == 0);
  CHECK(env->regs->x[1] == MAIN_PRIORITY);
  CHECK(one_arg(env, SVC_GET_THREAD_CORE_MASK, 2, PROCESS_MAIN_THREAD_HANDLE) == 0);
  CHECK(env->regs->x[1] == 0 && env->regs->x[2] == PROCESS_CORE_MASK);

  /* The pseudo-handle is the caller; with no caller it names nothing. */
  env->regs->x[1] = PSEUDO_THREAD;
  svc_as(env, &env->emu.main_thread, 0, SVC_GET_THREAD_ID);
  CHECK(env->regs->x[0] == 0 && env->regs->x[1] == THREAD_ID_FIRST);
  CHECK(one_arg(env, SVC_GET_THREAD_ID, 1, PSEUDO_THREAD) == EXPECT_INVALID_HANDLE);
  CHECK(one_arg(env, SVC_GET_THREAD_ID, 1, PSEUDO_PROCESS) == EXPECT_INVALID_HANDLE);
  CHECK(one_arg(env, SVC_GET_THREAD_ID, 1, HANDLE_INVALID) == EXPECT_INVALID_HANDLE);
  CHECK(one_arg(env, SVC_GET_THREAD_ID, 1, SECOND_HANDLE) == EXPECT_INVALID_HANDLE);
}

/* --- CreateThread / StartThread --- */

static void test_create_and_start(Test_Env *env) {
  const uint32_t handle = create_ok(env, 30, 1);
  CHECK(handle == SECOND_HANDLE);
  Guest_Thread *t = thread_of(env, handle);
  CHECK(t != NULL && t != &env->emu.main_thread);
  CHECK(t->run_state == THREAD_CREATED && t->priority == 30);
  CHECK(t->preferred_core == 1 && t->affinity_mask == 0x2);
  CHECK(t->thread_id == THREAD_ID_FIRST + 1);
  const CPU_Backend *cpu = env->emu.cpu_backend;
  CHECK(cpu->get_pc(t->cpu_state) == ENTRY);
  CHECK(cpu->get_reg(t->cpu_state, CPU_REG_X0) == ARGUMENT);
  CHECK(cpu->get_sp(t->cpu_state) == STACK_TOP);
  CHECK(t->tls_gva != 0 && t->tls_gva != env->emu.process.main_thread_tls_gva);
  CHECK(cpu->get_sys_reg(t->cpu_state, CPU_SYSREG_TPIDRRO_EL0) == t->tls_gva);
  CHECK(env->emu.scheduler.thread_count == 2);

  CHECK(one_arg(env, SVC_GET_THREAD_ID, 1, handle) == 0);
  CHECK(env->regs->x[1] == THREAD_ID_FIRST + 1);

  CHECK(one_arg(env, SVC_START_THREAD, 0, handle) == 0);
  CHECK(t->run_state == THREAD_RUNNABLE);
  CHECK(one_arg(env, SVC_START_THREAD, 0, handle) == EXPECT_INVALID_STATE);
  CHECK(one_arg(env, SVC_START_THREAD, 0, PROCESS_MAIN_THREAD_HANDLE) == EXPECT_INVALID_STATE);
  CHECK(one_arg(env, SVC_START_THREAD, 0, 0x12345u) == EXPECT_INVALID_HANDLE);

  /* Core -2: the process's default core (the main thread's, 0). */
  const uint32_t second = create_ok(env, MAIN_PRIORITY, SVC_CORE_USE_PROCESS_VALUE);
  CHECK(thread_of(env, second)->preferred_core == 0);
  CHECK(thread_of(env, second)->affinity_mask == 0x1);
  /* Priority bounds are the npdm's, inclusive. */
  (void)create_ok(env, PRIORITY_HIGHEST, 2);

  /* Rejections allocate nothing. */
  const uint32_t pooled = threads_in_pool(env);
  const uint32_t registered = env->emu.scheduler.thread_count;
  CHECK(create_thread(env, STACK_TOP, PRIORITY_HIGHEST - 1, 0) == EXPECT_INVALID_PRIORITY);
  CHECK(create_thread(env, STACK_TOP, MAIN_PRIORITY + 1, 0) == EXPECT_INVALID_PRIORITY);
  CHECK(create_thread(env, STACK_TOP, 64, 0) == EXPECT_INVALID_PRIORITY);
  CHECK(create_thread(env, STACK_TOP, 30, 3) == EXPECT_INVALID_CORE_ID); /* not the process's */
  CHECK(create_thread(env, STACK_TOP, 30, 4) == EXPECT_INVALID_CORE_ID);
  CHECK(create_thread(env, STACK_TOP, 30, SVC_CORE_DONT_CARE) == EXPECT_INVALID_CORE_ID);
  CHECK(create_thread(env, STACK_TOP, 64, 4) == EXPECT_INVALID_CORE_ID); /* core first */
  CHECK(create_thread(env, STACK_TOP + 8, 30, 0) == EXPECT_INVALID_ADDRESS);
  CHECK(threads_in_pool(env) == pooled && env->emu.scheduler.thread_count == registered);

  /* With no thread-info descriptor, any priority 0..63 goes. */
  env->emu.process.npdm.capabilities.has_thread_info = false;
  CHECK(create_thread(env, STACK_TOP, 64, 0) == EXPECT_INVALID_PRIORITY);
  (void)create_ok(env, 0, 0);
  (void)create_ok(env, 63, 0);
  reload(env);
}

/* --- Priority and core mask --- */

static void test_priority(Test_Env *env) {
  const uint32_t handle = create_ok(env, 40, 0);
  Guest_Thread *t = thread_of(env, handle);
  env->regs->x[0] = handle;
  env->regs->x[1] = 31;
  svc(env, SVC_SET_THREAD_PRIORITY);
  CHECK(env->regs->x[0] == 0 && t->priority == 31);
  CHECK(one_arg(env, SVC_GET_THREAD_PRIORITY, 1, handle) == 0 && env->regs->x[1] == 31);

  env->regs->x[0] = handle;
  env->regs->x[1] = PRIORITY_HIGHEST - 1;
  svc(env, SVC_SET_THREAD_PRIORITY);
  CHECK(env->regs->x[0] == EXPECT_INVALID_PRIORITY && t->priority == 31);
  env->regs->x[0] = 0xBADu;
  env->regs->x[1] = 31;
  svc(env, SVC_SET_THREAD_PRIORITY);
  CHECK(env->regs->x[0] == EXPECT_INVALID_HANDLE);

  /* The pseudo-handle: the caller's own priority. */
  env->regs->x[0] = PSEUDO_THREAD;
  env->regs->x[1] = 33;
  svc_as(env, t, 0, SVC_SET_THREAD_PRIORITY);
  CHECK(env->regs->x[0] == 0 && t->priority == 33);
  CHECK(env->emu.main_thread.priority == MAIN_PRIORITY);
  reload(env);
}

static uint32_t set_core_mask(Test_Env *env, uint32_t handle, int32_t core, uint64_t mask) {
  env->regs->x[0] = handle;
  env->regs->x[1] = (uint32_t)core;
  env->regs->x[2] = mask;
  svc(env, SVC_SET_THREAD_CORE_MASK);
  return (uint32_t)env->regs->x[0];
}

static void test_core_mask(Test_Env *env) {
  const uint32_t handle = create_ok(env, 40, 0);
  Guest_Thread *t = thread_of(env, handle);

  CHECK(set_core_mask(env, handle, 1, 0x6) == 0);
  CHECK(one_arg(env, SVC_GET_THREAD_CORE_MASK, 2, handle) == 0);
  CHECK(env->regs->x[1] == 1 && env->regs->x[2] == 0x6);
  /* -3 keeps the preferred core while the mask still holds it... */
  CHECK(set_core_mask(env, handle, SVC_CORE_NO_UPDATE, 0x3) == 0);
  CHECK(t->preferred_core == 1 && t->affinity_mask == 0x3);
  /* ...else fails and changes nothing. */
  CHECK(set_core_mask(env, handle, SVC_CORE_NO_UPDATE, 0x5) == EXPECT_INVALID_COMBINATION);
  CHECK(t->preferred_core == 1 && t->affinity_mask == 0x3);
  /* -1: the mask's lowest core. */
  CHECK(set_core_mask(env, handle, SVC_CORE_DONT_CARE, 0x6) == 0);
  CHECK(t->preferred_core == 1 && t->affinity_mask == 0x6);
  /* -2: the process's default core, alone (the mask argument is ignored). */
  CHECK(set_core_mask(env, handle, SVC_CORE_USE_PROCESS_VALUE, 0x0) == 0);
  CHECK(t->preferred_core == 0 && t->affinity_mask == 0x1);

  CHECK(set_core_mask(env, handle, 0, 0x0) == EXPECT_INVALID_COMBINATION);
  CHECK(set_core_mask(env, handle, SVC_CORE_DONT_CARE, 0x0) == EXPECT_INVALID_COMBINATION);
  CHECK(set_core_mask(env, handle, SVC_CORE_NO_UPDATE, 0x0) == EXPECT_INVALID_COMBINATION);
  CHECK(set_core_mask(env, handle, 0, 0x6) == EXPECT_INVALID_COMBINATION);
  CHECK(set_core_mask(env, handle, 3, 0x8) == EXPECT_INVALID_CORE_ID); /* mask past the process */
  CHECK(set_core_mask(env, handle, 0, 0x9) == EXPECT_INVALID_CORE_ID);
  CHECK(set_core_mask(env, handle, 4, 0x1) == EXPECT_INVALID_CORE_ID);
  CHECK(set_core_mask(env, handle, -4, 0x1) == EXPECT_INVALID_CORE_ID);
  CHECK(set_core_mask(env, 0xBADu, 0, 0x1) == EXPECT_INVALID_HANDLE);
  CHECK(t->preferred_core == 0 && t->affinity_mask == 0x1); /* untouched by the failures */

  env->regs->x[0] = 0xFFu;
  svc_as(env, t, 2, SVC_GET_CURRENT_PROCESSOR_NUMBER);
  CHECK(env->regs->x[0] == 2);
  reload(env);
}

/* --- ExitThread, CloseHandle, and when a slot comes back --- */

static void test_exit_and_close(Test_Env *env) {
  const uint32_t handle = create_ok(env, 40, 0);
  Guest_Thread *t = thread_of(env, handle);
  const uint32_t slot = 1;
  CHECK(env->emu.threads.slots[slot].thread == t);
  CHECK(one_arg(env, SVC_START_THREAD, 0, handle) == 0);

  svc_as(env, t, 0, SVC_EXIT_THREAD);
  CHECK(t->run_state == THREAD_DEAD && t->exit_signal.signaled);
  CHECK(env->emu.scheduler.thread_count == 1);
  /* The handle still names it: still a thread to ask about. */
  CHECK(one_arg(env, SVC_GET_THREAD_ID, 1, handle) == 0);
  CHECK(env->regs->x[1] == THREAD_ID_FIRST + 1);
  CHECK(one_arg(env, SVC_START_THREAD, 0, handle) == EXPECT_INVALID_STATE);
  env->regs->x[0] = handle;
  env->regs->x[1] = 30;
  svc(env, SVC_SET_THREAD_PRIORITY);
  CHECK(env->regs->x[0] == 0 && t->priority == 30);
  CHECK(set_core_mask(env, handle, 1, 0x2) == 0 && t->preferred_core == 1);
  /* An open handle keeps a dead thread's slot through a sweep. */
  const uint32_t bystander = create_ok(env, 40, 0);
  CHECK(env->emu.threads.slots[slot].thread == t && thread_of(env, handle) == t);
  CHECK(one_arg(env, SVC_CLOSE_HANDLE, 0, bystander) == 0);
  CHECK(env->emu.threads.slots[slot].thread == t);
  CHECK(env->emu.threads.slots[slot + 1].thread == NULL); /* never started: gone */
  CHECK(env->emu.scheduler.thread_count == 1);

  /* Closing it while it is the running thread (its own CloseHandle,
   * after exiting) keeps the slot: its state is still inside run(). */
  env->regs->x[0] = handle;
  svc_as(env, t, 0, SVC_CLOSE_HANDLE);
  CHECK(env->regs->x[0] == 0);
  CHECK(env->emu.threads.slots[slot].thread == t);
  CHECK(one_arg(env, SVC_GET_THREAD_ID, 1, handle) == EXPECT_INVALID_HANDLE);
  CHECK(one_arg(env, SVC_CLOSE_HANDLE, 0, handle) == EXPECT_INVALID_HANDLE);

  /* The next CreateThread sweeps it and reuses the slot. */
  const uint32_t next = create_ok(env, 40, 0);
  CHECK(next != handle);
  CHECK(env->emu.threads.slots[slot].thread == thread_of(env, next));
  CHECK(thread_of(env, next)->run_state == THREAD_CREATED);
  CHECK(thread_of(env, next)->thread_id == THREAD_ID_FIRST + 3);

  /* A live thread whose handle closes keeps running; it is reclaimed
   * once it has exited and something sweeps. */
  Guest_Thread *live = thread_of(env, next);
  CHECK(one_arg(env, SVC_START_THREAD, 0, next) == 0);
  CHECK(one_arg(env, SVC_CLOSE_HANDLE, 0, next) == 0);
  CHECK(live->run_state == THREAD_RUNNABLE && env->emu.threads.slots[slot].thread == live);
  svc_as(env, live, 0, SVC_EXIT_THREAD);
  CHECK(env->emu.threads.slots[slot].thread == live); /* exited, not yet swept */
  const uint32_t other = create_ok(env, 40, 0);
  CHECK(one_arg(env, SVC_CLOSE_HANDLE, 0, other) == 0); /* sweeps: live goes */
  CHECK(threads_in_pool(env) == 1); /* never-started threads go with their last handle */

  CHECK(one_arg(env, SVC_CLOSE_HANDLE, 0, PSEUDO_THREAD) == EXPECT_INVALID_HANDLE);
  CHECK(one_arg(env, SVC_CLOSE_HANDLE, 0, PSEUDO_PROCESS) == EXPECT_INVALID_HANDLE);
  CHECK(one_arg(env, SVC_CLOSE_HANDLE, 0, HANDLE_INVALID) == EXPECT_INVALID_HANDLE);

  /* A thread handle is not a session handle, nor the reverse. */
  const uint64_t name_gva = env->emu.process.main_thread_stack.base;
  CHECK_OK(vmm_write_block(env->emu.vmm, name_gva, "sm:", 4));
  CHECK(one_arg(env, SVC_CONNECT_TO_NAMED_PORT, 1, name_gva) == 0);
  const uint32_t session = (uint32_t)env->regs->x[1];
  CHECK(one_arg(env, SVC_START_THREAD, 0, session) == EXPECT_INVALID_HANDLE);
  CHECK(one_arg(env, 0x21u /* SendSyncRequest */, 0, PROCESS_MAIN_THREAD_HANDLE) ==
        EXPECT_INVALID_HANDLE);
  CHECK(one_arg(env, SVC_CLOSE_HANDLE, 0, session) == 0);
  CHECK(!env->emu.hle.sessions.in_use[0]);
  reload(env);
}

/* --- ExitProcess --- */

static void test_exit_process(Test_Env *env) {
  Guest_Thread *main_thread = &env->emu.main_thread;
  const uint32_t runnable = create_ok(env, 40, 0);
  const uint32_t sleeping = create_ok(env, 40, 1);
  const uint32_t created = create_ok(env, 40, 2);
  CHECK(one_arg(env, SVC_START_THREAD, 0, runnable) == 0);
  CHECK(one_arg(env, SVC_START_THREAD, 0, sleeping) == 0);
  env->regs->x[0] = 1000000; /* 1 ms */
  svc_as(env, thread_of(env, sleeping), 1, SVC_SLEEP_THREAD);
  CHECK(thread_of(env, sleeping)->run_state == THREAD_SLEEPING);
  const uint64_t name_gva = env->emu.process.main_thread_stack.base;
  CHECK_OK(vmm_write_block(env->emu.vmm, name_gva, "sm:", 4));
  CHECK(one_arg(env, SVC_CONNECT_TO_NAMED_PORT, 1, name_gva) == 0);
  svc(env, SVC_CREATE_EVENT);
  CHECK(env->regs->x[0] == 0);
  const uint32_t handles_before = env->emu.hle.handles.count;

  const uint32_t untouched = 0x5A5A5A5Au;
  env->regs->x[0] = untouched;
  svc_as(env, main_thread, 0, SVC_EXIT_PROCESS);
  CHECK(env->regs->x[0] == untouched); /* it does not return: no Result */
  CHECK(env->emu.scheduler.thread_count == 0);
  const uint32_t handles[] = {PROCESS_MAIN_THREAD_HANDLE, runnable, sleeping, created};
  for (uint32_t i = 0; i < 4; i++) {
    const Guest_Thread *t = thread_of(env, handles[i]);
    CHECK(t && t->run_state == THREAD_DEAD && t->exit_signal.signaled);
  }

  const uint64_t vt = env->emu.scheduler.vt;
  const Scheduler_Slice slice = emulator_run_slice(&env->emu, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_STOPPED);
  CHECK(slice.stop_reason == SCHEDULER_STOP_ALL_EXITED && slice.stop_thread == NULL);
  CHECK(env->emu.scheduler.vt == vt); /* the sleep's deadline is gone */

  /* Handles and their objects stay until the program is unloaded. */
  CHECK(env->emu.hle.handles.count == handles_before);
  CHECK(threads_in_pool(env) == 4 && env->emu.hle.sessions.in_use[0]);
  CHECK(env->emu.hle.events.slots[0].state == EVENT_SLOT_OPEN);
  emulator_unload_program(&env->emu);
  CHECK(threads_in_pool(env) == 0 && env->emu.hle.handles.count == 0);
  CHECK(!env->emu.hle.sessions.in_use[0] && env->emu.pages.used_bytes == 0);
  CHECK(env->emu.hle.events.slots[0].state == EVENT_SLOT_FREE);

  CHECK_OK(emulator_load_program(&env->emu, env->nca, 0));
  CHECK(main_thread->run_state == THREAD_RUNNABLE && !main_thread->exit_signal.signaled);
  CHECK(emulator_run_slice(&env->emu, 1, 0).stop_reason != SCHEDULER_STOP_ALL_EXITED);
  reload(env);
}

/* --- SleepThread --- */

static void test_sleep(Test_Env *env) {
  const uint32_t handle = create_ok(env, 40, 0);
  Guest_Thread *t = thread_of(env, handle);
  CHECK(one_arg(env, SVC_START_THREAD, 0, handle) == 0);
  env->regs->x[0] = (uint64_t)-5; /* not a yield value: nothing */
  svc_as(env, t, 0, SVC_SLEEP_THREAD);
  CHECK(t->run_state == THREAD_RUNNABLE && env->regs->x[0] == (uint64_t)-5);
  CHECK(set_core_mask(env, handle, 0, 0x3) == 0);

  /* The yields: 0 requeues in place, -1 moves to an idle allowed core,
   * -2 to the next allowed core; other negatives do nothing. */
  uint64_t seq = t->queue_seq;
  env->regs->x[0] = (uint64_t)-5;
  svc_as(env, t, 0, SVC_SLEEP_THREAD);
  CHECK(t->queue_seq == seq && t->assigned_core == 0);
  env->regs->x[0] = 0;
  svc_as(env, t, 0, SVC_SLEEP_THREAD);
  CHECK(t->queue_seq > seq && t->assigned_core == 0 && t->run_state == THREAD_RUNNABLE);
  seq = t->queue_seq;
  env->regs->x[0] = (uint64_t)SVC_SLEEP_YIELD_WITH_MIGRATION;
  svc_as(env, t, 0, SVC_SLEEP_THREAD);
  CHECK(t->queue_seq > seq && t->assigned_core == 1);
  env->regs->x[0] = (uint64_t)SVC_SLEEP_YIELD_TO_ANY_THREAD;
  svc_as(env, t, 1, SVC_SLEEP_THREAD);
  CHECK(t->assigned_core == 0);

  /* Any positive time sleeps, however short. */
  env->regs->x[0] = 1;
  svc_as(env, t, 0, SVC_SLEEP_THREAD);
  CHECK(t->run_state == THREAD_SLEEPING && t->wake_at_vt != UINT64_MAX);
  reload(env);
}

/* --- Limits --- */

static void test_limits(Test_Env *env) {
  /* The pool: the main thread plus THREAD_POOL_CAPACITY - 1 others. */
  for (uint32_t i = 1; i < THREAD_POOL_CAPACITY; i++) (void)create_ok(env, 40, 0);
  CHECK(create_thread(env, STACK_TOP, 40, 0) == EXPECT_LIMIT_REACHED);
  CHECK(threads_in_pool(env) == THREAD_POOL_CAPACITY);
  reload(env);

  /* The handle table: full, CreateThread leaves nothing behind. */
  uint32_t filler = 0;
  while (error_is_ok(handle_table_add(&env->emu.hle.handles, KERNEL_OBJECT_THREAD, 0, &filler))) {
  }
  CHECK(create_thread(env, STACK_TOP, 40, 0) == EXPECT_OUT_OF_HANDLES);
  CHECK(threads_in_pool(env) == 1 && env->emu.scheduler.thread_count == 1);
  reload(env);
}

/* --- Unload --- */

static void test_unload_resets_objects(Test_Env *env) {
  for (uint32_t i = 0; i < 5; i++) {
    const uint32_t handle = create_ok(env, 40, (int32_t)(i % 3));
    if (i % 2 == 0) CHECK(one_arg(env, SVC_START_THREAD, 0, handle) == 0);
  }
  reload(env);
  CHECK(threads_in_pool(env) == 1);
  CHECK(env->emu.hle.handles.count == 1);
  CHECK(thread_of(env, PROCESS_MAIN_THREAD_HANDLE) == &env->emu.main_thread);
  CHECK(env->emu.main_thread.thread_id == THREAD_ID_FIRST);
  CHECK(create_ok(env, 40, 0) == SECOND_HANDLE);
  reload(env);
}

int main(void) {
  Fixture_Buffer nca_image = build_program_nca();
  const Byte_Source nca = byte_source_from_memory(nca_image.bytes, nca_image.size);

  Test_Env *env = &g_env;
  CHECK_OK(emulator_create(&env->emu));
  env->emu.deterministic_time = true;
  env->regs = env->emu.cpu_backend->get_register_file(env->emu.cpu_state);
  env->nca = &nca;
  CHECK_OK(emulator_load_program(&env->emu, &nca, 0));

  test_main_thread_handle(env);
  test_create_and_start(env);
  test_priority(env);
  test_core_mask(env);
  test_exit_and_close(env);
  test_exit_process(env);
  test_sleep(env);
  test_limits(env);
  test_unload_resets_objects(env);

  emulator_destroy(&env->emu);
  fixture_buffer_free(&nca_image);
  printf("[" CHECK_NAME "] all checks passed\n");
  return 0;
}
