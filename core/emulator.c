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

/* The services' states in the order create_services allocates them: its size
 * is what the arena needs, padding included. Never instantiated. */
typedef struct Service_Contexts {
  Nvdrv_Context nvdrv;
  VI_Context vi;
  APM_Context apm;
  Applet_Context applet;
  Time_Context time;
  Hid_Context hid;
  Audio_Output audio_output;
  Audout_Context audout;
  Audren_Context audren;
  FSP_Context fsp;
} Service_Contexts;

/* False if the arena could not be made. */
static bool create_services(Emulator* out) {
  if (!arena_create(&out->service_arena, sizeof(Service_Contexts)) ||
      !arena_create(&out->sd_card_arena, MEMORY_FS_CAPACITY_BYTES)) {
    return false;
  }
  out->nvdrv = ARENA_ALLOC(&out->service_arena, Nvdrv_Context);
  out->vi = ARENA_ALLOC(&out->service_arena, VI_Context);
  out->apm = ARENA_ALLOC(&out->service_arena, APM_Context);
  out->applet = ARENA_ALLOC(&out->service_arena, Applet_Context);
  out->time = ARENA_ALLOC(&out->service_arena, Time_Context);
  out->hid = ARENA_ALLOC(&out->service_arena, Hid_Context);
  out->audio_output = ARENA_ALLOC(&out->service_arena, Audio_Output);
  out->audout = ARENA_ALLOC(&out->service_arena, Audout_Context);
  out->audren = ARENA_ALLOC(&out->service_arena, Audren_Context);
  out->fsp = ARENA_ALLOC(&out->service_arena, FSP_Context);
  if (!out->nvdrv || !out->vi || !out->apm || !out->applet || !out->time || !out->hid ||
      !out->audio_output || !out->audout || !out->audren || !out->fsp) {
    return false;
  }

  nvdrv_init(out->nvdrv, &out->hle);
  vi_init(out->vi, &out->hle, out->nvdrv);
  apm_init(out->apm);
  applet_init(out->applet, &out->hle, out->vi);
  time_service_init(out->time, &out->hle);
  hid_init(out->hid, &out->hle);
  audio_output_init(out->audio_output);
  audout_init(out->audout, &out->hle);
  audren_init(out->audren, &out->hle);
  fsp_init(out->fsp, &out->hle, out->sd_card_arena.base);
  const Error registered[] = {
      nvdrv_register(out->nvdrv, &out->sm),         vi_register(out->vi, &out->sm),
      apm_register(out->apm, &out->sm),             applet_register(out->applet, &out->sm),
      time_service_register(out->time, &out->sm),   set_sys_register(&out->sm),
      hid_register(out->hid, &out->sm),             fsp_register(out->fsp, &out->sm),
      audout_register(out->audout, &out->sm, out->audio_output),
      audren_register(out->audren, &out->sm, out->audio_output),
  };
  for (size_t i = 0; i < sizeof(registered) / sizeof(registered[0]); i++) {
    SWITCH_ASSERT_ALWAYS(error_is_ok(registered[i]), "a service did not register with a new sm");
  }
  return true;
}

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

  /* 4. Guest physical pages (§4): the title's part of guest RAM, handed out
   * by the bootstrap and the memory SVCs, and the shared part, handed out by
   * services. */
  Error pages_err = page_allocator_init_title(&out->pages);
  if (error_is_ok(pages_err)) pages_err = page_allocator_init_shared(&out->shared_pages);
  SWITCH_ASSERT_ALWAYS(error_is_ok(pages_err), "page allocators over guest RAM failed");

  /* 5. HLE context + svc/undefined hooks. `&out->process` is valid
   * before emulator_load_program() populates it - same pattern as
   * `out->cpu_state` above being handed `&out->hle` before
   * hle_context_init() has even run (see hle.h's doc comment). */
  hle_context_init(&out->hle, out->cpu_backend, out->vmm, &out->process, &out->pages);
  out->hle.shared_pages = &out->shared_pages;
  out->hle.scheduler = &out->scheduler;
  thread_pool_init(&out->threads);
  out->hle.threads = &out->threads;
  out->cpu_backend->set_svc_handler(out->cpu_state, hle_on_svc);
  out->cpu_backend->set_undefined_handler(out->cpu_state, hle_on_undefined);

  /* 6. IPC (§25 Phase 1 "Minimal IPC + sm: stub"): sm:'s registry, bound
   * to the well-known port ConnectToNamedPort("sm:") resolves to
   * (svc_ipc.c). hle_context_init already emptied the session table. */
  sm_context_init(&out->sm);
  out->hle.sm_object = sm_make_service_object(&out->sm);

  /* 7. Services, registered with sm. */
  if (!create_services(out)) {
    emulator_destroy(out);
    return ERR(RESULT_OUT_OF_MEMORY, "emulator_create: service arena");
  }

  log_info("[emulator] created (backend=%s %s)",
           out->cpu_backend->name,
           out->cpu_backend->version);

  return OK;
}

