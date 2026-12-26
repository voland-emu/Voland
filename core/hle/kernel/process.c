/**
 * Process bootstrap. See process.h for the contract and docs/DESIGN.md
 * §12 for the steps.
 */
#include "hle/kernel/process.h"

#include "common/layout.h"
#include "common/log.h"

#include <string.h>

/* X1 carries the main thread handle at entry (step 4). */
#define PROCESS_REG_MAIN_THREAD_HANDLE ((uint8_t)(CPU_REG_X0 + 1))

/* SplitMix64's published constants (fill_random_entropy). */
#define SPLITMIX64_INCREMENT 0x9E3779B97F4A7C15ull
#define SPLITMIX64_MULTIPLIER_1 0xBF58476D1CE4E5B9ull
#define SPLITMIX64_MULTIPLIER_2 0x94D049BB133111EBull

/* One stack on top of the modules; TLS pages roll back through their
 * own allocator. */
#define BOOTSTRAP_MAX_MAPPINGS (PROCESS_MAX_MODULES + 1u)

typedef struct Mapping_List {
  Address_Region ranges[BOOTSTRAP_MAX_MAPPINGS];
  uint32_t count;
} Mapping_List;

static uint64_t align_up_page(uint64_t value) {
  return (value + VMM_PAGE_OFFSET_MASK) & ~VMM_PAGE_OFFSET_MASK;
}

/* Bounded copy of a well-known module name (every name in the load
 * order fits PROCESS_MODULE_NAME_BYTES; the bound is defensive). */
static void copy_name(char out[PROCESS_MODULE_NAME_BYTES], const char *name) {
  const size_t length = strlen(name);
  const size_t copy =
      length < PROCESS_MODULE_NAME_BYTES - 1 ? length : PROCESS_MODULE_NAME_BYTES - 1;
  memcpy(out, name, copy);
  out[copy] = '\0';
}

/* Horizon load order: rtld, main, subsdk0..subsdk9, sdk. */
static void module_name_at(uint32_t index, char out[PROCESS_MODULE_NAME_BYTES]) {
  if (index == 0) {
    copy_name(out, EXEFS_FILE_RTLD);
  } else if (index == 1) {
    copy_name(out, EXEFS_FILE_MAIN);
  } else if (index < 2 + EXEFS_SUBSDK_COUNT) {
    const size_t prefix_length = strlen(EXEFS_FILE_SUBSDK_PREFIX);
    memcpy(out, EXEFS_FILE_SUBSDK_PREFIX, prefix_length);
    out[prefix_length] = (char)('0' + (index - 2));
    out[prefix_length + 1] = '\0';
  } else {
    copy_name(out, EXEFS_FILE_SDK);
  }
}

/* The scratch arena is shared with the caller (the ExeFS directory lives
 * in it), so a full arena_reset() is off limits; each staged segment is
 * released by rewinding to the mark taken at entry instead. */
static void arena_rewind_to(Arena *arena, size_t mark) {
  arena->used_bytes = mark;
}

static void unmap_all(VMM_Context *vmm, const Mapping_List *list) {
  for (uint32_t i = 0; i < list->count; i++) {
    const Error err = vmm_unmap(vmm, list->ranges[i].base, list->ranges[i].size);
    if (!error_is_ok(err)) {
      log_error("process: rollback unmap of 0x%llx failed: %s",
                (unsigned long long)list->ranges[i].base, err.message);
    }
  }
}

/* Allocates physical pages for `size` bytes and maps them RW at `gva`,
 * recording the range for rollback. */
static Error map_fresh_rw(VMM_Context *vmm, Page_Allocator *pages, Mapping_List *list,
                          uint64_t gva, uint64_t size) {
  uint64_t pa = 0;
  Error err = page_allocator_allocate(pages, size >> VMM_PAGE_BITS, &pa);
  if (!error_is_ok(err)) return err;
  err = vmm_map(vmm, gva, pa, size, VMM_PERM_RW);
  if (!error_is_ok(err)) return err;
  list->ranges[list->count].base = gva;
  list->ranges[list->count].size = size;
  list->count++;
  return OK;
}

