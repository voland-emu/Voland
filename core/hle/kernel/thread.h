/**
 * Guest thread objects. See docs/DESIGN.md §7 (one CPU_State per guest
 * thread), §8 (the backend creates and owns the register file) and §12
 * (a thread's TLS block; tpidrro_el0 points at it).
 *
 * Phase 1 scope (§25 "TLS allocation + tpidrro_el0 plumbing"): the
 * object that owns a thread's execution state and TLS block, and the
 * one place that arms `tpidrro_el0`. thread_create is what the Phase 2
 * CreateThread SVC will call once it has validated its arguments against
 * the npdm and resolved the stack; the SVC itself and the handle table
 * entry land with the threading HLE. The scheduler fields of §7's
 * Guest_Thread (run state, affinity, wake deadline, wait list, queue
 * order) are here and belong to scheduler.h: only the scheduler writes
 * them. thread_create leaves a thread CREATED with its affinity mask set
 * to its preferred (ideal) core.
 *
 * Plumbing note: under green threading (§7) "set tpidrro_el0 on every
 * context switch" reduces to "every CPU_State carries its own value":
 * the scheduler switches threads by running a different state, and a
 * JIT-emitted `mrs tpidrro_el0` reads the per-thread state. So the
 * register is written once, here, through the backend's sys-reg
 * interface, and never touched again for the thread's lifetime.
 *
 * The main thread is the one thread not created here: the bootstrap
 * (process.h) allocates its TLS block from the same allocator and
 * process_enter_main_thread arms the emulator's pre-existing CPU_State
 * with the Horizon entry ABI (X1 = handle), which CreateThread threads
 * do not receive. The emulator wraps that state in a Guest_Thread it
 * owns (emulator.c) and hands it to the scheduler like any other.
 *
 * Thread objects (v3.49): a process's threads live in a Thread_Pool,
 * fixed slots so CreateThread never allocates. The main thread is
 * adopted into slot 0 (its storage stays the emulator's); every other
 * thread is created into a slot's own storage. A slot lives while its
 * thread can still run or a handle names it: ExitThread only marks the
 * thread DEAD (its CPU_State is still inside run()), and a DEAD thread
 * whose last handle is closed is reclaimed by the next sweep that is not
 * running it.
 *
 * Stacks are the caller's: CreateThread receives an SP the guest already
 * mapped (its own heap or stack region), so thread_create takes a stack
 * top and maps nothing. This unit performs no guest memory access at
 * all; the TLS block's bytes are the allocator's (tls.h) and the IPC
 * layer's, both through vmm (rule 3).
 */
#ifndef SWITCH_HLE_KERNEL_THREAD_H
#define SWITCH_HLE_KERNEL_THREAD_H

#include <stdint.h>

#include "common/result.h"
#include "common/vmm.h"
#include "cpu/cpu.h"
#include "hle/hle.h"
#include "hle/kernel/tls.h"
#include "hle/kernel/wait_object.h"

/* Horizon priority range, 0 highest .. 63 lowest. npdm.h bounds the
 * subset a title may use; the SVC enforces that, this unit enforces only
 * the architectural range. */
#define THREAD_PRIORITY_HIGHEST ((uint32_t)0)
#define THREAD_PRIORITY_LOWEST ((uint32_t)63)
/* Cores 0..2 run applications; core 3 is the system core (§7). */
#define THREAD_CORE_COUNT ((uint32_t)4)
/* AArch64 procedure call standard: SP is 16-byte aligned at entry. */
#define THREAD_STACK_ALIGN ((uint64_t)16)

/* A thread waits on at most this many objects at once (Horizon's
 * WaitSynchronization limit). */
#define THREAD_MAX_WAIT_OBJECTS 64u

/* §7 run states. "Running" is not a state: a core's current thread is
 * the scheduler's (scheduler.h), and is RUNNABLE. */
typedef enum Thread_Run_State {
  THREAD_CREATED = 0, /* not yet started; never picked */
  THREAD_RUNNABLE,
  THREAD_WAITING,     /* on wait objects, optionally until wake_at_vt */
  THREAD_SLEEPING,    /* until wake_at_vt */
  THREAD_DEAD,
} Thread_Run_State;

