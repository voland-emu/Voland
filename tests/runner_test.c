/* platform/cli/runner.h: every outcome over real guest code. No guest can
 * show a frame before vi: (Phase 4), so the frames come from the
 * scheduler's round handler, which runs inside the slice as a guest's
 * would. Needs a backend that executes. */
#define CHECK_NAME "runner_test"
#include "check.h"

#include "cli_programs.h"
#include "runner.h"

#define PC_OF(index) (g_emu.process.modules[0].base_gva + FIXTURE_NRO_HEADER_SIZE + 4u * (index))

static Emulator g_emu;

/* Publishes `per_ms` frames in every millisecond the scheduler visits from
 * `first_ms` on, until `total` are out. Each is filled with its number. */
typedef struct Painter {
  uint32_t first_ms;
  uint32_t per_ms;
  uint32_t total;
  uint32_t painted;
  uint64_t next_ms; /* the handler can run more than once per round */
} Painter;

static void paint(Scheduler *sched, void *userdata) {
  Painter *painter = userdata;
  const uint64_t ms = sched->vt / VT_CYCLES_PER_MILLISECOND;
  if (ms < painter->first_ms || ms < painter->next_ms) return;
  painter->next_ms = ms + 1;
  for (uint32_t i = 0; i < painter->per_ms && painter->painted < painter->total; i++) {
    uint8_t *pixels = framebuffer_begin();
    CHECK(pixels != NULL);
    painter->painted++;
    memset(pixels, (int)painter->painted, 4 * 2 * 1);
    const Framebuffer_Info info = {.width = 2, .height = 1, .format = FRAMEBUFFER_FORMAT_RGBA8};
    CHECK_OK(framebuffer_publish(&info));
  }
}

typedef struct Seen {
  uint32_t calls;
  uint32_t last;
  uint32_t fail_on; /* 0: never */
} Seen;

static Error see(void *userdata, uint32_t number, const Framebuffer_Info *info, const uint8_t *pixels) {
  Seen *seen = userdata;
  seen->calls++;
  seen->last = number;
  CHECK(info->width == 2 && info->height == 1);
  CHECK(pixels[0] == (uint8_t)number && pixels[7] == (uint8_t)number);
  if (number == seen->fail_on) return ERR(RESULT_IO_ERROR, "the test's handler gave up");
  return OK;
}

