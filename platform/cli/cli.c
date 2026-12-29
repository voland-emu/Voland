#include "cli.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "audio/audio_ring.h"
#include "audio_capture.h"
#include "common/layout.h"
#include "emulator.h"
#include "file_source.h"
#include "frame_image.h"
#include "gpu/framebuffer.h"
#include "offscreen.h"
#include "options.h"
#include "runner.h"

#define MS_PER_SECOND 1000u

/* What one command holds while it runs. */
typedef struct Session {
  const Cli_Options *options;
  FILE *out;
  FILE *err;
  Offscreen *offscreen; /* NULL without a renderer */
  uint8_t *pixels;      /* the last frame, room for the largest one */
  Frame_Image image;    /* over `pixels`; pixels NULL while there is none */
  Audio_Capture *audio; /* NULL unless an option asks for the sound */
  bool gpu_failed;
} Session;

static Cli_Exit fail(const Session *session, Cli_Exit code, const char *what, const char *why) {
  fprintf(session->err, "voland-cli: %s: %s\n", what, why ? why : "unknown error");
  return code;
}

static Error keep_frame(void *userdata, uint32_t number, const Framebuffer_Info *info,
                        const uint8_t *pixels) {
  (void)number;
  Session *session = userdata;
  memcpy(session->pixels, pixels,
         (size_t)info->width * info->height * LAYOUT_FRAMEBUFFER_BYTES_PER_PIXEL);
  session->image =
      (Frame_Image){.width = info->width, .height = info->height, .pixels = session->pixels};
  return OK;
}

static Error run_gpu(void *userdata, uint32_t *out_records) {
  Session *session = userdata;
  const Error error = offscreen_run_gpu(session->offscreen, out_records);
  session->gpu_failed = !error_is_ok(error);
  return error;
}

static bool same_colours(const Frame_Image *a, const Frame_Image *b) {
  const Frame_Hash first = frame_image_hash(a);
  const Frame_Hash second = frame_image_hash(b);
  return frame_hash_equal(&first, &second);
}

/* Draws the frame if asked to, ends the report line with its hash, and
 * checks and dumps it. `code` is the run's own verdict; it wins over a hash
 * mismatch or a missing frame. */
static Cli_Exit finish_frame(Session *session, Cli_Exit code) {
  const Cli_Options *options = session->options;
  if (!session->image.pixels) {
    fputc('\n', session->out);
    if (code != CLI_EXIT_OK || (!options->has_expected_hash && !options->dump_path)) return code;
    return fail(session, CLI_EXIT_GOAL_MISSED, "frame", "the program showed none");
  }

  Frame_Image image = session->image;
  if (session->offscreen) {
    const uint8_t *drawn = NULL;
    const Error error =
        offscreen_render(session->offscreen, image.width, image.height, image.pixels, &drawn);
    if (!error_is_ok(error)) {
      fputc('\n', session->out);
      return fail(session, CLI_EXIT_RENDER_FAILED, "drawing the frame", error.message);
    }
    image.pixels = drawn;
  }
  const Frame_Hash hash = frame_image_hash(&image);
  char text[FRAME_HASH_HEX_BYTES];
  frame_hash_format(&hash, text);
  fprintf(session->out, " hash=%s\n", text);

  if (options->dump_path) {
    const Error error = frame_image_write_ppm(&image, options->dump_path);
    if (!error_is_ok(error)) return fail(session, CLI_EXIT_HOST_ERROR, options->dump_path, error.message);
  }
  if (session->offscreen && !same_colours(&image, &session->image)) {
    return fail(session, CLI_EXIT_RENDER_FAILED, "drawing the frame",
                "the drawn frame differs from the published one");
  }
  if (code != CLI_EXIT_OK) return code;
  if (options->has_expected_hash && !frame_hash_equal(&hash, &options->expected_hash)) {
    frame_hash_format(&options->expected_hash, text);
    fprintf(session->err, "voland-cli: hash mismatch, expected %s\n", text);
    return CLI_EXIT_HASH_MISMATCH;
  }
  return CLI_EXIT_OK;
}

/* Goes on with the report line. */
static void report_audio(Session *session, uint64_t frames, const Frame_Hash *hash) {
  char text[FRAME_HASH_HEX_BYTES];
  frame_hash_format(hash, text);
  fprintf(session->out, " audio_ms=%" PRIu64 " audio_hash=%s",
          frames * MS_PER_SECOND / AUDIO_RING_SAMPLE_RATE_HZ, text);
}

