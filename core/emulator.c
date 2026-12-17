#include "emulator.h"

#include "common/arena.h"
#include "common/assert.h"
#include "common/log.h"
#include "hle/loader/exefs.h"
#include "hle/loader/nca_parse.h"
#include "hle/loader/npdm.h"
#include "hle/loader/nro.h"
#include "hle/kernel/svc_sync.h"

#include <string.h>

Error emulator_create(Emulator* out) {
  if (!out) {
    return ERR(RESULT_INVALID_ARGUMENT, "emulator_create: out is NULL");
  }

  memset(out, 0, sizeof(*out));

  /* 1. Linear memory layout (§4): every region reserved in one pass. */
  Error layout_err = layout_create();
  if (!error_is_ok(layout_err)) {
    return layout_err;
  }

  /* 2. Softmmu (§5): page tables over the layout's L1 region. Shared by
   * every CPU_State and by HLE. */
  out->vmm = vmm_create();
  if (!out->vmm) {
    layout_destroy();
    memset(out, 0, sizeof(*out));
    return ERR(RESULT_OUT_OF_MEMORY, "emulator_create: vmm_create failed");
  }

  /* 3. CPU backend selected at configure time; it receives the MMU, never
   * raw guest RAM (§8). */
  out->cpu_backend = cpu_get_active_backend();
  SWITCH_ASSERT_ALWAYS(out->cpu_backend != NULL, "no CPU backend registered");

  out->cpu_state = out->cpu_backend->create(out->vmm, &out->hle);
  if (!out->cpu_state) {
    vmm_destroy(out->vmm);
    layout_destroy();
    memset(out, 0, sizeof(*out));
    return ERR(RESULT_OUT_OF_MEMORY, "emulator_create: CPU backend failed to init");
  }

  /* 4. Guest physical pages (§4): all of guest RAM, handed out by the
   * bootstrap and later the memory HLE. */
  const Error pages_err = page_allocator_init_guest_ram(&out->pages);
  SWITCH_ASSERT_ALWAYS(error_is_ok(pages_err), "page allocator over guest RAM failed");

  /* 5. HLE context + svc/undefined hooks. `&out->process` is valid
   * before emulator_load_program() populates it - same pattern as
   * `out->cpu_state` above being handed `&out->hle` before
   * hle_context_init() has even run (see hle.h's doc comment). */
  hle_context_init(&out->hle, out->cpu_backend, out->vmm, &out->process, &out->pages);
  out->hle.scheduler = &out->scheduler;
  thread_pool_init(&out->threads);
  out->hle.threads = &out->threads;
  out->cpu_backend->set_svc_handler(out->cpu_state, hle_on_svc);
  out->cpu_backend->set_undefined_handler(out->cpu_state, hle_on_undefined);

  /* 6. IPC (§25 Phase 1 "Minimal IPC + sm: stub"): sm:'s registry, bound
   * to the well-known port ConnectToNamedPort("sm:") resolves to
   * (svc_ipc.c). hle_context_init already emptied the session table. No
   * service module registers with sm yet - none exist before Phase 2+. */
  sm_context_init(&out->sm);
  out->hle.sm_object = sm_make_service_object(&out->sm);

  log_info("[emulator] created (backend=%s %s)",
           out->cpu_backend->name,
           out->cpu_backend->version);

  return OK;
}

void emulator_destroy(Emulator* emulator) {
  if (!emulator) return;
  emulator_unload_program(emulator);
  if (emulator->cpu_backend && emulator->cpu_state) {
    emulator->cpu_backend->destroy(emulator->cpu_state);
  }
  vmm_destroy(emulator->vmm);
  layout_destroy();
  memset(emulator, 0, sizeof(*emulator));
}

/* An NRO needs no staging (segments are a raw copy), but the bootstrap
 * takes a scratch arena; one page is ample. */
#define EMULATOR_NRO_SCRATCH_BYTES ((size_t)4096)