/* Zeroes a freshly mapped RW range through a borrowed host pointer. */
static Error zero_range(VMM_Context *vmm, uint64_t gva, uint64_t size) {
  void *host = NULL;
  vmm_borrow_scope_begin(vmm);
  Error err = vmm_guest_to_host(vmm, gva, size, VMM_PERM_RW, &host);
  if (error_is_ok(err)) memset(host, 0, (size_t)size);
  vmm_borrow_scope_end(vmm);
  return err;
}

/* Fills the mapped RW image at `module->base_gva`: zero everything (so
 * .bss and inter-segment gaps are clean), decompress each segment into
 * place, then apply final permissions. */
static Error load_module_image(VMM_Context *vmm, Arena *scratch, size_t scratch_mark,
                               const NSO *nso, Process_Module *module) {
  void *host = NULL;
  vmm_borrow_scope_begin(vmm);
  Error err = vmm_guest_to_host(vmm, module->base_gva, module->image_size, VMM_PERM_RW, &host);
  if (error_is_ok(err)) {
    memset(host, 0, (size_t)module->image_size);
    for (uint32_t kind = 0; kind < NSO_SEGMENT_COUNT && error_is_ok(err); kind++) {
      const NSO_Segment *segment = &nso->segments[kind];
      err = nso_read_segment(nso, (NSO_Segment_Kind)kind, scratch,
                             (uint8_t *)host + segment->memory_offset, segment->memory_size);
      arena_rewind_to(scratch, scratch_mark);
    }
  }
  vmm_borrow_scope_end(vmm);
  if (!error_is_ok(err)) return err;

  /* Final permissions. Regions were page-rounded when the module was
   * described; the image is RW until here. */
  if (module->text.size > 0) {
    err = vmm_reprotect(vmm, module->text.base, module->text.size, VMM_PERM_RX);
    if (!error_is_ok(err)) return err;
  }
  if (module->rodata.size > 0) {
    err = vmm_reprotect(vmm, module->rodata.base, module->rodata.size, VMM_PERM_R);
    if (!error_is_ok(err)) return err;
  }
  /* .data + .bss stay RW. */
  return OK;
}

/* Derives the page-rounded segment regions of a module from its NSO. A
 * segment of size 0 yields an empty region. */
static void describe_module(const NSO *nso, const char *name, uint64_t base_gva,
                            Process_Module *module) {
  memset(module, 0, sizeof(*module));
  copy_name(module->name, name);
  module->base_gva = base_gva;
  module->image_size = nso->image_size;
  memcpy(module->module_id, nso->module_id, NSO_MODULE_ID_SIZE);

  const NSO_Segment *text = &nso->segments[NSO_SEGMENT_TEXT];
  const NSO_Segment *rodata = &nso->segments[NSO_SEGMENT_RODATA];
  const NSO_Segment *data = &nso->segments[NSO_SEGMENT_DATA];
  module->text.base = base_gva + text->memory_offset;
  module->text.size = align_up_page(text->memory_size);
  module->rodata.base = base_gva + rodata->memory_offset;
  module->rodata.size = align_up_page(rodata->memory_size);
  module->data.base = base_gva + data->memory_offset;
  module->data.size = nso->image_size - data->memory_offset; /* through .bss */
}

/* Expands `seed` into the process's entropy words (process.h) with
 * SplitMix64 (Steele et al., public domain): a counter stepped by the
 * golden ratio, then a 64-bit finalizer. */