/* As for the frame, the run's own verdict wins. */
static Cli_Exit check_audio(const Session *session, Cli_Exit code, const Frame_Hash *hash) {
  const Cli_Options *options = session->options;
  if (code != CLI_EXIT_OK || !options->has_expected_audio_hash ||
      frame_hash_equal(hash, &options->expected_audio_hash)) {
    return code;
  }
  char text[FRAME_HASH_HEX_BYTES];
  frame_hash_format(&options->expected_audio_hash, text);
  fprintf(session->err, "voland-cli: audio hash mismatch, expected %s\n", text);
  return CLI_EXIT_HASH_MISMATCH;
}

static const char *stop_reason_name(Scheduler_Stop_Reason reason) {
  switch (reason) {
    case SCHEDULER_STOP_FAULT: return "fault";
    case SCHEDULER_STOP_HALT: return "halt";
    case SCHEDULER_STOP_BREAKPOINT: return "breakpoint";
    case SCHEDULER_STOP_NONE:
    case SCHEDULER_STOP_ALL_EXITED: break;
  }
  return "unknown";
}

static Cli_Exit run_verdict(const Cli_Options *options, Runner_Outcome outcome) {
  switch (outcome) {
    case RUNNER_EXITED: return options->frames == 0 ? CLI_EXIT_OK : CLI_EXIT_GOAL_MISSED;
    case RUNNER_FRAME_GOAL: return CLI_EXIT_OK;
    case RUNNER_FRAME_MISSED: return CLI_EXIT_GOAL_MISSED;
    case RUNNER_STOPPED: return CLI_EXIT_GUEST_STOPPED;
    case RUNNER_DEADLOCK: return CLI_EXIT_DEADLOCK;
    case RUNNER_TIME_LIMIT: return CLI_EXIT_TIME_LIMIT;
    case RUNNER_HANDLER_FAILED: break;
  }
  return CLI_EXIT_HOST_ERROR;
}

static Cli_Exit run_loaded(Session *session, Emulator *emulator) {
  const Cli_Options *options = session->options;
  const Runner_Config config = {.frames = options->frames,
                                .max_ms = options->max_ms,
                                .frame_handler = keep_frame,
                                .frame_userdata = session,
                                .gpu_handler = session->offscreen ? run_gpu : NULL,
                                .gpu_userdata = session,
                                .audio_handler = session->audio ? audio_capture_drain : NULL,
                                .audio_userdata = session->audio};
  Runner_Result result;
  const Error error = runner_run(emulator, &config, &result);
  if (!error_is_ok(error)) return fail(session, CLI_EXIT_HOST_ERROR, "run", error.message);
  if (session->gpu_failed) {
    return fail(session, CLI_EXIT_RENDER_FAILED, "GPU commands", result.handler_error.message);
  }
  if (result.outcome == RUNNER_HANDLER_FAILED) {
    return fail(session, CLI_EXIT_HOST_ERROR, "recording the sound", result.handler_error.message);
  }
  uint64_t audio_frames = 0;
  Frame_Hash audio_hash = {{0}};
  if (session->audio) {
    const Error finished = audio_capture_finish(session->audio, &audio_frames, &audio_hash);
    if (!error_is_ok(finished)) {
      return fail(session, CLI_EXIT_HOST_ERROR, "recording the sound", finished.message);
    }
  }
  fprintf(session->out, "outcome=%s frames=%" PRIu32 " virtual_ms=%" PRIu64,
          runner_outcome_name(result.outcome), result.frames, result.virtual_ms);
  if (result.outcome == RUNNER_STOPPED) {
    fprintf(session->out, " reason=%s pc=0x%" PRIx64 " thread=%" PRIu64,
            stop_reason_name(result.stop_reason), result.stop_pc, result.stop_thread_id);
  }
  if (session->audio) report_audio(session, audio_frames, &audio_hash);
  const Cli_Exit code = finish_frame(session, run_verdict(options, result.outcome));
  return session->audio ? check_audio(session, code, &audio_hash) : code;
}

