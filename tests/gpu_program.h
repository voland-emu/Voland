/**
 * A program that has the GPU draw its frame, on frame_program.h's loop: a
 * channel set up as libnx does it, and two pushbuffers as deko3d writes them
 * (engines on their subchannels, a clear through an uploaded macro, a copy
 * from linear to block-linear memory, a scissored clear). The second waits
 * for a syncpoint that the first one increments, and the frame is queued
 * with the second one's fence. gpu_program_pixel is the picture:
 *
 *   left half    the copy: R = 4x, G = 8y, B = 128
 *   right half   the clear: 51, 102, 153
 *   a rectangle  x 40 to 55, y 8 to 23, the second clear: 255, 128, 0
 *
 * tests/gpu_program.txt is this program as text, for the browser test;
 * gpu_program_test checks that it is up to date.
 *
 * It relies on ids being given out from 1 up: files, nvmap objects and
 * syncpoints. Include after check.h.
 */
#ifndef VOLAND_TESTS_GPU_PROGRAM_H
#define VOLAND_TESTS_GPU_PROGRAM_H

#include "frame_program.h"

#define GP_COMMANDS FP_READ                /* .data: object 2, two pages */
#define GP_PICTURE (GP_COMMANDS + 0x1000u) /* the second one: 32x32 linear RGBA */
#define GP_SECOND 0x800u                   /* the second pushbuffer, from GP_COMMANDS */
#define GP_COPY_SIZE 32u
#define GP_MAX_WORDS 0x400u
#define GP_FRAME_VA 0x10000000u /* object 1 */
#define GP_COMMANDS_VA 0x10002000u
#define GP_PICTURE_VA (GP_COMMANDS_VA + 0x1000u)
#define GP_SYNCPOINT 1u

static inline void gpu_program_pixel(uint32_t x, uint32_t y, uint8_t out[3]) {
  if (x < GP_COPY_SIZE) {
    out[0] = (uint8_t)(4 * x);
    out[1] = (uint8_t)(8 * y);
    out[2] = 128;
  } else if (x >= 40 && x < 56 && y >= 8 && y < 24) {
    out[0] = 255;
    out[1] = 128;
    out[2] = 0;
  } else {
    out[0] = 51;
    out[1] = 102;
    out[2] = 153;
  }
}

typedef struct GP_Words {
  uint32_t words[GP_MAX_WORDS];
  uint32_t count;
} GP_Words;

/* `count` values into methods from `method` on. */
static inline void gp_methods(GP_Words *w, uint32_t subchannel, uint32_t method, uint32_t count,
                              const uint32_t *values) {
  CHECK(w->count + 1 + count <= GP_MAX_WORDS);
  w->words[w->count++] = 0x20000000u | count << 16 | subchannel << 13 | method;
  memcpy(w->words + w->count, values, count * 4u);
  w->count += count;
}
#define GP_METHODS(w, subchannel, method, ...)                                            \
  gp_methods(w, subchannel, method,                                                       \
             (uint32_t)(sizeof((const uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t)),      \
             (const uint32_t[]){__VA_ARGS__})

static inline uint32_t gp_float(float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof bits);
  return bits;
}

/* The engines, a macro, the target; everything cleared; syncpoint to 1. */
static inline void gp_first_commands(GP_Words *w) {
  GP_METHODS(w, 0, 0x000, 0xB197); /* 3D */
  GP_METHODS(w, 1, 0x000, 0xB1C0); /* compute */
  GP_METHODS(w, 2, 0x000, 0xA140); /* inline to memory */
  GP_METHODS(w, 3, 0x000, 0x902D); /* 2D */
  GP_METHODS(w, 4, 0x000, 0xB0B5); /* copy */
  /* Macro 3: write its parameter to CLEAR_SURFACE (0x674), end. */
  GP_METHODS(w, 0, 0x045, 0x20);
  GP_METHODS(w, 0, 0x046, 0x21u | 0x674u << 14);
  GP_METHODS(w, 0, 0x046, 0x40u | 1u << 11);
  GP_METHODS(w, 0, 0x046, 0x91u);
  GP_METHODS(w, 0, 0x046, 0x11u);
  GP_METHODS(w, 0, 0x047, 3, 0x20);
  /* Target 0: A8B8G8R8, blocks of two GOBs. */
  GP_METHODS(w, 0, 0x200, 0, GP_FRAME_VA, FRAME_PROGRAM_WIDTH, FRAME_PROGRAM_HEIGHT, 0xD5,
             1u << 4, 1, 0, 0);
  GP_METHODS(w, 0, 0x3FD, FRAME_PROGRAM_WIDTH << 16, FRAME_PROGRAM_HEIGHT << 16);
  GP_METHODS(w, 0, 0x360, gp_float(0.2f), gp_float(0.4f), gp_float(0.6f), gp_float(1.0f));
  GP_METHODS(w, 0, 0xE00 + 2 * 3, 0x3C);
  GP_METHODS(w, 0, 0x0B2, GP_SYNCPOINT);
}

