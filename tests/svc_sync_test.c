/**
 * Sync SVCs (svc_sync.h, v3.50) driven through hle_on_svc, each call
 * made "as" a pool thread: the test sets the scheduler's current thread,
 * invokes the handler on that thread's own CPU state, and reads that
 * thread's registers - including the Result the wake handler writes when
 * a blocked thread wakes. Timeouts pass by running scheduler rounds; every
 * word of the program's .text is `b .`, so whatever runs just spins.
 *
 * The npdm allows priorities 28..44 and cores 0..2.
 */
#define CHECK_NAME "svc_sync_test"
#include "check.h"

#include "emulator.h"
#include "hle/hle.h"
#include "hle/kernel/event.h"
#include "hle/kernel/handle_table.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/svc_sync.h"
#include "hle/kernel/thread.h"
#include "hle/loader/nca_parse.h"
#include "loader_fixtures.h"

#include <string.h>

#define PAGE VMM_PAGE_SIZE
#define STACK_BYTES 0x80000u
#define PROGRAM_ID 0x0100000000046000ull
#define MAIN_PRIORITY 44u
#define PRIORITY_HIGHEST 28u

/* SVC ids, libnx svc.s. */
#define SVC_EXIT_PROCESS 0x07u
#define SVC_CREATE_THREAD 0x08u
#define SVC_START_THREAD 0x09u
#define SVC_EXIT_THREAD 0x0Au
#define SVC_SLEEP_THREAD 0x0Bu
#define SVC_SIGNAL_EVENT 0x11u
#define SVC_CLEAR_EVENT 0x12u
#define SVC_CLOSE_HANDLE 0x16u
#define SVC_RESET_SIGNAL 0x17u
#define SVC_WAIT_SYNCHRONIZATION 0x18u
#define SVC_CANCEL_SYNCHRONIZATION 0x19u
#define SVC_ARBITRATE_LOCK 0x1Au
#define SVC_ARBITRATE_UNLOCK 0x1Bu
#define SVC_WAIT_PROCESS_WIDE_KEY 0x1Cu
#define SVC_SIGNAL_PROCESS_WIDE_KEY 0x1Du
#define SVC_CREATE_EVENT 0x45u

/* (description << 9) | 1, descriptions from libnx result.h. */
#define EXPECT_INVALID_ADDRESS 0xCC01u        /* 102 */
#define EXPECT_INVALID_CURRENT_MEMORY 0xD401u /* 106 */
#define EXPECT_INVALID_HANDLE 0xE401u         /* 114 */
#define EXPECT_INVALID_USER_BUFFER 0xE601u    /* 115 */
#define EXPECT_TIMED_OUT 0xEA01u              /* 117 */
#define EXPECT_CANCELLED 0xEC01u              /* 118 */
#define EXPECT_OUT_OF_RANGE 0xEE01u           /* 119 */
#define EXPECT_INVALID_STATE 0xFA01u          /* 125 */
#define EXPECT_LIMIT_REACHED 0x10801u         /* 132 */

#define WAITERS 0x40000000u
#define UNTOUCHED 0x5A5A5A5Au /* a register value no SVC writes */
#define ONE_MS 1000000u
#define NO_TIMEOUT ((uint64_t)-1)
#define MAX_ROUNDS 64

static const uint32_t k_caps[] = {
    0x7u | (MAIN_PRIORITY << 4) | (PRIORITY_HIGHEST << 10) | (0u << 16) | (2u << 24),
    0xFu | (0xFFu << 5)};

static Fixture_Buffer build_program_nca(void) {
  static uint8_t text[PAGE];
  /* Every word `b .`: any thread started anywhere in .text spins. */
  for (size_t i = 0; i + 4 <= sizeof(text); i += 4) {
    text[i] = 0x00;
    text[i + 1] = 0x00;
    text[i + 2] = 0x00;
    text[i + 3] = 0x14;
  }
  Fixture_NSO_Params nso_params;
  memset(&nso_params, 0, sizeof(nso_params));
  nso_params.text = (Fixture_NSO_Segment){text, sizeof(text), 0, false, false};
  static const uint8_t empty_segment[1] = {0};
  nso_params.rodata = (Fixture_NSO_Segment){empty_segment, 0, (uint32_t)sizeof(text), false, false};
  nso_params.data = (Fixture_NSO_Segment){empty_segment, 0, (uint32_t)sizeof(text), false, false};
  uint8_t module_id[0x20];
  memset(module_id, 0xCF, sizeof(module_id));
  nso_params.module_id = module_id;
  Fixture_Buffer nso_image;
  fixture_buffer_init(&nso_image);
  fixture_build_nso(&nso_params, &nso_image);

  Fixture_NPDM_Params npdm_params;
  memset(&npdm_params, 0, sizeof(npdm_params));
  npdm_params.flags = (uint8_t)(0x01 | (3u << 1));
  npdm_params.main_thread_priority = MAIN_PRIORITY;
  npdm_params.main_thread_stack_size = STACK_BYTES;
  npdm_params.name = "SvcSyncTest";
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
  const Byte_Source *nca;
  uint64_t scratch; /* RW guest memory the program never touches */
} Test_Env;