static void fill_random_entropy(uint64_t seed, uint64_t out[PROCESS_RANDOM_ENTROPY_WORDS]) {
  for (uint32_t i = 0; i < PROCESS_RANDOM_ENTROPY_WORDS; i++) {
    seed += SPLITMIX64_INCREMENT;
    uint64_t z = seed;
    z = (z ^ (z >> 30)) * SPLITMIX64_MULTIPLIER_1;
    z = (z ^ (z >> 27)) * SPLITMIX64_MULTIPLIER_2;
    out[i] = z ^ (z >> 31);
  }
}

/* Step 4: the main-thread stack behind a guard page, then the process's
 * TLS allocator with the main thread's block. Shared by every bootstrap
 * path. On failure the caller unwinds `mapped` and the TLS allocator; this
 * only appends what it maps to `mapped`. */
static Error bootstrap_main_thread(VMM_Context *vmm, Page_Allocator *pages, const NPDM *npdm,
                                   Mapping_List *mapped, Process *out) {
  out->main_thread_stack.base =
      out->address_space.stack.base + PROCESS_STACK_GUARD_PAGES * VMM_PAGE_SIZE;
  out->main_thread_stack.size = npdm->main_thread_stack_size;
  /* Validate against the layout, not against vmm: a stack that spills
   * past the stack region would otherwise fail only if something else
   * happens to be mapped there. */
  if (!address_region_contains(&out->address_space.stack, out->main_thread_stack.base,
                               out->main_thread_stack.size)) {
    return ERR(RESULT_INVALID_ARGUMENT,
               "process_bootstrap: main thread stack does not fit the stack region");
  }
  Error err = map_fresh_rw(vmm, pages, mapped, out->main_thread_stack.base,
                           out->main_thread_stack.size);
  if (!error_is_ok(err)) return err;
  err = zero_range(vmm, out->main_thread_stack.base, out->main_thread_stack.size);
  if (!error_is_ok(err)) return err;

  /* The process's TLS allocator over tls_io; the main thread's block is
   * its first allocation (block 0 of the first page, zeroed). */
  err = tls_allocator_init(&out->tls, vmm, pages, out->address_space.tls_io);
  if (!error_is_ok(err)) return err;
  err = tls_allocate(&out->tls, &out->main_thread_tls_gva);
  if (!error_is_ok(err)) return err;

  out->main_thread_handle = PROCESS_MAIN_THREAD_HANDLE;
  out->npdm = *npdm;
  log_info("process: '%s' bootstrapped, %u modules, entry 0x%010llx, stack 0x%010llx+0x%x, tls 0x%010llx",
           npdm->name, (unsigned)out->module_count, (unsigned long long)out->entry_point,
           (unsigned long long)out->main_thread_stack.base, (unsigned)npdm->main_thread_stack_size,
           (unsigned long long)out->main_thread_tls_gva);
  return OK;
}

