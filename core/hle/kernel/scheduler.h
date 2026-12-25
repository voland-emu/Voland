/**
 * Guest thread scheduler. See docs/DESIGN.md §7 ("Virtual cores",
 * "Bounded execution", "Scheduler", "Virtual time") and §6 (the CPU
 * worker driver calls scheduler_run_slice).
 *
 * Green threads on virtual cores. Every guest thread runs inside the one
 * CPU worker; the scheduler models the cores the title's npdm allows, each
 * with its own queue, and runs them one after another within a round:
 *
 *   - A round gives each usable core, in index order, a quantum of
 *     VT_QUANTUM_CYCLES. The core runs its best runnable thread with
 *     backend->run(state, remaining) and continues with its next runnable
 *     thread after an exit that leaves cycles, until the quantum is spent
 *     or nothing on it can run. Then virtual time advances by one quantum:
 *     the cores run in parallel on hardware, so a round costs one quantum,
 *     not the sum of what the cores ran (§7 "Rounds, not sums").
 *   - A core's best thread is the RUNNABLE thread assigned to it with the
 *     lowest priority number, then the lowest queue_seq (first in its
 *     priority's queue). A thread runs on at most one core per round.
 *   - A core with nothing of its own may take a RUNNABLE thread assigned
 *     to another core when the thread's affinity mask allows it and the
 *     thread is not that core's best; the thread is then assigned here.
 *   - Exit reasons: CYCLES_ELAPSED ends the core's quantum; the thread
 *     stays first in its queue and resumes next round. YIELD, WFE and WFI
 *     exit the same way, with cycles left, and also end the quantum (J17
 *     question 6: no CPU_EXIT_YIELD). SVC: the handler already ran; if it
 *     blocked the thread the core picks its next one, else the thread goes
 *     on. FAULT, HALT, BREAKPOINT stop the scheduler (scheduler_run_slice
 *     reports STOPPED) until scheduler_reset.
 *   - Rotation: every SCHEDULER_ROTATION_ROUNDS rounds, on each core, the
 *     first RUNNABLE thread at that core's preemption priority moves to the
 *     back of its priority (Horizon's periodic rotation).
 *
 * Virtual time is one cycle count, `vt`, the start of the current round.
 * Before each run the scheduler sets the state's clock to vt plus what its
 * core has run so far this round (backend set_time_base), so every core's
 * CNTVCT_EL0 lies within one quantum of the others and never goes back.
 * Deadlines (sleeps, wait timeouts) are absolute cycle counts. A thread
 * whose deadline has passed becomes RUNNABLE at the next round start, so
 * a wake is never early and at most one quantum late while cores are busy.
 * When no core has a runnable thread, vt jumps to the earliest deadline
 * (idle skipping). Pacing, unless the scheduler is deterministic: vt never
 * runs more than SCHEDULER_PACING_LEAD_CYCLES (one 1/60 s frame) ahead of
 * the host clock the driver passes in, measured from the first slice or
 * the last scheduler_resume; past that the slice reports IDLE until the
 * host clock catches up. Virtual time never catches up after falling
 * behind. Deterministic mode (tests, golden runs) ignores the host clock.
 *
 * Wait objects: a thread blocks on up to THREAD_MAX_WAIT_OBJECTS of them,
 * optionally with a deadline. wait_object_signal marks an object signaled
 * and wakes every thread waiting on it, each with the index of that object
 * in its own list; the object stays signaled until wait_object_clear, so
 * auto-reset behavior is the caller's. A woken thread resumes at the
 * instruction after its SVC: the scheduler calls the wake handler first,
 * which writes the SVC's results into the thread's registers.
 *
 * Nothing here blocks, allocates, or reads a clock (CLAUDE.md rule 3,
 * §3): threads are the caller's storage, registered by pointer.
 */
#ifndef SWITCH_HLE_KERNEL_SCHEDULER_H
#define SWITCH_HLE_KERNEL_SCHEDULER_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "common/virtual_time.h"
#include "cpu/cpu.h"
#include "hle/kernel/thread.h"

/* One quantum is 1 ms of virtual time (DESIGN.md §7). */
#define VT_CYCLES_PER_MILLISECOND (VT_CPU_HZ / 1000u)
#define VT_QUANTUM_CYCLES VT_CYCLES_PER_MILLISECOND
/* Horizon rotates the threads at a core's preemption priority every 10 ms:
 * priority 59 on the application cores 0-2, 63 on the system core 3. */
#define SCHEDULER_ROTATION_ROUNDS 10u
#define SCHEDULER_PREEMPTION_PRIORITY_APP 59u
#define SCHEDULER_PREEMPTION_PRIORITY_SYSTEM 63u
#define SCHEDULER_SYSTEM_CORE 3u
/* Pacing lead: one 1/60 s frame of virtual time. */
#define SCHEDULER_FRAMES_PER_SECOND 60u
#define SCHEDULER_PACING_LEAD_CYCLES (VT_CPU_HZ / SCHEDULER_FRAMES_PER_SECOND)