/* Once syncpoint 1 is at 1: the copy, the second clear, syncpoint to 2. */
static inline void gp_second_commands(GP_Words *w) {
  GP_METHODS(w, 6, 0x01C, 1, GP_SYNCPOINT << 8);
  GP_METHODS(w, 4, 0x100, 0, GP_PICTURE_VA, 0, GP_FRAME_VA, GP_COPY_SIZE * 4, 0, GP_COPY_SIZE * 4,
             GP_COPY_SIZE);
  GP_METHODS(w, 4, 0x1C3, 1u << 4, FRAME_PROGRAM_WIDTH * 4, FRAME_PROGRAM_HEIGHT, 1, 0, 0);
  GP_METHODS(w, 4, 0x0C0, 1u | 1u << 7 | 1u << 9);
  GP_METHODS(w, 0, 0x360, gp_float(1.0f), gp_float(0.5f), gp_float(0.0f), gp_float(1.0f));
  GP_METHODS(w, 0, 0x380, 1, 40u | 56u << 16, 8u | 24u << 16);
  GP_METHODS(w, 0, 0x43E, 1u << 8); /* clears heed the scissor */
  GP_METHODS(w, 0, 0xE00 + 2 * 3, 0x3C);
  GP_METHODS(w, 0, 0x0B2, GP_SYNCPOINT);
}

/* An address space (file 2) with objects 1 and 2 (GP_COMMANDS and the page
 * after it) in it, a channel (file 3). */
static inline void gp_open_channel(FP_Builder *b) {
  fp_create_object(b, 2, GP_COMMANDS, 0x2000);
  fp_open_file(b, "/dev/nvhost-as-gpu");
  fp_open_file(b, "/dev/nvhost-gpu");
  const uint32_t space[10] = {1, 0, 0x10000};
  fp_ioctl(b, 2, 0x40284109u, space);
  const uint32_t channel = 3;
  fp_ioctl(b, 2, 0x40044101u, &channel);
  const uint32_t reserve[6] = {4, 0x1000, 1, 0, GP_FRAME_VA, 0};
  fp_ioctl(b, 2, 0xC0184102u, reserve);
  for (uint32_t object = 1; object <= 2; object++) {
    const uint32_t va = object == 1 ? GP_FRAME_VA : GP_COMMANDS_VA;
    const uint32_t map[10] = {1, 0, object, 0x1000, 0, 0, 0x2000, 0, va, 0};
    fp_ioctl(b, 2, 0xC0284106u, map);
  }
  const uint32_t gpfifo[8] = {0x800, 1};
  fp_ioctl(b, 3, 0xC020481Au, gpfifo);
  const uint32_t object_context[4] = {0xB197};
  fp_ioctl(b, 3, 0xC0104809u, object_context);
}

/* SUBMIT_GPFIFO: two entries, and two increments among their commands. */
static inline void gp_submit(FP_Builder *b, const GP_Words *first, const GP_Words *second) {
  CHECK(first->count * 4u <= GP_SECOND && second->count * 4u <= GP_SECOND);
  memcpy(b->data + GP_COMMANDS, first->words, first->count * 4u);
  memcpy(b->data + GP_COMMANDS + GP_SECOND, second->words, second->count * 4u);
  const uint32_t submit[10] = {0, 0, 2, 0x100, 0, 2,
                               GP_COMMANDS_VA, first->count << 10,
                               GP_COMMANDS_VA + GP_SECOND, second->count << 10};
  fp_ioctl(b, 3, 0xC0284808u, submit);
}

static inline void gp_draw(FP_Builder *b) {
  static GP_Words first, second;
  first.count = second.count = 0;
  gp_first_commands(&first);
  gp_second_commands(&second);
  for (uint32_t y = 0; y < GP_COPY_SIZE; y++) {
    for (uint32_t x = 0; x < GP_COPY_SIZE; x++) {
      uint8_t *pixel = b->data + GP_PICTURE + (y * GP_COPY_SIZE + x) * 4;
      gpu_program_pixel(x, y, pixel);
      pixel[3] = 255;
    }
  }

  gp_open_channel(b);
  gp_submit(b, &first, &second);
}

/* The NRO. Free it with fixture_buffer_free. */
static inline void build_gpu_program(Fixture_Buffer *out) {
  static FP_Builder b;
  fp_begin(&b);
  fp_open_driver(&b);
  fp_open_display(&b);
  fp_open_stray_layer(&b);
  gp_draw(&b);
  fp_present(&b, 2);
  fp_finish(&b, NULL, 0, out);
}

#endif /* VOLAND_TESTS_GPU_PROGRAM_H */
