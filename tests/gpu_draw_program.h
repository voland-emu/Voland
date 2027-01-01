/**
 * gpu_program.h's program with draws in its second pushbuffer, set up as
 * deko3d does it. gpu_draw_program_pixel is the picture:
 *
 *   the clear            51, 102, 153
 *   a triangle           from vertices, the upper left corner: 255, 128, 0
 *   a rectangle          x 36 to 47, y 8 to 23, its left half from a strip and
 *                        its right half from a fan, both through 16-bit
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
 *   a texture            x 36 to 47, y 24 to 31, one and a half times across.
 *                        The copy engine brings it from linear to block-linear
 *                        memory right before the draw. Its four quarters are
 *                        opaque or only add their color to what is there
 *                        (premultiplied alpha): gd_texel
 *
 *   a stair              x 36 to 47, y 0 to 4: pixels left of x = 36 + y are
 *                        discarded, and a loop adds 51 to green once per row:
 *                        0, 51, 0 to 0, 255, 0
 *
 * The other shapes have one color each, and the texture is read at its texels'
 * centers, so the picture is the same on every adapter.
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
#define GD_HANDLE 0x680u      /* in the constants */
#define GD_TEXELS 0xA00u      /* GD_TEXTURE_SIZE rows of as many, 4 bytes each */
#define GD_HEADER 0xB00u      /* pools of one entry */
#define GD_SAMPLER 0xB40u
#define GD_TEXTURE 0xC00u     /* one GOB */
#define GD_TEXTURE_PROGRAM 0xE00u
#define GD_LOOP_PROGRAM 0xF00u
#define GD_LOOP_BYTES 0x100u
#define GD_TEXTURE_SIZE 8u
#define GD_VERTEX_COUNT 7u
#define GD_VERTEX_BYTES 24u
#define GD_TRIANGLES 4u /* topologies */
#define GD_STRIP 5u
#define GD_FAN 6u
#define GD_DEPTH_VA 0x10010000u /* object 3: pixels of 4 bytes, blocks of one GOB */
#define GD_DEPTH_BYTES 0x2000u

static inline const uint8_t *gd_texel(uint32_t x, uint32_t y) {
  static const uint8_t k_quarters[4][4] = {
      {60, 30, 0, 0}, {255, 255, 0, 255}, {0, 128, 255, 255}, {100, 100, 100, 0}};
  return k_quarters[(y % GD_TEXTURE_SIZE / 4) * 2 + x % GD_TEXTURE_SIZE / 4];
}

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
  if (x >= 36 + y && x < 48 && y < 5) {
    out[0] = out[2] = 0;
    out[1] = (uint8_t)(51 * (y + 1));
  }
  if (x >= 36 && x < 48 && y >= 24) {
    const uint8_t *texel = gd_texel(x, y);
    for (uint32_t i = 0; i < 3; i++) out[i] = (uint8_t)(texel[i] + (texel[3] ? 0 : out[i]));
  }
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