/* How the thread's last wait ended. */
typedef enum Thread_Wait_Status {
  THREAD_WAIT_NONE = 0,
  THREAD_WAIT_SIGNALED,  /* wait_index names the object; also an explicit wake */
  THREAD_WAIT_TIMED_OUT, /* the deadline passed first; also a finished sleep */
  THREAD_WAIT_CANCELLED, /* scheduler_wake_thread with this status (CancelSynchronization) */
} Thread_Wait_Status;

/* What a WAITING thread is blocked in, for the SVC layer (svc_sync.h):
 * it decides which registers the wake writes. A sleep is not a wait. */
typedef enum Thread_Sync_Wait {
  THREAD_SYNC_NONE = 0,
  THREAD_SYNC_WAIT_SYNCHRONIZATION, /* WaitSynchronization */
  THREAD_SYNC_MUTEX,                /* ArbitrateLock, or a signaled condvar waiter */
  THREAD_SYNC_CONDVAR,              /* WaitProcessWideKeyAtomic */
} Thread_Sync_Wait;

/* What every thread needs from the process it belongs to. Borrowed
 * pointers; all outlive the threads. */
typedef struct Thread_Env {
  const CPU_Backend *backend;
  VMM_Context *vmm;
  TLS_Allocator *tls;
  HLE_Context *hle; /* the state's SVC/undefined handlers dispatch here */
} Thread_Env;

typedef struct Thread_Create_Params {
  uint64_t entry_point;    /* PC */
  uint64_t argument;       /* X0 */
  uint64_t stack_top;      /* SP; caller-mapped, THREAD_STACK_ALIGN-aligned */
  uint32_t priority;       /* THREAD_PRIORITY_HIGHEST .. THREAD_PRIORITY_LOWEST */
  uint32_t preferred_core; /* < THREAD_CORE_COUNT */
} Thread_Create_Params;

typedef struct Guest_Thread {
  CPU_State *cpu_state; /* owned; created by env->backend */
  uint64_t tls_gva;     /* owned TLS block (tls.h); tpidrro_el0 == this */
  uint64_t entry_point;
  uint64_t stack_top;
  uint32_t priority;
  uint32_t preferred_core; /* Horizon's ideal core */

  /* Scheduler fields (§7; written only by scheduler.c). */
  uint64_t affinity_mask;  /* cores it may run on; bit n = core n */
  uint32_t assigned_core;  /* the core whose queue it is on */
  uint32_t current_core;   /* core it last ran on (GetCurrentProcessorNumber) */
  Thread_Run_State run_state;
  uint64_t wake_at_vt;     /* deadline in virtual-time cycles; UINT64_MAX = none */
  struct Wait_Object *waiting_on[THREAD_MAX_WAIT_OBJECTS];
  uint32_t wait_count;
  Thread_Wait_Status wait_status;
  uint32_t wait_index;     /* valid when wait_status == THREAD_WAIT_SIGNALED */
  uint64_t queue_seq;      /* order within a priority: lower runs first */
  uint64_t last_round;     /* scheduler round it last ran in (0 = never) */
  uint64_t clock_vt;       /* its virtual-time clock when it last stopped: a thread's
                            * CNTVCT_EL0 never goes back, even across cores */

  /* Kernel object fields (v3.49; written by the thread pool and the
   * threading SVCs). */
  uint64_t thread_id;      /* GetThreadId; unique within the pool's life, never 0 */
  Wait_Object exit_signal; /* signaled when the thread exits */

  /* Synchronization fields (v3.50; written by svc_sync.c). A mutex
   * waiter waits behind `sync_owner` on the word at `sync_addr`; a
   * condvar waiter on the key at `sync_key`, holding `sync_addr`'s
   * mutex until it waits. `sync_tag` is the value the mutex word takes
   * when the mutex passes to this thread. Equal-priority waiters are
   * woken in `sync_seq` order. */
  Thread_Sync_Wait sync_wait;
  uint64_t sync_addr;
  uint64_t sync_key;
  uint32_t sync_tag;
  const struct Guest_Thread *sync_owner; /* compared, never dereferenced */
  uint64_t sync_seq;
  uint32_t sync_result; /* the Result a mutex or condvar wake writes to W0 */
  bool cancel_pending; /* CancelSynchronization before the next WaitSynchronization */
} Guest_Thread;

