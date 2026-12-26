/**
 * gpu_program.h's program with draws in its second pushbuffer, set up as
 * deko3d does it. gpu_draw_program_pixel is the picture:
 *
 *   the clear            51, 102, 153
 *   a triangle           from vertices, the upper left corner: 255, 128, 0
 *   a rectangle          x 36 to 47, y 8 to 23, a strip through 16-bit
 *                        indices, from the same vertices: 0, 255, 102
 *   two rectangles       x 50 to 55 and 56 to 61, y 4 to 27: a triangle over
 *                        everything whose corners are constants, scissored.
 *                        The color, a constant too, is changed between the
 *                        two draws: 255, 0, 0 and 0, 0, 255
 *   two crossing         x 22 to 33, y 14 to 29: two such triangles that lean
 *   triangles            against each other, with a depth buffer. The one that
 *                        is drawn first is in front to the left of x = 28:
 *                        255, 0, 255 and 0, 0, 0
 *
 * Every shape has one color, so the picture is the same on every adapter.
 * tests/gpu_draw_program.txt is it as text.
 */
#ifndef VOLAND_TESTS_GPU_DRAW_PROGRAM_H
#define VOLAND_TESTS_GPU_DRAW_PROGRAM_H

#include "gpu_program.h"
#include "shader_assembler.h"

/* In the page after the commands. */
#define GD_VERTEX_PROGRAM 0x000u
#define GD_TABLE_PROGRAM 0x200u
#define GD_FRAGMENT_PROGRAM 0x400u
#define GD_CONSTANTS 0x600u
#define GD_CONSTANT_BYTES 0x100u
#define GD_VERTICES 0x700u
#define GD_INDICES 0x900u
#define GD_VERTEX_COUNT 7u
#define GD_VERTEX_BYTES 24u
#define GD_TRIANGLES 4u /* topologies */
#define GD_STRIP 5u
#define GD_DEPTH_VA 0x10010000u /* object 3: pixels of 4 bytes, blocks of one GOB */
#define GD_DEPTH_BYTES 0x2000u

static inline void gpu_draw_program_pixel(uint32_t x, uint32_t y, uint8_t out[3]) {
  static const uint8_t k_colors[7][3] = {
      {51, 102, 153}, {255, 128, 0}, {0, 255, 102}, {255, 0, 0}, {0, 0, 255},
      {255, 0, 255}, {0, 0, 0}};
  uint32_t shape = 0;
  if (x + y < 32) shape = 1;
  if (x >= 36 && x < 48 && y >= 8 && y < 24) shape = 2;
  if (x >= 50 && x < 62 && y >= 4 && y < 28) shape = x < 56 ? 3 : 4;
  if (x >= 22 && x < 34 && y >= 14 && y < 30) shape = x < 28 ? 5 : 6;
  memcpy(out, k_colors[shape], 3);
}

static inline void gd_scissor(GP_Words *w, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1) {
  GP_METHODS(w, 0, 0x380, 1, x0 | x1 << 16, y0 | y1 << 16);
}

/* The three corners' color, at 0x30 of the constants. */
static inline void gd_color(GP_Words *w, float red, float blue) {
  GP_METHODS(w, 0, 0x8E3, 0x30);
  for (uint32_t i = 0; i < 3; i++) {
    GP_METHODS(w, 0, 0x8E4, gp_float(red), 0, gp_float(blue), gp_float(1.0f));
  }
}

/* The three corners themselves, at 0: over everything, with a depth of 0.5 at
 * x = 28, and `slope` more for every half of the picture to the right. */
static inline void gd_leaning_corners(GP_Words *w, float slope) {
  static const float k_corners[3][2] = {{-1, 1}, {3, 1}, {-1, -3}};
  GP_METHODS(w, 0, 0x8E3, 0);
  for (uint32_t i = 0; i < 3; i++) {
    const float x = k_corners[i][0];
    GP_METHODS(w, 0, 0x8E4, gp_float(x), gp_float(k_corners[i][1]),
               gp_float(0.5f + slope * (x + 0.125f)), gp_float(1.0f));
  }
}