static Test_Env g_env;

static void load(Test_Env *env) {
  CHECK_OK(emulator_load_program(&env->emu, env->nca, 0));
  env->scratch = env->emu.process.main_thread_stack.base;
}

static void reload(Test_Env *env) {
  emulator_unload_program(&env->emu);
  load(env);
}

static CPU_Register_File *regs(Test_Env *env, Guest_Thread *t) {
  return env->emu.cpu_backend->get_register_file(t->cpu_state);
}

/* Invokes `id` as `t` (see the file comment); returns its W0. */
static uint32_t svc_as(Test_Env *env, Guest_Thread *t, uint32_t id) {
  env->emu.scheduler.current = t;
  hle_on_svc(t->cpu_state, id, &env->emu.hle);
  env->emu.scheduler.current = NULL;
  return (uint32_t)regs(env, t)->x[0];
}

static Guest_Thread *main_thread(Test_Env *env) { return &env->emu.main_thread; }

typedef struct Worker {
  Guest_Thread *thread;
  uint32_t handle;
} Worker;

/* A started thread at `priority` on core 0, spinning in .text. */
static Worker spawn(Test_Env *env, uint32_t priority) {
  Guest_Thread *m = main_thread(env);
  CPU_Register_File *r = regs(env, m);
  r->x[1] = env->emu.process.entry_point;
  r->x[2] = 0;
  r->x[3] = env->scratch + STACK_BYTES;
  r->x[4] = priority;
  r->x[5] = 0;
  CHECK(svc_as(env, m, SVC_CREATE_THREAD) == 0);
  Worker w;
  w.handle = (uint32_t)r->x[1];
  uint32_t slot = 0;
  CHECK(handle_table_get(&env->emu.hle.handles, w.handle, KERNEL_OBJECT_THREAD, NULL, &slot));
  w.thread = thread_pool_get(&env->emu.threads, slot);
  r->x[0] = w.handle;
  CHECK(svc_as(env, m, SVC_START_THREAD) == 0);
  return w;
}

static void run_until_runnable(Test_Env *env, Guest_Thread *t) {
  for (int round = 0; round < MAX_ROUNDS && t->run_state != THREAD_RUNNABLE; round++) {
    scheduler_tick(&env->emu.scheduler);
  }
  CHECK(t->run_state == THREAD_RUNNABLE);
}

static uint32_t read_word(Test_Env *env, uint64_t gva) {
  uint32_t value = 0;
  CHECK_OK(vmm_read_block(env->emu.vmm, gva, &value, sizeof(value)));
  return value;
}

static void write_word(Test_Env *env, uint64_t gva, uint32_t value) {
  CHECK_OK(vmm_write_block(env->emu.vmm, gva, &value, sizeof(value)));
}

typedef struct Event_Handles {
  uint32_t writable;
  uint32_t readable;
} Event_Handles;

static Event_Handles create_event(Test_Env *env) {
  Guest_Thread *m = main_thread(env);
  CHECK(svc_as(env, m, SVC_CREATE_EVENT) == 0);
  const Event_Handles e = {(uint32_t)regs(env, m)->x[1], (uint32_t)regs(env, m)->x[2]};
  return e;
}

static uint32_t one_handle(Test_Env *env, Guest_Thread *t, uint32_t id, uint32_t handle) {
  regs(env, t)->x[0] = handle;
  return svc_as(env, t, id);
}

/* WaitSynchronization on `handles` (written to scratch + 0x100). */
static uint32_t wait_sync(Test_Env *env, Guest_Thread *t, const uint32_t *handles, uint32_t count,
                          uint64_t timeout) {
  const uint64_t array = env->scratch + 0x100;
  if (count > 0) CHECK_OK(vmm_write_block(env->emu.vmm, array, handles, count * sizeof(*handles)));
  CPU_Register_File *r = regs(env, t);
  r->x[0] = UNTOUCHED;
  r->x[1] = array;
  r->x[2] = count;
  r->x[3] = timeout;
  return svc_as(env, t, SVC_WAIT_SYNCHRONIZATION);
}

/* --- Events --- */

