/**
 * Block-linear surfaces: the tiled layout the Tegra X1's GPU and display
 * use, converted to plain rows. See docs/DESIGN.md section 13 ("The present
 * path is vi:").
 *
 * The unit is a GOB: 512 bytes covering 64 bytes by 8 rows. 2^n GOBs
 * stacked vertically make a block, and blocks fill the surface left to
 * right, then top to bottom. Inside a GOB, 16-byte pieces are stored in the
 * order of the "16Bx2" kinds, the only sector order handled here.
 *
 * Pure byte shuffling: no guest memory, no formats. vi: reads a surface one
 * GOB at a time through vmm_* and passes the bytes here. The texture cache
 * will need the same layout.
 */
#ifndef SWITCH_GPU_BLOCK_LINEAR_H
#define SWITCH_GPU_BLOCK_LINEAR_H

#include <stdbool.h>
#include <stdint.h>

#define BLOCK_LINEAR_GOB_WIDTH_BYTES 64u
#define BLOCK_LINEAR_GOB_ROWS 8u
#define BLOCK_LINEAR_GOB_BYTES 512u
#define BLOCK_LINEAR_MAX_BLOCK_HEIGHT_LOG2 5u /* 32 GOBs */

/* Bytes a surface of `pitch` bytes by `rows` rows takes, with its last row
 * of blocks complete. 0 if pitch is 0 or not a multiple of the GOB width,
 * rows is 0, or the block height is above the maximum. */
uint64_t block_linear_size(uint32_t pitch, uint32_t rows, uint32_t block_height_log2);

/* Byte offset of the GOB holding byte column `x` of row `y`. The arguments
 * must be ones block_linear_size accepts, with x < pitch. */
uint64_t block_linear_gob_offset(uint32_t pitch, uint32_t block_height_log2, uint32_t x,
                                 uint32_t y);

/* Byte offset inside a GOB of byte column `x` (below 64) of row `y` (below 8).
 * Columns that share a multiple of 16 are together in memory. */
uint32_t block_linear_offset_in_gob(uint32_t x, uint32_t y);

/* One GOB as BLOCK_LINEAR_GOB_ROWS rows of 64 bytes, packed. */
void block_linear_untile_gob(const uint8_t gob[BLOCK_LINEAR_GOB_BYTES],
                             uint8_t out[BLOCK_LINEAR_GOB_BYTES]);
/* The other way: packed rows to one GOB. */
void block_linear_tile_gob(const uint8_t rows[BLOCK_LINEAR_GOB_BYTES],
                           uint8_t out[BLOCK_LINEAR_GOB_BYTES]);

#endif /* SWITCH_GPU_BLOCK_LINEAR_H */