static Cli_Exit run_with_audio(Session *session, Emulator *emulator) {
  const Cli_Options *options = session->options;
  if (options->audio_dump_path || options->has_expected_audio_hash) {
    const Error error = audio_capture_create(options->audio_dump_path, &session->audio);
    if (!error_is_ok(error)) {
      return fail(session, CLI_EXIT_HOST_ERROR,
                  options->audio_dump_path ? options->audio_dump_path : "sound", error.message);
    }
  }
  const Cli_Exit code = run_loaded(session, emulator);
  audio_capture_destroy(session->audio);
  session->audio = NULL;
  return code;
}

static Cli_Exit command_run(Session *session) {
  /* Too large for the stack; one command runs at a time. */
  static Emulator emulator;
  const Cli_Options *options = session->options;
  File_Source file;
  Error error = file_source_open(&file, options->input_path);
  if (!error_is_ok(error)) {
    return fail(session, CLI_EXIT_LOAD_FAILED, options->input_path, error.message);
  }
  error = emulator_create(&emulator);
  if (!error_is_ok(error)) {
    file_source_close(&file);
    return fail(session, CLI_EXIT_HOST_ERROR, "starting the emulator", error.message);
  }
  emulator.deterministic_time = true;
  if (session->offscreen) error = emulator_set_external_gpu(&emulator, true);
  if (error_is_ok(error)) error = emulator_load_program(&emulator, &file.source, options->aslr_seed);
  const Cli_Exit code =
      error_is_ok(error) ? run_with_audio(session, &emulator)
                         : fail(session, CLI_EXIT_LOAD_FAILED, options->input_path, error.message);
  emulator_destroy(&emulator);
  file_source_close(&file); /* the program read it while it ran */
  return code;
}

static Cli_Exit command_test_frame(Session *session) {
  const Error created = layout_create();
  if (!error_is_ok(created)) {
    return fail(session, CLI_EXIT_HOST_ERROR, "reserving memory", created.message);
  }
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  Cli_Exit code = CLI_EXIT_OK;
  const Error published = framebuffer_publish_test_frame();
  if (!error_is_ok(published) || !framebuffer_acquire(&info, &pixels, &ticket)) {
    code = fail(session, CLI_EXIT_HOST_ERROR, "test frame", published.message);
  } else {
    (void)keep_frame(session, ticket, &info, pixels);
    framebuffer_consume(ticket);
    fprintf(session->out, "outcome=test-frame frames=1");
    code = finish_frame(session, CLI_EXIT_OK);
  }
  layout_destroy();
  return code;
}

static Cli_Exit open_renderer(Session *session) {
  const Offscreen_Config config = {.software_adapter =
                                       session->options->adapter == CLI_ADAPTER_SOFTWARE};
  const Error error = offscreen_create(&config, &session->offscreen);
  if (!error_is_ok(error)) {
    const bool no_gpu = error.code == RESULT_NOT_IMPLEMENTED || error.code == RESULT_NOT_FOUND;
    return fail(session, no_gpu ? CLI_EXIT_NO_GPU : CLI_EXIT_RENDER_FAILED, "WebGPU", error.message);
  }
  log_info("[cli] drawing on %s", offscreen_adapter_name(session->offscreen));
  return CLI_EXIT_OK;
}

Cli_Exit cli_main(int argc, const char *const *argv, FILE *out, FILE *err) {
  Cli_Options options;
  char message[CLI_ERROR_BYTES];
  if (!cli_options_parse(argc, argv, &options, message)) {
    fprintf(err, "voland-cli: %s\n\n%s", message, cli_usage());
    return CLI_EXIT_USAGE;
  }
  if (options.command == CLI_COMMAND_HELP) {
    fputs(cli_usage(), out);
    return CLI_EXIT_OK;
  }
  log_set_minimum_level(options.log_level);

  Session session = {.options = &options, .out = out, .err = err};
  Cli_Exit code = CLI_EXIT_OK;
  if (options.renderer == CLI_RENDERER_WEBGPU) code = open_renderer(&session);
  if (code == CLI_EXIT_OK) {
    session.pixels = malloc((size_t)LAYOUT_FRAMEBUFFER_SLOT_BYTES);
    if (!session.pixels) {
      code = fail(&session, CLI_EXIT_HOST_ERROR, "frame buffer", "out of memory");
    } else {
      code = options.command == CLI_COMMAND_RUN ? command_run(&session) : command_test_frame(&session);
    }
  }
  free(session.pixels);
  offscreen_destroy(session.offscreen);
  return code;
}