/* The cores a program may use: the npdm's thread-info range, else its
 * main thread's core alone. */
static uint64_t program_core_mask(const NPDM* npdm) {
  const NPDM_Kernel_Capabilities* caps = &npdm->capabilities;
  if (!caps->has_thread_info) return (uint64_t)1 << npdm->main_thread_core_number;
  uint64_t mask = 0;
  for (uint32_t core = caps->min_core; core <= caps->max_core && core < THREAD_CORE_COUNT; core++) {
    mask |= (uint64_t)1 << core;
  }
  return mask;
}

/* §7: a scheduler for the program's cores, with the main thread (the
 * emulator's own CPU_State, armed by process_enter_main_thread) as its
 * first thread, started. */
static Error start_main_thread(Emulator* emulator) {
  const Process* process = &emulator->process;
  const Scheduler_Config config = {
      .backend = emulator->cpu_backend,
      .core_mask = program_core_mask(&process->npdm),
      .deterministic = emulator->deterministic_time,
      .wake_handler = hle_on_thread_wake, /* writes blocked SVCs' results */
      .wake_userdata = &emulator->hle,
  };
  Error err = scheduler_init(&emulator->scheduler, &config);
  if (!error_is_ok(err)) return err;

  Guest_Thread* main_thread = &emulator->main_thread;
  memset(main_thread, 0, sizeof(*main_thread));
  main_thread->cpu_state = emulator->cpu_state;
  main_thread->tls_gva = process->main_thread_tls_gva;
  main_thread->entry_point = process->entry_point;
  main_thread->stack_top = process->main_thread_stack.base + process->main_thread_stack.size;
  main_thread->priority = process->npdm.main_thread_priority;
  main_thread->preferred_core = process->npdm.main_thread_core_number;
  main_thread->affinity_mask = config.core_mask;
  main_thread->run_state = THREAD_CREATED;
  err = scheduler_add_thread(&emulator->scheduler, main_thread);
  if (error_is_ok(err)) err = scheduler_start_thread(&emulator->scheduler, main_thread);
  if (!error_is_ok(err)) return err;

  /* v3.49: the main thread is a kernel object like any other - slot 0 of
   * the pool, and the process's first handle, which the entry ABI has
   * already put in X1 (process.h). */
  uint32_t slot = 0;
  err = thread_pool_adopt(&emulator->threads, main_thread, &slot);
  if (!error_is_ok(err)) return err;
  uint32_t handle = HANDLE_INVALID;
  err = handle_table_add(&emulator->hle.handles, KERNEL_OBJECT_THREAD, slot, &handle);
  if (!error_is_ok(err)) return err;
  if (handle != PROCESS_MAIN_THREAD_HANDLE) {
    return ERR(RESULT_INVALID_ARGUMENT,
               "start_main_thread: the main thread's handle is not the entry ABI's");
  }
  thread_pool_ref(&emulator->threads, slot);
  return OK;
}

/* Every per-process thread object and handle goes: the scheduler first
 * (it points into the pool), then the pool (its threads' TLS blocks and
 * CPU states), then the handle table. */
static void reset_threads(Emulator* emulator) {
  scheduler_reset(&emulator->scheduler);
  const Thread_Env env = {
      .backend = emulator->cpu_backend,
      .vmm = emulator->vmm,
      .tls = &emulator->process.tls,
      .hle = &emulator->hle,
  };
  thread_pool_reset(&emulator->threads, &env);
  hle_reset_process_state(&emulator->hle);
  memset(&emulator->main_thread, 0, sizeof(emulator->main_thread));
}

/* Steps 2-4 for either input: bootstrap the process, then arm the main
 * thread and hand it to the scheduler. On failure nothing stays mapped
 * and the page allocator is reset (nothing else has allocated from it
 * yet). */