static inline void gd_draw_arrays(GP_Words *w, uint32_t topology, uint32_t count) {
  GP_METHODS(w, 0, 0x586, topology);
  GP_METHODS(w, 0, 0x35D, 0, count);
  GP_METHODS(w, 0, 0x585, 0);
}

static inline void gd_second_commands(GP_Words *w) {
  const uint32_t va = GP_PICTURE_VA;
  GP_METHODS(w, 6, 0x01C, 1, GP_SYNCPOINT << 8);
  /* The viewport, row 0 at the top, and depth from 0 to 1. */
  GP_METHODS(w, 0, 0x300, FRAME_PROGRAM_WIDTH << 16, FRAME_PROGRAM_HEIGHT << 16);
  GP_METHODS(w, 0, 0x280, gp_float(32), gp_float(-16), gp_float(1), gp_float(32), gp_float(16), 0);
  gd_scissor(w, 0, 0xFFFF, 0, 0xFFFF);
  GP_METHODS(w, 0, 0x4EB, 0);
  GP_METHODS(w, 0, 0x64B, 1);
  GP_METHODS(w, 0, 0x64F, 0x181D);
  GP_METHODS(w, 0, 0x35F, 1);
  /* One target, all channels; rasterize, nothing culled. */
  GP_METHODS(w, 0, 0x487, 1 | 076543210u << 4);
  GP_METHODS(w, 0, 0x680, 0x1111);
  GP_METHODS(w, 0, 0x0DF, 1);
  GP_METHODS(w, 0, 0x646, 0);
  GP_METHODS(w, 0, 0x5A1, 1);
  GP_METHODS(w, 0, 0x593, 1u << 12);
  GP_METHODS(w, 0, 0x36B, 0x1B02, 0x1B02);
  GP_METHODS(w, 0, 0x4EC, gp_float(1));
  GP_METHODS(w, 0, 0x546, gp_float(1));
  /* The programs; attributes 0 and 1 of stream 0, float3 both. */
  GP_METHODS(w, 0, 0x582, 0, va);
  GP_METHODS(w, 0, 0x810, 0x11, GD_VERTEX_PROGRAM);
  GP_METHODS(w, 0, 0x850, 0x51, GD_FRAGMENT_PROGRAM);
  GP_METHODS(w, 0, 0x458, 0x02u << 21 | 7u << 27, 12u << 7 | 0x02u << 21 | 7u << 27);
  uint32_t unused[30];
  for (uint32_t i = 0; i < 30; i++) unused[i] = 1u << 6 | 0x12u << 21 | 7u << 27;
  gp_methods(w, 0, 0x45A, 30, unused);
  GP_METHODS(w, 0, 0x700, GD_VERTEX_BYTES | 1u << 12, 0, va + GD_VERTICES);
  GP_METHODS(w, 0, 0x7C0, 0, va + GD_VERTICES + GD_VERTEX_COUNT * GD_VERTEX_BYTES - 1);
  GP_METHODS(w, 0, 0x5F2, 0, va + GD_INDICES, 0, va + GD_INDICES + 7, 1);
  gd_draw_arrays(w, GD_TRIANGLES, 3);
  GP_METHODS(w, 0, 0x586, GD_STRIP);
  GP_METHODS(w, 0, 0x5F7, 0, 4);
  GP_METHODS(w, 0, 0x585, 0);

  GP_METHODS(w, 0, 0x811, GD_TABLE_PROGRAM);
  GP_METHODS(w, 0, 0x8E0, GD_CONSTANT_BYTES, 0, va + GD_CONSTANTS);
  GP_METHODS(w, 0, 0x904, 1u | 1u << 4);
  gd_color(w, 1, 0);
  gd_scissor(w, 50, 56, 4, 28);
  gd_draw_arrays(w, GD_TRIANGLES, 3);
  gd_color(w, 0, 1);
  gd_scissor(w, 56, 62, 4, 28);
  gd_draw_arrays(w, GD_TRIANGLES, 3);

  /* The depth target: cleared to 1, less, written. */
  GP_METHODS(w, 0, 0x3F8, 0, GD_DEPTH_VA, 0x0A, 0, 1);
  GP_METHODS(w, 0, 0x54E, 0);
  GP_METHODS(w, 0, 0x54E, 1);
  GP_METHODS(w, 0, 0x48A, FRAME_PROGRAM_WIDTH, FRAME_PROGRAM_HEIGHT, 1);
  GP_METHODS(w, 0, 0x302, gp_float(0), gp_float(1));
  GP_METHODS(w, 0, 0x364, gp_float(1));
  GP_METHODS(w, 0, 0x674, 1);
  GP_METHODS(w, 0, 0x4B3, 1);
  GP_METHODS(w, 0, 0x4BA, 1);
  GP_METHODS(w, 0, 0x4C3, 2);
  gd_scissor(w, 22, 34, 14, 30);
  gd_color(w, 1, 1);
  gd_leaning_corners(w, 0.125f);
  gd_draw_arrays(w, GD_TRIANGLES, 3);
  gd_color(w, 0, 0);
  gd_leaning_corners(w, -0.125f);
  gd_draw_arrays(w, GD_TRIANGLES, 3);
  GP_METHODS(w, 0, 0x0B2, GP_SYNCPOINT);
}