static void test_events(Test_Env *env) {
  Worker a = spawn(env, 40);
  Worker b = spawn(env, 40);
  const Event_Handles e = create_event(env);
  CHECK(e.writable != e.readable);
  Kernel_Object_Kind kind = KERNEL_OBJECT_NONE;
  CHECK(handle_table_get(&env->emu.hle.handles, e.writable, KERNEL_OBJECT_NONE, &kind, NULL));
  CHECK(kind == KERNEL_OBJECT_WRITABLE_EVENT);
  CHECK(handle_table_get(&env->emu.hle.handles, e.readable, KERNEL_OBJECT_NONE, &kind, NULL));
  CHECK(kind == KERNEL_OBJECT_READABLE_EVENT);

  /* Only the writable half signals; only the readable half resets. */
  CHECK(one_handle(env, a.thread, SVC_SIGNAL_EVENT, e.readable) == EXPECT_INVALID_HANDLE);
  CHECK(one_handle(env, a.thread, SVC_RESET_SIGNAL, e.readable) == EXPECT_INVALID_STATE);
  CHECK(one_handle(env, a.thread, SVC_RESET_SIGNAL, e.writable) == EXPECT_INVALID_HANDLE);
  CHECK(one_handle(env, a.thread, SVC_SIGNAL_EVENT, e.writable) == 0);
  /* Signaled: a wait returns at once, and the event stays signaled. */
  CHECK(wait_sync(env, a.thread, &e.readable, 1, NO_TIMEOUT) == 0);
  CHECK(regs(env, a.thread)->x[1] == 0 && a.thread->run_state == THREAD_RUNNABLE);
  CHECK(wait_sync(env, b.thread, &e.readable, 1, NO_TIMEOUT) == 0);
  CHECK(one_handle(env, a.thread, SVC_RESET_SIGNAL, e.readable) == 0);
  CHECK(one_handle(env, a.thread, SVC_RESET_SIGNAL, e.readable) == EXPECT_INVALID_STATE);

  /* Two waiters, the event second in one list: a signal wakes both,
   * each with its own index. */
  const uint32_t a_list[2] = {b.handle, e.readable};
  CHECK(wait_sync(env, a.thread, a_list, 2, NO_TIMEOUT) == UNTOUCHED);
  CHECK(a.thread->run_state == THREAD_WAITING);
  CHECK(wait_sync(env, b.thread, &e.readable, 1, NO_TIMEOUT) == UNTOUCHED);
  CHECK(one_handle(env, main_thread(env), SVC_SIGNAL_EVENT, e.writable) == 0);
  CHECK(a.thread->run_state == THREAD_RUNNABLE && b.thread->run_state == THREAD_RUNNABLE);
  CHECK(regs(env, a.thread)->x[0] == 0 && regs(env, a.thread)->x[1] == 1);
  CHECK(regs(env, b.thread)->x[0] == 0 && regs(env, b.thread)->x[1] == 0);
  CHECK(a.thread->sync_wait == THREAD_SYNC_NONE);

  /* ClearEvent takes either half. */
  CHECK(one_handle(env, a.thread, SVC_CLEAR_EVENT, e.writable) == 0);
  CHECK(wait_sync(env, a.thread, &e.readable, 1, 0) == EXPECT_TIMED_OUT);
  CHECK(one_handle(env, a.thread, SVC_SIGNAL_EVENT, e.writable) == 0);
  CHECK(one_handle(env, a.thread, SVC_CLEAR_EVENT, e.readable) == 0);
  CHECK(wait_sync(env, a.thread, &e.readable, 1, 0) == EXPECT_TIMED_OUT);
  CHECK(one_handle(env, a.thread, SVC_CLEAR_EVENT, a.handle) == EXPECT_INVALID_HANDLE);
  reload(env);
}