Error process_bootstrap(const Process_Bootstrap_Params *params, Process *out) {
  if (!params || !out || !params->exefs || !params->npdm || !params->vmm || !params->pages ||
      !params->scratch) {
    return ERR(RESULT_INVALID_ARGUMENT, "process_bootstrap: NULL argument");
  }
  const NPDM *npdm = params->npdm;
  if (npdm->main_thread_stack_size == 0 ||
      (npdm->main_thread_stack_size & VMM_PAGE_OFFSET_MASK) != 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "process_bootstrap: npdm stack size not page-aligned");
  }
  memset(out, 0, sizeof(*out));
  const size_t scratch_mark = params->scratch->used_bytes;

  /* Pass 1 (step 1's tail): open every present NSO in load order and
   * total the code region. Nothing is mapped yet, so failures here need
   * no rollback. */
  NSO nsos[PROCESS_MAX_MODULES];
  Byte_Source_Slice sources[PROCESS_MAX_MODULES];
  char names[PROCESS_MAX_MODULES][PROCESS_MODULE_NAME_BYTES];
  uint32_t module_count = 0;
  uint64_t code_size = 0;
  bool has_main = false;
  for (uint32_t i = 0; i < PROCESS_MAX_MODULES; i++) {
    char name[PROCESS_MODULE_NAME_BYTES];
    module_name_at(i, name);
    const ExeFS_Entry *entry = exefs_find(params->exefs, name);
    if (!entry) continue;

    Error err = exefs_entry_source(params->exefs, entry, &sources[module_count]);
    if (!error_is_ok(err)) return err;
    err = nso_open(&sources[module_count].source, &nsos[module_count]);
    if (!error_is_ok(err)) {
      log_error("process: %s: %s", name, err.message);
      return err;
    }
    if (code_size > UINT64_MAX - nsos[module_count].image_size) {
      return ERR(RESULT_INVALID_ARGUMENT, "process_bootstrap: code size overflow");
    }
    code_size += nsos[module_count].image_size;
    copy_name(names[module_count], name);
    if (i == 1) has_main = true;
    module_count++;
  }
  if (!has_main) {
    return ERR(RESULT_NOT_FOUND, "process_bootstrap: ExeFS has no `main` NSO");
  }

  /* Step 2 + 3a: the address space from the npdm's type. */
  Error err = address_space_init(npdm->address_space, code_size, params->aslr_seed,
                                 &out->address_space);
  if (!error_is_ok(err)) return err;

  /* Step 3b: map the modules back to back from the code base. From here
   * on every failure unwinds `mapped`. */
  Mapping_List mapped;
  mapped.count = 0;
  uint64_t cursor = out->address_space.code.base;
  for (uint32_t m = 0; m < module_count; m++) {
    Process_Module *module = &out->modules[m];
    describe_module(&nsos[m], names[m], cursor, module);
    err = map_fresh_rw(params->vmm, params->pages, &mapped, cursor, module->image_size);
    if (!error_is_ok(err)) goto fail;
    err = load_module_image(params->vmm, params->scratch, scratch_mark, &nsos[m], module);
    if (!error_is_ok(err)) goto fail;
    cursor += module->image_size;
    out->module_count++;
    log_info("process: %-8s at 0x%010llx (%llu KB)", module->name,
             (unsigned long long)module->base_gva,
             (unsigned long long)(module->image_size / 1024));
  }
  out->code_bytes_mapped = code_size;
  /* rtld is index 0 when present (load order is fixed). Enter at its
   * .text, not the image base: nso_open allows a page-aligned non-zero
   * .text offset, and the image base is RW there. */
  out->entry_point = out->modules[0].text.base;

  /* Step 4: the main thread's stack and TLS block. */
  fill_random_entropy(params->aslr_seed, out->random_entropy);
  err = bootstrap_main_thread(params->vmm, params->pages, npdm, &mapped, out);
  if (!error_is_ok(err)) goto fail;
  return OK;

fail:
  tls_allocator_teardown(&out->tls);
  unmap_all(params->vmm, &mapped);
  arena_rewind_to(params->scratch, scratch_mark);
  memset(out, 0, sizeof(*out));
  return err;
}

/* ------------------------------------------------------------------ */
/* Homebrew (NRO).                                                      */
/* ------------------------------------------------------------------ */

/* The process descriptor a title's npdm would have supplied. */
static void synthesize_nro_npdm(NPDM *npdm) {
  memset(npdm, 0, sizeof(*npdm));
  npdm->is_64bit_instruction = true;
  npdm->address_space = NPDM_ADDRESS_SPACE_64_BIT_39;
  npdm->main_thread_priority = PROCESS_NRO_MAIN_THREAD_PRIORITY;
  npdm->main_thread_core_number = PROCESS_NRO_MAIN_THREAD_CORE;
  npdm->main_thread_stack_size = PROCESS_NRO_MAIN_THREAD_STACK_SIZE;
  copy_name(npdm->name, PROCESS_NRO_MODULE_NAME);
  npdm->capabilities.has_thread_info = true;
  npdm->capabilities.lowest_priority = NPDM_PRIORITY_MAX;
  npdm->capabilities.highest_priority = PROCESS_NRO_HIGHEST_PRIORITY;
  npdm->capabilities.min_core = 0;
  npdm->capabilities.max_core = PROCESS_NRO_MAX_CORE;
  npdm->capabilities.has_program_type = true;
  npdm->capabilities.program_type = NPDM_PROGRAM_TYPE_APPLICATION;
  for (uint32_t word = 0; word < NPDM_SVC_MASK_WORDS; word++) {
    npdm->capabilities.svc_mask[word] = UINT64_MAX;
  }
}

