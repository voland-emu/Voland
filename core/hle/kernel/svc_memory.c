/**
 * Memory SVCs. See svc_memory.h for the register ABI (verified against
 * libnx) and the two flagged simplifications (UnmapMemory exact-range-only,
 * QueryMemory's partial MemoryType/MemoryAttribute fidelity).
 */
#include "hle/kernel/svc_memory.h"

#include "common/assert.h"
#include "common/layout.h"
#include "common/log.h"

#include <stddef.h>
#include <string.h>

static bool ranges_overlap(uint64_t a_base, uint64_t a_size, uint64_t b_base, uint64_t b_size) {
  return a_base < b_base + b_size && b_base < a_base + a_size;
}

/* True if `gva` falls inside the source or destination half of a
 * currently-live svcMapMemory borrow. Used by classify_type() to tell a
 * plain stack/heap page apart from one that is a borrow's other half -
 * something vmm's own perm bits cannot do alone (see below). */
static const Memory_Borrow *find_borrow_by_dst(const Process *process, uint64_t gva) {
  for (uint32_t i = 0; i < process->heap_borrow_count; i++) {
    const Memory_Borrow *b = &process->heap_borrows[i];
    const Address_Region dst_region = {b->dst_base, b->size};
    if (address_region_contains(&dst_region, gva, 1)) return b;
  }
  return NULL;
}

static bool borrow_overlaps_src(const Process *process, uint64_t base, uint64_t size) {
  for (uint32_t i = 0; i < process->heap_borrow_count; i++) {
    const Memory_Borrow *b = &process->heap_borrows[i];
    if (ranges_overlap(base, size, b->src_base, b->size)) return true;
  }
  return false;
}

/* The module data region that holds all of [base, base + size), or NULL. */
static const Address_Region *find_module_data(const Process *process, uint64_t base,
                                              uint64_t size) {
  for (uint32_t i = 0; i < process->module_count; i++) {
    if (address_region_contains(&process->modules[i].data, base, size)) {
      return &process->modules[i].data;
    }
  }
  return NULL;
}

/* Whether [base, base + size) is wholly inside the committed heap or one
 * module's data: what a guest may change, and what may be transferred. */
static bool is_heap_or_data(const Process *process, uint64_t base, uint64_t size) {
  const Address_Region committed_heap = {process->address_space.heap.base, process->heap_size};
  return address_region_contains(&committed_heap, base, size) ||
         find_module_data(process, base, size) != NULL;
}

/* NOTE ON PARTIAL FIDELITY (see svc_memory.h's top comment for the full
 * reasoning): Horizon's real MemoryType has ~30 values; the ones missing
 * here all describe kernel objects (mapped transfer memory, IPC buffers,
 * module code, ...) that no SVC implemented before Phase 5+ can create, so no
 * Phase 1 title can construct a gva that would need one of them - this
 * is a closure argument over what is reachable right now, not a shortcut
 * with a known-broken case. The heap/stack split below is the one place
 * vmm's own state (is_mapped + perms) is NOT enough to answer correctly:
 * a MapMemory dst alias and a plain stack page are both mapped RW, and a
 * MapMemory'd-away heap source and a plain heap page would both read as
 * "mapped" if perms were VMM_PERM_NONE for some other reason (they are
 * not, today, but the borrow table is the honest source of truth rather
 * than perms as a proxy for it). */
static uint32_t classify_type(const HLE_Context *context, uint64_t gva, bool is_mapped) {
  if (!is_mapped) return HLE_MEMTYPE_UNMAPPED;
  if (shared_memory_pool_find_mapping(&context->shared_memory, gva)) return HLE_MEMTYPE_SHARED;
  const Process *process = context->process;
  const Address_Space *as = &process->address_space;
  if (address_region_contains(&as->code, gva, 1)) {
    return find_module_data(process, gva, 1) ? HLE_MEMTYPE_CODE_MUTABLE : HLE_MEMTYPE_CODE_STATIC;
  }
  if (address_region_contains(&as->heap, gva, 1)) {
    return borrow_overlaps_src(process, gva, 1) ? HLE_MEMTYPE_WEIRD_MAPPED_MEM : HLE_MEMTYPE_HEAP;
  }
  if (address_region_contains(&as->stack, gva, 1)) {
    return find_borrow_by_dst(process, gva) ? HLE_MEMTYPE_MAPPED_MEMORY : HLE_MEMTYPE_NORMAL;
  }
  if (address_region_contains(&as->tls_io, gva, 1)) return HLE_MEMTYPE_THREAD_LOCAL;
  /* Falls through for the alias region (nothing maps it until
   * svcMapPhysicalMemory exists) and anything outside every region. */
  return HLE_MEMTYPE_UNMAPPED;
}