static void release_process(Emulator* emulator);

void emulator_destroy(Emulator* emulator) {
  if (!emulator) return;
  /* Whatever the GPU still does: the memory goes, so its thread has to be
   * gone by now anyway. */
  if (emulator->program_loaded) release_process(emulator);
  if (emulator->cpu_backend && emulator->cpu_state) {
    emulator->cpu_backend->destroy(emulator->cpu_state);
  }
  arena_destroy(&emulator->service_arena);
  arena_destroy(&emulator->sd_card_arena);
  vmm_destroy(emulator->vmm);
  layout_destroy();
  memset(emulator, 0, sizeof(*emulator));
}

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

/* Scheduler_Round_Handler (§13): GPU work is done and reaches the guest, then
 * the vsync, which may be waiting for that work, then the controllers, then
 * sound. */
static void run_devices(Scheduler* sched, void* userdata) {
  Emulator* emulator = userdata;
  nvdrv_update(emulator->nvdrv, scheduler_now(sched));
  vi_update(emulator->vi, scheduler_now(sched));
  hid_update(emulator->hid, scheduler_now(sched));
  audio_output_update(emulator->audio_output, scheduler_now(sched));
}

/* Scheduler_Deadline_Handler: idle time is not skipped past a vsync, nor
 * past a controller sample that something waits for, a tick of sound while
 * something plays, nor while pushbuffers are left to decode. */
static uint64_t next_device_deadline(const Scheduler* sched, void* userdata) {
  const Emulator* emulator = userdata;
  const uint64_t now = scheduler_now(sched);
  const uint64_t deadlines[] = {
      vi_next_deadline(emulator->vi, now),
      hid_next_deadline(emulator->hid, now),
      nvdrv_next_deadline(emulator->nvdrv, now),
      audio_output_next_deadline(emulator->audio_output, now),
  };
  uint64_t earliest = SCHEDULER_NO_DEADLINE;
  for (size_t i = 0; i < sizeof(deadlines) / sizeof(deadlines[0]); i++) {
    if (deadlines[i] < earliest) earliest = deadlines[i];
  }
  return earliest;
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
      .round_handler = run_devices,
      .round_userdata = emulator,
      .deadline_handler = next_device_deadline,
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
 * CPU states), then the services' states (vi's before nvdrv's, which it
 * refers to), then the handle table and the events and shared memory they
 * held, then fsp-srv, whose open storages and files went with the sessions. */
static void reset_threads(Emulator* emulator) {
  scheduler_reset(&emulator->scheduler);
  const Thread_Env env = {
      .backend = emulator->cpu_backend,
      .vmm = emulator->vmm,
      .tls = &emulator->process.tls,
      .hle = &emulator->hle,
  };
  thread_pool_reset(&emulator->threads, &env);
  applet_reset(emulator->applet);
  vi_reset(emulator->vi);
  nvdrv_reset(emulator->nvdrv);
  apm_reset(emulator->apm);
  time_service_reset(emulator->time);
  hid_reset(emulator->hid);
  audout_reset(emulator->audout);
  audren_reset(emulator->audren);
  audio_output_reset(emulator->audio_output);
  hle_reset_process_state(&emulator->hle);
  fsp_reset(emulator->fsp);
  memset(&emulator->main_thread, 0, sizeof(emulator->main_thread));
}

/* Lets go of the program's file. */
static void forget_content(Emulator* emulator) {
  memset(&emulator->content, 0, sizeof(emulator->content));
}