static void test_event_lifetime(Test_Env *env) {
  Worker a = spawn(env, 40);
  Event_Handles e = create_event(env);
  uint32_t slot = 0;
  CHECK(handle_table_get(&env->emu.hle.handles, e.readable, KERNEL_OBJECT_NONE, NULL, &slot));
  /* The writable half gone: the readable one still works. */
  CHECK(one_handle(env, a.thread, SVC_CLOSE_HANDLE, e.writable) == 0);
  CHECK(one_handle(env, a.thread, SVC_CLEAR_EVENT, e.readable) == 0);
  CHECK(one_handle(env, a.thread, SVC_CLOSE_HANDLE, e.readable) == 0);
  CHECK(env->emu.hle.events.slots[slot].state == EVENT_SLOT_FREE);

  /* Both halves closed while a thread waits: the slot is not reused. */
  e = create_event(env);
  CHECK(handle_table_get(&env->emu.hle.handles, e.readable, KERNEL_OBJECT_NONE, NULL, &slot));
  CHECK(wait_sync(env, a.thread, &e.readable, 1, NO_TIMEOUT) == UNTOUCHED);
  CHECK(one_handle(env, main_thread(env), SVC_CLOSE_HANDLE, e.readable) == 0);
  CHECK(one_handle(env, main_thread(env), SVC_CLOSE_HANDLE, e.writable) == 0);
  CHECK(env->emu.hle.events.slots[slot].state == EVENT_SLOT_CLOSED);
  const Event_Handles next = create_event(env);
  uint32_t next_slot = 0;
  CHECK(handle_table_get(&env->emu.hle.handles, next.readable, KERNEL_OBJECT_NONE, NULL,
                         &next_slot));
  CHECK(next_slot != slot);
  CHECK(one_handle(env, main_thread(env), SVC_SIGNAL_EVENT, next.writable) == 0);
  CHECK(a.thread->run_state == THREAD_WAITING);
  /* Once nobody waits, the next sweep frees it. */
  CHECK(one_handle(env, main_thread(env), SVC_CANCEL_SYNCHRONIZATION, a.handle) == 0);
  CHECK(one_handle(env, main_thread(env), SVC_CLOSE_HANDLE, next.writable) == 0);
  CHECK(env->emu.hle.events.slots[slot].state == EVENT_SLOT_FREE);

  /* A waiter that leaves by timing out triggers no sweep: the slot stays
   * CLOSED until CreateEvent's own sweep frees it for reuse. */
  e = create_event(env);
  CHECK(handle_table_get(&env->emu.hle.handles, e.readable, KERNEL_OBJECT_NONE, NULL, &slot));
  CHECK(wait_sync(env, a.thread, &e.readable, 1, ONE_MS) == UNTOUCHED);
  CHECK(one_handle(env, main_thread(env), SVC_CLOSE_HANDLE, e.readable) == 0);
  CHECK(one_handle(env, main_thread(env), SVC_CLOSE_HANDLE, e.writable) == 0);
  run_until_runnable(env, a.thread);
  CHECK(env->emu.hle.events.slots[slot].state == EVENT_SLOT_CLOSED);
  (void)create_event(env);
  CHECK(env->emu.hle.events.slots[slot].state == EVENT_SLOT_OPEN);
  reload(env);

  /* The pool: EVENT_POOL_CAPACITY events, then LimitReached. */
  for (uint32_t i = 0; i < EVENT_POOL_CAPACITY; i++) (void)create_event(env);
  CHECK(svc_as(env, main_thread(env), SVC_CREATE_EVENT) == EXPECT_LIMIT_REACHED);
  reload(env);
}

/* --- WaitSynchronization and CancelSynchronization --- */

static void test_wait_synchronization(Test_Env *env) {
  Worker a = spawn(env, 40);
  Worker b = spawn(env, 40);
  const Event_Handles e = create_event(env);

  uint32_t too_many[THREAD_MAX_WAIT_OBJECTS + 1];
  for (uint32_t i = 0; i < THREAD_MAX_WAIT_OBJECTS + 1; i++) too_many[i] = e.readable;
  CHECK(wait_sync(env, a.thread, too_many, THREAD_MAX_WAIT_OBJECTS + 1, 0) ==
        EXPECT_OUT_OF_RANGE);
  CPU_Register_File *r = regs(env, a.thread);
  r->x[1] = 0; /* unmapped */
  r->x[2] = 1;
  r->x[3] = 0;
  CHECK(svc_as(env, a.thread, SVC_WAIT_SYNCHRONIZATION) == EXPECT_INVALID_USER_BUFFER);
  const uint32_t bad = 0xBADu;
  CHECK(wait_sync(env, a.thread, &bad, 1, 0) == EXPECT_INVALID_HANDLE);
  CHECK(wait_sync(env, a.thread, &e.writable, 1, 0) == EXPECT_INVALID_HANDLE);
  CHECK(a.thread->run_state == THREAD_RUNNABLE);

  /* A timeout: blocked, then TimedOut once virtual time passes it. */
  CHECK(wait_sync(env, a.thread, &e.readable, 1, ONE_MS) == UNTOUCHED);
  CHECK(a.thread->run_state == THREAD_WAITING);
  run_until_runnable(env, a.thread);
  CHECK(regs(env, a.thread)->x[0] == EXPECT_TIMED_OUT);
  /* No handles, a timeout: a plain sleep that answers TimedOut. */
  CHECK(wait_sync(env, a.thread, NULL, 0, ONE_MS) == UNTOUCHED);
  run_until_runnable(env, a.thread);
  CHECK(regs(env, a.thread)->x[0] == EXPECT_TIMED_OUT);

  /* A thread is signaled when it exits. */
  CHECK(wait_sync(env, a.thread, &b.handle, 1, NO_TIMEOUT) == UNTOUCHED);
  (void)svc_as(env, b.thread, SVC_EXIT_THREAD);
  CHECK(a.thread->run_state == THREAD_RUNNABLE && regs(env, a.thread)->x[0] == 0);
  CHECK(wait_sync(env, a.thread, &b.handle, 1, 0) == 0); /* and stays so */
  /* Already signaled at index 1: no wait, and W1 names that index. */
  const uint32_t pair[2] = {e.readable, b.handle};
  CHECK(wait_sync(env, a.thread, pair, 2, 0) == 0);
  CHECK(regs(env, a.thread)->x[1] == 1);

  /* A sleep wake writes nothing. */
  regs(env, a.thread)->x[0] = ONE_MS;
  (void)svc_as(env, a.thread, SVC_SLEEP_THREAD);
  regs(env, a.thread)->x[0] = UNTOUCHED;
  run_until_runnable(env, a.thread);
  CHECK(regs(env, a.thread)->x[0] == UNTOUCHED);
  reload(env);
}

