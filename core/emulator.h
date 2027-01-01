/**
 * Top-level emulator wiring. The core entry point for every platform.
 * Phase 0 scope: create/destroy, wire the no-op CPU backend into the stub
 * HLE dispatcher, expose the bounded run/step contract.
 */
#ifndef SWITCH_EMULATOR_H
#define SWITCH_EMULATOR_H

#include <stdbool.h>
#include <stdint.h>

#include "audio/audio_output.h"
#include "common/arena.h"
#include "common/layout.h"
#include "common/result.h"
#include "common/vmm.h"
#include "cpu/cpu.h"
#include "hle/hle.h"
#include "hle/kernel/page_allocator.h"
#include "hle/kernel/process.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/thread.h"
#include "hle/loader/byte_source.h"
#include "hle/loader/nca_parse.h"
#include "hle/services/apm/apm.h"
#include "hle/services/applet/applet.h"
#include "hle/services/audio/audout.h"
#include "hle/services/audio/audren.h"
#include "hle/services/fsp/fsp_srv.h"
#include "hle/services/hid/hid.h"
#include "hle/services/nvdrv/nvdrv.h"
#include "hle/services/set/set_sys.h"
#include "hle/services/sm/sm.h"
#include "hle/services/time/time_service.h"
#include "hle/services/vi/vi.h"

/* Scratch for one bootstrap: the ExeFS directory plus the largest
 * compressed NSO segment staged for LZ4. A shipping title's biggest
 * `main` .text compresses to ~50-60MB; created for the duration of
 * emulator_load_program() only, then freed. */
#define EMULATOR_LOADER_ARENA_BYTES ((size_t)96 * 1024 * 1024)

/* The file the loaded program came from, kept for what it reads while it
 * runs (fsp-srv). The sections point at `source`, so this does not move. */
typedef struct Program_Content
{
  Byte_Source source;          /* a copy of the caller's struct */
  NCA_File nca;                /* for an NCA */
  Byte_Source_Slice nro_romfs; /* for an NRO with a RomFS in its assets */
  const Byte_Source *romfs;    /* into one of the two; NULL: none */
} Program_Content;

typedef struct Emulator
{
  /* Softmmu (§5). Created after the layout and before the CPU backend,
   * which receives it at CPU_State creation; shared by every CPU_State
   * and by HLE. */
  VMM_Context *vmm;
  const CPU_Backend *cpu_backend;
  /* The main thread's register file. The emulator creates it with the
   * backend and the loaded program's main thread (main_thread) wraps it;
   * threads created later have their own states (thread.h). */
  CPU_State *cpu_state;
  HLE_Context hle;

  /* sm:'s host-side registry (sm.h). Outlives any one program load - a
   * service module registers with it once at the point it comes online
   * (emulator_create), not per emulator_load_program() call.
   * hle.sm_object is bound to this at emulator_create() time. */
  SM_Context sm;

  /* The services with state, registered with `sm` (set:sys has none).
   * Several hundred KiB, so they live in an arena made at emulator_create()
   * rather than in this struct, which callers put on the stack. Reset on
   * unload. The scheduler's round handler drains nvdrv's completions, runs
   * vi's vsync, takes hid's samples, then makes a tick of sound; its deadline
   * handler answers the earliest of their deadlines. */
  Arena service_arena;
  Nvdrv_Context *nvdrv;
  VI_Context *vi;
  APM_Context *apm;
  Applet_Context *applet;
  Hid_Context *hid;
  Audio_Output *audio_output; /* the audio ring's producer (§14) */
  Audout_Context *audout;
  Audren_Context *audren;
  Time_Context *time;
  FSP_Context *fsp;
  Arena sd_card_arena; /* the bytes of fsp-srv's SD card, MEMORY_FS_CAPACITY_BYTES */

  /* Guest physical pages (§4): the title's, and those services own and it
   * maps (hle.shared_pages). Then the loaded process (§12) and its file,
   * valid only while `program_loaded` is true. */
  Page_Allocator pages;
  Page_Allocator shared_pages;
  Process process;
  Program_Content content;
  bool program_loaded;

  /* Guest threads (§7). Configured per program from its npdm by
   * emulator_load_program, which registers and starts main_thread;
   * hle.scheduler points here. `deterministic_time` (default false) is
   * read at load: true turns pacing off (tests, golden runs). */
  Scheduler scheduler;
  Guest_Thread main_thread;
  /* The process's thread objects (thread.h, v3.49): main_thread adopted
   * into slot 0 (handle 0x8000), then every CreateThread. hle.threads
   * points here; emptied on unload. */
  Thread_Pool threads;
  bool deterministic_time;
  /* emulator_pause / emulator_resume (§6). Survives load and unload: a
   * pause is the host's state (hidden tab, user), not the program's. */
  bool paused;
} Emulator;