static bool vmm_run_covers(const VMM_Region_Info *info, uint64_t gva, uint64_t size) {
  const Address_Region run = {info->base_gva, info->size};
  return address_region_contains(&run, gva, size);
}

/* Every page mapped, RW and without attributes. */
static bool is_plain_memory(const VMM_Context *vmm, uint64_t gva, uint64_t size) {
  VMM_Region_Info info;
  return error_is_ok(vmm_query(vmm, gva, &info)) && info.is_mapped && info.perms == VMM_PERM_RW &&
         info.attributes == VMM_ATTRIBUTE_NONE && vmm_run_covers(&info, gva, size);
}

/* Releases one page's physical backing. Its own borrow scope, not the
 * caller's: vmm's debug borrow cap (VMM_DEBUG_MAX_BORROWS=64, vmm.c)
 * exists to catch a handler that LEAKS borrows, not to size a loop that
 * calls this hundreds of times - scoping tightly here keeps at most one
 * borrow live at a time no matter how many pages the caller walks. */
static void free_one_page(VMM_Context *vmm, Page_Allocator *pages, uint64_t gva) {
  vmm_borrow_scope_begin(vmm);
  void *host_ptr = NULL;
  const Error got = vmm_guest_to_host(vmm, gva, VMM_PAGE_SIZE, VMM_PERM_R, &host_ptr);
  SWITCH_ASSERT_ALWAYS(error_is_ok(got), "free_one_page: heap page not readable");
  const uint64_t guest_pa = (uint64_t)(uintptr_t)host_ptr - layout_get()->guest_ram_base;
  vmm_borrow_scope_end(vmm);
  const Error freed = page_allocator_free(pages, guest_pa, 1);
  SWITCH_ASSERT_ALWAYS(error_is_ok(freed), "free_one_page: page_allocator_free failed");
}

/* Releases the physical pages backing [gva, gva + size), then unmaps the
 * whole range in one call. Every page must currently be mapped and
 * readable (SetHeapSize has checked that the range is plain RW memory, which
 * no live borrow's source is); a violation is an internal bug, not a bad
 * guest argument, hence the asserts rather than a Result.
 *
 * Fast path: try the whole range as ONE physical run first - the common
 * case, since a single SetHeapSize grow maps one page_allocator_allocate()
 * run in one vmm_map() call, so the range this releases is usually
 * exactly that one run. Only a range whose backing got fragmented across
 * a shrink-then-regrow (page_allocator.h's freelist) falls back to one
 * page at a time.
 *
 * Duplicated (not shared) between here and process.c's process_teardown,
 * which needs the identical logic: factoring a two-call-site helper out
 * into a new header felt like more ceremony than the ~20 lines of
 * duplication it would remove. Revisit if a third caller shows up. */
static void free_and_unmap_heap_range(VMM_Context *vmm, Page_Allocator *pages,
                                      uint64_t gva, uint64_t size) {
  vmm_borrow_scope_begin(vmm);
  void *host_ptr = NULL;
  const Error got = vmm_guest_to_host(vmm, gva, size, VMM_PERM_R, &host_ptr);
  vmm_borrow_scope_end(vmm);
  if (error_is_ok(got)) {
    const uint64_t guest_pa = (uint64_t)(uintptr_t)host_ptr - layout_get()->guest_ram_base;
    const Error freed = page_allocator_free(pages, guest_pa, size >> VMM_PAGE_BITS);
    SWITCH_ASSERT_ALWAYS(error_is_ok(freed), "free_and_unmap_heap_range: page_allocator_free failed");
  } else {
    for (uint64_t offset = 0; offset < size; offset += VMM_PAGE_SIZE) {
      free_one_page(vmm, pages, gva + offset);
    }
  }
  const Error unmapped = vmm_unmap(vmm, gva, size);
  SWITCH_ASSERT_ALWAYS(error_is_ok(unmapped), "free_and_unmap_heap_range: vmm_unmap failed");
}

