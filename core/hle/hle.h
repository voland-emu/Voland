/**
 * HLE dispatcher. See docs/DESIGN.md section 12 for the priority list and
 * the dispatch table this file's switch mirrors.
 *
 * The dispatcher:
 *   - owns an HLE_Context: the active CPU backend vtable plus the shared
 *     state every SVC handler needs (the softmmu, the loaded process, the
 *     guest physical page allocator) - the same "environment bundle" shape
 *     as Thread_Env (thread.h), so handlers stay plain functions over data
 *     they don't own.
 *   - intercepts every SVC via the CPU backend's svc handler
 *   - for an SVC with a real handler (svc_memory.h and friends as they
 *     land), dispatches to it; for everything else, logs the syscall id and
 *     writes HLE_RESULT_NOT_IMPLEMENTED back into X0 (§12 unimplemented-
 *     surface policy)
 *
 * `vmm`/`process`/`pages` are pointers into the owning Emulator's fields
 * (see emulator.c), stored at hle_context_init() time before the process is
 * necessarily loaded - same pattern as `out->cpu_backend->create(out->vmm,
 * &out->hle)` already relies on elsewhere in emulator_create(). A handler
 * that touches `process` is only ever reached once emulator_load_program()
 * has populated it; nothing here re-checks that at dispatch time, matching
 * how the rest of HLE trusts the caller's lifecycle contract.
 */
#ifndef SWITCH_HLE_HLE_H
#define SWITCH_HLE_HLE_H

#include "common/vmm.h"
#include "cpu/cpu.h"
#include "hle/kernel/event.h"
#include "hle/kernel/handle_table.h"
#include "hle/kernel/ipc.h"
#include "hle/kernel/page_allocator.h"
#include "hle/kernel/process.h"
#include "hle/kernel/shared_memory.h"
#include "hle/kernel/transfer_memory.h"

/* Switch OS result codes (subset relevant to Phase 0). Horizon Result
 * encoding: (description << 9) | module. Module 1 is the kernel - these
 * constants are genuine kernel results, e.g. 0xE401 = (114 << 9) | 1.
 * Service-specific results use their own module (§12). */
#define HLE_RESULT_SUCCESS 0x00000000u
/* Every value below is (description << 9) | 1 for the named libnx
 * result.h KernelError_* description, checked when the IPC SVCs became
 * the first code to return NOT_IMPLEMENTED/NOT_FOUND from a guest-visible
 * path: NOT_IMPLEMENTED was 0xF601 (that is ConnectionClosed=123),
 * NOT_FOUND 0xE002 and ALREADY_EXISTS 0xFA02 (both module 2, FS). */
#define HLE_RESULT_NOT_IMPLEMENTED 0x4201u /* KernelError_NotImplemented=33 */
#define HLE_RESULT_INVALID_HANDLE 0xE401u
#define HLE_RESULT_INVALID_POINTER 0xCC01u /* KernelError_InvalidAddress=102 */
/* Was 0x1A01 (module=13, not a real kernel description) until the memory
 * SVCs (svc_memory.h) became the first code to actually write this into
 * a guest register - verified against libnx's result.h
 * (KernelError_OutOfMemory=104) and corrected here rather than shipped
 * wrong the first time it became observable. */
#define HLE_RESULT_OUT_OF_MEMORY 0xD001u /* KernelError_OutOfMemory=104 */
#define HLE_RESULT_NOT_FOUND 0xF201u         /* KernelError_NotFound=121 */
#define HLE_RESULT_ALREADY_EXISTS 0xF401u    /* KernelError_AlreadyExists=122 */
/* Added for the IPC SVCs (svc_ipc.h); same libnx result.h source. */
#define HLE_RESULT_OUT_OF_SESSIONS 0x0E01u   /* KernelError_OutOfSessions=7 */
#define HLE_RESULT_OUT_OF_RANGE 0xEE01u      /* KernelError_OutOfRange=119 */
#define HLE_RESULT_CONNECTION_CLOSED 0xF601u /* KernelError_ConnectionClosed=123 */
/* Added for the memory SVCs (svc_memory.h); same libnx result.h source. */
#define HLE_RESULT_INVALID_SIZE 0xCA01u          /* KernelError_InvalidSize=101 */
#define HLE_RESULT_INVALID_MEMORY_STATE 0xD401u  /* KernelError_InvalidMemoryState=106, aka InvalidCurrentMemory */
#define HLE_RESULT_INVALID_MEMORY_RANGE 0xDC01u  /* KernelError_InvalidMemoryRange=110 */
/* Added for the thread SVCs (svc_thread.h, v3.49); same libnx result.h
 * source. */