#define SCHEDULER_MAX_THREADS THREAD_POOL_CAPACITY /* one entry per pool slot */
#define SCHEDULER_NO_DEADLINE UINT64_MAX
/* scheduler_sleep_current / scheduler_wait_current: no timeout. */
#define SCHEDULER_TIMEOUT_INFINITE UINT64_MAX
/* Scheduler_Slice.timeout_ms when the core waits for the host, not a time. */
#define SCHEDULER_SLICE_WAIT_FOREVER UINT32_MAX

typedef enum Scheduler_Yield {
  SCHEDULER_YIELD_NO_MIGRATION = 0,   /* SleepThread(0): back of its priority */
  SCHEDULER_YIELD_WITH_MIGRATION,     /* SleepThread(-1): ... and to another allowed core with
                                       * nothing better, if there is one */
  SCHEDULER_YIELD_TO_ANY_THREAD,      /* SleepThread(-2): ... and off this core: to the next
                                       * allowed core in index order, if there is one */
} Scheduler_Yield;

typedef enum Scheduler_Slice_Kind {
  SCHEDULER_SLICE_RUNNING = 0, /* slice spent; call again soon */
  SCHEDULER_SLICE_IDLE,        /* nothing can run until timeout_ms or a host wake */
  SCHEDULER_SLICE_STOPPED,     /* a thread stopped the scheduler, or every thread is dead */
} Scheduler_Slice_Kind;

typedef enum Scheduler_Stop_Reason {
  SCHEDULER_STOP_NONE = 0,
  SCHEDULER_STOP_FAULT,       /* CPU_EXIT_FAULT */
  SCHEDULER_STOP_HALT,        /* CPU_EXIT_HALT */
  SCHEDULER_STOP_BREAKPOINT,  /* CPU_EXIT_BREAKPOINT */
  SCHEDULER_STOP_ALL_EXITED,  /* no thread left that is not DEAD */
} Scheduler_Stop_Reason;

typedef struct Scheduler_Slice {
  Scheduler_Slice_Kind kind;
  uint32_t timeout_ms;          /* IDLE: wall time to wait, or SCHEDULER_SLICE_WAIT_FOREVER */
  Scheduler_Stop_Reason stop_reason;
  Guest_Thread *stop_thread;    /* STOPPED by a thread: which one */
} Scheduler_Slice;

struct Scheduler;
/* Called when a WAITING or SLEEPING thread becomes RUNNABLE, before it
 * runs again; wait_status / wait_index say why. */
typedef void (*Scheduler_Wake_Handler)(struct Scheduler *sched, Guest_Thread *thread,
                                       void *userdata);

/* Called before due deadlines are looked at: at the start of every round,
 * and before a slice decides that nothing can run or skips idle time. This
 * is where work finished outside the guest (GPU completions, DESIGN.md §13)
 * signals its wait objects, so it wakes threads in that same round, wins
 * over a timeout due at the same moment, and is never skipped past. May
 * run more than once per round; no thread is current. */
typedef void (*Scheduler_Round_Handler)(struct Scheduler *sched, void *userdata);

/* When the round handler next has something due, in virtual time, or
 * SCHEDULER_NO_DEADLINE (vsync, DESIGN.md §13). Idle skipping stops there as
 * at a thread's deadline, and an idle slice's timeout covers it. */
typedef uint64_t (*Scheduler_Deadline_Handler)(const struct Scheduler *sched, void *userdata);

typedef struct Scheduler_Config {
  const CPU_Backend *backend;
  uint64_t core_mask;            /* usable cores, bit n = core n (npdm min..max core) */
  bool deterministic;            /* ignore the host clock (no pacing) */
  Scheduler_Wake_Handler wake_handler; /* optional */
  void *wake_userdata;
  Scheduler_Round_Handler round_handler; /* optional */
  void *round_userdata; /* both this handler's and deadline_handler's */
  Scheduler_Deadline_Handler deadline_handler; /* optional */
} Scheduler_Config;

typedef struct Scheduler {
  Scheduler_Config config;
  Guest_Thread *threads[SCHEDULER_MAX_THREADS]; /* registered, in registration order */
  uint32_t thread_count;
  uint64_t vt;             /* virtual time: cycles at the start of the current round */
  uint64_t round;          /* rounds run; 0 before the first */
  uint64_t next_seq;       /* queue order source */
  Guest_Thread *current;   /* the thread inside backend->run(), else NULL */
  uint64_t current_base;   /* the clock current's run started at */
  uint32_t current_core;
  uint64_t core_used;      /* cycles the current core has run this round */
  /* A run may overrun its budget by up to one loop body (cpu.h); the
   * overrun is charged to the core's next quantum. */
  uint64_t core_carry[THREAD_CORE_COUNT];
  bool stopped;
  Scheduler_Stop_Reason stop_reason;
  Guest_Thread *stop_thread;
  /* Pacing origin: host_ns and vt at the first slice or the last resume. */
  bool pace_started;
  uint64_t pace_host_ns;
  uint64_t pace_vt;
} Scheduler;