/* Fills the mapped RW image: zero everything (.bss and the gaps between
 * segments), copy each segment to its memory offset, then apply final
 * permissions. */
static Error load_nro_image(VMM_Context *vmm, const NRO *nro, Process_Module *module) {
  void *host = NULL;
  vmm_borrow_scope_begin(vmm);
  Error err = vmm_guest_to_host(vmm, module->base_gva, module->image_size, VMM_PERM_RW, &host);
  if (error_is_ok(err)) {
    memset(host, 0, (size_t)module->image_size);
    for (uint32_t kind = 0; kind < NRO_SEGMENT_COUNT && error_is_ok(err); kind++) {
      const NRO_Segment *segment = &nro->segments[kind];
      err = nro_read_segment(nro, (NRO_Segment_Kind)kind, (uint8_t *)host + segment->memory_offset,
                             segment->size);
    }
  }
  vmm_borrow_scope_end(vmm);
  if (!error_is_ok(err)) return err;

  if (module->text.size > 0) {
    err = vmm_reprotect(vmm, module->text.base, module->text.size, VMM_PERM_RX);
    if (!error_is_ok(err)) return err;
  }
  if (module->rodata.size > 0) {
    err = vmm_reprotect(vmm, module->rodata.base, module->rodata.size, VMM_PERM_R);
    if (!error_is_ok(err)) return err;
  }
  return OK; /* .data + .bss stay RW */
}

static void describe_nro_module(const NRO *nro, uint64_t base_gva, Process_Module *module) {
  memset(module, 0, sizeof(*module));
  copy_name(module->name, PROCESS_NRO_MODULE_NAME);
  module->base_gva = base_gva;
  module->image_size = nro->image_size;
  memcpy(module->module_id, nro->module_id, NRO_MODULE_ID_SIZE);

  const NRO_Segment *text = &nro->segments[NRO_SEGMENT_TEXT];
  const NRO_Segment *rodata = &nro->segments[NRO_SEGMENT_RODATA];
  const NRO_Segment *data = &nro->segments[NRO_SEGMENT_DATA];
  module->text.base = base_gva + text->memory_offset;
  module->text.size = align_up_page(text->size);
  module->rodata.base = base_gva + rodata->memory_offset;
  module->rodata.size = align_up_page(rodata->size);
  module->data.base = base_gva + data->memory_offset;
  module->data.size = nro->image_size - data->memory_offset; /* through .bss */
}