void hle_svc_set_heap_size(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  Process *process = context->process;
  const Address_Region *heap = &process->address_space.heap;

  /* Verified ABI (svc_memory.h): the requested size arrives in X1, not
   * X0 - libnx's stub never lets the kernel see X0 for this SVC. */
  const uint64_t requested = regs->x[1];

  if (requested % PROCESS_HEAP_SIZE_GRANULE != 0) {
    regs->x[0] = HLE_RESULT_INVALID_SIZE;
    return;
  }
  if (requested > heap->size) {
    regs->x[0] = HLE_RESULT_INVALID_MEMORY_RANGE;
    return;
  }

  if (requested > process->heap_size) {
    const uint64_t grow_bytes = requested - process->heap_size;
    uint64_t pa = 0;
    uint64_t recycled_bytes = 0;
    Error err = page_allocator_allocate_tracked(context->pages, grow_bytes >> VMM_PAGE_BITS, &pa,
                                                &recycled_bytes);
    if (!error_is_ok(err)) {
      regs->x[0] = HLE_RESULT_OUT_OF_MEMORY;
      return;
    }
    err = vmm_map(context->vmm, heap->base + process->heap_size, pa, grow_bytes, VMM_PERM_RW);
    if (!error_is_ok(err)) {
      /* vmm_map validates its whole range before mutating anything, so
       * nothing to unwind there; just give the pages back. */
      const Error freed = page_allocator_free(context->pages, pa, grow_bytes >> VMM_PAGE_BITS);
      SWITCH_ASSERT_ALWAYS(error_is_ok(freed), "hle_svc_set_heap_size: rollback free failed");
      regs->x[0] = HLE_RESULT_OUT_OF_MEMORY;
      return;
    }
    /* Horizon hands out zeroed heap. Recycled pages (a shrink-then-regrow,
     * an earlier program) still hold old bytes; fresh ones are zero, and
     * clearing them would make the host back all of a multi-GiB heap. */
    if (recycled_bytes > 0) {
      vmm_borrow_scope_begin(context->vmm);
      void *host = NULL;
      err = vmm_guest_to_host(context->vmm, heap->base + process->heap_size, recycled_bytes,
                              VMM_PERM_RW, &host);
      if (error_is_ok(err)) memset(host, 0, (size_t)recycled_bytes);
      vmm_borrow_scope_end(context->vmm);
      SWITCH_ASSERT_ALWAYS(error_is_ok(err), "hle_svc_set_heap_size: grown heap range not RW");
    }
    process->heap_size = requested;
  } else if (requested < process->heap_size) {
    const uint64_t shrink_base = heap->base + requested;
    const uint64_t shrink_bytes = process->heap_size - requested;
    if (!is_plain_memory(context->vmm, shrink_base, shrink_bytes) ||
        transfer_memory_pool_find(&context->transfer_memory, shrink_base, shrink_bytes)) {
      regs->x[0] = HLE_RESULT_INVALID_MEMORY_STATE;
      return;
    }
    free_and_unmap_heap_range(context->vmm, context->pages, shrink_base, shrink_bytes);
    process->heap_size = requested;
  }

  regs->x[0] = HLE_RESULT_SUCCESS;
  regs->x[1] = heap->base; /* fixed by address_space_init at bootstrap - no per-call ASLR to do */
}