/* Undoes a bootstrap and everything since. */
static void release_process(Emulator* emulator) {
  reset_threads(emulator);
  process_teardown(&emulator->process, emulator->vmm, &emulator->pages);
  page_allocator_reset(&emulator->pages);
  page_allocator_reset(&emulator->shared_pages);
  forget_content(emulator);
}

/* The NCA's RomFS section, or NULL if the title has none this build can read.
 * A section that is still encrypted fails the load (§1.6). */
static Error find_nca_romfs(const NCA_File* nca, const Byte_Source** out) {
  *out = NULL;
  const int index = nca_find_section(nca, NCA_FS_ROMFS);
  if (index < 0) return OK;
  const Error err = nca_probe_section(nca, (uint32_t)index);
  if (err.code == RESULT_NOT_IMPLEMENTED) {
    log_warn("[emulator] the program's RomFS is not readable: %s", err.message);
    return OK;
  }
  if (error_is_ok(err)) *out = nca_section_source(nca, (uint32_t)index);
  return err;
}

/* The same for an NRO's asset section. A malformed one costs the program its
 * RomFS, not its start: nothing before main needs it. */
static Error find_nro_romfs(const NRO* nro, Byte_Source_Slice* slice, const Byte_Source** out) {
  *out = NULL;
  const Error err = nro_open_romfs(nro, slice);
  if (err.code == RESULT_IO_ERROR) return err;
  if (err.code == RESULT_INVALID_ARGUMENT) {
    log_warn("[emulator] the program's RomFS is ignored: %s", err.message);
  }
  if (error_is_ok(err)) *out = &slice->source;
  return OK;
}

/* Step 4's last move, common to every format: arm the single CPU_State with
 * the main thread's entry state, hand it to the scheduler and mark the
 * program loaded. */
static Error arm_loaded_process(Emulator* emulator) {
  fsp_set_romfs(emulator->fsp, emulator->content.romfs);
  Error err =
      process_enter_main_thread(&emulator->process, emulator->cpu_backend, emulator->cpu_state);
  if (error_is_ok(err)) err = start_main_thread(emulator);
  if (!error_is_ok(err)) {
    release_process(emulator);
    return err;
  }
  emulator->program_loaded = true;
  log_info("[emulator] program '%s' loaded; main thread armed at pc=0x%010llx",
           emulator->process.npdm.name, (unsigned long long)emulator->process.entry_point);
  return OK;
}

static Error load_nca(Emulator* emulator, uint64_t aslr_seed);
static Error load_nro(Emulator* emulator, uint64_t aslr_seed);

/* §12 "what load a game actually does", step 1 through 4, with the §1.6
 * encrypted-input diagnosis surfaced before any structural parse. */
Error emulator_load_program(Emulator* emulator, const Byte_Source* nca_source,
                            uint64_t aslr_seed) {
  if (!emulator || !nca_source) {
    return ERR(RESULT_INVALID_ARGUMENT, "emulator_load_program: NULL argument");
  }
  if (emulator->program_loaded) {
    return ERR(RESULT_INVALID_ARGUMENT,
               "emulator_load_program: a program is already loaded; unload it first");
  }

  /* Homebrew is told apart by its magic, so one entry point (and the web
   * file picker behind it) serves both formats. */
  if (nro_probe(nca_source)) return emulator_load_nro(emulator, nca_source, aslr_seed);

  emulator->content.source = *nca_source;
  const Error err = load_nca(emulator, aslr_seed);
  if (!error_is_ok(err)) forget_content(emulator);
  return err;
}

