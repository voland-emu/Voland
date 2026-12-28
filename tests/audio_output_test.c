/**
 * Tests for core/audio/audio_output.{h,c} (docs/DESIGN.md §14): the tick
 * grid, the sum of two sources and its clamp, idle spells, and reset.
 */
#define CHECK_NAME "audio_output_test"
#include "check.h"

#include <string.h>

#include "audio/audio_output.h"
#include "audio/audio_ring.h"
#include "hle/kernel/scheduler.h"

#define TICK 5100000u /* 5 ms at 1.02 GHz */

typedef struct Level {
  bool playing;
  int32_t left, right;
  uint32_t ticks;
} Level;

static bool is_playing(const void *instance) { return ((const Level *)instance)->playing; }
static void render(void *instance, int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES]) {
  Level *level = instance;
  level->ticks++;
  for (uint32_t i = 0; i < AUDIO_OUTPUT_MIX_SAMPLES; i += 2) {
    mix[i] += level->left;
    mix[i + 1] += level->right;
  }
}

static void expect_tick(float left, float right) {
  float samples[AUDIO_OUTPUT_MIX_SAMPLES];
  CHECK(audio_ring_read(samples, 240) == 240);
  for (uint32_t i = 0; i < 240; i++) CHECK(samples[2 * i] == left && samples[2 * i + 1] == right);
}

int main(void) {
  CHECK_OK(layout_create());
  Audio_Output output;
  audio_output_init(&output);
  Level a = {0}, b = {0};
  const Audio_Source source = {is_playing, render, &a};
  CHECK_CODE(audio_output_add_source(&output, (Audio_Source){NULL, render, &a}), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(audio_output_add_source(&output, (Audio_Source){is_playing, NULL, &a}), RESULT_INVALID_ARGUMENT);
  CHECK_OK(audio_output_add_source(&output, source));
  CHECK_OK(audio_output_add_source(&output, (Audio_Source){is_playing, render, &b}));
  CHECK_CODE(audio_output_add_source(&output, source), RESULT_OUT_OF_MEMORY);

  /* Nothing plays. */
  audio_output_update(&output, 3 * TICK);
  CHECK(audio_output_next_deadline(&output, 3 * TICK) == SCHEDULER_NO_DEADLINE);
  CHECK(audio_ring_status().fill_frames == 0 && !audio_ring_status().active);

  /* A source that starts between ticks is heard from the next one on. */
  a = (Level){.playing = true, .left = 16384, .right = -8192};
  const uint64_t now = 3 * TICK + 1000;
  audio_output_update(&output, now);
  CHECK(audio_ring_status().active && audio_ring_status().fill_frames == 0);
  CHECK(audio_output_next_deadline(&output, now) == 4 * TICK);
  audio_output_update(&output, 4 * TICK - 1);
  CHECK(a.ticks == 0);
  audio_output_update(&output, 4 * TICK);
  audio_output_update(&output, 4 * TICK); /* once per tick */
  CHECK(a.ticks == 1 && b.ticks == 0);
  CHECK(audio_output_next_deadline(&output, 4 * TICK) == 5 * TICK);
  expect_tick(0.5f, -0.25f);

  /* Late by less than a tick: the grid stays. */
  b = (Level){.playing = true, .left = 32000, .right = -32000};
  audio_output_update(&output, 5 * TICK + 77);
  expect_tick(32767.0f / 32768.0f, -1.0f);
  CHECK(audio_output_next_deadline(&output, 5 * TICK + 77) == 6 * TICK);

  /* The time nobody played is not made up for. */
  a.playing = b.playing = false;
  audio_output_update(&output, 6 * TICK);
  audio_output_update(&output, 100 * TICK);
  a.playing = true;
  audio_output_update(&output, 100 * TICK + 5);
  CHECK(audio_ring_status().fill_frames == 0);
  audio_output_update(&output, 101 * TICK);
  expect_tick(0.5f, -0.25f);

  /* Reset: time starts again, what is in the ring stays. */
  audio_output_update(&output, 102 * TICK);
  audio_output_reset(&output);
  CHECK(!audio_ring_status().active && audio_ring_status().fill_frames == 240);
  audio_output_update(&output, TICK);
  CHECK(audio_ring_status().fill_frames == 480);

  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