void hle_svc_map_memory(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  Process *process = context->process;
  VMM_Context *vmm = context->vmm;

  const uint64_t dst = regs->x[0];
  const uint64_t src = regs->x[1];
  const uint64_t size = regs->x[2];

  if (size == 0 || (size & VMM_PAGE_OFFSET_MASK) != 0 || (dst & VMM_PAGE_OFFSET_MASK) != 0 ||
      (src & VMM_PAGE_OFFSET_MASK) != 0) {
    regs->x[0] = HLE_RESULT_INVALID_SIZE;
    return;
  }
  if (!address_region_contains(&process->address_space.stack, dst, size) ||
      !address_region_contains(&process->address_space.heap, src, size)) {
    regs->x[0] = HLE_RESULT_INVALID_MEMORY_RANGE;
    return;
  }
  if (process->heap_borrow_count >= PROCESS_MAX_HEAP_BORROWS) {
    regs->x[0] = HLE_RESULT_OUT_OF_MEMORY;
    return;
  }

  /* Transfer memory may still be RW, so its permission alone would not
   * refuse it. */
  if (!is_plain_memory(vmm, src, size) ||
      transfer_memory_pool_find(&context->transfer_memory, src, size)) {
    regs->x[0] = HLE_RESULT_INVALID_MEMORY_STATE;
    return;
  }

  VMM_Region_Info dst_info;
  Error err = vmm_query(vmm, dst, &dst_info);
  if (!error_is_ok(err) || dst_info.is_mapped || !vmm_run_covers(&dst_info, dst, size)) {
    regs->x[0] = HLE_RESULT_INVALID_MEMORY_STATE;
    return;
  }

  /* Recovers src's backing guest_pa via the host pointer vmm hands back
   * for a validated, host-contiguous range (svc_memory.h's ABI note: vmm
   * has no direct gva->guest_pa accessor, and this reuses vmm_guest_to_host
   * plus layout_get() rather than adding one). The pointer itself is never
   * kept past this call - only the derived guest_pa integer is - matching
   * vmm.h's borrow-scope contract. Scoped tightly around just this call
   * (not the whole handler, and not by hle_on_svc - see hle.c). */
  vmm_borrow_scope_begin(vmm);
  void *host_ptr = NULL;
  err = vmm_guest_to_host(vmm, src, size, VMM_PERM_R, &host_ptr);
  vmm_borrow_scope_end(vmm);
  if (!error_is_ok(err)) {
    regs->x[0] = HLE_RESULT_INVALID_MEMORY_STATE;
    return;
  }
  const uint64_t guest_pa = (uint64_t)(uintptr_t)host_ptr - layout_get()->guest_ram_base;

  err = vmm_reprotect(vmm, src, size, VMM_PERM_NONE);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "hle_svc_map_memory: reprotect of validated src failed");
  err = vmm_map(vmm, dst, guest_pa, size, VMM_PERM_RW);
  if (!error_is_ok(err)) {
    const Error undo = vmm_reprotect(vmm, src, size, VMM_PERM_RW);
    SWITCH_ASSERT_ALWAYS(error_is_ok(undo), "hle_svc_map_memory: rollback reprotect failed");
    regs->x[0] = HLE_RESULT_OUT_OF_MEMORY;
    return;
  }

  process->heap_borrows[process->heap_borrow_count++] =
      (Memory_Borrow){.dst_base = dst, .src_base = src, .size = size};
  regs->x[0] = HLE_RESULT_SUCCESS;
}

void hle_svc_unmap_memory(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  Process *process = context->process;
  VMM_Context *vmm = context->vmm;

  const uint64_t dst = regs->x[0];
  const uint64_t src = regs->x[1];
  const uint64_t size = regs->x[2];

  int32_t index = -1;
  for (uint32_t i = 0; i < process->heap_borrow_count; i++) {
    const Memory_Borrow *b = &process->heap_borrows[i];
    if (b->dst_base == dst && b->src_base == src && b->size == size) {
      index = (int32_t)i;
      break;
    }
  }
  if (index < 0) {
    /* Voland requires an exact match against a recorded MapMemory call -
     * real Horizon allows a partial unmap, but libnx's thread.c (the only
     * real-world caller in the reference SDK) always unmaps the exact
     * triple threadCreate mapped, and no title is known to need more.
     * See svc_memory.h. */
    regs->x[0] = HLE_RESULT_INVALID_MEMORY_STATE;
    return;
  }

  Error err = vmm_unmap(vmm, dst, size);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "hle_svc_unmap_memory: unmap of a tracked alias failed");
  err = vmm_reprotect(vmm, src, size, VMM_PERM_RW);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "hle_svc_unmap_memory: reprotect of a tracked borrow failed");

  /* Swap-remove: heap_borrows has no meaningful order. */
  process->heap_borrows[(uint32_t)index] = process->heap_borrows[--process->heap_borrow_count];
  regs->x[0] = HLE_RESULT_SUCCESS;
}