static void test_cancel(Test_Env *env) {
  Worker a = spawn(env, 40);
  Worker b = spawn(env, 40);
  const Event_Handles e = create_event(env);
  /* A waiting thread wakes with Cancelled. */
  CHECK(wait_sync(env, a.thread, &e.readable, 1, NO_TIMEOUT) == UNTOUCHED);
  CHECK(one_handle(env, b.thread, SVC_CANCEL_SYNCHRONIZATION, a.handle) == 0);
  CHECK(a.thread->run_state == THREAD_RUNNABLE && regs(env, a.thread)->x[0] == EXPECT_CANCELLED);
  CHECK(!a.thread->cancel_pending);
  /* A thread that is not waiting: its next wait that would block is
   * cancelled, and only that one. A poll or a signaled object comes first
   * and leaves the cancel pending. */
  CHECK(one_handle(env, b.thread, SVC_CANCEL_SYNCHRONIZATION, a.handle) == 0);
  CHECK(a.thread->cancel_pending);
  CHECK(wait_sync(env, a.thread, &e.readable, 1, 0) == EXPECT_TIMED_OUT);
  CHECK(a.thread->cancel_pending);
  CHECK(one_handle(env, b.thread, SVC_SIGNAL_EVENT, e.writable) == 0);
  CHECK(wait_sync(env, a.thread, &e.readable, 1, NO_TIMEOUT) == 0);
  CHECK(regs(env, a.thread)->x[1] == 0 && a.thread->cancel_pending);
  CHECK(one_handle(env, b.thread, SVC_CLEAR_EVENT, e.writable) == 0);
  CHECK(wait_sync(env, a.thread, &e.readable, 1, NO_TIMEOUT) == EXPECT_CANCELLED);
  CHECK(a.thread->run_state == THREAD_RUNNABLE && !a.thread->cancel_pending);
  CHECK(wait_sync(env, a.thread, &e.readable, 1, 0) == EXPECT_TIMED_OUT);
  /* Only WaitSynchronization: a mutex waiter is not cancelled. */
  const uint64_t mutex = env->scratch;
  write_word(env, mutex, b.handle | WAITERS);
  regs(env, a.thread)->x[0] = b.handle;
  regs(env, a.thread)->x[1] = mutex;
  regs(env, a.thread)->x[2] = a.handle;
  (void)svc_as(env, a.thread, SVC_ARBITRATE_LOCK);
  CHECK(a.thread->run_state == THREAD_WAITING);
  CHECK(one_handle(env, b.thread, SVC_CANCEL_SYNCHRONIZATION, a.handle) == 0);
  CHECK(a.thread->run_state == THREAD_WAITING && a.thread->cancel_pending);
  CHECK(one_handle(env, b.thread, SVC_CANCEL_SYNCHRONIZATION, 0xBADu) == EXPECT_INVALID_HANDLE);
  reload(env);
}

/* --- Mutexes --- */

static uint32_t lock_as(Test_Env *env, Worker *w, uint32_t owner_handle, uint64_t mutex) {
  CPU_Register_File *r = regs(env, w->thread);
  r->x[0] = owner_handle;
  r->x[1] = mutex;
  r->x[2] = w->handle; /* libnx's tag: the thread's own handle */
  return svc_as(env, w->thread, SVC_ARBITRATE_LOCK);
}

static uint32_t unlock_as(Test_Env *env, Guest_Thread *t, uint64_t mutex) {
  regs(env, t)->x[0] = mutex;
  return svc_as(env, t, SVC_ARBITRATE_UNLOCK);
}