/* Reserves the linear memory layout (§4), creates the softmmu (§5), and
 * wires the active CPU backend (§8) to the stub HLE dispatcher. There is
 * no Emulator_Config: guest RAM size and every other region size are
 * fixed by common/layout.h, not caller-configurable - on web the single
 * WebAssembly.Memory is created by the boot sequence (§16) before the
 * core module is even instantiated. */
Error emulator_create(Emulator *out);
void emulator_destroy(Emulator *emulator);

/* "Load a game" (§12): parses the decrypted PROGRAM NCA in `nca` (§1.6:
 * pre-decrypted only; RESULT_ENCRYPTED_INPUT otherwise, message naming
 * docs/DUMP.md) - or, when the source begins like an NRO (nro_probe), loads
 * it as homebrew through emulator_load_nro() - bootstraps the process (process.h) and arms `cpu_state`
 * with the main thread's entry state. `aslr_seed` 0 disables ASLR. The
 * Byte_Source struct is copied, but what its `user` points at must stay
 * readable until emulator_unload_program(), or until this fails: fsp-srv
 * reads the RomFS from it while the program runs. One program per
 * Emulator: a second call fails with RESULT_INVALID_ARGUMENT until
 * emulator_unload_program().
 * Also RESULT_INVALID_ARGUMENT while emulator_is_gpu_idle() is false. */
Error emulator_load_program(Emulator *emulator, const Byte_Source *nca, uint64_t aslr_seed);

/* Loads a homebrew NRO (§12; nro.h): maps its single image, arms the main
 * thread at the image's first instruction with the same entry state as a
 * title's, and synthesizes the process descriptor an npdm would have given
 * (process.h, PROCESS_NRO_*). Same lifetime and one-program rules as
 * emulator_load_program(); every NRO parse failure is
 * RESULT_INVALID_ARGUMENT. Not for NCAs: use emulator_load_program(), which
 * dispatches here for NROs. */
Error emulator_load_nro(Emulator *emulator, const Byte_Source *nro, uint64_t aslr_seed);

/* The host's wall clock, in POSIX seconds, for time:u (time_service.h). Call
 * it after a load and after emulator_resume. A program that never gets one
 * starts at TIME_DEFAULT_EPOCH. No-op if nothing is loaded. */
void emulator_set_wall_clock(Emulator *emulator, int64_t posix_seconds);

/* The §6 driver entry: scheduler_run_slice over the loaded program's
 * threads (scheduler.h). host_now_ns is the driver's monotonic clock.
 * With no program loaded the slice is STOPPED (SCHEDULER_STOP_ALL_EXITED). */
Scheduler_Slice emulator_run_slice(Emulator *emulator, uint32_t slice_ms, uint64_t host_now_ns);

/* Host pause (§6): while paused, emulator_run_slice runs nothing and
 * reports IDLE with SCHEDULER_SLICE_WAIT_FOREVER, so the driver sleeps on
 * the wake word until something changes. emulator_resume clears it and
 * restarts the pacing origin (scheduler_resume), so the paused wall time
 * is not caught up afterwards. Both are idempotent; NULL is a no-op. */
void emulator_pause(Emulator *emulator);
void emulator_resume(Emulator *emulator);

/* Who carries out the guest's GPU commands (gpu/command_stream.h): the core
 * itself, inside emulator_run_slice (false, the default), or a renderer on
 * another thread (true). RESULT_INVALID_ARGUMENT, with nothing changed, while
 * a program is loaded. */
Error emulator_set_external_gpu(Emulator *emulator, bool external);

/* With an external GPU, false while it still has commands of this program.
 * They write guest memory, so the driver stops running slices and waits for
 * this before it unloads the program or loads another; both refuse until
 * then. Always true otherwise.
 *
 * Takes in the completions that have arrived: with their ring full the GPU
 * would never get to the end, and no slice runs that would empty it. */
bool emulator_is_gpu_idle(Emulator *emulator);

/* Unmaps the process and resets the page allocator. No-op if nothing is
 * loaded, or while emulator_is_gpu_idle() is false. */
void emulator_unload_program(Emulator *emulator);

/* Runs the main thread's CPU_State for at most `cycle_budget` cycles and
 * reports why it stopped: a direct pass-through to the active backend
 * that bypasses the scheduler, for tests and the debugger. Programs run
 * through emulator_run_slice. `run(entry_point)`-until-done does not
 * exist in the interface (§7/§8). */
CPU_ExitReason emulator_run(Emulator *emulator, uint64_t cycle_budget);

/* Single-step. */
CPU_ExitReason emulator_step(Emulator *emulator);

/* Diagnostics. */
const char *emulator_backend_name(const Emulator *emulator);

#endif /* SWITCH_EMULATOR_H */