Error process_bootstrap_nro(const Process_Bootstrap_NRO_Params *params, Process *out) {
  if (!params || !out || !params->nro || !params->nro->source || !params->vmm || !params->pages) {
    return ERR(RESULT_INVALID_ARGUMENT, "process_bootstrap_nro: NULL argument");
  }
  const NRO *nro = params->nro;
  memset(out, 0, sizeof(*out));

  NPDM npdm;
  synthesize_nro_npdm(&npdm);

  Error err = address_space_init(npdm.address_space, nro->image_size, params->aslr_seed,
                                 &out->address_space);
  if (!error_is_ok(err)) return err;

  Mapping_List mapped;
  mapped.count = 0;
  Process_Module *module = &out->modules[0];
  describe_nro_module(nro, out->address_space.code.base, module);
  err = map_fresh_rw(params->vmm, params->pages, &mapped, module->base_gva, module->image_size);
  if (!error_is_ok(err)) goto fail;
  err = load_nro_image(params->vmm, nro, module);
  if (!error_is_ok(err)) goto fail;
  out->module_count = 1;
  out->code_bytes_mapped = module->image_size;
  /* The image's first instruction is the entry (nro.h): .text starts at 0. */
  out->entry_point = module->text.base;
  log_info("process: %-8s at 0x%010llx (%llu KB)", module->name,
           (unsigned long long)module->base_gva, (unsigned long long)(module->image_size / 1024));

  fill_random_entropy(params->aslr_seed, out->random_entropy);
  err = bootstrap_main_thread(params->vmm, params->pages, &npdm, &mapped, out);
  if (!error_is_ok(err)) goto fail;
  return OK;

fail:
  tls_allocator_teardown(&out->tls);
  unmap_all(params->vmm, &mapped);
  memset(out, 0, sizeof(*out));
  return err;
}

Error process_enter_main_thread(const Process *process, const CPU_Backend *backend,
                                CPU_State *state) {
  if (!process || !backend || !state) {
    return ERR(RESULT_INVALID_ARGUMENT, "process_enter_main_thread: NULL argument");
  }
  for (uint8_t reg = CPU_REG_X0; reg <= CPU_REG_X30; reg++) {
    backend->set_reg(state, reg, 0);
  }
  /* Horizon entry ABI (§12 step 4). X0 is the argument pointer, NULL
   * for a title. */
  backend->set_reg(state, CPU_REG_X0, 0);
  backend->set_reg(state, PROCESS_REG_MAIN_THREAD_HANDLE, process->main_thread_handle);
  backend->set_sp(state, process->main_thread_stack.base + process->main_thread_stack.size);
  backend->set_pc(state, process->entry_point);
  backend->set_pstate(state, 0);
  backend->set_sys_reg(state, CPU_SYSREG_TPIDRRO_EL0, process->main_thread_tls_gva);
  return OK;
}

const Process_Module *process_find_module(const Process *process, uint64_t gva) {
  if (!process) return NULL;
  for (uint32_t m = 0; m < process->module_count; m++) {
    const Process_Module *module = &process->modules[m];
    if (gva >= module->base_gva && gva - module->base_gva < module->image_size) {
      return module;
    }
  }
  return NULL;
}

/* Undoes every live svcMapMemory borrow (hle/kernel/svc_memory.h) before
 * the heap-wide release below runs: a borrowed-out heap range sits at
 * VMM_PERM_NONE, which free_teardown_heap_range's vmm_guest_to_host(...,
 * VMM_PERM_R, ...) would refuse to read - reprotecting first makes the
 * whole committed heap uniformly readable again. Best-effort like
 * unmap_all: a teardown that hits an inconsistency logs and keeps going
 * rather than aborting the whole process' destruction. */
static void unwind_heap_borrows(VMM_Context *vmm, Process *process) {
  for (uint32_t i = 0; i < process->heap_borrow_count; i++) {
    const Memory_Borrow *b = &process->heap_borrows[i];
    Error err = vmm_unmap(vmm, b->dst_base, b->size);
    if (!error_is_ok(err)) {
      log_error("process: teardown unmap of borrow dst 0x%llx failed: %s",
                (unsigned long long)b->dst_base, err.message);
    }
    err = vmm_reprotect(vmm, b->src_base, b->size, VMM_PERM_RW);
    if (!error_is_ok(err)) {
      log_error("process: teardown reprotect of borrow src 0x%llx failed: %s",
                (unsigned long long)b->src_base, err.message);
    }
  }
}

