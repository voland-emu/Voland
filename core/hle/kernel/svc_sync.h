/**
 * Synchronization SVCs (DESIGN.md §7, §12; v3.50, Thread-2): events,
 * WaitSynchronization and CancelSynchronization, and the mutex and
 * condition-variable arbitration libnx's Mutex and CondVar are built on.
 *
 * Register ABI (libnx svc.s; W0 is the Result, out values from W1 up):
 *
 *   0x11 SignalEvent        in: W0 writable event handle      out: W0
 *   0x12 ClearEvent         in: W0 either event handle        out: W0
 *   0x17 ResetSignal        in: W0 readable event handle      out: W0
 *   0x18 WaitSynchronization  in: X1 handle array (guest), W2 count
 *                           (0..64), X3 timeout ns (s64; negative: none)
 *                           out: W0, W1 index of the handle that fired
 *   0x19 CancelSynchronization  in: W0 thread handle          out: W0
 *   0x1A ArbitrateLock      in: W0 owner handle, X1 mutex address,
 *                           W2 the caller's tag               out: W0
 *   0x1B ArbitrateUnlock    in: X0 mutex address              out: W0
 *   0x1C WaitProcessWideKeyAtomic  in: X0 mutex address, X1 condvar key
 *                           address, W2 tag, X3 timeout ns    out: W0
 *   0x1D SignalProcessWideKey  in: X0 key address, W1 count (s32; <= 0
 *                           all)                              out: none
 *   0x45 CreateEvent        out: W0, W1 writable handle, W2 readable handle
 *
 * Blocking. An SVC that blocks returns with the thread WAITING; its
 * Result is written when it wakes, by hle_on_thread_wake (installed as
 * the scheduler's wake handler): Success (and the index, for
 * WaitSynchronization), HLE_RESULT_TIMED_OUT or HLE_RESULT_CANCELLED.
 *
 * Waitable: a readable event (signaled until cleared) and a thread
 * (signaled once it has exited). Any other handle is
 * HLE_RESULT_INVALID_HANDLE; a count over 64 HLE_RESULT_OUT_OF_RANGE; an
 * unreadable handle array HLE_RESULT_INVALID_USER_BUFFER. A cancel aimed
 * at a thread that is not in WaitSynchronization is kept, and its next
 * WaitSynchronization that would block returns HLE_RESULT_CANCELLED
 * instead; one that finds a signaled object, or polls, leaves it pending.
 *
 * Mutex word (libnx): 0 when free, else the owner's tag, with
 * SVC_SYNC_MUTEX_WAITERS set while threads wait. ArbitrateLock returns at
 * once if the word is no longer owner | WAITERS; otherwise the caller
 * waits behind the owner (HLE_RESULT_INVALID_HANDLE if the handle, which
 * may not be the pseudo-handle, names no thread). ArbitrateUnlock hands the mutex to the
 * caller's highest-priority waiter on that address (earliest among
 * equals): the word becomes its tag, with WAITERS if others still wait
 * (they now wait behind it), else 0 when nobody waits.
 * WaitProcessWideKeyAtomic releases the mutex the same way, writes 1 to
 * the key, and waits; a timeout returns TIMED_OUT without the mutex.
 * SignalProcessWideKey wakes up to `count` key waiters, best first: each
 * takes the mutex if its word is 0, else sets WAITERS and waits behind
 * the owner the word names (HLE_RESULT_INVALID_STATE if it names no
 * thread). When no waiter is left on the key, the key word becomes 0.
 * Addresses: not 4-byte aligned is HLE_RESULT_INVALID_POINTER (Horizon's
 * InvalidAddress); unreadable or unwritable is
 * HLE_RESULT_INVALID_MEMORY_STATE (InvalidCurrentMemory). All access goes
 * through vmm.
 *
 * Not modelled: priority inheritance (a mutex owner is not boosted by a
 * higher-priority waiter); WaitForAddress / SignalToAddress (0x34/0x35);
 * waiting on any object but events and threads.
 */
#ifndef SWITCH_HLE_KERNEL_SVC_SYNC_H
#define SWITCH_HLE_KERNEL_SVC_SYNC_H

#include "cpu/cpu.h"
#include "hle/hle.h"

#define SVC_SYNC_MUTEX_WAITERS ((uint32_t)0x40000000)

struct Scheduler;
struct Guest_Thread;

void hle_svc_signal_event(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_clear_event(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_reset_signal(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_wait_synchronization(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_cancel_synchronization(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_arbitrate_lock(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_arbitrate_unlock(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_wait_process_wide_key_atomic(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_signal_process_wide_key(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_create_event(HLE_Context *context, CPU_State *cpu_state);

/* Scheduler_Wake_Handler; userdata is the HLE_Context. Writes the Result
 * of the SVC the thread blocked in (see "Blocking"). */
void hle_on_thread_wake(struct Scheduler *sched, struct Guest_Thread *thread, void *userdata);

/* For services: signal / clear the event in Event_Pool slot `slot`.
 * False if it is not open. */
bool hle_event_signal(HLE_Context *context, uint32_t slot);
bool hle_event_clear(HLE_Context *context, uint32_t slot);

/* Frees every CLOSED event no thread waits on (event.h). */
void svc_sync_sweep_events(HLE_Context *context);

#endif /* SWITCH_HLE_KERNEL_SVC_SYNC_H */