/* From emulator->content.source. */
static Error load_nca(Emulator* emulator, uint64_t aslr_seed) {
  /* Step 1: NCA -> ExeFS -> npdm. The parsed NCA stays: the RomFS section
   * is read through it for as long as the program runs. */
  NCA_File* nca = &emulator->content.nca;
  Error err = nca_open(&emulator->content.source, nca);
  if (!error_is_ok(err)) return err;
  if (nca->header.content_type != NCA_CONTENT_PROGRAM) {
    return ERR(RESULT_INVALID_ARGUMENT, "emulator_load_program: not a PROGRAM NCA");
  }
  const int exefs_index = nca_find_section(nca, NCA_FS_PARTITION_FS);
  if (exefs_index < 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "emulator_load_program: PROGRAM NCA has no ExeFS");
  }
  err = nca_probe_section(nca, (uint32_t)exefs_index);
  if (error_is_ok(err)) err = find_nca_romfs(nca, &emulator->content.romfs);
  if (!error_is_ok(err)) return err;

  /* The loader arena lives for this call only: ExeFS directory, the npdm
   * bytes, then NSO staging. Not a hot path (§3). */
  Arena scratch;
  if (!arena_create(&scratch, EMULATOR_LOADER_ARENA_BYTES)) {
    return ERR(RESULT_OUT_OF_MEMORY, "emulator_load_program: loader arena");
  }

  ExeFS exefs;
  NPDM npdm;
  err = exefs_open(nca_section_source(nca, (uint32_t)exefs_index), &scratch, &exefs);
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

  /* Steps 2-4: the process. */
  if (error_is_ok(err)) {
    const Process_Bootstrap_Params params = {
        .exefs = &exefs,
        .npdm = &npdm,
        .vmm = emulator->vmm,
        .pages = &emulator->pages,
        .scratch = &scratch,
        .aslr_seed = aslr_seed,
    };
    err = process_bootstrap(&params, &emulator->process);
    if (!error_is_ok(err)) {
      /* The bootstrap unmapped its own; the pages it consumed come back
       * with the allocator (nothing else has allocated yet). */
      page_allocator_reset(&emulator->pages);
    }
  }
  arena_destroy(&scratch);
  if (!error_is_ok(err)) return err;

  return arm_loaded_process(emulator);
}

/* Homebrew (§12 "Process bootstrap", step 1's NRO half): one flat image, no
 * NCA, ExeFS or npdm, so no scratch arena either. */
Error emulator_load_nro(Emulator* emulator, const Byte_Source* nro_source, uint64_t aslr_seed) {
  if (!emulator || !nro_source) {
    return ERR(RESULT_INVALID_ARGUMENT, "emulator_load_nro: NULL argument");
  }
  if (emulator->program_loaded) {
    return ERR(RESULT_INVALID_ARGUMENT,
               "emulator_load_nro: a program is already loaded; unload it first");
  }
  emulator->content.source = *nro_source;
  const Error err = load_nro(emulator, aslr_seed);
  if (!error_is_ok(err)) forget_content(emulator);
  return err;
}

/* From emulator->content.source. */
static Error load_nro(Emulator* emulator, uint64_t aslr_seed) {
  Program_Content* content = &emulator->content;
  NRO nro;
  Error err = nro_open(&content->source, &nro);
  if (error_is_ok(err)) err = find_nro_romfs(&nro, &content->nro_romfs, &content->romfs);
  if (!error_is_ok(err)) return err;

  const Process_Bootstrap_NRO_Params params = {
      .nro = &nro,
      .vmm = emulator->vmm,
      .pages = &emulator->pages,
      .aslr_seed = aslr_seed,
  };
  err = process_bootstrap_nro(&params, &emulator->process);
  if (!error_is_ok(err)) {
    page_allocator_reset(&emulator->pages); /* nothing else has allocated yet */
    return err;
  }
  return arm_loaded_process(emulator);
}

Error emulator_set_external_gpu(Emulator* emulator, bool external) {
  if (!emulator || emulator->program_loaded || !emulator_is_gpu_idle(emulator)) {
    return ERR(RESULT_INVALID_ARGUMENT,
               "emulator_set_external_gpu: NULL argument, or a program is loaded");
  }
  nvdrv_set_external_ring_consumer(emulator->nvdrv, external);
  return OK;
}

bool emulator_is_gpu_idle(Emulator* emulator) {
  return !emulator || !emulator->nvdrv || nvdrv_is_gpu_idle(emulator->nvdrv);
}

void emulator_unload_program(Emulator* emulator) {
  if (!emulator || !emulator->program_loaded) return;
  if (!emulator_is_gpu_idle(emulator)) {
    log_error("[emulator] not unloaded: the GPU still has commands of the program");
    return;
  }
  release_process(emulator);
  emulator->program_loaded = false;
}

void emulator_set_wall_clock(Emulator* emulator, int64_t posix_seconds) {
  if (!emulator || !emulator->program_loaded) return;
  time_service_set_wall_clock(emulator->time, posix_seconds, scheduler_now(&emulator->scheduler));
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
