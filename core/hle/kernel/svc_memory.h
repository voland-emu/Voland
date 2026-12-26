/**
 * Memory SVCs: SetHeapSize, SetMemoryPermission, SetMemoryAttribute,
 * MapMemory, UnmapMemory, QueryMemory, CreateTransferMemory, MapSharedMemory
 * and UnmapSharedMemory - a thin layer over vmm (§5), the process's address
 * space (address_space.h) and the guest physical page allocator
 * (page_allocator.h). Phase 1, §25 checkbox 5; §12 priority list item 2.
 *
 * Scope. SetHeapSize, MapMemory, UnmapMemory and QueryMemory are the ones
 * the checkbox and the priority list both name; CreateTransferMemory (0x15)
 * joined them in Phase 3 because libnx's nvInitialize calls it before
 * nvdrv's own Initialize, and the shared memory pair (0x13, 0x14) in Phase 4 for hid and time.
 * MapTransferMemory (0x51) and UnmapTransferMemory (0x52) stay
 * HLE_RESULT_NOT_IMPLEMENTED: they are the receiving process's half, libnx
 * marks them privileged, and Voland's services are not guest processes.
 * SetMemoryPermission (0x02) and SetMemoryAttribute (0x03) also came in
 * Phase 4: libnx calls both before main() in a program linked with RELRO,
 * and the second for memory it shares with the GPU. GetInfo (0x29) is
 * svc_info.h's.
 *
 * Register ABI. Verified against libnx's svc.s/svc.h (the public SDK
 * every homebrew and every game links against - documentation of the
 * kernel's contract, not another emulator's implementation; CLAUDE.md
 * rule 2 is about not copying emulator code, and does not reach reading
 * the platform's own published ABI). §12's dispatch table comment says
 * arguments arrive in W0-W7/X0-X7 in C parameter order; that is NOT
 * uniformly true for these nine - three of them have an out-pointer as
 * their first C parameter, and libnx's raw asm stubs shift the real
 * scalar argument down into the register the pointer would have occupied
 * rather than passing the (meaningless, caller-local) pointer to the
 * kernel at all:
 *
 *   SetHeapSize   C: Result(void** out_addr, u64 size)
 *                 in:  X1 = size (must be a PROCESS_HEAP_SIZE_GRANULE
 *                      (0x200000) multiple - libnx's own doc comment)
 *                 out: W0 = Result, X1 = heap base address
 *                 (X0 is never read by the kernel; libnx's stub only
 *                 uses it locally, to remember where to store X1 after
 *                 the svc returns)
 *
 *   SetMemoryPermission
 *                 C: Result(void* addr, u64 size, u32 perm)
 *                 in:  X0 = addr, X1 = size, W2 = perm (0 none, 1 R, 3 RW)
 *                 out: W0 = Result
 *
 *   SetMemoryAttribute
 *                 C: Result(void* addr, u64 size, u32 mask, u32 attr)
 *                 in:  X0 = addr, X1 = size, W2 = mask, W3 = attr
 *                      (HLE_MEMATTR_*: the bits to change, and to what)
 *                 out: W0 = Result
 *
 *   MapMemory     C: Result(void* dst_addr, void* src_addr, u64 size)
 *                 in:  X0 = dst_addr, X1 = src_addr, X2 = size
 *                 out: W0 = Result
 *
 *   UnmapMemory   C: Result(void* dst_addr, void* src_addr, u64 size)
 *                 in:  X0 = dst_addr, X1 = src_addr, X2 = size
 *                 out: W0 = Result
 *
 *   QueryMemory   C: Result(MemoryInfo* meminfo_ptr, u32* pageinfo, u64 addr)
 *                 in:  X0 = meminfo_ptr (GUEST address; the handler writes
 *                      an HLE_Memory_Info there via vmm_write_block),
 *                      X2 = addr
 *                 out: W0 = Result, W1 = pageinfo (always 0 - Horizon
 *                      reserves it; Voland does the same)
 *                 (X1 is never read by the kernel, same reasoning as
 *                 SetHeapSize's X0)
 *
 *   CreateTransferMemory
 *                 C: Result(Handle* out, void* addr, size_t size, u32 perm)
 *                 in:  X1 = addr, X2 = size, W3 = perm (the access the
 *                      guest KEEPS to its own range: 0 none, 1 R, 3 RW)
 *                 out: W0 = Result, W1 = handle (untouched on failure)
 *                 (X0 is never read by the kernel, same reasoning as
 *                 SetHeapSize's X0)
 *
 *   MapSharedMemory
 *                 C: Result(Handle handle, void* addr, size_t size, u32 perm)
 *                 in:  W0 = handle, X1 = addr, X2 = size, W3 = perm
 *                 out: W0 = Result
 *
 *   UnmapSharedMemory
 *                 C: Result(Handle handle, void* addr, size_t size)
 *                 in:  W0 = handle, X1 = addr, X2 = size
 *                 out: W0 = Result
 *
 * SetMemoryPermission and SetMemoryAttribute (order of checks from the
 * behavior of Atmosphere's open-source kernel). First failure wins, nothing
 * changed on any failure:
 *       addr not page-aligned              HLE_RESULT_INVALID_POINTER
 *       size 0 or not a page multiple      HLE_RESULT_INVALID_SIZE
 *       addr + size wraps                  HLE_RESULT_INVALID_MEMORY_STATE
 *       perm not 0, 1 or 3   (Permission)  HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION
 *       bad mask and attr    (Attribute)   HLE_RESULT_INVALID_COMBINATION
 *       range not eligible (below)         HLE_RESULT_INVALID_MEMORY_STATE
 *   - mask and attr are good if attr has no bit that mask lacks, mask has
 *     none but UNCACHED and PERMISSION_LOCKED, and PERMISSION_LOCKED is in
 *     both or in neither: it can be set, never cleared. A mask of 0 is good
 *     and changes nothing.
 *   - Eligible, for both: wholly inside the committed heap or one module's
 *     data region, every page with the same permission, and no part of it a
 *     MapMemory source or transfer memory. For SetMemoryPermission, also no
 *     attribute on any page: not locked, and not uncached either. To lock,
 *     also not the heap: only module data can be.
 *   - Not eligible, as on Horizon: .text, .rodata, stacks, MapMemory
 *     aliases, TLS and shared memory.
 *   - UNCACHED has no effect but to be reported and to be in the way: guest
 *     memory is coherent with the GPU here.
 *   - A page with any attribute refuses CreateTransferMemory, being a
 *     MapMemory source, and SetHeapSize shrinking across it. So does one
 *     that is not RW. All with HLE_RESULT_INVALID_MEMORY_STATE.
 *   - process_teardown releases the heap whatever its pages' permissions
 *     and attributes are.
 *
 * MapMemory/UnmapMemory semantics (libnx's doc comment on svcMapMemory,
 * corroborated by the switchbrew SVC page): "Mainly used for adding guard
 * pages around stack. Source range gets reprotected to Perm_None (it can
 * no longer be accessed), and MemAttr_IsBorrowed is set in the source
 * MemoryAttribute." Voland's version:
 *   - dst must lie entirely in address_space.stack, every page currently
 *     UNMAPPED.
 *   - src must lie entirely in address_space.heap, every page currently
 *     mapped RW, without attributes, and host-contiguous (vmm_guest_to_host both validates this
 *     and hands back the host pointer this handler recovers src's
 *     guest_pa from - see svc_memory.c; vmm has no "what guest_pa backs
 *     this gva" accessor, and adding one just for this one caller was
 *     rejected in favor of reusing vmm_guest_to_host + layout_get()
 *     ->guest_ram_base, which is public vmm surface already).
 *   - src is vmm_reprotect()'d to VMM_PERM_NONE (still mapped, no longer
 *     accessible - matches "reprotected to Perm_None"); dst is vmm_map()'d
 *     onto the same guest_pa with VMM_PERM_RW (the heap's own permission).
 *   - the pair is recorded in process->heap_borrows so UnmapMemory can
 *     find it and QueryMemory can answer for either half.
 *   - KNOWN SIMPLIFICATION, flagged for review rather than silently
 *     shipped (CLAUDE.md "deviations update the doc"): real Horizon
 *     allows UnmapMemory to release part of a previously mapped range.
 *     Voland's UnmapMemory requires an exact (dst, src, size) match
 *     against a recorded Memory_Borrow and fails RESULT_INVALID_ARGUMENT
 *     otherwise. No title is known to need partial unmap for the guard-
 *     page use case; revisit if one surfaces.
 *
 * CreateTransferMemory semantics (switchbrew SVC page; order of checks
 * from the behavior of Atmosphere's open-source kernel):
 *   - The source range is reprotected to `perm` and locked. Its contents,
 *     its mapping and its physical pages do not change.
 *   - CloseHandle on the handle unlocks it and makes it RW again. RW is
 *     always right: only an RW range can become transfer memory. The bytes
 *     are whatever was last written; nothing is cleared.
 *   - Checks, first failure wins, nothing changed on any failure:
 *       addr not page-aligned              HLE_RESULT_INVALID_POINTER
 *       size 0 or not a page multiple      HLE_RESULT_INVALID_SIZE
 *       addr + size wraps                  HLE_RESULT_INVALID_MEMORY_STATE
 *       perm not 0, 1 or 3                 HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION
 *       TRANSFER_MEMORY_POOL_CAPACITY live HLE_RESULT_LIMIT_REACHED
 *       range not eligible (below)         HLE_RESULT_INVALID_MEMORY_STATE
 *       handle table full                  HLE_RESULT_OUT_OF_HANDLES
 *   - Eligible: every page mapped exactly RW, without attributes, not locked
 *     by another transfer memory, and the range wholly inside the committed heap or
 *     one module's data region (.data + .bss). Those are the ranges Voland
 *     maps whose Horizon memory state allows transfer; stacks, MapMemory
 *     aliases, TLS, .text and .rodata do not. A MapMemory source is
 *     inaccessible and so fails the RW test. Pages need not be physically
 *     contiguous.
 *   - While locked, a range refuses other changes even if perm left it RW:
 *     SetHeapSize shrinking across it and MapMemory with a source that
 *     overlaps it fail with HLE_RESULT_INVALID_MEMORY_STATE.
 *   - The softmmu enforces the permission on HLE too: a service handed a
 *     buffer inside a range created with perm 0 faults on it.
 *   - DEVIATION: Horizon unlocks the range when the LAST reference goes,
 *     and a service that received the handle holds one. Voland services
 *     hold none, so the range is RW again as soon as the guest closes its
 *     handle, even while on hardware the service would still use it. libnx
 *     closes its handle right after nvdrv's Initialize and calls
 *     tmemWaitForPermission(Perm_Rw) only in nvExit; that wait then ends on
 *     its first QueryMemory. Before any service reads or writes memory it
 *     was given this way, the object must count that service's reference:
 *     until then the guest may reuse the range at the same time.
 *
 * MapSharedMemory and UnmapSharedMemory (shared_memory.h; order of checks
 * from the behavior of Atmosphere's open-source kernel). First failure
 * wins, nothing changed on any failure:
 *       addr not page-aligned              HLE_RESULT_INVALID_POINTER
 *       size 0 or not a page multiple      HLE_RESULT_INVALID_SIZE
 *       addr + size wraps                  HLE_RESULT_INVALID_MEMORY_STATE
 *       perm not 1 (R) or 3 (RW)  (Map)    HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION
 *       not a shared memory handle         HLE_RESULT_INVALID_HANDLE
 *       range outside address_space.aslr, or touching the alias or heap
 *         region                           HLE_RESULT_INVALID_MEMORY_RANGE
 *       size not the object's              HLE_RESULT_INVALID_SIZE
 *       perm not the object's     (Map)    HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION
 *       a page already mapped     (Map)    HLE_RESULT_INVALID_MEMORY_STATE
 *       object not mapped at addr (Unmap)  HLE_RESULT_INVALID_MEMORY_STATE
 *       SHARED_MEMORY_MAX_MAPPINGS live    HLE_RESULT_OUT_OF_MEMORY
 *   - A mapping outlives its handle. libnx picks addr at random from the
 *     whole ASLR region, so it can land in the stack or TLS regions: TLS
 *     pages step around it (tls.h), and MapMemory already refuses mapped
 *     pages.
 *   - QueryMemory reports HLE_MEMTYPE_SHARED with attr 0 and the mapping's
 *     permission, in every region.
 *
 * QueryMemory on transfer memory. Inside a locked source range it reports
 * the type the range had before (HLE_MEMTYPE_HEAP or
 * HLE_MEMTYPE_CODE_MUTABLE: Horizon keeps the source's state, and 0x0D and
 * 0x0E are only for the receiver's mapping), attr = HLE_MEMATTR_LOCKED,
 * and the perm the range was created with. addr and size are exactly the
 * source range, and a query beside one stops at its edge: vmm knows only
 * permissions and attributes, and would run a locked RW range into the free heap
 * around it. After CloseHandle the range is ordinary RW memory with
 * attr 0, merged with its neighbors.
 *
 * QueryMemory's HLE_Memory_Info.type - ANOTHER FLAGGED SIMPLIFICATION:
 * Horizon's real MemoryType enum has ~30 values (module code, transfer
 * memory, IPC buffers, kernel stack, ...) covering kernel objects Voland
 * does not model yet. HLE_Memory_Type below reuses Horizon's own numeric
 * encoding for the values Voland CAN currently tell apart (so a title
 * that decodes the raw integer is not lied to for those), derived by
 * which address_space.h region a queried gva falls in, and reports
 * HLE_MEMTYPE_UNMAPPED for anything outside every region. A module's data
 * region is HLE_MEMTYPE_CODE_MUTABLE, its .text and .rodata are
 * HLE_MEMTYPE_CODE_STATIC, so a run never crosses from one into the other.
 * `attr` is what SetMemoryAttribute set, or HLE_MEMATTR_LOCKED on transfer
 * memory: MemAttr_IsBorrowed on a
 * MapMemory source is not modeled (the source's `perm` field alone
 * already tells a title the range is inaccessible, which is the observable
 * behavior that matters most). Extend both when a title's behavior demands more precision.
 */