static void test_mutex(Test_Env *env) {
  Worker owner = spawn(env, 40);
  Worker low = spawn(env, 40);
  Worker high = spawn(env, 30);
  Worker mid = spawn(env, 35);
  Worker low2 = spawn(env, 40);
  const uint64_t mutex = env->scratch;

  /* The word changed meanwhile: Success at once, no wait. */
  write_word(env, mutex, owner.handle);
  CHECK(lock_as(env, &low, owner.handle, mutex) == 0);
  CHECK(low.thread->run_state == THREAD_RUNNABLE);

  write_word(env, mutex, owner.handle | WAITERS);
  regs(env, low.thread)->x[0] = UNTOUCHED;
  CHECK(lock_as(env, &low, owner.handle, mutex) == owner.handle); /* W0 not yet written */
  CHECK(low.thread->run_state == THREAD_WAITING);
  (void)lock_as(env, &high, owner.handle, mutex);
  (void)lock_as(env, &low2, owner.handle, mutex);
  (void)lock_as(env, &mid, owner.handle, mutex);

  /* An unlock by a thread that does not own it hands nothing on. */
  CHECK(unlock_as(env, main_thread(env), mutex) == 0);
  CHECK(read_word(env, mutex) == 0);
  CHECK(high.thread->run_state == THREAD_WAITING);
  write_word(env, mutex, owner.handle | WAITERS);

  /* Highest priority first; equal priorities in the order they came. */
  CHECK(unlock_as(env, owner.thread, mutex) == 0);
  CHECK(high.thread->run_state == THREAD_RUNNABLE && regs(env, high.thread)->x[0] == 0);
  CHECK(read_word(env, mutex) == (high.handle | WAITERS));
  CHECK(unlock_as(env, high.thread, mutex) == 0);
  CHECK(mid.thread->run_state == THREAD_RUNNABLE);
  CHECK(read_word(env, mutex) == (mid.handle | WAITERS));
  CHECK(unlock_as(env, mid.thread, mutex) == 0);
  CHECK(low.thread->run_state == THREAD_RUNNABLE && low2.thread->run_state == THREAD_WAITING);
  CHECK(read_word(env, mutex) == (low.handle | WAITERS));
  CHECK(unlock_as(env, low.thread, mutex) == 0);
  CHECK(low2.thread->run_state == THREAD_RUNNABLE);
  CHECK(read_word(env, mutex) == low2.handle); /* nobody left: no waiters bit */
  CHECK(unlock_as(env, low2.thread, mutex) == 0);
  CHECK(read_word(env, mutex) == 0);

  /* Bad arguments. */
  write_word(env, mutex, 0xBADu | WAITERS);
  CHECK(lock_as(env, &low, 0xBADu, mutex) == EXPECT_INVALID_HANDLE);
  write_word(env, mutex, HANDLE_PSEUDO_CURRENT_THREAD | WAITERS);
  CHECK(lock_as(env, &low, HANDLE_PSEUDO_CURRENT_THREAD, mutex) == EXPECT_INVALID_HANDLE);
  CHECK(lock_as(env, &low, owner.handle, mutex + 2) == EXPECT_INVALID_ADDRESS);
  CHECK(lock_as(env, &low, owner.handle, 0) == EXPECT_INVALID_CURRENT_MEMORY);
  CHECK(unlock_as(env, low.thread, mutex + 1) == EXPECT_INVALID_ADDRESS);
  CHECK(unlock_as(env, low.thread, env->emu.process.entry_point) == EXPECT_INVALID_CURRENT_MEMORY);
  CHECK(low.thread->run_state == THREAD_RUNNABLE);
  reload(env);
}

/* --- Condition variables --- */

static uint32_t cv_wait_as(Test_Env *env, Worker *w, uint64_t mutex, uint64_t key,
                           uint64_t timeout) {
  CPU_Register_File *r = regs(env, w->thread);
  r->x[0] = mutex;
  r->x[1] = key;
  r->x[2] = w->handle;
  r->x[3] = timeout;
  return svc_as(env, w->thread, SVC_WAIT_PROCESS_WIDE_KEY);
}

static void cv_signal_as(Test_Env *env, Guest_Thread *t, uint64_t key, int32_t count) {
  regs(env, t)->x[0] = key;
  regs(env, t)->x[1] = (uint32_t)count;
  regs(env, t)->x[2] = UNTOUCHED;
  (void)svc_as(env, t, SVC_SIGNAL_PROCESS_WIDE_KEY);
}