/*   RESULT_INVALID_ARGUMENT NULL; no backend; core_mask names no core
 *                           below THREAD_CORE_COUNT */
Error scheduler_init(Scheduler *sched, const Scheduler_Config *config);
/* Forgets every thread and the stop state; keeps the config; vt restarts
 * at 0. */
void scheduler_reset(Scheduler *sched);

/* Registers a CREATED thread (thread_create, or the emulator's main
 * thread); it is not runnable until scheduler_start_thread. Its affinity
 * mask is narrowed to the usable cores, and its assigned core is its
 * preferred core.
 *   RESULT_INVALID_ARGUMENT NULL; already registered; not CREATED; its
 *                           preferred core is not usable or not in its mask
 *   RESULT_OUT_OF_MEMORY    SCHEDULER_MAX_THREADS registered */
Error scheduler_add_thread(Scheduler *sched, Guest_Thread *thread);
/* CREATED -> RUNNABLE, at the back of its priority.
 *   RESULT_INVALID_ARGUMENT not registered or not CREATED */
Error scheduler_start_thread(Scheduler *sched, Guest_Thread *thread);
/* -> DEAD, and unregistered. Safe on the current thread from inside its
 * SVC: the core moves on when run() returns. */
void scheduler_exit_thread(Scheduler *sched, Guest_Thread *thread);
/* Every registered thread -> DEAD, and unregistered, whatever its state
 * (CREATED, RUNNABLE, WAITING, SLEEPING). Nothing is woken: the wake
 * handler does not run and no wait gets a result. Safe from inside the
 * current thread's SVC: no core finds a thread to run once run() returns,
 * and the next check in scheduler_run_slice stops with
 * SCHEDULER_STOP_ALL_EXITED. */
void scheduler_exit_all(Scheduler *sched);

/* Runs one round (see the file comment). No-op once stopped. */
void scheduler_tick(Scheduler *sched);
/* §6 driver entry: rounds until slice_ms of virtual time has passed, the
 * pacer or an empty schedule makes it IDLE, or it stops. host_now_ns is
 * the driver's monotonic clock; ignored when deterministic. */
Scheduler_Slice scheduler_run_slice(Scheduler *sched, uint32_t slice_ms, uint64_t host_now_ns);
/* After a pause: the next slice restarts the pacing origin. */
void scheduler_resume(Scheduler *sched);

/* For SVC handlers, valid inside backend->run(): the running thread and
 * its core, and that core's virtual time now. NULL / 0 / vt outside. */
Guest_Thread *scheduler_current_thread(const Scheduler *sched);
uint32_t scheduler_current_core(const Scheduler *sched);
uint64_t scheduler_now(const Scheduler *sched);

/* The current thread sleeps for `ns` of virtual time (rounded up to whole
 * cycles); ns 0 is not a sleep (see scheduler_yield_current). */
void scheduler_sleep_current(Scheduler *sched, uint64_t ns);
void scheduler_yield_current(Scheduler *sched, Scheduler_Yield kind);
/* The current thread waits on `objects` (0..THREAD_MAX_WAIT_OBJECTS).
 * Returns the index of the first object already signaled, without
 * blocking; else, with timeout_ns 0, SCHEDULER_WAIT_TIMED_OUT; else
 * SCHEDULER_WAIT_BLOCKED: the thread is WAITING until a signal,
 * scheduler_wake_thread, or timeout_ns (SCHEDULER_TIMEOUT_INFINITE:
 * none). With count 0 (objects may be NULL) only a wake or the timeout
 * ends the wait: the kernel's own queues (mutexes, condition variables)
 * wait this way. SCHEDULER_WAIT_INVALID for no current thread, a bad
 * count, or a NULL object. */
#define SCHEDULER_WAIT_BLOCKED (-1)
#define SCHEDULER_WAIT_TIMED_OUT (-2)
#define SCHEDULER_WAIT_INVALID (-3)
int32_t scheduler_wait_current(Scheduler *sched, Wait_Object *const *objects, uint32_t count,
                               uint64_t timeout_ns);

void wait_object_signal(Scheduler *sched, Wait_Object *object);
/* Ends `thread`'s wait now with `status` (SIGNALED with index 0, or
 * CANCELLED; TIMED_OUT is the deadline's), through the wake handler like
 * any wake. False, nothing changed, if it is not WAITING (a sleep is not
 * a wait) or `status` is NONE. */
bool scheduler_wake_thread(Scheduler *sched, Guest_Thread *thread, Thread_Wait_Status status);
void wait_object_clear(Wait_Object *object);

/* Priority 0..63 and the affinity mask (non-empty within the usable
 * cores, and including the preferred core) of a registered thread. Either
 * one puts the thread at the back of its (new) priority.
 *   RESULT_INVALID_ARGUMENT not registered; out of range */
Error scheduler_set_priority(Scheduler *sched, Guest_Thread *thread, uint32_t priority);
Error scheduler_set_core_mask(Scheduler *sched, Guest_Thread *thread, uint32_t preferred_core,
                              uint64_t affinity_mask);

#endif /* SWITCH_HLE_KERNEL_SCHEDULER_H */