#ifndef SWITCH_HLE_KERNEL_SVC_MEMORY_H
#define SWITCH_HLE_KERNEL_SVC_MEMORY_H

#include <stdbool.h>
#include <stdint.h>

#include "cpu/cpu.h"
#include "hle/hle.h"

/* Subset of Horizon's MemoryType enum (libnx svc.h) Voland can currently
 * tell apart from address_space.h's region carve-up. Values match
 * Horizon's numbering where a Voland region corresponds 1:1 to a real
 * MemoryType; there is no entry here for a Horizon type Voland cannot
 * yet distinguish. */
typedef enum HLE_Memory_Type {
  HLE_MEMTYPE_UNMAPPED = 0x00,       /* address_space.h: outside every region, or unmapped within one */
  HLE_MEMTYPE_CODE_STATIC = 0x03,    /* address_space.code: .text and .rodata */
  HLE_MEMTYPE_CODE_MUTABLE = 0x04,   /* address_space.code: a module's .data and .bss */
  HLE_MEMTYPE_HEAP = 0x05,           /* address_space.heap, not currently borrowed out */
  HLE_MEMTYPE_SHARED = 0x06,         /* a MapSharedMemory mapping, wherever it is */
  HLE_MEMTYPE_WEIRD_MAPPED_MEM = 0x07, /* address_space.heap, borrowed out via MapMemory (Perm_None) */
  HLE_MEMTYPE_MAPPED_MEMORY = 0x0B, /* address_space.stack, a live MapMemory alias */
  HLE_MEMTYPE_THREAD_LOCAL = 0x0C,  /* address_space.tls_io */
  HLE_MEMTYPE_NORMAL = 0x02,        /* address_space.stack, not a MapMemory alias (plain stack) */
} HLE_Memory_Type;

