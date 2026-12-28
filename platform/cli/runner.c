#include "runner.h"

#include <string.h>

typedef struct Frame_Watch {
  uint32_t first;   /* the publish counter when the run began */
  bool handler_failed;
  uint32_t gpu_records; /* carried out after the last slice */
  uint32_t handled; /* number of the frame the handler last had, 0 for none */
} Frame_Watch;

/* Hands the newest frame to the handler, frees every slot, and leaves the
 * number of frames published so far in out->frames. */
static void take_frame(const Runner_Config *config, Frame_Watch *watch, Runner_Result *out) {
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  if (!framebuffer_acquire(&info, &pixels, &ticket)) return;
  out->frames = ticket - watch->first;
  if (config->frame_handler) {
    const Error error = config->frame_handler(config->frame_userdata, out->frames, &info, pixels);
    if (!error_is_ok(error)) {
      watch->handler_failed = true;
      out->handler_error = error;
    }
  }
  watch->handled = out->frames;
  framebuffer_consume(ticket);
}

/* The commands the slice left. What they complete can wake a thread that
 * the slice saw waiting for ever. */
static void run_gpu(const Runner_Config *config, Frame_Watch *watch, Runner_Result *out) {
  watch->gpu_records = 0;
  if (!config->gpu_handler || watch->handler_failed) return;
  const Error error = config->gpu_handler(config->gpu_userdata, &watch->gpu_records);
  if (error_is_ok(error)) return;
  watch->handler_failed = true;
  out->handler_error = error;
}

static void take_audio(const Runner_Config *config, Frame_Watch *watch, Runner_Result *out) {
  if (!config->audio_handler || watch->handler_failed) return;
  const Error error = config->audio_handler(config->audio_userdata);
  if (error_is_ok(error)) return;
  watch->handler_failed = true;
  out->handler_error = error;
}

static void record_stop(const Emulator *emulator, const Scheduler_Slice *slice, Runner_Result *out) {
  if (slice->stop_reason == SCHEDULER_STOP_ALL_EXITED) {
    out->outcome = RUNNER_EXITED;
    return;
  }
  out->outcome = RUNNER_STOPPED;
  out->stop_reason = slice->stop_reason;
  if (slice->stop_thread) {
    out->stop_pc = emulator->cpu_backend->get_pc(slice->stop_thread->cpu_state);
    out->stop_thread_id = slice->stop_thread->thread_id;
  }
}

/* True once the run is over, with the outcome set. The order is runner.h's. */
static bool finished(const Emulator *emulator, const Runner_Config *config,
                     const Frame_Watch *watch, const Scheduler_Slice *slice, uint64_t passed,
                     Runner_Result *out) {
  if (watch->handler_failed) {
    out->outcome = RUNNER_HANDLER_FAILED;
  } else if (config->frames != 0 && out->frames >= config->frames) {
    out->outcome = watch->handled == config->frames ? RUNNER_FRAME_GOAL : RUNNER_FRAME_MISSED;
  } else if (slice->kind == SCHEDULER_SLICE_STOPPED) {
    record_stop(emulator, slice, out);
  } else if (slice->kind == SCHEDULER_SLICE_IDLE && slice->timeout_ms == SCHEDULER_SLICE_WAIT_FOREVER &&
             watch->gpu_records == 0) {
    out->outcome = RUNNER_DEADLOCK;
  } else if (passed >= (uint64_t)config->max_ms * VT_CYCLES_PER_MILLISECOND) {
    out->outcome = RUNNER_TIME_LIMIT;
  } else {
    return false;
  }
  return true;
}

Error runner_run(Emulator *emulator, const Runner_Config *config, Runner_Result *out) {
  if (!emulator || !config || !out) return ERR(RESULT_INVALID_ARGUMENT, "runner_run: NULL argument");
  if (config->max_ms == 0) return ERR(RESULT_INVALID_ARGUMENT, "runner_run: no time limit");
  if (!emulator->program_loaded) return ERR(RESULT_INVALID_ARGUMENT, "runner_run: no program loaded");
  if (!emulator->scheduler.config.deterministic) {
    return ERR(RESULT_INVALID_ARGUMENT, "runner_run: the program was not loaded in deterministic mode");
  }
  if (emulator->paused) return ERR(RESULT_INVALID_ARGUMENT, "runner_run: the emulator is paused");

  memset(out, 0, sizeof *out);
  Frame_Watch watch = {.first = framebuffer_published_count()};
  framebuffer_consume(watch.first); /* a frame from before is not this run's */
  const uint64_t start = emulator->scheduler.vt;
  for (;;) {
    const Scheduler_Slice slice = emulator_run_slice(emulator, RUNNER_SLICE_MS, 0);
    take_frame(config, &watch, out);
    run_gpu(config, &watch, out);
    take_audio(config, &watch, out);
    const uint64_t passed = emulator->scheduler.vt - start;
    out->virtual_ms = passed / VT_CYCLES_PER_MILLISECOND;
    if (finished(emulator, config, &watch, &slice, passed, out)) return OK;
  }
}

const char *runner_outcome_name(Runner_Outcome outcome) {
  switch (outcome) {
    case RUNNER_EXITED: return "exited";
    case RUNNER_FRAME_GOAL: return "frame-goal";
    case RUNNER_FRAME_MISSED: return "frame-missed";
    case RUNNER_STOPPED: return "stopped";
    case RUNNER_DEADLOCK: return "deadlock";
    case RUNNER_TIME_LIMIT: return "time-limit";
    case RUNNER_HANDLER_FAILED: return "handler-failed";
  }
  return "unknown";
}