static void test_condvar(Test_Env *env) {
  Worker a = spawn(env, 40);
  Worker b = spawn(env, 40);
  Worker c = spawn(env, 30);
  const uint64_t mutex = env->scratch;
  const uint64_t key = env->scratch + 8;

  /* Wait: the mutex is released, the key says "waiters", A blocks. */
  write_word(env, mutex, a.handle);
  write_word(env, key, 0);
  CHECK(cv_wait_as(env, &a, mutex, key, NO_TIMEOUT) == (uint32_t)mutex); /* W0 not yet written */
  CHECK(a.thread->run_state == THREAD_WAITING);
  CHECK(read_word(env, mutex) == 0 && read_word(env, key) == 1);
  /* Signal with the mutex free: A takes it and runs; the key empties. */
  cv_signal_as(env, b.thread, key, 1);
  CHECK(a.thread->run_state == THREAD_RUNNABLE && regs(env, a.thread)->x[0] == 0);
  CHECK(read_word(env, mutex) == a.handle && read_word(env, key) == 0);
  CHECK(regs(env, b.thread)->x[0] == key); /* SignalProcessWideKey writes nothing */

  /* Releasing the mutex on wait hands it to a waiter. */
  write_word(env, mutex, a.handle | WAITERS);
  (void)lock_as(env, &c, a.handle, mutex);
  CHECK(c.thread->run_state == THREAD_WAITING);
  (void)cv_wait_as(env, &a, mutex, key, NO_TIMEOUT);
  CHECK(c.thread->run_state == THREAD_RUNNABLE && read_word(env, mutex) == c.handle);

  /* Count 1 of two waiters, best first; the key keeps saying "waiters". */
  (void)cv_wait_as(env, &c, mutex, key, NO_TIMEOUT); /* C releases; A and C wait */
  CHECK(read_word(env, mutex) == 0);
  write_word(env, mutex, b.handle); /* B holds the mutex now */
  cv_signal_as(env, b.thread, key, 1);
  /* C (30) goes first; the mutex is held, so C now waits for it. */
  CHECK(c.thread->run_state == THREAD_WAITING && c.thread->sync_wait == THREAD_SYNC_MUTEX);
  CHECK(read_word(env, mutex) == (b.handle | WAITERS) && read_word(env, key) == 1);
  CHECK(a.thread->sync_wait == THREAD_SYNC_CONDVAR);
  /* Count <= 0: all of them. */
  cv_signal_as(env, b.thread, key, -1);
  CHECK(a.thread->sync_wait == THREAD_SYNC_MUTEX && read_word(env, key) == 0);
  CHECK(unlock_as(env, b.thread, mutex) == 0);
  CHECK(c.thread->run_state == THREAD_RUNNABLE && read_word(env, mutex) == (c.handle | WAITERS));
  CHECK(unlock_as(env, c.thread, mutex) == 0);
  CHECK(a.thread->run_state == THREAD_RUNNABLE && read_word(env, mutex) == a.handle);
  CHECK(regs(env, a.thread)->x[0] == 0);

  /* A timeout: TimedOut, and the mutex stays released. */
  CHECK(cv_wait_as(env, &a, mutex, key, 0) == EXPECT_TIMED_OUT);
  CHECK(read_word(env, mutex) == 0 && a.thread->run_state == THREAD_RUNNABLE);
  write_word(env, mutex, a.handle);
  (void)cv_wait_as(env, &a, mutex, key, ONE_MS);
  run_until_runnable(env, a.thread);
  CHECK(regs(env, a.thread)->x[0] == EXPECT_TIMED_OUT && read_word(env, mutex) == 0);
  CHECK(a.thread->sync_wait == THREAD_SYNC_NONE);

  /* Once it waits for the mutex, the condvar timeout no longer applies. */
  write_word(env, mutex, a.handle);
  (void)cv_wait_as(env, &a, mutex, key, ONE_MS);
  write_word(env, mutex, b.handle);
  cv_signal_as(env, b.thread, key, 1);
  for (int round = 0; round < MAX_ROUNDS; round++) scheduler_tick(&env->emu.scheduler);
  CHECK(a.thread->run_state == THREAD_WAITING && a.thread->sync_wait == THREAD_SYNC_MUTEX);
  CHECK(unlock_as(env, b.thread, mutex) == 0);
  CHECK(a.thread->run_state == THREAD_RUNNABLE && regs(env, a.thread)->x[0] == 0);

  /* The mutex word names no thread: InvalidState. */
  write_word(env, mutex, a.handle);
  (void)cv_wait_as(env, &a, mutex, key, NO_TIMEOUT);
  write_word(env, mutex, 0xBADu);
  cv_signal_as(env, b.thread, key, 1);
  CHECK(a.thread->run_state == THREAD_RUNNABLE);
  CHECK(regs(env, a.thread)->x[0] == EXPECT_INVALID_STATE);
  CHECK(read_word(env, mutex) == (0xBADu | WAITERS));

  CHECK(cv_wait_as(env, &a, mutex, key + 2, NO_TIMEOUT) == EXPECT_INVALID_ADDRESS);
  CHECK(cv_wait_as(env, &a, mutex, 0, NO_TIMEOUT) == EXPECT_INVALID_CURRENT_MEMORY);
  CHECK(read_word(env, mutex) == (0xBADu | WAITERS)); /* checked before releasing */
  reload(env);
}

