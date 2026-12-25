#include "gpu/block_linear.h"

#include <string.h>

#define PIECE_BYTES 16u
#define PIECES_PER_ROW (BLOCK_LINEAR_GOB_WIDTH_BYTES / PIECE_BYTES)

uint64_t block_linear_size(uint32_t pitch, uint32_t rows, uint32_t block_height_log2) {
  if (pitch == 0 || pitch % BLOCK_LINEAR_GOB_WIDTH_BYTES != 0 || rows == 0 ||
      block_height_log2 > BLOCK_LINEAR_MAX_BLOCK_HEIGHT_LOG2) {
    return 0;
  }
  const uint64_t block_rows = (uint64_t)BLOCK_LINEAR_GOB_ROWS << block_height_log2;
  return (rows + block_rows - 1u) / block_rows * block_rows * pitch;
}

uint64_t block_linear_gob_offset(uint32_t pitch, uint32_t block_height_log2, uint32_t x,
                                 uint32_t y) {
  const uint32_t block_rows = BLOCK_LINEAR_GOB_ROWS << block_height_log2;
  const uint64_t row_of_blocks = (uint64_t)(y / block_rows) * block_rows * pitch;
  const uint64_t block = (uint64_t)(x / BLOCK_LINEAR_GOB_WIDTH_BYTES)
                         * ((uint64_t)BLOCK_LINEAR_GOB_BYTES << block_height_log2);
  const uint64_t gob = (uint64_t)(y % block_rows / BLOCK_LINEAR_GOB_ROWS) * BLOCK_LINEAR_GOB_BYTES;
  return row_of_blocks + block + gob;
}

/* Where the 16-byte piece in column `column` of row `row` is stored. Its
 * index has the bits, high to low: column 1, row 2, row 1, column 0, row 0. */
static uint32_t piece_index(uint32_t column, uint32_t row) {
  return (column & 2u) << 3 | (row & 6u) << 1 | (column & 1u) << 1 | (row & 1u);
}

uint32_t block_linear_offset_in_gob(uint32_t x, uint32_t y) {
  return piece_index(x / PIECE_BYTES, y) * PIECE_BYTES + x % PIECE_BYTES;
}

void block_linear_untile_gob(const uint8_t gob[BLOCK_LINEAR_GOB_BYTES],
                             uint8_t out[BLOCK_LINEAR_GOB_BYTES]) {
  for (uint32_t row = 0; row < BLOCK_LINEAR_GOB_ROWS; row++) {
    for (uint32_t column = 0; column < PIECES_PER_ROW; column++) {
      memcpy(out, gob + piece_index(column, row) * PIECE_BYTES, PIECE_BYTES);
      out += PIECE_BYTES;
    }
  }
}

void block_linear_tile_gob(const uint8_t rows[BLOCK_LINEAR_GOB_BYTES],
                           uint8_t out[BLOCK_LINEAR_GOB_BYTES]) {
  for (uint32_t row = 0; row < BLOCK_LINEAR_GOB_ROWS; row++) {
    for (uint32_t column = 0; column < PIECES_PER_ROW; column++) {
      memcpy(out + piece_index(column, row) * PIECE_BYTES, rows, PIECE_BYTES);
      rows += PIECE_BYTES;
    }
  }
}