/* Narrows `info`, a run around `gva`, so that it does not cross `edge`. */
static void split_at(uint64_t edge, uint64_t gva, VMM_Region_Info *info) {
  const uint64_t end = info->base_gva + info->size;
  if (edge <= info->base_gva || edge >= end) return;
  if (edge <= gva) {
    info->base_gva = edge;
    info->size = end - edge;
  } else {
    info->size = edge - info->base_gva;
  }
}

/* A module's data has another type than the code around it, but can have the
 * same permission. */
static void split_at_module_data(const Process *process, uint64_t gva, VMM_Region_Info *info) {
  for (uint32_t i = 0; i < process->module_count; i++) {
    const Address_Region *data = &process->modules[i].data;
    split_at(data->base, gva, info);
    split_at(data->base + data->size, gva, info);
  }
}

/* The same for shared memory mappings, which may touch memory of another
 * type with the same permission. */
static void split_at_shared_memory(const Shared_Memory_Pool *pool, uint64_t gva,
                                   VMM_Region_Info *info) {
  for (uint32_t i = 0; i < SHARED_MEMORY_MAX_MAPPINGS; i++) {
    const Shared_Memory *memory = shared_memory_pool_get(pool, pool->mappings[i].slot);
    if (!memory) continue;
    split_at(pool->mappings[i].gva, gva, info);
    split_at(pool->mappings[i].gva + memory->size, gva, info);
  }
}

/* Narrows `info`, the run of equal permissions around `gva`, so that it
 * does not cross the edge of a transfer memory source (svc_memory.h).
 * Returns the attribute bits of the run. */
static uint32_t split_at_transfer_memory(const Transfer_Memory_Pool *pool, uint64_t gva,
                                         VMM_Region_Info *info) {
  const Transfer_Memory *holder = transfer_memory_pool_find(pool, gva, 1);
  if (holder) {
    info->base_gva = holder->base;
    info->size = holder->size;
    return HLE_MEMATTR_LOCKED;
  }
  for (uint32_t slot = 0; slot < TRANSFER_MEMORY_POOL_CAPACITY; slot++) {
    const Transfer_Memory *memory = transfer_memory_pool_get(pool, slot);
    if (!memory) continue;
    split_at(memory->base, gva, info);
    split_at(memory->base + memory->size, gva, info);
  }
  return 0;
}

static uint32_t reported_attributes(uint32_t attributes) {
  return (attributes & VMM_ATTRIBUTE_UNCACHED ? HLE_MEMATTR_UNCACHED : 0) |
         (attributes & VMM_ATTRIBUTE_PERMISSION_LOCKED ? HLE_MEMATTR_PERMISSION_LOCKED : 0);
}

void hle_svc_query_memory(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  VMM_Context *vmm = context->vmm;

  /* Verified ABI (svc_memory.h): X0 is the GUEST address to write the
   * MemoryInfo struct into, X2 is the address to query - X1 is never
   * read by the kernel for this SVC either (same reasoning as
   * SetHeapSize's X0: libnx's stub only uses it locally, afterward, to
   * store the kernel's returned pageinfo word). */
  const uint64_t out_gva = regs->x[0];
  const uint64_t query_addr = regs->x[2];

  VMM_Region_Info info;
  const Error err = vmm_query(vmm, query_addr, &info);
  if (!error_is_ok(err)) {
    regs->x[0] = HLE_RESULT_INVALID_MEMORY_RANGE;
    return;
  }

  const uint32_t attr = split_at_transfer_memory(&context->transfer_memory, query_addr, &info) |
                        reported_attributes(info.attributes);
  if (info.is_mapped) {
    split_at_shared_memory(&context->shared_memory, query_addr, &info);
    split_at_module_data(context->process, query_addr, &info);
  }
  const HLE_Memory_Info out = {
      .addr = info.base_gva,
      .size = info.size,
      .type = classify_type(context, query_addr, info.is_mapped),
      .attr = attr, /* 0 for a MapMemory source: not modeled, see svc_memory.h */
      .perm = info.perms,
      .ipc_refcount = 0,
      .device_refcount = 0,
      .padding = 0,
  };
  const Error wrote = vmm_write_block(vmm, out_gva, &out, sizeof(out));
  if (!error_is_ok(wrote)) {
    regs->x[0] = HLE_RESULT_INVALID_POINTER;
    return;
  }

  regs->x[0] = HLE_RESULT_SUCCESS;
  regs->x[1] = 0; /* pageinfo: reserved, always 0 on real hardware too */
}

