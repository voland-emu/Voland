/**
 * Thread SVCs and CloseHandle (DESIGN.md §7, §12; v3.49, Phase 2 §25
 * "Threading + sync HLE", first slice). Thread objects live in the
 * emulator's Thread_Pool (thread.h, HLE_Context::threads); the guest
 * names them through the process handle table (handle_table.h,
 * HLE_Context::handles). Waiting on a thread, events, mutexes and
 * condition variables are the second slice.
 *
 * Register ABI (libnx svc.s: W0 is the Result, out values come back from
 * W1 up; an out-pointer parameter is never sent to the kernel):
 *
 *   0x07 ExitProcess    (no arguments; does not return)
 *   0x08 CreateThread   in:  X1 entry, X2 argument, X3 stack top,
 *                            W4 priority, W5 core (s32; -2 = the
 *                            process's default core, its main thread's)
 *                       out: W0, W1 = handle
 *   0x09 StartThread    in:  W0 handle               out: W0
 *   0x0A ExitThread     (does not return)
 *   0x0B SleepThread    in:  X0 ns (s64)             out: none (void)
 *                            ns > 0 sleeps; 0, -1, -2 are the yields
 *                            without migration, with migration, and to
 *                            any thread (scheduler.h); other negatives
 *                            do nothing.
 *   0x0C GetThreadPriority  in: W1 handle            out: W0, W1 priority
 *   0x0D SetThreadPriority  in: W0 handle, W1 priority      out: W0
 *   0x0E GetThreadCoreMask  in: W2 handle   out: W0, W1 core (s32), X2 mask
 *   0x0F SetThreadCoreMask  in: W0 handle, W1 core (s32), X2 mask  out: W0
 *   0x10 GetCurrentProcessorNumber                   out: W0 core
 *   0x16 CloseHandle    in:  W0 handle               out: W0
 *                            Any kind. Closing transfer memory gives its
 *                            source range back (svc_memory.h).
 *   0x25 GetThreadId    in:  W1 handle               out: W0, X1 id
 *
 * Handles: every handle argument above may be the pseudo-handle
 * HANDLE_PSEUDO_CURRENT_THREAD (0xFFFF8000), meaning the caller, except
 * CloseHandle's, where a pseudo-handle is HLE_RESULT_INVALID_HANDLE. A
 * handle that is not an open thread handle is HLE_RESULT_INVALID_HANDLE.
 *
 * Checks, in Horizon's order:
 *   - priority outside the process's npdm range (highest_priority ..
 *     lowest_priority; 0..63 with no thread-info descriptor):
 *     HLE_RESULT_INVALID_PRIORITY;
 *   - a core outside the process's cores (the scheduler's core mask):
 *     HLE_RESULT_INVALID_CORE_ID;
 *   - SetThreadCoreMask: core -2 means the process's default core with a
 *     mask of that core alone; -3 keeps the thread's preferred core,
 *     which the new mask must still hold; -1 ("don't care") has no equivalent in the scheduler, which always needs a
 *     preferred core, and takes the mask's lowest core. Any other
 *     negative core is HLE_RESULT_INVALID_CORE_ID; an empty mask, or a
 *     core outside its mask, HLE_RESULT_INVALID_COMBINATION;
 *   - CreateThread: a stack top that is not 16-byte aligned is
 *     HLE_RESULT_INVALID_POINTER (a Voland check: thread.h requires it);
 *     no free thread slot is HLE_RESULT_LIMIT_REACHED, no free handle
 *     HLE_RESULT_OUT_OF_HANDLES, and nothing stays allocated;
 *   - StartThread on a thread that is not CREATED: HLE_RESULT_INVALID_STATE.
 *
 * Lifetime: ExitThread marks the caller DEAD, unregisters it from the
 * scheduler and signals its exit object. Its pool slot is reclaimed only
 * once it is DEAD, no handle names it and it is not the thread running
 * now (thread_pool_sweep), checked on CreateThread and CloseHandle;
 * closing the handle of a thread that is still running leaves it running.
 * A thread that was never started goes with its last handle: nothing
 * could start it any more.
 *
 * ExitProcess ends every thread of the process, started or not, blocked
 * or not. No blocked SVC completes: no register, mutex word or condvar
 * key is written. Every thread's exit object is then marked signaled, as
 * after ExitThread. Handles and the objects they name stay as they are
 * until the program is unloaded (emulator_unload_program).
 */
#ifndef SWITCH_HLE_KERNEL_SVC_THREAD_H
#define SWITCH_HLE_KERNEL_SVC_THREAD_H

#include "cpu/cpu.h"
#include "hle/hle.h"

/* SleepThread's yield values (libnx: YieldType_*). */
#define SVC_SLEEP_YIELD_NO_MIGRATION ((int64_t)0)
#define SVC_SLEEP_YIELD_WITH_MIGRATION ((int64_t)-1)
#define SVC_SLEEP_YIELD_TO_ANY_THREAD ((int64_t)-2)

/* Core arguments with a special meaning (Horizon's IdealCore* values). */
#define SVC_CORE_DONT_CARE ((int32_t)-1)
#define SVC_CORE_USE_PROCESS_VALUE ((int32_t)-2)
#define SVC_CORE_NO_UPDATE ((int32_t)-3)

/* The thread `handle` names (the current-thread pseudo-handle: the
 * caller); NULL if none. For the other SVC files (svc_sync.c). */
struct Guest_Thread *svc_thread_resolve(HLE_Context *context, uint32_t handle);

/* CloseHandle for any kind: drops the handle and its reference to the
 * object. False if `handle` is not open. */
bool svc_close_handle(HLE_Context *context, uint32_t handle);

void hle_svc_exit_process(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_create_thread(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_start_thread(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_exit_thread(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_sleep_thread(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_get_thread_priority(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_set_thread_priority(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_get_thread_core_mask(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_set_thread_core_mask(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_get_current_processor_number(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_close_handle(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_get_thread_id(HLE_Context *context, CPU_State *cpu_state);

#endif /* SWITCH_HLE_KERNEL_SVC_THREAD_H */