static void load(const uint32_t *code, size_t size, bool deterministic, Painter *painter) {
  Fixture_Buffer image;
  build_program(code, size, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  CHECK_OK(emulator_create(&g_emu));
  g_emu.deterministic_time = deterministic;
  CHECK_OK(emulator_load_program(&g_emu, &source, 0));
  fixture_buffer_free(&image);
  if (painter) {
    g_emu.scheduler.config.round_handler = paint;
    g_emu.scheduler.config.round_userdata = painter;
    g_emu.scheduler.config.deadline_handler = NULL; /* it shares the userdata */
  }
}
#define LOAD(code, painter) load(code, sizeof(code), true, painter)

static Runner_Result run(uint32_t frames, uint32_t max_ms, Seen *seen) {
  const Runner_Config config = {.frames = frames,
                                .max_ms = max_ms,
                                .frame_handler = seen ? see : NULL,
                                .frame_userdata = seen};
  Runner_Result result;
  memset(&result, 0xA5, sizeof result); /* nothing may be left over from the caller */
  CHECK_OK(runner_run(&g_emu, &config, &result));
  return result;
}

static void test_endings(void) {
  LOAD(k_program_exit, NULL);
  Runner_Result r = run(0, 1000, NULL);
  CHECK(r.outcome == RUNNER_EXITED && r.frames == 0 && r.virtual_ms <= 2);
  emulator_destroy(&g_emu);

  LOAD(k_program_break, NULL);
  r = run(0, 1000, NULL);
  CHECK(r.outcome == RUNNER_STOPPED && r.stop_reason == SCHEDULER_STOP_BREAKPOINT);
  CHECK(r.stop_pc == PC_OF(1) && r.stop_thread_id == g_emu.main_thread.thread_id);
  emulator_destroy(&g_emu);

  LOAD(k_program_fault, NULL);
  r = run(0, 1000, NULL);
  CHECK(r.outcome == RUNNER_STOPPED && r.stop_reason == SCHEDULER_STOP_FAULT);
  CHECK(r.stop_pc == PC_OF(1));
  emulator_destroy(&g_emu);

  LOAD(k_program_wait_forever, NULL);
  r = run(0, 1000, NULL);
  CHECK(r.outcome == RUNNER_DEADLOCK && r.virtual_ms <= 2);
  emulator_destroy(&g_emu);

  LOAD(k_program_loop, NULL);
  r = run(0, 7, NULL);
  CHECK(r.outcome == RUNNER_TIME_LIMIT && r.virtual_ms == 7);
  /* A second run counts from its own start. */
  r = run(0, 5, NULL);
  CHECK(r.outcome == RUNNER_TIME_LIMIT && r.virtual_ms == 5);
  emulator_destroy(&g_emu);

  /* A sleep is waited out in virtual time, and can pass the limit. */
  LOAD(k_program_sleep_then_exit, NULL);
  r = run(0, 1000, NULL);
  CHECK(r.outcome == RUNNER_EXITED);
  CHECK(r.virtual_ms >= PROGRAM_SLEEP_MS && r.virtual_ms <= PROGRAM_SLEEP_MS + 3);
  emulator_destroy(&g_emu);
  LOAD(k_program_sleep_then_exit, NULL);
  r = run(0, 10, NULL);
  CHECK(r.outcome == RUNNER_TIME_LIMIT && r.virtual_ms >= 10);
  emulator_destroy(&g_emu);
}

static void test_frames(void) {
  /* One frame a millisecond from the third on. */
  Painter painter = {.first_ms = 2, .per_ms = 1, .total = 10};
  Seen seen = {0};
  LOAD(k_program_loop, &painter);
  Runner_Result r = run(1, 1000, &seen);
  CHECK(r.outcome == RUNNER_FRAME_GOAL && r.frames == 1 && r.virtual_ms == 3);
  CHECK(seen.calls == 1 && seen.last == 1);
  emulator_destroy(&g_emu);

  painter = (Painter){.first_ms = 2, .per_ms = 1, .total = 10};
  seen = (Seen){0};
  LOAD(k_program_loop, &painter);
  r = run(3, 1000, &seen);
  CHECK(r.outcome == RUNNER_FRAME_GOAL && r.frames == 3 && r.virtual_ms == 5);
  CHECK(seen.calls == 3 && seen.last == 3);
  emulator_destroy(&g_emu);

  /* No handler: counted, and slots are still freed. */
  painter = (Painter){.first_ms = 0, .per_ms = 1, .total = 10};
  LOAD(k_program_loop, &painter);
  r = run(0, 20, NULL);
  CHECK(r.outcome == RUNNER_TIME_LIMIT && r.frames == 10);
  emulator_destroy(&g_emu);

  /* Two a millisecond: frame 3 is replaced by 4 before the loop looks. */
  painter = (Painter){.first_ms = 0, .per_ms = 2, .total = 10};
  seen = (Seen){0};
  LOAD(k_program_loop, &painter);
  r = run(3, 1000, &seen);
  CHECK(r.outcome == RUNNER_FRAME_MISSED && r.frames == 4 && seen.calls == 2 && seen.last == 4);
  emulator_destroy(&g_emu);
  painter = (Painter){.first_ms = 0, .per_ms = 2, .total = 10};
  LOAD(k_program_loop, &painter);
  r = run(4, 1000, NULL);
  CHECK(r.outcome == RUNNER_FRAME_GOAL && r.frames == 4);
  emulator_destroy(&g_emu);

  /* A frame left over from before the run is not the run's. */
  LOAD(k_program_loop, NULL);
  CHECK_OK(framebuffer_publish_test_frame());
  CHECK_OK(framebuffer_publish_test_frame());
  seen = (Seen){0};
  r = run(1, 3, &seen);
  CHECK(r.outcome == RUNNER_TIME_LIMIT && r.frames == 0 && seen.calls == 0);
  emulator_destroy(&g_emu);
}

/* Several outcomes after one slice. */
static void test_precedence(void) {
  Painter painter = {.per_ms = 1, .total = 1};
  Seen seen = {.fail_on = 1};
  LOAD(k_program_break, &painter);
  Runner_Result r = run(1, 1, &seen);
  CHECK(r.outcome == RUNNER_HANDLER_FAILED && r.frames == 1);
  CHECK(r.handler_error.code == RESULT_IO_ERROR);
  emulator_destroy(&g_emu);

  painter = (Painter){.per_ms = 1, .total = 1};
  LOAD(k_program_break, &painter);
  r = run(1, 1, NULL);
  CHECK(r.outcome == RUNNER_FRAME_GOAL);
  emulator_destroy(&g_emu);

  painter = (Painter){.per_ms = 2, .total = 2};
  LOAD(k_program_break, &painter);
  r = run(1, 1, NULL);
  CHECK(r.outcome == RUNNER_FRAME_MISSED);
  emulator_destroy(&g_emu);

  LOAD(k_program_break, NULL);
  r = run(1, 1, NULL);
  CHECK(r.outcome == RUNNER_STOPPED);
  emulator_destroy(&g_emu);
}

typedef struct Fake_Gpu {
  uint32_t calls;
  uint32_t busy_for; /* calls that still find records */
  uint32_t fail_on;
} Fake_Gpu;

static Error work(void *userdata, uint32_t *out_records) {
  Fake_Gpu *gpu = userdata;
  gpu->calls++;
  *out_records = gpu->calls <= gpu->busy_for ? 3 : 0;
  return gpu->calls == gpu->fail_on ? ERR(RESULT_IO_ERROR, "the test's GPU gave up") : OK;
}

static Runner_Result run_with_gpu(Runner_Config config, Fake_Gpu *gpu) {
  config.gpu_handler = work;
  config.gpu_userdata = gpu;
  Runner_Result result;
  CHECK_OK(runner_run(&g_emu, &config, &result));
  emulator_destroy(&g_emu);
  return result;
}

static void test_gpu_handler(void) {
  /* After every slice. */
  Fake_Gpu gpu = {.busy_for = 2};
  LOAD(k_program_loop, NULL);
  Runner_Result r = run_with_gpu((Runner_Config){.max_ms = 7}, &gpu);
  CHECK(r.outcome == RUNNER_TIME_LIMIT && gpu.calls == 7);

  /* Nobody is stuck for good while the GPU still completes something. */
  gpu = (Fake_Gpu){.busy_for = 3};
  LOAD(k_program_wait_forever, NULL);
  r = run_with_gpu((Runner_Config){.max_ms = 1000}, &gpu);
  CHECK(r.outcome == RUNNER_DEADLOCK && gpu.calls == 4);

  /* Its error ends the run, before a stop that came with it. */
  gpu = (Fake_Gpu){.fail_on = 1};
  LOAD(k_program_break, NULL);
  r = run_with_gpu((Runner_Config){.max_ms = 1000}, &gpu);
  CHECK(r.outcome == RUNNER_HANDLER_FAILED && gpu.calls == 1);
  CHECK(r.handler_error.code == RESULT_IO_ERROR);

  /* Not called once the frame's handler has failed: that error stays. */
  Painter painter = {.per_ms = 1, .total = 1};
  Seen seen = {.fail_on = 1};
  gpu = (Fake_Gpu){0};
  LOAD(k_program_loop, &painter);
  r = run_with_gpu((Runner_Config){.max_ms = 1000, .frame_handler = see, .frame_userdata = &seen}, &gpu);
  CHECK(r.outcome == RUNNER_HANDLER_FAILED && gpu.calls == 0);
}

static void test_deterministic(void) {
  Runner_Result results[2];
  memset(results, 0, sizeof results);
  for (int i = 0; i < 2; i++) {
    Painter painter = {.first_ms = 5, .per_ms = 1, .total = 4};
    LOAD(k_program_sleep_then_exit, &painter);
    results[i] = run(0, 1000, NULL);
    emulator_destroy(&g_emu);
  }
  CHECK(results[0].outcome == RUNNER_EXITED && results[1].outcome == RUNNER_EXITED);
  CHECK(results[0].frames >= 1 && results[0].frames == results[1].frames);
  CHECK(results[0].virtual_ms == results[1].virtual_ms);
}

static void test_rejected(void) {
  const Runner_Config good = {.max_ms = 10};
  const Runner_Config no_limit = {.max_ms = 0};
  Runner_Result r;
  CHECK_OK(emulator_create(&g_emu));
  CHECK_CODE(runner_run(&g_emu, &good, &r), RESULT_INVALID_ARGUMENT); /* nothing loaded */
  emulator_destroy(&g_emu);

  LOAD(k_program_loop, NULL);
  CHECK_CODE(runner_run(NULL, &good, &r), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(runner_run(&g_emu, NULL, &r), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(runner_run(&g_emu, &good, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(runner_run(&g_emu, &no_limit, &r), RESULT_INVALID_ARGUMENT);
  emulator_pause(&g_emu);
  CHECK_CODE(runner_run(&g_emu, &good, &r), RESULT_INVALID_ARGUMENT);
  CHECK(g_emu.scheduler.vt == 0); /* none of them ran anything */
  emulator_resume(&g_emu);
  CHECK_OK(runner_run(&g_emu, &good, &r));
  emulator_destroy(&g_emu);

  load(k_program_loop, sizeof k_program_loop, false, NULL);
  CHECK_CODE(runner_run(&g_emu, &good, &r), RESULT_INVALID_ARGUMENT);
  emulator_destroy(&g_emu);
}

static void test_names(void) {
  static const char *const names[] = {"exited",   "frame-goal", "frame-missed",  "stopped",
                                      "deadlock", "time-limit", "handler-failed"};
  for (int i = 0; i <= RUNNER_HANDLER_FAILED; i++) {
    CHECK(strcmp(runner_outcome_name((Runner_Outcome)i), names[i]) == 0);
  }
}

int main(void) {
  test_names();
  if (strcmp(cpu_get_active_backend()->name, "interpreter") != 0) {
    printf("[" CHECK_NAME "] this backend does not execute; the runs are skipped\n");
    return 0;
  }
  test_endings();
  test_frames();
  test_precedence();
  test_gpu_handler();
  test_deterministic();
  test_rejected();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