/* The permissions a guest may give its own memory. */
static bool is_guest_perm(uint32_t perm) {
  return perm == VMM_PERM_NONE || perm == VMM_PERM_R || perm == VMM_PERM_RW;
}

/* True if [base, base + size) may become transfer memory (svc_memory.h,
 * "Eligible"). */
static bool transfer_memory_source_eligible(const HLE_Context *context, uint64_t base,
                                            uint64_t size) {
  return is_heap_or_data(context->process, base, size) &&
         is_plain_memory(context->vmm, base, size) &&
         !transfer_memory_pool_find(&context->transfer_memory, base, size);
}

/* The checks SetMemoryPermission and SetMemoryAttribute share, in the
 * kernel's order (svc_memory.h): first of the range alone, */
static uint32_t check_page_range(uint64_t base, uint64_t size) {
  if ((base & VMM_PAGE_OFFSET_MASK) != 0) return HLE_RESULT_INVALID_POINTER;
  if (size == 0 || (size & VMM_PAGE_OFFSET_MASK) != 0) return HLE_RESULT_INVALID_SIZE;
  if (base + size <= base) return HLE_RESULT_INVALID_MEMORY_STATE;
  return HLE_RESULT_SUCCESS;
}

/* then, after each call's own, of the memory ("Eligible"). Pages may have
 * the attributes in `allowed`, and differ in them. */
static bool is_changeable(const HLE_Context *context, uint64_t base, uint64_t size,
                          uint32_t allowed) {
  if (!is_heap_or_data(context->process, base, size) ||
      borrow_overlaps_src(context->process, base, size) ||
      transfer_memory_pool_find(&context->transfer_memory, base, size)) {
    return false;
  }
  VMM_Region_Info run;
  uint32_t perms = 0;
  for (uint64_t gva = base; gva < base + size; gva = run.base_gva + run.size) {
    if (!error_is_ok(vmm_query(context->vmm, gva, &run)) || !run.is_mapped) return false;
    if (gva == base) perms = run.perms;
    if (run.perms != perms || (run.attributes & ~allowed) != 0) return false;
  }
  return true;
}

static uint32_t set_memory_permission(HLE_Context *context, uint64_t base, uint64_t size,
                                      uint32_t perm) {
  const uint32_t checked = check_page_range(base, size);
  if (checked != HLE_RESULT_SUCCESS) return checked;
  if (!is_guest_perm(perm)) return HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION;
  if (!is_changeable(context, base, size, VMM_ATTRIBUTE_NONE)) {
    return HLE_RESULT_INVALID_MEMORY_STATE;
  }
  const Error err = vmm_reprotect(context->vmm, base, size, perm);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "SetMemoryPermission: a checked range failed");
  return HLE_RESULT_SUCCESS;
}

static uint32_t set_memory_attribute(HLE_Context *context, uint64_t base, uint64_t size,
                                     uint32_t mask, uint32_t attr) {
  const uint32_t checked = check_page_range(base, size);
  if (checked != HLE_RESULT_SUCCESS) return checked;
  const uint32_t settable = HLE_MEMATTR_UNCACHED | HLE_MEMATTR_PERMISSION_LOCKED;
  if ((mask & ~settable) != 0 || (attr & ~mask) != 0 ||
      ((mask ^ attr) & HLE_MEMATTR_PERMISSION_LOCKED) != 0) {
    return HLE_RESULT_INVALID_COMBINATION;
  }
  const bool locks = (mask & HLE_MEMATTR_PERMISSION_LOCKED) != 0;
  if (!is_changeable(context, base, size, VMM_ATTRIBUTE_ALL) ||
      (locks && !find_module_data(context->process, base, size))) {
    return HLE_RESULT_INVALID_MEMORY_STATE;
  }
  const uint32_t lock = locks ? VMM_ATTRIBUTE_PERMISSION_LOCKED : 0;
  const Error err = vmm_set_attributes(
      context->vmm, base, size, (mask & HLE_MEMATTR_UNCACHED ? VMM_ATTRIBUTE_UNCACHED : 0) | lock,
      (attr & HLE_MEMATTR_UNCACHED ? VMM_ATTRIBUTE_UNCACHED : 0) | lock);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "SetMemoryAttribute: a checked range failed");
  return HLE_RESULT_SUCCESS;
}

