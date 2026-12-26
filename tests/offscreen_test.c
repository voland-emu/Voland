/* platform/cli/offscreen.h on a real WebGPU adapter: what is drawn is what
 * was given. Only built with GPU_BACKEND=webgpu; exits with
 * SKIP_EXIT_CODE where there is no adapter at all. */
#define CHECK_NAME "offscreen_test"
#include "check.h"

#include "common/layout.h"
#include "gpu/command_stream.h"
#include "gpu/completion.h"
#include "gpu/framebuffer.h"
#include "offscreen.h"

#include <string.h>

#define SKIP_EXIT_CODE 77
#define LARGEST_BYTES ((size_t)LAYOUT_FRAMEBUFFER_SLOT_BYTES)

static uint8_t *g_pixels;

static void fill_random(size_t bytes, uint32_t seed) {
  uint32_t x = seed;
  for (size_t i = 0; i < bytes; i++) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_pixels[i] = (uint8_t)(x >> 8);
  }
}

/* Every colour byte must come back as given, and alpha as 255. */
static void expect_drawn(Offscreen *offscreen, uint32_t width, uint32_t height, const uint8_t *pixels) {
  const uint8_t *drawn = NULL;
  const Error error = offscreen_render(offscreen, width, height, pixels, &drawn);
  if (!error_is_ok(error)) fprintf(stderr, "%ux%u: %s\n", width, height, error.message);
  CHECK_OK(error);
  CHECK(drawn != NULL && drawn != pixels);
  const size_t count = (size_t)width * height;
  for (size_t i = 0; i < count; i++) {
    CHECK(memcmp(drawn + 4 * i, pixels + 4 * i, 3) == 0);
    CHECK(drawn[4 * i + 3] == 255);
  }
}

static void expect_random_drawn(Offscreen *offscreen, uint32_t width, uint32_t height) {
  fill_random((size_t)width * height * 4, width * 31 + height);
  expect_drawn(offscreen, width, height, g_pixels);
}

static void test_test_frame(Offscreen *offscreen) {
  CHECK_OK(framebuffer_publish_test_frame());
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  CHECK(framebuffer_acquire(&info, &pixels, &ticket));
  expect_drawn(offscreen, info.width, info.height, pixels);
  framebuffer_consume(ticket);
}

static void test_sizes(Offscreen *offscreen) {
  expect_random_drawn(offscreen, 1, 1);
  expect_random_drawn(offscreen, 64, 3);  /* a row of exactly 256 bytes */
  expect_random_drawn(offscreen, 65, 3);  /* one pixel more: padded rows */
  expect_random_drawn(offscreen, 65, 7);  /* only the height changes */
  expect_random_drawn(offscreen, 3, 200);
  expect_random_drawn(offscreen, 1366, 768);
  expect_random_drawn(offscreen, (uint32_t)LAYOUT_FRAMEBUFFER_MAX_WIDTH,
                      (uint32_t)LAYOUT_FRAMEBUFFER_MAX_HEIGHT);
  expect_random_drawn(offscreen, 2, 2); /* and back */
}

static void test_rejected(Offscreen *offscreen) {
  const uint8_t *drawn = NULL;
  const uint32_t width = (uint32_t)LAYOUT_FRAMEBUFFER_MAX_WIDTH;
  const uint32_t height = (uint32_t)LAYOUT_FRAMEBUFFER_MAX_HEIGHT;
  CHECK_CODE(offscreen_render(offscreen, 0, 1, g_pixels, &drawn), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(offscreen_render(offscreen, 1, 0, g_pixels, &drawn), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(offscreen_render(offscreen, width + 1, 1, g_pixels, &drawn), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(offscreen_render(offscreen, 1, height + 1, g_pixels, &drawn), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(offscreen_render(offscreen, 1, 1, NULL, &drawn), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(offscreen_render(offscreen, 1, 1, g_pixels, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(offscreen_render(NULL, 1, 1, g_pixels, &drawn), RESULT_INVALID_ARGUMENT);
  CHECK(drawn == NULL);
  expect_random_drawn(offscreen, 5, 5); /* a refused call breaks nothing */

  Offscreen *none = offscreen;
  CHECK_CODE(offscreen_create(NULL, &none), RESULT_INVALID_ARGUMENT);
  CHECK(none == NULL);
  offscreen_destroy(NULL);
}

/* The command ring: what cli_test's whole programs do not get to. */
static void test_run_gpu(Offscreen *offscreen) {
  uint32_t records = 9;
  CHECK_CODE(offscreen_run_gpu(NULL, &records), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(offscreen_run_gpu(offscreen, NULL), RESULT_INVALID_ARGUMENT);
  gpu_ring_reset();
  CHECK_OK(offscreen_run_gpu(offscreen, &records));
  CHECK(records == 0);
  /* The completion ring full: it returns, and goes on when there is room. */
  while (completion_push((Completion_Record){.syncpoint_id = 1, .value = 1})) {
  }
  for (uint32_t i = 0; i < 300; i++) {
    CHECK(gpu_ring_reserve(GPU_COMMAND_BARRIER, sizeof(Gpu_Command_Header)) != NULL);
    gpu_ring_commit();
  }
  Gpu_Command_Syncpoint *record = gpu_ring_reserve(GPU_COMMAND_SYNCPOINT, sizeof *record);
  CHECK(record != NULL);
  record->syncpoint_id = 1;
  record->value = 2;
  gpu_ring_commit();
  CHECK_OK(offscreen_run_gpu(offscreen, &records));
  CHECK(records == 300 && !gpu_ring_is_empty());
  Completion_Record done;
  CHECK(completion_pop(&done));
  CHECK_OK(offscreen_run_gpu(offscreen, &records));
  CHECK(records == 1 && gpu_ring_is_empty());
}

int main(void) {
  CHECK(offscreen_available());
  g_pixels = malloc(LARGEST_BYTES);
  CHECK(g_pixels != NULL);
  const Offscreen_Config config = {0};
  Offscreen *offscreen = NULL;
  const Error error = offscreen_create(&config, &offscreen);
  if (error.code == RESULT_NOT_FOUND) {
    printf("[" CHECK_NAME "] skipped, no adapter: %s\n", error.message);
    free(g_pixels);
    return SKIP_EXIT_CODE;
  }
  if (!error_is_ok(error)) fprintf(stderr, "%s\n", error.message);
  CHECK_OK(error);
  CHECK(offscreen_adapter_name(offscreen)[0] != '\0');
  printf("[" CHECK_NAME "] drawing on %s\n", offscreen_adapter_name(offscreen));
  fill_random(4, 1);
  const uint8_t *drawn = NULL;
  CHECK_CODE(offscreen_render(offscreen, 1, 1, g_pixels, &drawn), RESULT_INVALID_ARGUMENT);
  CHECK_OK(layout_create()); /* and that broke nothing */
  test_test_frame(offscreen);
  test_sizes(offscreen);
  test_rejected(offscreen);
  test_run_gpu(offscreen);
  offscreen_destroy(offscreen);
  CHECK_OK(offscreen_create(&config, &offscreen));
  expect_random_drawn(offscreen, 17, 9);
  offscreen_destroy(offscreen);
  layout_destroy();
  free(g_pixels);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