/* Allocates a TLS block, creates a CPU_State bound to env->vmm with the
 * HLE SVC/undefined handlers installed (hle.h), and arms the start
 * state: X0 = argument, every other X register 0, SP = stack_top, PC =
 * entry_point, PSTATE = 0, tpidrro_el0 = the TLS block. The thread is
 * ready for backend->run() but nothing runs it until the Phase 2
 * scheduler.
 *   RESULT_INVALID_ARGUMENT NULL; priority or core out of range;
 *                           stack_top not THREAD_STACK_ALIGN-aligned
 *   RESULT_OUT_OF_MEMORY    no TLS block (tls.h) or the backend could
 *                           not create a state; nothing is left allocated */
Error thread_create(const Thread_Env *env, const Thread_Create_Params *params,
                    Guest_Thread *out);

/* Destroys the state and frees the TLS block; zeroes `thread`. Safe on a
 * zeroed Guest_Thread. */
void thread_destroy(const Thread_Env *env, Guest_Thread *thread);

/* ------------------------------------------------------------------ */
/* Thread pool                                                          */
/* ------------------------------------------------------------------ */

/* Threads per process. Equal to the scheduler's table (scheduler.h
 * SCHEDULER_MAX_THREADS), which static-asserts it. */
#define THREAD_POOL_CAPACITY 128u
#define THREAD_POOL_NO_SLOT ((uint32_t)0xFFFFFFFF)
#define THREAD_ID_FIRST ((uint64_t)1)

typedef struct Thread_Pool_Slot {
  Guest_Thread *thread;  /* &storage, or the adopted thread; NULL when free */
  Guest_Thread storage;  /* stays zeroed for an adopted thread */
  uint32_t handle_refs;  /* open handles naming this slot */
} Thread_Pool_Slot;

typedef struct Thread_Pool {
  Thread_Pool_Slot slots[THREAD_POOL_CAPACITY];
  uint64_t next_thread_id;
} Thread_Pool;

/* Empties the pool without destroying anything (a fresh pool). */
void thread_pool_init(Thread_Pool *pool);

/* Takes `thread` (owned elsewhere, e.g. the emulator's main thread) into
 * the lowest free slot and gives it the next thread id.
 *   RESULT_INVALID_ARGUMENT NULL
 *   RESULT_OUT_OF_MEMORY    no free slot */
Error thread_pool_adopt(Thread_Pool *pool, Guest_Thread *thread, uint32_t *out_slot);

/* thread_create into the lowest free slot's storage, with the next
 * thread id. On failure the slot stays free.
 *   RESULT_OUT_OF_MEMORY    no free slot (the SVC reports OutOfResource)
 *   anything thread_create returns */
Error thread_pool_create(Thread_Pool *pool, const Thread_Env *env,
                         const Thread_Create_Params *params, uint32_t *out_slot);

/* The thread in `slot`; NULL if out of range or free. */
Guest_Thread *thread_pool_get(Thread_Pool *pool, uint32_t slot);
/* The slot holding `thread`; THREAD_POOL_NO_SLOT if none. */
uint32_t thread_pool_slot_of(const Thread_Pool *pool, const Guest_Thread *thread);

/* A handle to `slot` was opened / closed. Closing never frees: see
 * thread_pool_sweep. */
void thread_pool_ref(Thread_Pool *pool, uint32_t slot);
void thread_pool_unref(Thread_Pool *pool, uint32_t slot);

/* Reclaims every slot whose thread is DEAD with no handle left, except
 * `running` (the thread inside run() now, or NULL): created threads are
 * thread_destroy'd, adopted ones just released. Returns how many. */
uint32_t thread_pool_sweep(Thread_Pool *pool, const Thread_Env *env, const Guest_Thread *running);

/* Program unload: destroys every created thread and releases every slot,
 * whatever its state; the pool is fresh afterwards. */
void thread_pool_reset(Thread_Pool *pool, const Thread_Env *env);

#endif /* SWITCH_HLE_KERNEL_THREAD_H */
