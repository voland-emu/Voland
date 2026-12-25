/**
 * core/gpu/block_linear unit test: the GOB's piece order against a table
 * from the layout's description, block and GOB offsets, sizes.
 */
#define CHECK_NAME "block_linear_test"
#include "check.h"

#include "gpu/block_linear.h"

#include <string.h>

static void test_untile(void) {
  /* Which stored 16-byte piece belongs at each row and column. */
  static const uint8_t k_piece[8][4] = {{0, 2, 16, 18},  {1, 3, 17, 19},   {4, 6, 20, 22},
                                        {5, 7, 21, 23},  {8, 10, 24, 26},  {9, 11, 25, 27},
                                        {12, 14, 28, 30}, {13, 15, 29, 31}};
  uint8_t gob[512], out[512];
  for (uint32_t i = 0; i < 512; i++) gob[i] = (uint8_t)(i / 16 << 3 | (i % 16) >> 1);
  block_linear_untile_gob(gob, out);
  for (uint32_t row = 0; row < 8; row++) {
    for (uint32_t x = 0; x < 64; x++) {
      CHECK(out[row * 64 + x] == (uint8_t)(k_piece[row][x / 16] << 3 | (x % 16) >> 1));
    }
  }
}

static void test_tile(void) {
  uint8_t rows[512], gob[512], back[512];
  for (uint32_t i = 0; i < 512; i++) rows[i] = (uint8_t)(i * 37u + (i >> 8));
  block_linear_tile_gob(rows, gob);
  block_linear_untile_gob(gob, back);
  CHECK(memcmp(rows, back, 512) == 0);
  /* Not a copy: row 1 starts at piece 1, column 1 at piece 2. */
  CHECK(memcmp(gob + 16, rows + 64, 16) == 0 && memcmp(gob + 32, rows + 16, 16) == 0);
}

static void test_offsets(void) {
  /* Height 1 GOB: plain rows of GOBs. */
  CHECK(block_linear_gob_offset(256, 0, 0, 0) == 0);
  CHECK(block_linear_gob_offset(256, 0, 63, 7) == 0);
  CHECK(block_linear_gob_offset(256, 0, 64, 0) == 512);
  CHECK(block_linear_gob_offset(256, 0, 0, 8) == 2048);
  /* 2 GOBs: down first, then right. */
  CHECK(block_linear_gob_offset(256, 1, 0, 8) == 512);
  CHECK(block_linear_gob_offset(256, 1, 64, 0) == 1024);
  CHECK(block_linear_gob_offset(256, 1, 192, 15) == 3 * 1024 + 512);
  CHECK(block_linear_gob_offset(256, 1, 0, 16) == 4096);
  /* 16 GOBs, 1280x720 at 4 bytes a pixel: the last GOB. */
  CHECK(block_linear_gob_offset(5120, 4, 5119, 719) == 5120u * 640 + 79u * 8192 + 9u * 512);
  CHECK(block_linear_gob_offset(64, 5, 0, 255) == 31 * 512);
  CHECK(block_linear_gob_offset(64, 5, 0, 256) == 32 * 512);
  /* Past 32 bits. */
  CHECK(block_linear_gob_offset(0x10000, 0, 0, 0x20000) == 0x200000000u);
}

static void test_size(void) {
  CHECK(block_linear_size(64, 1, 0) == 512 && block_linear_size(64, 8, 0) == 512);
  CHECK(block_linear_size(64, 9, 0) == 1024 && block_linear_size(64, 9, 1) == 1024);
  CHECK(block_linear_size(5120, 720, 4) == 5120u * 768);
  CHECK(block_linear_size(64, 1, 5) == 64 * 256);
  CHECK(block_linear_size(0xFFFFFFC0u, 0xFFFFFFFFu, 0) == 0xFFFFFFC0ull << 32);
  CHECK(block_linear_size(0, 8, 0) == 0 && block_linear_size(65, 8, 0) == 0);
  CHECK(block_linear_size(64, 0, 0) == 0 && block_linear_size(64, 8, 6) == 0);
}

int main(void) {
  test_untile();
  test_tile();
  test_offsets();
  test_size();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