/* A thread that never started and loses its last handle wakes anyone
 * waiting for it. */
static void test_never_started_wakes_waiters(Test_Env *env) {
  Worker a = spawn(env, 40);
  Guest_Thread *m = main_thread(env);
  CPU_Register_File *r = regs(env, m);
  r->x[1] = env->emu.process.entry_point;
  r->x[2] = 0;
  r->x[3] = env->scratch + STACK_BYTES;
  r->x[4] = 40;
  r->x[5] = 0;
  CHECK(svc_as(env, m, SVC_CREATE_THREAD) == 0);
  const uint32_t idle = (uint32_t)r->x[1];
  CHECK(wait_sync(env, a.thread, &idle, 1, NO_TIMEOUT) == UNTOUCHED);
  CHECK(one_handle(env, m, SVC_CLOSE_HANDLE, idle) == 0);
  CHECK(a.thread->run_state == THREAD_RUNNABLE && regs(env, a.thread)->x[0] == 0);
  reload(env);
}

/* ExitProcess ends threads in every kind of wait without completing any:
 * their registers, the mutex word and the condvar key stay as they were. */
static void test_exit_process_ends_waits(Test_Env *env) {
  enum { WAITS = 5 };
  const uint64_t mutex = env->scratch;
  const uint64_t key = env->scratch + 4;
  Worker caller = spawn(env, 40);
  Worker w[WAITS];
  for (int i = 0; i < WAITS; i++) w[i] = spawn(env, 40);
  const Event_Handles e = create_event(env);

  (void)cv_wait_as(env, &w[0], mutex, key, NO_TIMEOUT);
  (void)cv_wait_as(env, &w[1], mutex, key, ONE_MS);
  write_word(env, mutex, caller.handle | WAITERS);
  (void)lock_as(env, &w[2], caller.handle, mutex);
  (void)wait_sync(env, w[3].thread, &e.readable, 1, ONE_MS);
  /* Joins the caller, whose exit object ExitProcess signals. */
  (void)wait_sync(env, w[4].thread, &caller.handle, 1, NO_TIMEOUT);
  CPU_Register_File before[WAITS];
  for (int i = 0; i < WAITS; i++) {
    CHECK(w[i].thread->run_state == THREAD_WAITING);
    before[i] = *regs(env, w[i].thread);
  }

  (void)svc_as(env, caller.thread, SVC_EXIT_PROCESS);
  const Scheduler_Slice slice = emulator_run_slice(&env->emu, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_STOPPED);
  CHECK(slice.stop_reason == SCHEDULER_STOP_ALL_EXITED);
  CHECK(caller.thread->run_state == THREAD_DEAD && caller.thread->exit_signal.signaled);
  for (int i = 0; i < WAITS; i++) {
    CHECK(w[i].thread->run_state == THREAD_DEAD);
    const CPU_Register_File *after = regs(env, w[i].thread);
    CHECK(memcmp(after->x, before[i].x, sizeof(after->x)) == 0 && after->pc == before[i].pc);
  }
  CHECK(read_word(env, mutex) == (caller.handle | WAITERS) && read_word(env, key) == 1);
  reload(env);
}

int main(void) {
  Fixture_Buffer nca_image = build_program_nca();
  const Byte_Source nca = byte_source_from_memory(nca_image.bytes, nca_image.size);
  Test_Env *env = &g_env;
  CHECK_OK(emulator_create(&env->emu));
  env->emu.deterministic_time = true;
  env->nca = &nca;
  load(env);
  CHECK(env->emu.scheduler.config.wake_handler == hle_on_thread_wake);

  test_events(env);
  test_event_lifetime(env);
  test_wait_synchronization(env);
  test_cancel(env);
  test_mutex(env);
  test_condvar(env);
  test_never_started_wakes_waiters(env);
  test_exit_process_ends_waits(env);

  emulator_destroy(&env->emu);
  fixture_buffer_free(&nca_image);
  printf("[" CHECK_NAME "] all checks passed\n");
  return 0;
}
