/**
 * GPU command ring: the CPU -> GPU direction. See docs/DESIGN.md section 13
 * and docs/GPU_COMMAND_STREAM.md, which this header must match. Any change
 * to a record or to the ring's header bumps GPU_COMMAND_STREAM_VERSION and
 * updates that document.
 *
 * An SPSC ring of variable-size records in the layout's GPU ring region.
 *
 *   producer  the CPU worker (decoder.h, and nvhost_host1x.c for video):
 *             gpu_ring_reserve(), fill the record in, gpu_ring_commit()
 *   consumer  executor.h, on the CPU worker or, inside the renderer, in the
 *             GPU worker. gpu_ring_peek(), carry it out,
 *             gpu_ring_consume(). It is also the completion ring's only
 *             producer, whatever thread it is on.
 *
 * Records are carried out in order, and a record's effects on guest memory
 * are visible before the next record's. So a semaphore or syncpoint record
 * needs no "wait for idle": being behind the work is enough. DRAW is the
 * exception: its pixels are in guest memory once a later SYNCPOINT, SEMAPHORE
 * or BARRIER is carried out, or a record that touches the same target. Its
 * depths are pixels like its colors.
 *
 * Records name guest memory by guest physical range, never by pointer, and
 * hold no host state. A consumer checks every range and size against guest RAM
 * again before it touches memory.
 *
 * Textures are the exception. A draw names them by GPU address, because what
 * they are is only known once the records before it are carried out. MAP
 * records tell the consumer what GPU addresses mean (memory/address_map.h).
 * They are the only state it keeps from one record to the next.
 *
 * Records are 8-byte aligned and never wrap: where one would not fit before
 * the end of the ring, a PAD record fills the rest. Both indices count bytes
 * and wrap at 2^32; the data area is a power of two.
 */
#ifndef SWITCH_GPU_COMMAND_STREAM_H
#define SWITCH_GPU_COMMAND_STREAM_H

#include <stdbool.h>
#include <stdint.h>

#include "common/layout.h"
#include "gpu/memory/gmmu.h"

#define GPU_COMMAND_STREAM_VERSION 5u

/* Region offsets, in bytes from Memory_Layout.gpu_ring_base. */
#define GPU_RING_WRITE_INDEX_OFFSET 0u /* u32; the producer's */
#define GPU_RING_READ_INDEX_OFFSET 4u  /* u32; the consumer's */
#define GPU_RING_VERSION_OFFSET 8u     /* u32; written by gpu_ring_reset */
#define GPU_RING_RECORDS_OFFSET ((uint32_t)LAYOUT_GPU_RING_HEADER_BYTES)
#define GPU_RING_CAPACITY_BYTES (4u * 1024u * 1024u)
#define GPU_COMMAND_ALIGNMENT 8u
/* The largest record. Enough for a surface whose 4096 ranges are all apart,
 * and small next to the ring, so padding cannot starve it. */
#define GPU_COMMAND_MAX_BYTES (256u * 1024u)
#define GPU_COMMAND_MAX_RANGES 4096u
#define GPU_COMMAND_MAX_INLINE_BYTES 4096u

typedef enum Gpu_Command_Type {
  GPU_COMMAND_PAD = 0,
  GPU_COMMAND_SYNCPOINT = 1,
  GPU_COMMAND_SEMAPHORE = 2,
  GPU_COMMAND_WRITE = 3,
  GPU_COMMAND_COPY = 4,
  GPU_COMMAND_CLEAR_COLOR = 5,
  GPU_COMMAND_DRAW = 6,
  GPU_COMMAND_BARRIER = 7, /* only a header: what was drawn is in guest memory */
  GPU_COMMAND_CLEAR_DEPTH = 8,
  GPU_COMMAND_MAP = 9,
} Gpu_Command_Type;

typedef struct Gpu_Command_Header {
  uint32_t type; /* Gpu_Command_Type */
  uint32_t size; /* bytes, this header included; a multiple of GPU_COMMAND_ALIGNMENT */
} Gpu_Command_Header;