static Error bootstrap_and_enter(Emulator* emulator, const Process_Bootstrap_Params* params) {
  Error err = process_bootstrap(params, &emulator->process);
  if (!error_is_ok(err)) {
    page_allocator_reset(&emulator->pages);
    return err;
  }
  err = process_enter_main_thread(&emulator->process, emulator->cpu_backend, emulator->cpu_state);
  if (error_is_ok(err)) err = start_main_thread(emulator);
  if (!error_is_ok(err)) {
    reset_threads(emulator);
    process_teardown(&emulator->process, emulator->vmm, &emulator->pages);
    page_allocator_reset(&emulator->pages);
  }
  return err;
}

/* Homebrew: an NRO is its own step 1 (no NCA, no ExeFS, no npdm), run
 * under npdm_homebrew_default. */
static Error load_nro(Emulator* emulator, const Byte_Source* source, uint64_t aslr_seed) {
  NRO nro;
  Error err = nro_open(source, &nro);
  if (!error_is_ok(err)) return err;
  NPDM npdm;
  npdm_homebrew_default(&npdm);

  Arena scratch;
  if (!arena_create(&scratch, EMULATOR_NRO_SCRATCH_BYTES)) {
    return ERR(RESULT_OUT_OF_MEMORY, "emulator_load_program: loader arena");
  }
  const Process_Bootstrap_Params params = {
      .exefs = NULL,
      .nro = &nro,
      .npdm = &npdm,
      .vmm = emulator->vmm,
      .pages = &emulator->pages,
      .scratch = &scratch,
      .aslr_seed = aslr_seed,
  };
  err = bootstrap_and_enter(emulator, &params);
  arena_destroy(&scratch);
  return err;
}

/* A title: NCA -> ExeFS -> npdm, with the §1.6 encrypted-input diagnosis
 * surfaced by nca_open before any structural parse. */
static Error load_nca(Emulator* emulator, const Byte_Source* nca_source, uint64_t aslr_seed) {
  NCA_File nca;
  Error err = nca_open(nca_source, &nca);
  if (!error_is_ok(err)) return err;
  if (nca.header.content_type != NCA_CONTENT_PROGRAM) {
    return ERR(RESULT_INVALID_ARGUMENT, "emulator_load_program: not a PROGRAM NCA");
  }
  const int exefs_index = nca_find_section(&nca, NCA_FS_PARTITION_FS);
  if (exefs_index < 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "emulator_load_program: PROGRAM NCA has no ExeFS");
  }
  err = nca_probe_section(&nca, (uint32_t)exefs_index);
  if (!error_is_ok(err)) return err;

  /* The loader arena lives for this call only: ExeFS directory, the npdm
   * bytes, then NSO staging. Not a hot path (§3). */
  Arena scratch;
  if (!arena_create(&scratch, EMULATOR_LOADER_ARENA_BYTES)) {
    return ERR(RESULT_OUT_OF_MEMORY, "emulator_load_program: loader arena");
  }

  ExeFS exefs;
  NPDM npdm;
  err = exefs_open(nca_section_source(&nca, (uint32_t)exefs_index), &scratch, &exefs);
  if (error_is_ok(err)) {
    const ExeFS_Entry* npdm_entry = exefs_find(&exefs, EXEFS_FILE_NPDM);
    if (!npdm_entry) {
      err = ERR(RESULT_NOT_FOUND, "emulator_load_program: ExeFS has no main.npdm");
    } else if (npdm_entry->size > NPDM_MAX_FILE_BYTES) {
      err = ERR(RESULT_INVALID_ARGUMENT, "emulator_load_program: main.npdm over size cap");
    } else {
      uint8_t* npdm_bytes = ARENA_ALLOC_ARRAY(&scratch, uint8_t, (size_t)npdm_entry->size);
      if (!npdm_bytes) {
        err = ERR(RESULT_OUT_OF_MEMORY, "emulator_load_program: loader arena exhausted");
      } else {
        err = exefs_read(&exefs, npdm_entry, 0, npdm_bytes, npdm_entry->size);
        if (error_is_ok(err)) err = npdm_parse(npdm_bytes, npdm_entry->size, &npdm);
      }
    }
  }

  if (error_is_ok(err)) {
    const Process_Bootstrap_Params params = {
        .exefs = &exefs,
        .nro = NULL,
        .npdm = &npdm,
        .vmm = emulator->vmm,
        .pages = &emulator->pages,
        .scratch = &scratch,
        .aslr_seed = aslr_seed,
    };
    err = bootstrap_and_enter(emulator, &params);
  }
  arena_destroy(&scratch);
  return err;
}