#define HLE_RESULT_OUT_OF_HANDLES 0xD201u      /* KernelError_OutOfHandles=105 */
#define HLE_RESULT_INVALID_PRIORITY 0xE001u    /* KernelError_InvalidPriority=112 */
#define HLE_RESULT_INVALID_CORE_ID 0xE201u     /* KernelError_InvalidCoreId=113 */
#define HLE_RESULT_INVALID_COMBINATION 0xE801u /* KernelError_InvalidCombination=116 */
#define HLE_RESULT_INVALID_STATE 0xFA01u       /* KernelError_InvalidState=125 */
#define HLE_RESULT_LIMIT_REACHED 0x10801u      /* KernelError_LimitReached=132 */
/* Added for the sync SVCs (svc_sync.h, v3.50); same libnx result.h source. */
#define HLE_RESULT_TIMED_OUT 0xEA01u           /* KernelError_TimedOut=117 */
#define HLE_RESULT_CANCELLED 0xEC01u           /* KernelError_Cancelled=118 */
#define HLE_RESULT_INVALID_USER_BUFFER 0xE601u /* KernelError_InvalidUserBuffer=115, Horizon's InvalidPointer */
/* Added for GetInfo (svc_info.h); same libnx result.h source. */
#define HLE_RESULT_INVALID_ENUM_VALUE 0xF001u  /* KernelError_InvalidEnumValue=120 */
/* Added for CreateTransferMemory (svc_memory.h); same libnx result.h source. */
#define HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION 0xD801u /* KernelError_InvalidMemoryPermissions=108 */

#define HLE_MAKE_RESULT(module, description) \
  ((uint32_t)(((description) << 9) | ((module) & 0x1FF)))

struct Scheduler;   /* hle/kernel/scheduler.h */
struct Thread_Pool; /* hle/kernel/thread.h (which includes this header) */

typedef struct HLE_Context
{
  const CPU_Backend *cpu_backend;
  VMM_Context *vmm;      /* softmmu (§5); the only guest-memory gateway memory SVCs use */
  Process *process;      /* the loaded process (§12); valid once emulator_load_program() has run */
  Page_Allocator *pages; /* guest physical pages (§4), shared with the bootstrap */
  /* Pages for memory that services own and the guest maps (§4 HLE
   * carve-out). Bound by the owner (emulator.c), which also resets it on
   * unload; NULL until then. */
  Page_Allocator *shared_pages;
  /* The process's handle table (handle_table.h, v3.49): every handle
   * the guest holds, whatever it names. Per-process: emptied by
   * hle_context_init and by hle_reset_process_state, which the program
   * unload path must call so one program's handles never reach the
   * next. */
  Handle_Table handles;
  /* Storage for IPC sessions (ipc.h); a session's handle lives in
   * `handles`, which names a slot here. Per-process, like `handles`. */
  IPC_Session_Table sessions;
  /* Kernel events (event.h, v3.50); named from `handles`. Per-process,
   * like `handles`. */
  Event_Pool events;
  /* Transfer memory objects (transfer_memory.h); named from `handles`.
   * Per-process, like `handles`. */
  Transfer_Memory_Pool transfer_memory;
  /* Shared memory objects and where the guest maps them (shared_memory.h);
   * named from `handles`. Per-process, like `handles`. */
  Shared_Memory_Pool shared_memory;
  /* The order equal-priority mutex and condvar waiters are woken in
   * (svc_sync.c); per-process. */
  uint64_t next_sync_seq;
  /* The object ConnectToNamedPort("sm:") binds a new session to - see
   * svc_ipc.c. hle_context_init leaves it unbound (NULL interface); the
   * owner binds it afterwards (emulator.c, to its SM_Context via
   * sm_make_service_object(), sm.h). HLE_Context only stores the
   * Service_Object value, keeping this generic dispatch layer from
   * depending on any one service's header. Not per-process: survives
   * hle_reset_process_state. */
  Service_Object sm_object;
  uint64_t svc_call_count;
  /* The guest thread scheduler (§7), for SVCs that need the calling
   * thread, its core or virtual time. Bound by the owner (emulator.c);
   * NULL until then. */
  struct Scheduler *scheduler;
  /* The process's thread objects (thread.h's Thread_Pool), for the
   * thread SVCs and CloseHandle. Bound by the owner (emulator.c), which
   * also resets it on unload; NULL until then. A pointer rather than a
   * value because thread.h includes this header. */
  struct Thread_Pool *threads;
} HLE_Context;

void hle_context_init(HLE_Context *context, const CPU_Backend *backend,
                      VMM_Context *vmm, Process *process, Page_Allocator *pages);

/* Drops every per-process HLE object held here (the handle table, the
 * session storage, the events, the transfer memory and the shared memory,
 * unmapping what the guest still has mapped; the owner resets the thread
 * pool itself).
 * Called on program unload; the next program starts with no handles.
 *
 * Releasing transfer memory gives its source ranges their permission back,
 * so this runs while the process is still mapped: before
 * process_teardown(), which can only free heap pages it can read. */
void hle_reset_process_state(HLE_Context *context);

/* CPU_SVC_Handler-compatible entry point. `swi` is the SVC instruction's
 * immediate - the actual Horizon syscall id. It is NOT in X8; that is the
 * Linux ARM64 convention and does not apply here (§12). */
void hle_on_svc(CPU_State *cpu_state, uint32_t swi, void *userdata);

/* CPU_Undefined_Handler-compatible entry point. */
void hle_on_undefined(CPU_State *cpu_state, uint32_t instruction, void *userdata);

#endif /* SWITCH_HLE_HLE_H */