/* The syncpoint has reached at least `value`: becomes a completion record. */
typedef struct Gpu_Command_Syncpoint {
  Gpu_Command_Header header;
  uint32_t syncpoint_id;
  uint32_t value;
} Gpu_Command_Syncpoint;

/* Four bytes, or sixteen: payload, 0, then the timestamp. The range is
 * contiguous (a semaphore is aligned to its size). */
typedef struct Gpu_Command_Semaphore {
  Gpu_Command_Header header;
  uint64_t guest_pa;
  uint64_t timestamp; /* taken when decoded, in GET_GPU_TIME's unit */
  uint32_t payload;
  uint32_t with_timestamp; /* 0 or 1 */
} Gpu_Command_Semaphore;

typedef enum Gpu_Surface_Layout {
  GPU_SURFACE_PITCH = 0,
  GPU_SURFACE_BLOCK_LINEAR = 1,
} Gpu_Surface_Layout;

/* A two-dimensional surface: rows of bytes. Its memory is the concatenation
 * of its ranges, which follow the record (`first_range` counts from the
 * record's first). */
typedef struct Gpu_Surface {
  uint32_t layout; /* Gpu_Surface_Layout */
  uint32_t first_range;
  uint32_t range_count;
  /* PITCH: bytes from one row to the next; negative goes up. BLOCK_LINEAR:
   * the width in bytes, a multiple of the GOB's. */
  int32_t pitch;
  uint32_t row_zero;          /* PITCH: where row 0 starts in the memory */
  uint32_t rows;              /* BLOCK_LINEAR: the height */
  uint32_t block_height_log2; /* BLOCK_LINEAR */
  uint32_t reserved;
} Gpu_Surface;

/* In bytes across and rows down, so formats do not matter. */
typedef struct Gpu_Rect {
  uint32_t x_bytes;
  uint32_t y;
  uint32_t width_bytes;
  uint32_t rows;
} Gpu_Rect;

/* Data carried in the record: inline uploads and constant buffer updates.
 * Then: Gpu_Range[destination.range_count], then rect.width_bytes *
 * rect.rows bytes, rows packed. */
typedef struct Gpu_Command_Write {
  Gpu_Command_Header header;
  Gpu_Surface destination;
  Gpu_Rect rect;
} Gpu_Command_Write;

/* The DMA copy engine. Then: Gpu_Range[source.range_count +
 * destination.range_count]. If the two overlap the result is undefined, but
 * nothing outside the destination changes. */
typedef struct Gpu_Command_Copy {
  Gpu_Command_Header header;
  Gpu_Surface source;
  Gpu_Surface destination;
  uint32_t source_x_bytes, source_y;
  Gpu_Rect destination_rect;
} Gpu_Command_Copy;

#define GPU_CLEAR_RED (1u << 0)
#define GPU_CLEAR_GREEN (1u << 1)
#define GPU_CLEAR_BLUE (1u << 2)
#define GPU_CLEAR_ALPHA (1u << 3)

/* One layer of one color target. Then: Gpu_Range[target.range_count]. */
typedef struct Gpu_Command_Clear_Color {
  Gpu_Command_Header header;
  Gpu_Surface target;
  uint32_t format; /* the 3D engine's color target format number */
  uint32_t channels; /* GPU_CLEAR_* */
  uint32_t value[4]; /* red to alpha; float or integer bits, as the format says */
  uint32_t x, y, width, height; /* pixels; inside the target */
} Gpu_Command_Clear_Color;

/* One layer of the depth target. Then: Gpu_Range[target.range_count]. */
typedef struct Gpu_Command_Clear_Depth {
  Gpu_Command_Header header;
  Gpu_Surface target;
  uint32_t format; /* the 3D engine's depth format number */
  float value;     /* as the register has it: the consumer clamps it to [0, 1], NaN to 0 */
  uint32_t x, y, width, height; /* pixels; inside the target */
} Gpu_Command_Clear_Depth;

/* From here on, [gpu_va, gpu_va + size) of an address space is these ranges,
 * one after the other, whatever it was before. Then: Gpu_Range[range_count],
 * which together have `size` bytes; none if it is not mapped any more. A long
 * mapping takes several records. For the consumer that draws; the others
 * skip it. */
