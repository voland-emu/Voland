/**
 * A program that plays a tone the way libnx's audout does (audoutInitialize,
 * then audoutWaitPlayFinish before each further buffer), on frame_program.h's
 * loop. The tone is a triangle wave of 375 Hz, tone_program_sample. Two
 * buffers are queued at a time; a buffer is no whole number of 5 ms ticks, so
 * most ticks that end one start the next.
 *
 * build_tone_program plays TONE_BUFFERS of them, stops and exits;
 * build_tone_loop_program, which tests/tone_loop_program.txt is as text, goes
 * on for ever. Include after check.h.
 */
#ifndef VOLAND_TESTS_TONE_PROGRAM_H
#define VOLAND_TESTS_TONE_PROGRAM_H

#include "frame_program.h"

#define TONE_PERIOD_FRAMES 128u
#define TONE_BUFFER_FRAMES (13u * TONE_PERIOD_FRAMES)
#define TONE_BUFFERS 5u
#define TONE_FRAMES (TONE_BUFFERS * TONE_BUFFER_FRAMES)
/* The last tick is filled up with silence. */
#define TONE_PLAYED_FRAMES ((TONE_FRAMES + 239u) / 240u * 240u)

#define TONE_LOOP_START 18u /* in k_frame_program_code: the top of its loop */
#define TONE_SLEEP 66u      /* and what follows it */
#define TONE_TAIL ((uint32_t)(sizeof k_frame_program_code / 4u))
#define TONE_AFTER_WAIT (TONE_TAIL - 2u) /* FP_WAIT's branch back to the loop */
#define TONE_CONTINUE (TONE_AFTER_WAIT - 27u)
#define TONE_CODE_WORDS (sizeof k_frame_program_code / 4u + 6u)

enum { TONE_MANAGER = FP_FIRST_FREE_SLOT, TONE_OUT, TONE_EVENT };

/* Frame `frame` of the tone, channel 0 or 1. */
static inline int16_t tone_program_sample(uint32_t frame, uint32_t channel) {
  const uint32_t phase = frame % TONE_PERIOD_FRAMES;
  const uint32_t half = TONE_PERIOD_FRAMES / 2u;
  const int32_t left = (int32_t)(phase < half ? phase : TONE_PERIOD_FRAMES - phase) * 512 - 16384;
  return (int16_t)(channel == 0 ? left : -(left / 2));
}

static inline void tone_command(FP_Builder *b, uint32_t command) {
  (void)fp_send(b, TONE_OUT, FP_DISCARD, &(Message){.command = command});
}

static inline void tone_append(FP_Builder *b) {
  const uint64_t tag = FP_DATA_GVA + FP_READ;
  (void)fp_send(b, TONE_OUT, FP_DISCARD,
                &(Message){.command = 7, .data = &tag, .data_size = 8, .in_count = 1,
                           .in = {{FP_DATA_GVA + FP_READ, 40}}});
}

static inline void tone_wait_played(FP_Builder *b) {
  fp_send(b, TONE_EVENT, FP_DISCARD, NULL)->kind = FP_WAIT;
  (void)fp_send(b, TONE_OUT, FP_DISCARD,
                &(Message){.command = 8, .out_count = 1, .out = {{FP_DATA_GVA + FP_REPLY, 8}}});
}

/* As far as two buffers that play. */
static inline void tone_begin(FP_Builder *b) {
  fp_begin(b);
  const uint32_t size = TONE_BUFFER_FRAMES * 4u;
  CHECK(FP_PIXELS + size <= FP_IOCTLS);
  for (uint32_t i = 0; i < TONE_BUFFER_FRAMES; i++) {
    const int16_t frame[2] = {tone_program_sample(i, 0), tone_program_sample(i, 1)};
    memcpy(b->data + FP_PIXELS + 4u * i, frame, sizeof frame);
  }
  const uint64_t buffer[5] = {0, FP_DATA_GVA + FP_PIXELS, size, size, 0};
  memcpy(b->data + FP_READ, buffer, sizeof buffer);

  fp_get_service(b, "audout:u", TONE_MANAGER);
  const uint32_t open[4] = {48000, 0xCAFE0002u, 0, 0};
  const Buffer name = {FP_DATA_GVA + FP_WINDOW, 0x100};
  (void)fp_send(b, TONE_MANAGER, TONE_OUT,
                &(Message){.command = 3, .data = open, .data_size = 16, .send_pid = true,
                           .handle_count = 1, .handles = {0xFFFF8001u}, .in_count = 1,
                           .out_count = 1, .in = {name}, .out = {name}});
  (void)fp_send(b, TONE_OUT, TONE_EVENT, &(Message){.command = 4});
  tone_append(b);
  tone_append(b);
  tone_command(b, 1);
}

/* The code, with svcResetSignal after each wait (libnx's autoclear):
 * ldr w0, [x24]; svc #0x17; b continue. */
static inline void tone_code(uint32_t code[TONE_CODE_WORDS]) {
  memset(code, 0, TONE_CODE_WORDS * 4u);
  memcpy(code, k_frame_program_code, sizeof k_frame_program_code);
  code[TONE_AFTER_WAIT] = 0x14000002u;
  code[TONE_TAIL] = 0xB9400300u;
  code[TONE_TAIL + 1u] = 0xD40002E1u;
  code[TONE_TAIL + 2u] = 0x14000000u | ((TONE_CONTINUE - (TONE_TAIL + 2u)) & 0x03FFFFFFu);
}

static inline void build_tone_program(Fixture_Buffer *out) {
  static FP_Builder b;
  tone_begin(&b);
  for (uint32_t i = 2; i < TONE_BUFFERS; i++) {
    tone_wait_played(&b);
    tone_append(&b);
  }
  tone_wait_played(&b);
  tone_wait_played(&b);
  tone_command(&b, 2);
  uint32_t code[TONE_CODE_WORDS];
  tone_code(code);
  fp_finish_with_code(&b, code, sizeof code, NULL, 0, out);
}

static inline void build_tone_loop_program(Fixture_Buffer *out) {
  static FP_Builder b;
  tone_begin(&b);
  const uint32_t again = b.steps;
  tone_wait_played(&b);
  tone_append(&b);
  const uint32_t steps = b.steps - again;
  /* Instead of the sleep, back to the last steps:
   * sub x19, x19, #steps * 0x120; movz w20, #steps; b loop. */
  uint32_t code[TONE_CODE_WORDS];
  tone_code(code);
  const uint32_t at = TONE_TAIL + 3u;
  code[TONE_SLEEP] = 0x14000000u | (at - TONE_SLEEP);
  code[at] = 0xD1000273u | steps * (uint32_t)sizeof(FP_Step) << 10;
  code[at + 1u] = 0x52800014u | steps << 5;
  code[at + 2u] = 0x14000000u | ((TONE_LOOP_START - (at + 2u)) & 0x03FFFFFFu);
  fp_finish_with_code(&b, code, sizeof code, NULL, 0, out);
}

#endif /* VOLAND_TESTS_TONE_PROGRAM_H */
