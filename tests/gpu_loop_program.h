/**
 * gpu_program.h's program made to go on: it clears its frame, shows it, sleeps
 * and starts again, for ever. One round clears 8 KiB GL_CLEARS times, about
 * what one clear of a 1280x720 frame writes, so there is GPU work under way
 * when something else happens to the program. The whole picture is
 * gpu_loop_program_color. tests/gpu_loop_program.txt is it as text.
 */
#ifndef VOLAND_TESTS_GPU_LOOP_PROGRAM_H
#define VOLAND_TESTS_GPU_LOOP_PROGRAM_H

#include "gpu_program.h"

#define GL_CLEARS 450u
#define GL_LOOP_COMMANDS 0x400u /* from GP_COMMANDS: the second pushbuffer */
#define GL_ARGUMENTS 0x1F00u    /* from GP_COMMANDS: what is submitted */
#define GL_LOOP_START 18u       /* in k_frame_program_code: the top of its loop */
#define GL_SLEEP 66u            /* and what follows it: movz, movk, svc, svc */
#define GL_CODE_WORDS (sizeof k_frame_program_code / 4u + 3u)

static const uint8_t gpu_loop_program_color[3] = {0, 255, 102};

/* Submits `count` words at `offset` of the object, which increment syncpoint 1
 * once. The answer goes elsewhere: the request is sent again every round. */
static inline void gl_submit(FP_Builder *b, uint32_t *next_argument, uint32_t offset,
                             uint32_t count) {
  const uint32_t submit[8] = {0, 0, 1, 0x100, 0, 1, GP_COMMANDS_VA + offset, count << 10};
  const uint32_t at = *next_argument;
  *next_argument += sizeof submit;
  CHECK(*next_argument <= FP_PIXELS);
  memcpy(b->data + at, submit, sizeof submit);
  const uint32_t words[2] = {3, 0xC0204808u};
  (void)fp_send(b, FP_NVDRV, FP_DISCARD,
                &(Message){.command = 1, .data = words, .data_size = 8, .in_count = 1,
                           .out_count = 1, .in = {{FP_DATA_GVA + at, sizeof submit}},
                           .out = {{FP_DATA_GVA + FP_REPLY, sizeof submit}}});
}

/* DequeueBuffer and QueueBuffer for buffer 0. */
static inline void gl_present_again(FP_Builder *b) {
  Test_Parcel p = new_parcel();
  const uint32_t dequeue[5] = {0, FRAME_PROGRAM_WIDTH, FRAME_PROGRAM_HEIGHT, 1, 0xB00};
  add_bytes(&p, dequeue, sizeof dequeue);
  fp_transact_at(b, FP_EXPECTED, BQ_DEQUEUE_BUFFER, &p);
  p = new_parcel();
  const Bq_Input input = {.swap_interval = 1};
  add_u32(&p, 0);
  add_object(&p, &input, sizeof input);
  fp_transact_at(b, FP_EXPECTED + PARCEL_BYTES, BQ_QUEUE_BUFFER, &p);
}

static inline void build_gpu_loop_program(Fixture_Buffer *out) {
  static FP_Builder b;
  static GP_Words first, loop;
  fp_begin(&b);
  fp_open_driver(&b);
  fp_open_display(&b);
  fp_open_stray_layer(&b);
  gp_open_channel(&b);
  first.count = loop.count = 0;
  gp_first_commands(&first);
  GP_METHODS(&loop, 0, 0x360, gp_float(0.0f), gp_float(1.0f), gp_float(0.4f), gp_float(1.0f));
  for (uint32_t i = 0; i < GL_CLEARS; i++) GP_METHODS(&loop, 0, 0xE00 + 2 * 3, 0x3C);
  GP_METHODS(&loop, 0, 0x0B2, GP_SYNCPOINT);
  CHECK(first.count * 4u <= GL_LOOP_COMMANDS);
  CHECK(GP_COMMANDS + GL_LOOP_COMMANDS + loop.count * 4u <= GP_COMMANDS + GL_ARGUMENTS);
  memcpy(b.data + GP_COMMANDS, first.words, first.count * 4u);
  memcpy(b.data + GP_COMMANDS + GL_LOOP_COMMANDS, loop.words, loop.count * 4u);
  uint32_t argument = GP_COMMANDS + GL_ARGUMENTS;
  gl_submit(&b, &argument, 0, first.count);
  gl_submit(&b, &argument, GL_LOOP_COMMANDS, loop.count);
  fp_present(&b, 2);
  const uint32_t again = b.steps;
  gl_submit(&b, &argument, GL_LOOP_COMMANDS, loop.count);
  gl_present_again(&b);
  const uint32_t steps = b.steps - again;

  /* SleepThread(16 ms), then, instead of ExitThread, back to the last steps:
   * sub x19, x19, #steps * 0x120; movz w20, #steps; b loop. */
  uint32_t code[GL_CODE_WORDS];
  memcpy(code, k_frame_program_code, sizeof k_frame_program_code);
  const uint32_t tail = sizeof k_frame_program_code / 4u;
  code[GL_SLEEP] = 0xD2848000u;     /* movz x0, #0x2400 */
  code[GL_SLEEP + 1] = 0xF2A01E80u; /* movk x0, #0xF4, lsl 16 */
  code[GL_SLEEP + 3] = 0x14000000u | (tail - (GL_SLEEP + 3));
  code[tail] = 0xD1000273u | steps * (uint32_t)sizeof(FP_Step) << 10;
  code[tail + 1] = 0x52800014u | steps << 5;
  code[tail + 2] = 0x14000000u | ((GL_LOOP_START - (tail + 2)) & 0x03FFFFFFu);
  fp_finish_with_code(&b, code, sizeof code, NULL, 0, out);
}

#endif /* VOLAND_TESTS_GPU_LOOP_PROGRAM_H */