typedef struct Gpu_Command_Map {
  Gpu_Command_Header header;
  uint64_t gpu_va;
  uint64_t size; /* not 0 */
  uint32_t space;
  uint32_t range_count; /* up to GPU_COMMAND_MAX_RANGES */
} Gpu_Command_Map;

/* Some of the ranges behind a draw: `size` bytes, from the first one on. */
typedef struct Gpu_Memory {
  uint32_t first_range;
  uint32_t range_count; /* 0: nothing is there, and it reads as 0 */
  uint32_t size;
} Gpu_Memory;

typedef enum Gpu_Draw_Stage {
  GPU_DRAW_STAGE_VERTEX = 0,
  GPU_DRAW_STAGE_FRAGMENT = 1,
  GPU_DRAW_STAGE_COUNT = 2,
} Gpu_Draw_Stage;

/* A constant buffer as it is when the record is carried out. */
typedef struct Gpu_Draw_Constant {
  uint32_t stage; /* Gpu_Draw_Stage */
  uint32_t slot;
  Gpu_Memory memory;
} Gpu_Draw_Constant;

typedef struct Gpu_Draw_Stream {
  uint32_t index;
  uint32_t stride; /* bytes */
  Gpu_Memory memory; /* from vertex 0 to the end the program gave, or the last one drawn */
} Gpu_Draw_Stream;

typedef struct Gpu_Draw_Attribute {
  uint32_t index;
  uint32_t value; /* the 3D engine's register: stream, offset, format */
} Gpu_Draw_Attribute;

typedef enum Gpu_Draw_Cull {
  GPU_DRAW_CULL_NONE = 0,
  GPU_DRAW_CULL_FRONT = 1,
  GPU_DRAW_CULL_BACK = 2,
} Gpu_Draw_Cull;

typedef enum Gpu_Draw_Clip {
  GPU_DRAW_CLIP_NONE = 0,
  GPU_DRAW_CLIP_ZERO_TO_ONE = 1,       /* z in [0, w] */
  GPU_DRAW_CLIP_MINUS_ONE_TO_ONE = 2, /* z in [-w, w] */
} Gpu_Draw_Clip;

typedef enum Gpu_Draw_Compare {
  GPU_DRAW_COMPARE_NONE = 0, /* no depth test */
  GPU_DRAW_COMPARE_NEVER = 1,
  GPU_DRAW_COMPARE_LESS = 2, /* passes if the new depth is less than the old */
  GPU_DRAW_COMPARE_EQUAL = 3,
  GPU_DRAW_COMPARE_LESS_EQUAL = 4,
  GPU_DRAW_COMPARE_GREATER = 5,
  GPU_DRAW_COMPARE_NOT_EQUAL = 6,
  GPU_DRAW_COMPARE_GREATER_EQUAL = 7,
  GPU_DRAW_COMPARE_ALWAYS = 8,
} Gpu_Draw_Compare;

/* A draw's depth target; all 0 if there is none. One that the draw does not
 * test is named too, if the record can say it: draws around it do test, and
 * the consumer then need not start a new pass for this one. */
typedef struct Gpu_Draw_Depth {
  Gpu_Surface surface; /* at least as wide and high as the color target */
  uint32_t format;     /* the 3D engine's depth format number; 0: no depth target */
  uint32_t compare;    /* Gpu_Draw_Compare */
  uint32_t write;      /* 0 or 1; 0 without a test */
  uint32_t reserved;
} Gpu_Draw_Depth;

typedef enum Gpu_Draw_Blend_Operation {
  GPU_DRAW_BLEND_NONE = 0, /* no blending: the new color replaces the old */
  GPU_DRAW_BLEND_ADD = 1,
  GPU_DRAW_BLEND_SUBTRACT = 2,         /* new - old */
  GPU_DRAW_BLEND_REVERSE_SUBTRACT = 3, /* old - new */
  GPU_DRAW_BLEND_MINIMUM = 4,          /* of the two colors: factors do not count */
  GPU_DRAW_BLEND_MAXIMUM = 5,
} Gpu_Draw_Blend_Operation;