/* HLE_Memory_Info.attr bit 0: libnx MemAttr_IsBorrowed, switchbrew
 * "Locked". Reported for transfer memory sources only (see above). */
#define HLE_MEMATTR_LOCKED ((uint32_t)1)
/* The two SetMemoryAttribute takes: libnx MemAttr_IsUncached and
 * MemAttr_IsPermissionLocked. */
#define HLE_MEMATTR_UNCACHED ((uint32_t)1 << 3)
#define HLE_MEMATTR_PERMISSION_LOCKED ((uint32_t)1 << 4)

/* Byte-for-byte Horizon's MemoryInfo (libnx svc.h): QueryMemory writes
 * this into guest memory at the caller-supplied address via
 * vmm_write_block, so the layout must match what a title's own struct
 * definition expects. ipc_refcount/device_refcount are always 0 - Voland
 * has no IPC buffers or device mappings yet for this to count. */
typedef struct HLE_Memory_Info {
  uint64_t addr;
  uint64_t size;
  uint32_t type;
  uint32_t attr;
  uint32_t perm;
  uint32_t ipc_refcount;
  uint32_t device_refcount;
  uint32_t padding;
} HLE_Memory_Info;

/* CPU_SVC_Handler-shaped: called from hle_on_svc's dispatch (§12) with the
 * same (context, cpu_state) pair hle_on_svc itself received. Every
 * handler reads its arguments from
 * context->cpu_backend->get_register_file(cpu_state) per the ABI table
 * above and writes its Result to X0 (additional outputs per that table).
 * context and cpu_state are never NULL - hle_on_svc guarantees both, the
 * same contract hle_on_svc itself is held to; context->process is assumed
 * to be the caller's loaded process (§12: only reachable once
 * emulator_load_program() has run). */
void hle_svc_set_heap_size(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_set_memory_permission(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_set_memory_attribute(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_map_memory(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_unmap_memory(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_query_memory(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_create_transfer_memory(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_map_shared_memory(HLE_Context *context, CPU_State *cpu_state);
void hle_svc_unmap_shared_memory(HLE_Context *context, CPU_State *cpu_state);

/* Ends the transfer memory in `slot`: its source range becomes RW again and
 * the slot FREE. For svc_close_handle (svc_thread.c), which has already
 * dropped the handle. False, with nothing changed, if the slot is FREE. */
bool svc_release_transfer_memory(HLE_Context *context, uint32_t slot);

/* svc_release_transfer_memory for every live slot, for
 * hle_reset_process_state. Never touches context->vmm or
 * context->process when no slot is live: hle_context_init runs it, over an
 * emptied pool, before either need exist. */
void svc_release_all_transfer_memory(HLE_Context *context);

/* Unmaps every shared memory mapping and frees every object, for
 * hle_reset_process_state. Same rule for an empty pool. The pages go back
 * when the owner resets context->shared_pages. */
void svc_release_all_shared_memory(HLE_Context *context);

#endif /* SWITCH_HLE_KERNEL_SVC_MEMORY_H */