/* Releases the heap's physical pages (see hle/kernel/svc_memory.c's
 * free_and_unmap_heap_range, which this duplicates - a two-call-site
 * header felt like more ceremony than the duplication removes, revisit
 * if a third caller shows up), then unmaps the whole committed heap
 * range in one call. Best-effort: an inconsistency here means a prior
 * teardown or SVC path already left the heap in a state this cannot
 * make sense of; log and move on rather than aborting process
 * destruction over it.
 *
 * Tries the whole range as one physical run first (the common case: a
 * single SetHeapSize grow maps one page_allocator_allocate() run in one
 * vmm_map() call), falling back to one page at a time - each in its own
 * borrow scope - only if the backing got fragmented. Never one scope
 * around the whole loop: vmm's debug borrow cap (VMM_DEBUG_MAX_BORROWS=64,
 * vmm.c) exists to catch a leaking handler, not to size a loop that can
 * run for hundreds of pages. */
static void free_teardown_heap(VMM_Context *vmm, Page_Allocator *pages, Process *process) {
  const uint64_t base = process->address_space.heap.base;
  const uint64_t size = process->heap_size;

  /* The guest may have made pages unreadable (SetMemoryPermission). */
  const Error readable = vmm_reprotect(vmm, base, size, VMM_PERM_RW);
  if (!error_is_ok(readable)) {
    log_error("process: teardown heap reprotect failed: %s", readable.message);
  }

  vmm_borrow_scope_begin(vmm);
  void *host_ptr = NULL;
  const Error got = vmm_guest_to_host(vmm, base, size, VMM_PERM_R, &host_ptr);
  vmm_borrow_scope_end(vmm);
  if (error_is_ok(got)) {
    const uint64_t guest_pa = (uint64_t)(uintptr_t)host_ptr - layout_get()->guest_ram_base;
    const Error freed = page_allocator_free(pages, guest_pa, size >> VMM_PAGE_BITS);
    if (!error_is_ok(freed)) {
      log_error("process: teardown heap free (pa=0x%llx) failed: %s",
                (unsigned long long)guest_pa, freed.message);
    }
  } else {
    for (uint64_t offset = 0; offset < size; offset += VMM_PAGE_SIZE) {
      vmm_borrow_scope_begin(vmm);
      void *page_host_ptr = NULL;
      const Error page_got =
          vmm_guest_to_host(vmm, base + offset, VMM_PAGE_SIZE, VMM_PERM_R, &page_host_ptr);
      vmm_borrow_scope_end(vmm);
      if (!error_is_ok(page_got)) {
        log_error("process: teardown heap page 0x%llx unreadable: %s",
                  (unsigned long long)(base + offset), page_got.message);
        continue;
      }
      const uint64_t page_pa = (uint64_t)(uintptr_t)page_host_ptr - layout_get()->guest_ram_base;
      const Error page_freed = page_allocator_free(pages, page_pa, 1);
      if (!error_is_ok(page_freed)) {
        log_error("process: teardown heap page pa=0x%llx free failed: %s",
                  (unsigned long long)page_pa, page_freed.message);
      }
    }
  }

  const Error unmapped = vmm_unmap(vmm, base, size);
  if (!error_is_ok(unmapped)) {
    log_error("process: teardown heap unmap failed: %s", unmapped.message);
  }
}

void process_teardown(Process *process, VMM_Context *vmm, Page_Allocator *pages) {
  if (!process || !vmm || !pages) return;
  Mapping_List mapped;
  mapped.count = 0;
  for (uint32_t m = 0; m < process->module_count; m++) {
    mapped.ranges[mapped.count].base = process->modules[m].base_gva;
    mapped.ranges[mapped.count].size = process->modules[m].image_size;
    mapped.count++;
  }
  if (process->main_thread_stack.size > 0) {
    mapped.ranges[mapped.count++] = process->main_thread_stack;
  }
  unmap_all(vmm, &mapped);
  unwind_heap_borrows(vmm, process);
  if (process->heap_size > 0) {
    free_teardown_heap(vmm, pages, process);
  }
  tls_allocator_teardown(&process->tls);
  memset(process, 0, sizeof(*process));
}