/* "Source" is what the program puts out, "destination" what the target has.
 * A target without alpha (the X8 formats) reads as alpha 1. */
typedef enum Gpu_Draw_Blend_Factor {
  GPU_DRAW_FACTOR_NONE = 0, /* no blending */
  GPU_DRAW_FACTOR_ZERO = 1,
  GPU_DRAW_FACTOR_ONE = 2,
  GPU_DRAW_FACTOR_SOURCE_COLOR = 3,
  GPU_DRAW_FACTOR_INVERSE_SOURCE_COLOR = 4,
  GPU_DRAW_FACTOR_SOURCE_ALPHA = 5,
  GPU_DRAW_FACTOR_INVERSE_SOURCE_ALPHA = 6,
  GPU_DRAW_FACTOR_DESTINATION_ALPHA = 7,
  GPU_DRAW_FACTOR_INVERSE_DESTINATION_ALPHA = 8,
  GPU_DRAW_FACTOR_DESTINATION_COLOR = 9,
  GPU_DRAW_FACTOR_INVERSE_DESTINATION_COLOR = 10,
  GPU_DRAW_FACTOR_SOURCE_ALPHA_SATURATED = 11,
  GPU_DRAW_FACTOR_CONSTANT_COLOR = 12,
  GPU_DRAW_FACTOR_INVERSE_CONSTANT_COLOR = 13,
  GPU_DRAW_FACTOR_CONSTANT_ALPHA = 14,
  GPU_DRAW_FACTOR_INVERSE_CONSTANT_ALPHA = 15,
} Gpu_Draw_Blend_Factor;

typedef struct Gpu_Draw_Blend_Function {
  uint32_t operation; /* Gpu_Draw_Blend_Operation */
  uint32_t source, destination; /* Gpu_Draw_Blend_Factor */
} Gpu_Draw_Blend_Function;

/* All 0 if the draw does not blend; otherwise both functions are set. */
typedef struct Gpu_Draw_Blend {
  Gpu_Draw_Blend_Function color, alpha;
  float constant[4]; /* red to alpha; 0 if no factor uses it */
} Gpu_Draw_Blend;

/* Where a draw's programs find their textures. The handles are words of the
 * constant buffer `constant_slot` of each stage, at offsets the program has. A
 * pool is an array of 32-byte entries (texture/decode.h). */
typedef struct Gpu_Draw_Textures {
  uint64_t header_pool, sampler_pool; /* GPU addresses */
  uint32_t header_last, sampler_last; /* the highest index of each */
  uint32_t space; /* of all GPU addresses here and in the headers */
  uint32_t constant_slot;
  uint32_t sampler_is_header; /* 1: a handle's header index picks the sampler too */
  uint32_t reserved;
} Gpu_Draw_Textures;

/* One draw of one instance to one color target, with all the state it needs:
 * but for MAP, nothing carries over from an earlier record. Then:
 *   Gpu_Range[range_count]
 *   Gpu_Draw_Constant[constant_count]
 *   Gpu_Draw_Stream[stream_count]
 *   Gpu_Draw_Attribute[attribute_count]
 * Both targets and every Gpu_Memory count their ranges from the first of
 * those. Shaders are read from guest memory too: the consumer knows by their
 * bytes whether it has compiled them before. */