void hle_svc_set_memory_permission(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  regs->x[0] = set_memory_permission(context, regs->x[0], regs->x[1], (uint32_t)regs->x[2]);
}

void hle_svc_set_memory_attribute(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  regs->x[0] = set_memory_attribute(context, regs->x[0], regs->x[1], (uint32_t)regs->x[2],
                                    (uint32_t)regs->x[3]);
}

/* Validates, then creates; the Result, and on success *out_handle. */
static uint32_t create_transfer_memory(HLE_Context *context, uint64_t base, uint64_t size,
                                       uint32_t perm, uint32_t *out_handle) {
  const uint32_t checked = check_page_range(base, size);
  if (checked != HLE_RESULT_SUCCESS) return checked;
  if (!is_guest_perm(perm)) return HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION;

  /* The kernel counts the object against the limit before it looks at the
   * range, so a full pool is reported first. */
  const bool eligible = transfer_memory_source_eligible(context, base, size);
  const uint32_t slot = transfer_memory_pool_create(&context->transfer_memory, base, size);
  if (slot == TRANSFER_MEMORY_NO_SLOT) return HLE_RESULT_LIMIT_REACHED;

  uint32_t result = eligible ? HLE_RESULT_SUCCESS : HLE_RESULT_INVALID_MEMORY_STATE;
  if (eligible) {
    const Error added = handle_table_add(&context->handles, KERNEL_OBJECT_TRANSFER_MEMORY, slot,
                                         out_handle);
    if (!error_is_ok(added)) result = HLE_RESULT_OUT_OF_HANDLES;
  }
  if (result != HLE_RESULT_SUCCESS) {
    const bool freed = transfer_memory_pool_free(&context->transfer_memory, slot);
    SWITCH_ASSERT_ALWAYS(freed, "CreateTransferMemory: rollback of a slot just taken failed");
    return result;
  }

  const Error err = vmm_reprotect(context->vmm, base, size, perm);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "CreateTransferMemory: reprotect of a checked range failed");
  return HLE_RESULT_SUCCESS;
}

void hle_svc_create_transfer_memory(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  uint32_t handle = HANDLE_INVALID;
  const uint32_t result = create_transfer_memory(context, regs->x[1], regs->x[2],
                                                 (uint32_t)regs->x[3], &handle);
  regs->x[0] = result;
  if (result == HLE_RESULT_SUCCESS) regs->x[1] = handle;
}

bool svc_release_transfer_memory(HLE_Context *context, uint32_t slot) {
  const Transfer_Memory *memory = transfer_memory_pool_get(&context->transfer_memory, slot);
  if (!memory) return false;
  const Error err = vmm_reprotect(context->vmm, memory->base, memory->size, VMM_PERM_RW);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "transfer memory: its source range was unmapped");
  return transfer_memory_pool_free(&context->transfer_memory, slot);
}

void svc_release_all_transfer_memory(HLE_Context *context) {
  for (uint32_t slot = 0; slot < TRANSFER_MEMORY_POOL_CAPACITY; slot++) {
    svc_release_transfer_memory(context, slot);
  }
}

/* ------------------------------------------------------------------ */
/* Shared memory.                                                      */
/* ------------------------------------------------------------------ */

/* The checks both SVCs share, in the kernel's order (svc_memory.h). `perm`
 * is NULL for Unmap, which has none. */
