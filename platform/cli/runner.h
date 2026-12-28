/**
 * The headless run loop: a loaded program, driven until it reaches the
 * goal, ends, or cannot go on (docs/DESIGN.md §6 "Native builds", §7
 * "Deterministic mode", §17).
 *
 * The loop calls emulator_run_slice() with a slice of one quantum (1 ms of
 * virtual time), then takes the newest frame the core has published
 * (gpu/framebuffer.h) and hands it to the frame handler. The emulator must
 * be in deterministic mode, so no host clock is read, nothing sleeps, and
 * the outcome, the virtual time and every frame are the same on every host.
 *
 * One host thread. In deterministic mode nothing outside the loop can wake
 * the guest, so the host thread and condition variable that §6 plans for
 * native frontends come with the first paced one (windowed `run`).
 *
 * Frames are counted by the framebuffer's publish counter, which includes
 * one that was replaced before the loop saw it. Two frames within one
 * quantum would be needed for that; the count then jumps, and the goal is
 * reported as MISSED rather than met by another frame.
 */
#ifndef VOLAND_CLI_RUNNER_H
#define VOLAND_CLI_RUNNER_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "emulator.h"
#include "gpu/framebuffer.h"
#include "hle/kernel/scheduler.h"

#define RUNNER_SLICE_MS 1u

typedef enum Runner_Outcome {
  RUNNER_EXITED = 0,   /* every guest thread has ended */
  RUNNER_FRAME_GOAL,   /* frame number `frames` was handled */
  RUNNER_FRAME_MISSED, /* it was replaced before the loop saw it */
  RUNNER_STOPPED,      /* fault, halt or breakpoint: see stop_reason */
  RUNNER_DEADLOCK,     /* every thread waits, with no timeout, and the GPU is idle */
  RUNNER_TIME_LIMIT,   /* max_ms of virtual time have passed */
  RUNNER_HANDLER_FAILED, /* a handler returned an error */
} Runner_Outcome;

/* `number` counts from 1. The pixels are the framebuffer slot's and are
 * gone when the handler returns. An error ends the run. */
typedef Error (*Runner_Frame_Handler)(void *userdata, uint32_t number,
                                      const Framebuffer_Info *info, const uint8_t *pixels);

/* Carries out all GPU commands there are, waiting for the GPU, and returns
 * how many. An error ends the run. */
typedef Error (*Runner_Gpu_Handler)(void *userdata, uint32_t *out_records);

/* Takes the sound out of the audio ring (audio/audio_ring.h). An error ends
 * the run. */
typedef Error (*Runner_Audio_Handler)(void *userdata);

typedef struct Runner_Config {
  uint32_t frames;                    /* 0: no goal */
  uint32_t max_ms;                    /* virtual time from the call; at least 1 */
  Runner_Frame_Handler frame_handler; /* NULL: frames are only counted */
  void *frame_userdata;
  /* NULL: the core does it itself. Else the emulator must have been given an
   * external GPU (emulator_set_external_gpu). Called after every slice, so
   * when a fence is reached depends on virtual time only. */
  Runner_Gpu_Handler gpu_handler;
  void *gpu_userdata;
  /* NULL: nobody listens, which the guest cannot tell. Called after every
   * slice. */
  Runner_Audio_Handler audio_handler;
  void *audio_userdata;
} Runner_Config;

typedef struct Runner_Result {
  Runner_Outcome outcome;
  uint32_t frames;     /* published during the run */
  uint64_t virtual_ms; /* passed during the run */
  /* STOPPED only: why, and the pc and id of the thread that stopped. */
  Scheduler_Stop_Reason stop_reason;
  uint64_t stop_pc;
  uint64_t stop_thread_id;
  Error handler_error; /* HANDLER_FAILED only */
} Runner_Result;

/* Runs `emulator` to one of the outcomes above. When several hold after the
 * same slice, a failed handler comes first, then the frame goal or its
 * miss, a stop or exit, a deadlock, and the time limit last. A sleep is
 * skipped as a whole, so virtual_ms can pass max_ms.
 *
 * RESULT_INVALID_ARGUMENT, with nothing run, for a NULL argument, max_ms 0,
 * no program loaded, a program not loaded in deterministic mode, or a
 * paused emulator (it would never progress). */
Error runner_run(Emulator *emulator, const Runner_Config *config, Runner_Result *out);

/* Lower-case word for the report line: "exited", "frame-goal", ... */
const char *runner_outcome_name(Runner_Outcome outcome);

#endif /* VOLAND_CLI_RUNNER_H */