typedef struct Gpu_Command_Draw {
  Gpu_Command_Header header;
  Gpu_Surface target;
  uint32_t format; /* the 3D engine's color target format number */
  uint32_t width, height;       /* pixels */
  uint32_t color_mask;          /* GPU_CLEAR_*; 0 only if it writes depth */
  float viewport_scale[3];      /* clip space to pixels and depth, as the registers have it */
  float viewport_offset[3];
  uint32_t scissor_x, scissor_y; /* pixels; inside the target, not empty */
  uint32_t scissor_width, scissor_height;
  uint32_t depth_clip; /* Gpu_Draw_Clip */
  uint32_t topology;   /* the 3D engine's BEGIN number */
  uint32_t cull;       /* Gpu_Draw_Cull */
  uint32_t front_is_clockwise; /* 0 or 1, as seen on the screen */
  uint32_t flat_takes_last;    /* 1: a flat input is the last vertex's, 0: the first's */
  uint32_t first, count; /* vertices; or `first` is 0, and the number of indices */
  uint32_t instance;     /* what the vertex shader reads as its number */
  int32_t vertex_offset; /* added to every index */
  int32_t vertex_number_offset; /* what the shader reads as the vertex's number, minus the
                                 * number of the vertex it is given; 0 but for odd programs */
  uint32_t index_bytes;  /* 0 not indexed, or 1, 2, 4 */
  Gpu_Memory indices;    /* only those drawn */
  Gpu_Memory programs[GPU_DRAW_STAGE_COUNT]; /* a window that holds each */
  uint32_t constant_count, stream_count, attribute_count, range_count;
  Gpu_Draw_Depth depth;
  Gpu_Draw_Blend blend;
  Gpu_Draw_Textures textures; /* whether a program uses any is not known here */
} Gpu_Command_Draw;

_Static_assert(sizeof(Gpu_Command_Header) == 8 && sizeof(Gpu_Command_Syncpoint) == 16 &&
                   sizeof(Gpu_Command_Semaphore) == 32 && sizeof(Gpu_Surface) == 32 &&
                   sizeof(Gpu_Command_Write) == 56 && sizeof(Gpu_Command_Copy) == 96 &&
                   sizeof(Gpu_Command_Clear_Color) == 80 && sizeof(Gpu_Command_Draw) == 320 &&
                   sizeof(Gpu_Command_Clear_Depth) == 64 && sizeof(Gpu_Draw_Depth) == 48 &&
                   sizeof(Gpu_Draw_Blend) == 40 && sizeof(Gpu_Draw_Textures) == 40 &&
                   sizeof(Gpu_Command_Map) == 32 &&
                   sizeof(Gpu_Draw_Constant) == 20 && sizeof(Gpu_Draw_Stream) == 20 &&
                   sizeof(Gpu_Draw_Attribute) == 8 && sizeof(Gpu_Range) == 16,
               "record layouts are shared with the GPU worker's module");
_Static_assert((GPU_RING_CAPACITY_BYTES & (GPU_RING_CAPACITY_BYTES - 1u)) == 0,
               "the capacity must be a power of two");
_Static_assert(LAYOUT_GPU_RING_HEADER_BYTES + (uint64_t)GPU_RING_CAPACITY_BYTES <=
                   LAYOUT_GPU_RING_SIZE,
               "the ring must fit its layout region");
_Static_assert(sizeof(Gpu_Command_Copy) +
                       2u * GPU_COMMAND_MAX_RANGES * (uint64_t)sizeof(Gpu_Range) <=
                   GPU_COMMAND_MAX_BYTES,
               "the largest copy must fit a record");

/* Empties the ring and stamps the version. Only while no consumer runs: once
 * the renderer drains the ring from another thread, only before it starts.
 * After that the ring is empty when its consumer has emptied it. */
void gpu_ring_reset(void);

/* Producer. Room for a record of `bytes` (rounded up to the alignment), its
 * header filled in and the rest zeroed; NULL if there is not enough, or no
 * layout is live. One record at a time; the consumer does not see it until
 * gpu_ring_commit(). Reserving again without committing starts over. */
void *gpu_ring_reserve(Gpu_Command_Type type, uint32_t bytes);
/* Whether `count` reservations of `bytes` each would all succeed. A true
 * answer stays true until then: only the consumer frees space. */
bool gpu_ring_has_room(uint32_t count, uint32_t bytes);
/* Whether the consumer is done with every record. */
bool gpu_ring_is_empty(void);
/* Publishes the reserved record and, on web, wakes whoever waits on the
 * write index. */
void gpu_ring_commit(void);

/* Consumer. The oldest record, PADs skipped; NULL if there is none. A ring
 * with another version, or a header with an impossible size, is logged and
 * reads as empty for good: the two sides disagree. */
const Gpu_Command_Header *gpu_ring_peek(void);
void gpu_ring_consume(void);

#endif /* SWITCH_GPU_COMMAND_STREAM_H */