/* Coordinates instead of colors: one texel per pixel. */
static inline void gd_draw_texture(GP_Words *w) {
  const uint32_t va = GP_PICTURE_VA;
  const uint32_t row = GD_TEXTURE_SIZE * 4;
  GP_METHODS(w, 4, 0x100, 0, va + GD_TEXELS, 0, va + GD_TEXTURE, row, 0, row, GD_TEXTURE_SIZE);
  GP_METHODS(w, 4, 0x1C3, 0, row, GD_TEXTURE_SIZE, 1, 0, 0);
  GP_METHODS(w, 4, 0x0C0, 1u | 1u << 7 | 1u << 9);
  static const float k_corners[3][2] = {{0, 0}, {128, 0}, {0, 64}}; /* in pixels */
  GP_METHODS(w, 0, 0x8E3, 0x30);
  for (uint32_t i = 0; i < 3; i++) {
    GP_METHODS(w, 0, 0x8E4, gp_float(k_corners[i][0] / GD_TEXTURE_SIZE),
               gp_float(k_corners[i][1] / GD_TEXTURE_SIZE), 0, gp_float(1.0f));
  }
  GP_METHODS(w, 0, 0x557, 0, va + GD_SAMPLER, 0);
  GP_METHODS(w, 0, 0x55D, 0, va + GD_HEADER, 0);
  GP_METHODS(w, 0, 0x982, 1);
  GP_METHODS(w, 0, 0x924, 1u | 1u << 4); /* the fragment program's constants too */
  GP_METHODS(w, 0, 0x851, GD_TEXTURE_PROGRAM);
  GP_METHODS(w, 0, 0x4CF, 0); /* what it has + (1 - alpha) * what is there */
  GP_METHODS(w, 0, 0x4D0, 1, 2, 6);
  GP_METHODS(w, 0, 0x4D8, 1);
  gd_scissor(w, 36, 48, 24, 32);
  gd_draw_arrays(w, GD_TRIANGLES, 3);
  GP_METHODS(w, 0, 0x4D8, 0);
  GP_METHODS(w, 0, 0x851, GD_FRAGMENT_PROGRAM);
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
  GP_METHODS(w, 0, 0x5F2, 0, va + GD_INDICES, 0, va + GD_INDICES + 15, 1);
  gd_draw_arrays(w, GD_TRIANGLES, 3);
  gd_scissor(w, 36, 42, 0, 0xFFFF);
  GP_METHODS(w, 0, 0x586, GD_STRIP);
  GP_METHODS(w, 0, 0x5F7, 0, 4);
  GP_METHODS(w, 0, 0x585, 0);
  gd_scissor(w, 42, 48, 0, 0xFFFF);
  GP_METHODS(w, 0, 0x586, GD_FAN);
  GP_METHODS(w, 0, 0x5F7, 4, 4);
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

  gd_draw_texture(w);

  GP_METHODS(w, 0, 0x851, GD_LOOP_PROGRAM);
  gd_scissor(w, 36, 48, 0, 5);
  gd_draw_arrays(w, GD_TRIANGLES, 3);
  GP_METHODS(w, 0, 0x851, GD_FRAGMENT_PROGRAM);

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

/* Discards left of 36 + y, and counts y down to below 0 for the color. */
static inline void gd_loop_program(Assembled *program) {
  enum { LOOP = 7, END = 12 }; /* instructions */
  sa_begin_fragment(program);
  sa_may_discard(program);
  sa_op(program, SA_IPA_PASS(2, SA_POSITION + 0));
  sa_op(program, SA_IPA_PASS(0, SA_POSITION + 4));
  sa_op(program, SA_FADD_I(3, 0, gp_float(36.0f)));
  sa_op(program, SA_FSETP(0, 7, 2, SA_LT, 3));
  sa_op(program, SA_IF(0, SA_KIL));
  sa_op(program, SA_MOV(1, SA_RZ));
  sa_op(program, SA_PBK | sa_to(program, END));
  sa_op(program, SA_FADD_I(0, 0, gp_float(-1.0f))); /* LOOP */
  sa_op(program, SA_FADD32I(1, 1, gp_float(0.2f)));
  sa_op(program, SA_FSETP(1, 7, 0, SA_LT, SA_RZ));
  sa_op(program, SA_IF(1, SA_BRK));
  sa_op(program, SA_BRA | sa_to(program, LOOP));
  sa_op(program, SA_MOV(2, SA_RZ)); /* END; red is below 0, which is black */
  sa_op(program, SA_MOV32I(3, gp_float(1.0f)));
  sa_op(program, SA_EXIT);
  CHECK(program->size <= GD_LOOP_BYTES);
}

static inline void gd_put_data(uint8_t *page) {
  Assembled program;
  sa_buffer_vertex_program(&program);
  gd_put_program(page, GD_VERTEX_PROGRAM, &program);
  sa_table_vertex_program(&program);
  gd_put_program(page, GD_TABLE_PROGRAM, &program);
  sa_color_fragment_program(&program);
  gd_put_program(page, GD_FRAGMENT_PROGRAM, &program);
  sa_begin_fragment(&program);
  sa_interpolate(&program, 0, 2);
  sa_op(&program, SA_IPA_PASS(4, SA_POSITION + 12));
  sa_op(&program, SA_RCP(4, 4));
  sa_op(&program, SA_IPA_MULTIPLY(0, SA_GENERIC(0) + 0, 4));
  sa_op(&program, SA_IPA_MULTIPLY(1, SA_GENERIC(0) + 4, 4));
  sa_op(&program, SA_TEX(0, 0, 255, (GD_HANDLE - GD_CONSTANTS) / 4, 15));
  sa_op(&program, SA_EXIT);
  CHECK(program.size <= GD_LOOP_PROGRAM - GD_TEXTURE_PROGRAM);
  gd_put_program(page, GD_TEXTURE_PROGRAM, &program);
  gd_loop_program(&program);
  gd_put_program(page, GD_LOOP_PROGRAM, &program);
  for (uint32_t i = 0; i < GD_TEXTURE_SIZE * GD_TEXTURE_SIZE; i++) {
    memcpy(page + GD_TEXELS + i * 4, gd_texel(i % GD_TEXTURE_SIZE, i / GD_TEXTURE_SIZE), 4);
  }
  /* RGBA8, block-linear, 2D; it repeats, nearest. Handle 0 names both. */
  const uint32_t header[8] = {0x08 | 02222u << 7 | 05432u << 19, GP_PICTURE_VA + GD_TEXTURE,
                              3u << 21, 0, (GD_TEXTURE_SIZE - 1) | 1u << 23,
                              (GD_TEXTURE_SIZE - 1) | 1u << 31, 0, 0};
  const uint32_t sampler[8] = {1u << 13, 1u | 1u << 4 | 1u << 6, 0, 0, 0, 0, 0, 0};
  memcpy(page + GD_HEADER, header, sizeof header);
  memcpy(page + GD_SAMPLER, sampler, sizeof sampler);
  /* In pixels. The slanted edge passes between the pixels' centers. */
  static const float k_corners[GD_VERTEX_COUNT][2] = {{0, 0},  {32.5f, 0}, {0, 32.5f}, {36, 8},
                                                      {48, 8}, {36, 24},   {48, 24}};
  for (uint32_t i = 0; i < GD_VERTEX_COUNT; i++) {
    const float vertex[6] = {k_corners[i][0] / 32.0f - 1.0f, 1.0f - k_corners[i][1] / 16.0f, 0.5f,
                             i < 3 ? 1.0f : 0.0f, i < 3 ? 128.0f / 255.0f : 1.0f,
                             i < 3 ? 0.0f : 0.4f};
    memcpy(page + GD_VERTICES + i * GD_VERTEX_BYTES, vertex, sizeof vertex);
  }
  const uint16_t indices[8] = {3, 4, 5, 6, /* and around */ 3, 4, 6, 5};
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
