/**
 * GetInfo (0x29): what a process asks the kernel about itself. See
 * docs/DESIGN.md §12 ("Process bootstrap", step 3): the answers come from
 * the bootstrap's own Address_Space, Process and Thread_Pool, never from a
 * second copy. libnx queries it before main(): virtmemSetup for the
 * regions, __libnx_initheap for the heap size, randomGet for its seed.
 *
 * Register ABI, verified against libnx's svc.s (846b36e); the out-pointer
 * is X0 in the stub's local frame only, as for SetHeapSize (svc_memory.h):
 *
 *   GetInfo  C:   Result(u64* out, u32 type, Handle handle, u64 subtype)
 *            in:  W1 = type, W2 = handle, X3 = subtype
 *            out: W0 = Result, X1 = value (untouched on failure)
 *
 * Checks, in the kernel's order. Queries about a process take a process
 * handle and subtype 0: a nonzero subtype is InvalidCombination, checked
 * first, then anything but a process handle is InvalidHandle. Queries
 * about "the current process" (DebuggerAttached, RandomEntropy) take
 * handle 0, checked first, then the subtype. A type the kernel does not
 * know is InvalidEnumValue.
 *
 * The only process handle is the pseudo-handle 0xFFFF8001: no SVC creates
 * a process object, so the handle table never holds one.
 *
 * Memory accounting. Total is the application pool (§4). Used is what the
 * kernel charges the process: code, committed heap, the main thread's stack
 * and the npdm's system resource. TLS pages are not charged, and Voland
 * takes them from the HLE carve-out's slack above the pool, so
 * total - used is always really allocatable. The page allocator's
 * used_bytes is a high-water mark and is not used here.
 *
 * Deviations and gaps:
 *   - RandomEntropy is expanded from the load call's `aslr_seed`
 *     (process.h): the core never reads a host RNG (§3), so it is only as
 *     random as that seed, and fixed when the seed is 0.
 *   - SystemResourceSizeUsed is 0: Voland's page tables and handles live
 *     outside guest RAM.
 *   - FreeThreadCount counts free Thread_Pool slots; there is no resource
 *     limit object.
 *   - Known to the kernel but logged and answered NOT_IMPLEMENTED (§12
 *     policy): ResourceLimit, IdleTickCount, UserExceptionContextAddress,
 *     ThreadTickCount, IsSvcPermitted. IoRegionHint and TransferMemoryHint
 *     join them until those objects exist.
 *   - The 23.0.0 types (36 to 38) and types an older kernel dropped are
 *     InvalidEnumValue.
 */
#ifndef SWITCH_HLE_KERNEL_SVC_INFO_H
#define SWITCH_HLE_KERNEL_SVC_INFO_H

#include "cpu/cpu.h"
#include "hle/hle.h"

/* libnx svc.h InfoType. */
typedef enum HLE_Info_Type {
  HLE_INFO_CORE_MASK = 0,
  HLE_INFO_PRIORITY_MASK = 1,
  HLE_INFO_ALIAS_REGION_ADDRESS = 2,
  HLE_INFO_ALIAS_REGION_SIZE = 3,
  HLE_INFO_HEAP_REGION_ADDRESS = 4,
  HLE_INFO_HEAP_REGION_SIZE = 5,
  HLE_INFO_TOTAL_MEMORY_SIZE = 6,
  HLE_INFO_USED_MEMORY_SIZE = 7,
  HLE_INFO_DEBUGGER_ATTACHED = 8,
  HLE_INFO_RESOURCE_LIMIT = 9,
  HLE_INFO_IDLE_TICK_COUNT = 10,
  HLE_INFO_RANDOM_ENTROPY = 11,
  HLE_INFO_ASLR_REGION_ADDRESS = 12,
  HLE_INFO_ASLR_REGION_SIZE = 13,
  HLE_INFO_STACK_REGION_ADDRESS = 14,
  HLE_INFO_STACK_REGION_SIZE = 15,
  HLE_INFO_SYSTEM_RESOURCE_SIZE_TOTAL = 16,
  HLE_INFO_SYSTEM_RESOURCE_SIZE_USED = 17,
  HLE_INFO_PROGRAM_ID = 18,
  HLE_INFO_USER_EXCEPTION_CONTEXT_ADDRESS = 20,
  HLE_INFO_TOTAL_NON_SYSTEM_MEMORY_SIZE = 21,
  HLE_INFO_USED_NON_SYSTEM_MEMORY_SIZE = 22,
  HLE_INFO_IS_APPLICATION = 23,
  HLE_INFO_FREE_THREAD_COUNT = 24,
  HLE_INFO_THREAD_TICK_COUNT = 25,
  HLE_INFO_IS_SVC_PERMITTED = 26,
  HLE_INFO_IO_REGION_HINT = 27,
  HLE_INFO_ALIAS_REGION_EXTRA_SIZE = 28,
  HLE_INFO_TRANSFER_MEMORY_HINT = 34,
} HLE_Info_Type;

/* Same contract as svc_memory.h's handlers. */
void hle_svc_get_info(HLE_Context *context, CPU_State *cpu_state);

#endif /* SWITCH_HLE_KERNEL_SVC_INFO_H */