static inline void gd_put_program(uint8_t *page, uint32_t offset, const Assembled *program) {
  CHECK(program->size <= GD_TABLE_PROGRAM);
  memcpy(page + offset, program->bytes, program->size);
}

static inline void gd_put_data(uint8_t *page) {
  Assembled program;
  sa_buffer_vertex_program(&program);
  gd_put_program(page, GD_VERTEX_PROGRAM, &program);
  sa_table_vertex_program(&program);
  gd_put_program(page, GD_TABLE_PROGRAM, &program);
  sa_color_fragment_program(&program);
  gd_put_program(page, GD_FRAGMENT_PROGRAM, &program);
  /* In pixels. The slanted edge passes between the pixels' centers. */
  static const float k_corners[GD_VERTEX_COUNT][2] = {{0, 0},  {32.5f, 0}, {0, 32.5f}, {36, 8},
                                                      {48, 8}, {36, 24},   {48, 24}};
  for (uint32_t i = 0; i < GD_VERTEX_COUNT; i++) {
    const float vertex[6] = {k_corners[i][0] / 32.0f - 1.0f, 1.0f - k_corners[i][1] / 16.0f, 0.5f,
                             i < 3 ? 1.0f : 0.0f, i < 3 ? 128.0f / 255.0f : 1.0f,
                             i < 3 ? 0.0f : 0.4f};
    memcpy(page + GD_VERTICES + i * GD_VERTEX_BYTES, vertex, sizeof vertex);
  }
  const uint16_t indices[4] = {3, 4, 5, 6};
  memcpy(page + GD_INDICES, indices, sizeof indices);
  const float positions[3][4] = {{-1, 1, 0.5f, 1}, {3, 1, 0.5f, 1}, {-1, -3, 0.5f, 1}};
  memcpy(page + GD_CONSTANTS, positions, sizeof positions);
}

/* Object 3, at an address of its own. */
static inline void gd_map_depth(FP_Builder *b) {
  fp_create_object(b, 3, FP_DEPTH, GD_DEPTH_BYTES);
  const uint32_t reserve[6] = {GD_DEPTH_BYTES / 0x1000u, 0x1000, 1, 0, GD_DEPTH_VA, 0};
  fp_ioctl(b, 2, 0xC0184102u, reserve);
  const uint32_t map[10] = {1, 0, 3, 0x1000, 0, 0, GD_DEPTH_BYTES, 0, GD_DEPTH_VA, 0};
  fp_ioctl(b, 2, 0xC0284106u, map);
}

/* The NRO. Free it with fixture_buffer_free. */
static inline void build_gpu_draw_program(Fixture_Buffer *out) {
  static FP_Builder b;
  static GP_Words first, second;
  fp_begin(&b);
  fp_open_driver(&b);
  fp_open_display(&b);
  fp_open_stray_layer(&b);
  first.count = second.count = 0;
  gp_first_commands(&first);
  gd_second_commands(&second);
  gd_put_data(b.data + GP_PICTURE);
  gp_open_channel(&b);
  gd_map_depth(&b);
  gp_submit(&b, &first, &second);
  fp_present(&b, 2);
  fp_finish(&b, NULL, 0, out);
}

#endif /* VOLAND_TESTS_GPU_DRAW_PROGRAM_H */