static uint32_t check_shared_memory_call(const HLE_Context *context, uint32_t handle, uint64_t gva,
                                         uint64_t size, const uint32_t *perm, uint32_t *out_slot) {
  if ((gva & VMM_PAGE_OFFSET_MASK) != 0) return HLE_RESULT_INVALID_POINTER;
  if (size == 0 || (size & VMM_PAGE_OFFSET_MASK) != 0) return HLE_RESULT_INVALID_SIZE;
  if (gva + size <= gva) return HLE_RESULT_INVALID_MEMORY_STATE;
  if (perm && *perm != VMM_PERM_R && *perm != VMM_PERM_RW) {
    return HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION;
  }
  if (!handle_table_get(&context->handles, handle, KERNEL_OBJECT_SHARED_MEMORY, NULL, out_slot)) {
    return HLE_RESULT_INVALID_HANDLE;
  }
  const Address_Space *as = &context->process->address_space;
  if (!address_region_contains(&as->aslr, gva, size) ||
      ranges_overlap(gva, size, as->alias.base, as->alias.size) ||
      ranges_overlap(gva, size, as->heap.base, as->heap.size)) {
    return HLE_RESULT_INVALID_MEMORY_RANGE;
  }
  const Shared_Memory *memory = shared_memory_pool_get(&context->shared_memory, *out_slot);
  SWITCH_ASSERT_ALWAYS(memory != NULL, "a shared memory handle named a free slot");
  if (size != memory->size) return HLE_RESULT_INVALID_SIZE;
  if (perm && *perm != memory->guest_perm) return HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION;
  return HLE_RESULT_SUCCESS;
}

static uint32_t map_shared_memory(HLE_Context *context, uint32_t handle, uint64_t gva,
                                  uint64_t size, uint32_t perm) {
  uint32_t slot = SHARED_MEMORY_NO_SLOT;
  const uint32_t checked = check_shared_memory_call(context, handle, gva, size, &perm, &slot);
  if (checked != HLE_RESULT_SUCCESS) return checked;
  VMM_Region_Info info;
  const Error queried = vmm_query(context->vmm, gva, &info);
  if (!error_is_ok(queried) || info.is_mapped || !vmm_run_covers(&info, gva, size)) {
    return HLE_RESULT_INVALID_MEMORY_STATE;
  }
  if (!shared_memory_pool_add_mapping(&context->shared_memory, slot, gva)) {
    return HLE_RESULT_OUT_OF_MEMORY;
  }
  const Shared_Memory *memory = shared_memory_pool_get(&context->shared_memory, slot);
  const Error mapped = vmm_map(context->vmm, gva, memory->pa, size, perm);
  if (!error_is_ok(mapped)) {
    (void)shared_memory_pool_remove_mapping(&context->shared_memory, slot, gva);
    return HLE_RESULT_OUT_OF_MEMORY;
  }
  return HLE_RESULT_SUCCESS;
}

static uint32_t unmap_shared_memory(HLE_Context *context, uint32_t handle, uint64_t gva,
                                    uint64_t size) {
  uint32_t slot = SHARED_MEMORY_NO_SLOT;
  const uint32_t checked = check_shared_memory_call(context, handle, gva, size, NULL, &slot);
  if (checked != HLE_RESULT_SUCCESS) return checked;
  if (!shared_memory_pool_remove_mapping(&context->shared_memory, slot, gva)) {
    return HLE_RESULT_INVALID_MEMORY_STATE;
  }
  const Error err = vmm_unmap(context->vmm, gva, size);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "UnmapSharedMemory: a recorded mapping was gone");
  return HLE_RESULT_SUCCESS;
}

void hle_svc_map_shared_memory(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  regs->x[0] = map_shared_memory(context, (uint32_t)regs->x[0], regs->x[1], regs->x[2],
                                 (uint32_t)regs->x[3]);
}

void hle_svc_unmap_shared_memory(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  regs->x[0] = unmap_shared_memory(context, (uint32_t)regs->x[0], regs->x[1], regs->x[2]);
}

void svc_release_all_shared_memory(HLE_Context *context) {
  const Shared_Memory_Pool *pool = &context->shared_memory;
  for (uint32_t i = 0; i < SHARED_MEMORY_MAX_MAPPINGS; i++) {
    const Shared_Memory *memory = shared_memory_pool_get(pool, pool->mappings[i].slot);
    if (!memory) continue;
    const Error err = vmm_unmap(context->vmm, pool->mappings[i].gva, memory->size);
    SWITCH_ASSERT_ALWAYS(error_is_ok(err), "shared memory: a recorded mapping was gone");
  }
  shared_memory_pool_init(&context->shared_memory);
}