/* §12 "what load a game actually does", step 1 through 4. The input is
 * an NRO when it carries the NRO0 magic, else a PROGRAM NCA. */
Error emulator_load_program(Emulator* emulator, const Byte_Source* nca_source,
                            uint64_t aslr_seed) {
  if (!emulator || !nca_source) {
    return ERR(RESULT_INVALID_ARGUMENT, "emulator_load_program: NULL argument");
  }
  if (emulator->program_loaded) {
    return ERR(RESULT_INVALID_ARGUMENT,
               "emulator_load_program: a program is already loaded; unload it first");
  }
  const Error err = nro_is_nro(nca_source) ? load_nro(emulator, nca_source, aslr_seed)
                                           : load_nca(emulator, nca_source, aslr_seed);
  if (!error_is_ok(err)) return err;
  emulator->program_loaded = true;
  log_info("[emulator] program '%s' loaded; main thread armed at pc=0x%010llx",
           emulator->process.npdm.name, (unsigned long long)emulator->process.entry_point);
  return OK;
}

void emulator_unload_program(Emulator* emulator) {
  if (!emulator || !emulator->program_loaded) return;
  reset_threads(emulator);
  process_teardown(&emulator->process, emulator->vmm, &emulator->pages);
  page_allocator_reset(&emulator->pages);
  emulator->program_loaded = false;
}

Scheduler_Slice emulator_run_slice(Emulator* emulator, uint32_t slice_ms, uint64_t host_now_ns) {
  if (!emulator || !emulator->program_loaded) {
    Scheduler_Slice stopped;
    memset(&stopped, 0, sizeof(stopped));
    stopped.kind = SCHEDULER_SLICE_STOPPED;
    stopped.stop_reason = SCHEDULER_STOP_ALL_EXITED;
    return stopped;
  }
  /* A stop outranks a pause: the driver must still hear about it. */
  if (emulator->paused && !emulator->scheduler.stopped) {
    Scheduler_Slice idle;
    memset(&idle, 0, sizeof(idle));
    idle.kind = SCHEDULER_SLICE_IDLE;
    idle.timeout_ms = SCHEDULER_SLICE_WAIT_FOREVER;
    return idle;
  }
  return scheduler_run_slice(&emulator->scheduler, slice_ms, host_now_ns);
}

void emulator_pause(Emulator* emulator) {
  if (emulator) emulator->paused = true;
}

void emulator_resume(Emulator* emulator) {
  if (!emulator || !emulator->paused) return;
  emulator->paused = false;
  scheduler_resume(&emulator->scheduler);
}

CPU_ExitReason emulator_run(Emulator* emulator, uint64_t cycle_budget) {
  SWITCH_ASSERT_ALWAYS(emulator != NULL, "emulator_run: emulator is NULL");
  return emulator->cpu_backend->run(emulator->cpu_state, cycle_budget);
}

CPU_ExitReason emulator_step(Emulator* emulator) {
  SWITCH_ASSERT_ALWAYS(emulator != NULL, "emulator_step: emulator is NULL");
  return emulator->cpu_backend->step(emulator->cpu_state);
}

const char* emulator_backend_name(const Emulator* emulator) {
  if (!emulator || !emulator->cpu_backend) return "<none>";
  return emulator->cpu_backend->name;
}
