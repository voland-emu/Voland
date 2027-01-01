#include "gpu/decoder.h"

#include <string.h>

#include "common/log.h"
#include "gpu/block_linear.h"
#include "gpu/shader/decompiler.h"

/* What is logged once per channel: bits of `logged`. */
#define LOG_SEGMENT 0u
#define LOG_HEADER 1u
#define LOG_CLASS 2u
#define LOG_DRAW 3u
#define LOG_DISPATCH 4u
#define LOG_BLIT 5u
#define LOG_DEPTH_CLEAR 6u
#define LOG_CLEAR_FORMAT 7u
#define LOG_REPORT 8u
#define LOG_REDUCTION 9u
#define LOG_REMAP 10u
#define LOG_PHYSICAL 11u
#define LOG_BLOCK 12u
#define LOG_SURFACE 13u
#define LOG_MACRO 14u
#define LOG_SHORT_FENCE 15u
#define LOG_SYNCPOINT 16u
#define LOG_SEMAPHORE 17u
#define LOG_FIRMWARE 18u
#define LOG_INLINE_SEMAPHORE 19u
#define LOG_BUFFER 20u
#define LOG_PROGRAM 21u
#define LOG_TARGET 22u
#define LOG_TOPOLOGY 23u
#define LOG_CLIP 24u
#define LOG_SIZE 25u
#define LOG_STREAM_STEP 26u
#define LOG_DEPTH 27u
#define LOG_BLEND 28u
#define LOG_STATE 32u /* and one for each of k_unsupported_state */

#define WORD_BYTES ((uint32_t)sizeof(uint32_t))
#define SEMAPHORE_SHORT_BYTES 4u
#define SEMAPHORE_LONG_BYTES 16u
#define ADDRESS_HIGH_MASK 0xFFu
#define ADDRESS_LIMIT ((uint64_t)1 << GMMU_ADDRESS_BITS)

static void log_once(Gpu_Channel *channel, uint32_t what, const char *message, uint32_t detail) {
  const uint64_t bit = (uint64_t)1 << what;
  if (channel->logged & bit) return;
  channel->logged |= bit;
  log_warn("[gpu] %s (0x%x); logged once per channel", message, detail);
}

static uint64_t address_at(const uint32_t *registers, uint32_t high) {
  return (uint64_t)(registers[high] & ADDRESS_HIGH_MASK) << 32 | registers[high + 1u];
}

/* a is past b, as a syncpoint compares. */
static bool is_past(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }

/* ------------------------------------------------------------------ */
/* Records. Each function is all or nothing: false means the ring has   */
/* no room, nothing changed, and the method will be offered again.      */
/* What cannot be done at all is logged, and counts as done.            */
/* ------------------------------------------------------------------ */

/* Room for the largest records there are, so a method that writes several
 * can check once. */
static bool room_for(uint32_t records) {
  return gpu_ring_has_room(records, GPU_COMMAND_MAX_BYTES);
}

bool gpu_decoder_signal(Gpu_Decoder *decoder, uint32_t syncpoint_id, uint32_t value) {
  Gpu_Command_Syncpoint *record = gpu_ring_reserve(GPU_COMMAND_SYNCPOINT, sizeof *record);
  if (!record) return false;
  record->syncpoint_id = syncpoint_id;
  record->value = value;
  gpu_ring_commit();
  decoder->issued[syncpoint_id] = value;
  decoder->unsettled = false;
  return true;
}

/* What the syncpoint will read once all records so far are carried out. The
 * CPU can increment it too, past what was issued here. */
static uint32_t issued_value(const Gpu_Decoder *decoder, uint32_t id) {
  const uint32_t reached = decoder->syncpoints->points[id].value;
  return is_past(reached, decoder->issued[id]) ? reached : decoder->issued[id];
}

static bool increment_syncpoint(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t id) {
  if (!syncpoint_id_valid(id) || id == SYNCPOINT_NONE) {
    log_once(channel, LOG_SYNCPOINT, "increment of a syncpoint that does not exist", id);
    return true;
  }
  return gpu_decoder_signal(decoder, id, issued_value(decoder, id) + 1u);
}

static bool release_semaphore(Gpu_Decoder *decoder, Gpu_Channel *channel, uint64_t gpu_va,
                              uint32_t payload, bool with_timestamp) {
  const uint32_t bytes = with_timestamp ? SEMAPHORE_LONG_BYTES : SEMAPHORE_SHORT_BYTES;
  Gpu_Range range;
  uint32_t count = 0;
  const Error err = gmmu_translate(&decoder->gmmu, decoder->vmm, channel->space, gpu_va, bytes,
                                   VMM_PERM_W, &range, 1, &count);
  if (err.code != RESULT_OK) {
    log_once(channel, LOG_SEMAPHORE, "semaphore outside mapped memory", (uint32_t)gpu_va);
    return true;
  }
  Gpu_Command_Semaphore *record = gpu_ring_reserve(GPU_COMMAND_SEMAPHORE, sizeof *record);
  if (!record) return false;
  record->guest_pa = range.guest_pa;
  record->timestamp = decoder->gpu_time;
  record->payload = payload;
  record->with_timestamp = with_timestamp ? 1u : 0u;
  gpu_ring_commit();
  decoder->unsettled = false;
  return true;
}

bool gpu_decoder_settle(Gpu_Decoder *decoder) {
  if (!decoder->unsettled) return true;
  if (!gpu_ring_reserve(GPU_COMMAND_BARRIER, sizeof(Gpu_Command_Header))) return false;
  gpu_ring_commit();
  decoder->unsettled = false;
  return true;
}

typedef enum Acquire { ACQUIRE_EQUAL, ACQUIRE_GEQUAL, ACQUIRE_AND } Acquire;

static bool acquire_semaphore(Gpu_Decoder *decoder, Gpu_Channel *channel, uint64_t gpu_va,
                              uint32_t payload, Acquire how) {
  uint32_t value = 0;
  if (gmmu_read(&decoder->gmmu, decoder->vmm, channel->space, gpu_va, &value, sizeof value).code !=
      RESULT_OK) {
    log_once(channel, LOG_SEMAPHORE, "semaphore outside mapped memory", (uint32_t)gpu_va);
    return true;
  }
  const bool reached = how == ACQUIRE_EQUAL    ? value == payload
                       : how == ACQUIRE_GEQUAL ? (int32_t)(value - payload) >= 0
                                               : (value & payload) != 0;
  if (!reached) channel->waiting = true;
  return reached;
}

/* A rectangle of a surface as the registers describe it. */
typedef struct Surface {
  uint64_t gpu_va;
  bool is_pitch;
  int32_t pitch;        /* pitch */
  uint32_t block;       /* block-linear, and the rest: a block size register */
  uint32_t width_bytes; /* one row; rounded up to a GOB */
  uint32_t height;
  uint32_t layer;
  uint32_t x_bytes, y; /* the rectangle */
  uint32_t rect_bytes, rect_rows; /* not 0 */
} Surface;

static uint32_t block_field(uint32_t block, uint32_t shift) {
  return block >> shift & MAXWELL_BLOCK_FIELD_MASK;
}

/* The bytes of memory to translate, and where the rectangle is in them. Only
 * what the rectangle touches: the rest need not be mapped. */
typedef struct Placement {
  uint64_t gpu_va, size;
  Gpu_Surface surface;
  uint32_t x_bytes, y;
} Placement;

static bool place_pitch(const Surface *s, Placement *out) {
  const int64_t first = (int64_t)s->gpu_va + (int64_t)s->y * s->pitch + s->x_bytes;
  const int64_t last = first + (int64_t)(s->rect_rows - 1u) * s->pitch;
  const int64_t low = first < last ? first : last;
  const int64_t high = (first < last ? last : first) + s->rect_bytes;
  if (low < 0 || high > (int64_t)ADDRESS_LIMIT || first - low > (int64_t)UINT32_MAX) return false;
  *out = (Placement){.gpu_va = (uint64_t)low,
                     .size = (uint64_t)(high - low),
                     .surface = {.layout = GPU_SURFACE_PITCH,
                                 .pitch = s->pitch,
                                 .row_zero = (uint32_t)(first - low)}};
  return true;
}

static bool place_block_linear(Gpu_Channel *channel, const Surface *s, Placement *out) {
  const uint32_t height_log2 = block_field(s->block, MAXWELL_BLOCK_HEIGHT_SHIFT);
  if (block_field(s->block, MAXWELL_BLOCK_WIDTH_SHIFT) != 0 ||
      block_field(s->block, MAXWELL_BLOCK_DEPTH_SHIFT) != 0 ||
      height_log2 > BLOCK_LINEAR_MAX_BLOCK_HEIGHT_LOG2) {
    log_once(channel, LOG_BLOCK, "block size not implemented", s->block);
    return true; /* `out->size` stays 0 */
  }
  const uint64_t stride = ((uint64_t)s->width_bytes + BLOCK_LINEAR_GOB_WIDTH_BYTES - 1u) &
                          ~(uint64_t)(BLOCK_LINEAR_GOB_WIDTH_BYTES - 1u);
  const uint32_t block_rows = BLOCK_LINEAR_GOB_ROWS << height_log2;
  const uint64_t layer_blocks = ((uint64_t)s->height + block_rows - 1u) / block_rows;
  if (stride > INT32_MAX || (uint64_t)s->x_bytes + s->rect_bytes > stride ||
      (uint64_t)s->y + s->rect_rows > layer_blocks * block_rows) {
    return false;
  }
  const uint64_t row_of_blocks = stride * block_rows;
  const uint32_t first = s->y / block_rows;
  const uint32_t blocks = (s->y + s->rect_rows - 1u) / block_rows - first + 1u;
  /* No overflow: beyond the address space either way. */
  if (row_of_blocks * layer_blocks > ADDRESS_LIMIT ||
      (s->layer != 0 && row_of_blocks * layer_blocks > ADDRESS_LIMIT / s->layer)) {
    return false;
  }
  *out = (Placement){.gpu_va = s->gpu_va + s->layer * (row_of_blocks * layer_blocks) +
                               first * row_of_blocks,
                     .size = blocks * row_of_blocks,
                     .surface = {.layout = GPU_SURFACE_BLOCK_LINEAR,
                                 .pitch = (int32_t)stride,
                                 .rows = blocks * block_rows,
                                 .block_height_log2 = height_log2},
                     .x_bytes = s->x_bytes,
                     .y = s->y - first * block_rows};
  return true;
}

/* Adds the surface's ranges behind the `first_range` that are already in
 * decoder->ranges. False if it cannot be used: logged. */
static bool resolve_surface(Gpu_Decoder *decoder, Gpu_Channel *channel, const Surface *s,
                            uint32_t perms, uint32_t first_range, Placement *out) {
  *out = (Placement){0};
  bool valid = s->is_pitch ? place_pitch(s, out) : place_block_linear(channel, s, out);
  if (valid && out->size == 0) return false;
  if (valid) {
    out->surface.first_range = first_range;
    valid = gmmu_translate(&decoder->gmmu, decoder->vmm, channel->space, out->gpu_va, out->size,
                           perms, decoder->ranges + first_range, GPU_COMMAND_MAX_RANGES,
                           &out->surface.range_count)
                .code == RESULT_OK;
  }
  if (!valid) {
    log_once(channel, LOG_SURFACE, "surface outside mapped memory", (uint32_t)s->gpu_va);
  }
  return valid;
}

/* ------------------------------------------------------------------ */
/* Inline uploads.                                                      */
/* ------------------------------------------------------------------ */

static void begin_upload(Gpu_Channel *channel, Gpu_Engine engine, uint32_t launch) {
  const uint32_t *registers = channel->registers[engine];
  if (launch & MAXWELL_INLINE_LAUNCH_SEMAPHORE) {
    log_once(channel, LOG_INLINE_SEMAPHORE, "semaphore of an inline upload not implemented", launch);
  }
  channel->upload.active = registers[MAXWELL_INLINE_LINE_LENGTH] != 0 &&
                           registers[MAXWELL_INLINE_LINE_COUNT] != 0;
  channel->upload.engine = (uint32_t)engine;
  channel->upload.bytes_taken = 0;
  channel->upload.staged_bytes = 0;
}

/* The next record's share of the upload: whole rows, or part of a long one. */
static uint32_t upload_chunk_bytes(uint32_t line_length, uint32_t taken, uint64_t total) {
  const uint32_t most =
      line_length <= GPU_COMMAND_MAX_INLINE_BYTES
          ? GPU_COMMAND_MAX_INLINE_BYTES / line_length * line_length
          : (line_length - taken % line_length < GPU_COMMAND_MAX_INLINE_BYTES
                 ? line_length - taken % line_length
                 : GPU_COMMAND_MAX_INLINE_BYTES);
  return total - taken < most ? (uint32_t)(total - taken) : most;
}

static void write_upload_chunk(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t bytes) {
  const Gpu_Inline_Upload *upload = &channel->upload;
  const uint32_t *registers = channel->registers[upload->engine];
  const uint32_t line_length = registers[MAXWELL_INLINE_LINE_LENGTH];
  const uint32_t row = upload->bytes_taken / line_length;
  const bool is_pitch = (registers[MAXWELL_INLINE_LAUNCH] & MAXWELL_INLINE_LAUNCH_PITCH) != 0;
  const uint32_t rows = bytes < line_length ? 1u : bytes / line_length;
  const Surface surface = {
      .gpu_va = address_at(registers, MAXWELL_INLINE_ADDRESS_HIGH),
      .is_pitch = is_pitch,
      .pitch = (int32_t)registers[MAXWELL_INLINE_PITCH],
      .block = registers[MAXWELL_INLINE_BLOCK_SIZE],
      .width_bytes = registers[MAXWELL_INLINE_WIDTH],
      .height = registers[MAXWELL_INLINE_HEIGHT],
      .layer = registers[MAXWELL_INLINE_LAYER],
      .x_bytes = (is_pitch ? 0u : registers[MAXWELL_INLINE_ORIGIN_X]) +
                 upload->bytes_taken % line_length,
      .y = (is_pitch ? 0u : registers[MAXWELL_INLINE_ORIGIN_Y]) + row,
      .rect_bytes = bytes / rows,
      .rect_rows = rows,
  };
  Placement place;
  if (!resolve_surface(decoder, channel, &surface, VMM_PERM_W, 0, &place)) return;
  const uint32_t range_bytes = place.surface.range_count * (uint32_t)sizeof(Gpu_Range);
  Gpu_Command_Write *record =
      gpu_ring_reserve(GPU_COMMAND_WRITE, (uint32_t)sizeof *record + range_bytes + bytes);
  if (!record) return; /* cannot be: the caller made sure of the room */
  record->destination = place.surface;
  record->rect = (Gpu_Rect){place.x_bytes, place.y, surface.rect_bytes, rows};
  uint8_t *payload = (uint8_t *)(record + 1);
  memcpy(payload, decoder->ranges, range_bytes);
  memcpy(payload + range_bytes, upload->staged, bytes);
  gpu_ring_commit();
}

static bool upload_data(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t word) {
  Gpu_Inline_Upload *upload = &channel->upload;
  if (!upload->active) return true;
  /* A word can end one chunk and hold all of the next. */
  if (!room_for(2)) return false;
  const uint32_t *registers = channel->registers[upload->engine];
  const uint32_t line_length = registers[MAXWELL_INLINE_LINE_LENGTH];
  const uint64_t total = (uint64_t)line_length * registers[MAXWELL_INLINE_LINE_COUNT];
  /* Registers can change under an upload; hardware does not define it. */
  if (total > UINT32_MAX || upload->bytes_taken >= total) {
    log_once(channel, LOG_SURFACE, "inline upload of an impossible size", line_length);
    upload->active = false;
    return true;
  }
  memcpy(upload->staged + upload->staged_bytes, &word, sizeof word);
  upload->staged_bytes += WORD_BYTES;
  while (upload->active) {
    const uint32_t bytes = upload_chunk_bytes(line_length, upload->bytes_taken, total);
    if (upload->staged_bytes < bytes) break;
    write_upload_chunk(decoder, channel, bytes);
    upload->staged_bytes -= bytes;
    memmove(upload->staged, upload->staged + bytes, upload->staged_bytes);
    upload->bytes_taken += bytes;
    upload->active = upload->bytes_taken < total;
  }
  return true;
}

/* One word into the bound constant buffer window; one record per word. */
static bool constant_data(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t word) {
  uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  const uint32_t offset = registers[MAXWELL_3D_CONSTANT_OFFSET];
  if (!room_for(1)) return false;
  if (registers[MAXWELL_3D_CONSTANT_SIZE] < WORD_BYTES ||
      offset > registers[MAXWELL_3D_CONSTANT_SIZE] - WORD_BYTES) {
    log_once(channel, LOG_SURFACE, "constant outside its buffer", offset);
    return true;
  }
  const Surface surface = {
      .gpu_va = address_at(registers, MAXWELL_3D_CONSTANT_ADDRESS_HIGH) + offset,
      .is_pitch = true,
      .rect_bytes = WORD_BYTES,
      .rect_rows = 1,
  };
  registers[MAXWELL_3D_CONSTANT_OFFSET] = offset + WORD_BYTES;
  Placement place;
  if (!resolve_surface(decoder, channel, &surface, VMM_PERM_W, 0, &place)) return true;
  const uint32_t range_bytes = place.surface.range_count * (uint32_t)sizeof(Gpu_Range);
  Gpu_Command_Write *record =
      gpu_ring_reserve(GPU_COMMAND_WRITE, (uint32_t)sizeof *record + range_bytes + WORD_BYTES);
  if (!record) return true; /* as above */
  record->destination = place.surface;
  record->rect = (Gpu_Rect){0, 0, WORD_BYTES, 1};
  memcpy(record + 1, decoder->ranges, range_bytes);
  memcpy((uint8_t *)(record + 1) + range_bytes, &word, sizeof word);
  gpu_ring_commit();
  return true;
}

/* ------------------------------------------------------------------ */
/* Clears.                                                              */
/* ------------------------------------------------------------------ */

#define DEPTH_PIXEL_BYTES 4u

/* 0 for a format that cannot be cleared yet. */
static uint32_t color_bytes(uint32_t format) {
  switch (format) {
    case MAXWELL_COLOR_A8R8G8B8:
    case MAXWELL_COLOR_A8RL8GL8BL8:
    case MAXWELL_COLOR_A8B8G8R8:
    case MAXWELL_COLOR_A8BL8GL8RL8:
    case MAXWELL_COLOR_X8R8G8B8:
    case MAXWELL_COLOR_X8RL8GL8BL8:
    case MAXWELL_COLOR_X8B8G8R8:
    case MAXWELL_COLOR_X8BL8GL8RL8: return 4;
    case MAXWELL_COLOR_R5G6B5: return 2;
    default: return 0;
  }
}

typedef struct Span {
  uint32_t first, end;
} Span;

static uint32_t low_half(uint32_t value) { return value & 0xFFFFu; }
static uint32_t high_half(uint32_t value) { return value >> 16; }

static Span intersect(Span a, Span b) {
  return (Span){a.first > b.first ? a.first : b.first, a.end < b.end ? a.end : b.end};
}
/* Registers that limit where pixels go. The one for the vertical direction
 * directly follows the horizontal one. */
static Span first_and_size(uint32_t value) {
  return (Span){low_half(value), low_half(value) + high_half(value)};
}
static Span first_and_end(uint32_t value) { return (Span){low_half(value), high_half(value)}; }

/* The part of the target a clear covers, in one direction. */
static Span clear_span(const uint32_t *registers, uint32_t vertical, uint32_t size) {
  const uint32_t control = registers[MAXWELL_3D_CLEAR_CONTROL];
  Span span = intersect((Span){0, size},
                        first_and_size(registers[MAXWELL_3D_SURFACE_CLIP_HORIZONTAL + vertical]));
  if (control & MAXWELL_3D_CLEAR_CONTROL_RECT) {
    span = intersect(span, first_and_end(registers[MAXWELL_3D_CLEAR_RECT_HORIZONTAL + vertical]));
  }
  if ((control & MAXWELL_3D_CLEAR_CONTROL_SCISSOR) && registers[MAXWELL_3D_SCISSOR_ENABLE]) {
    span = intersect(span, first_and_end(registers[MAXWELL_3D_SCISSOR_HORIZONTAL + vertical]));
  }
  if (control & MAXWELL_3D_CLEAR_CONTROL_VIEWPORT) {
    span = intersect(span,
                     first_and_size(registers[MAXWELL_3D_VIEWPORT_CLIP_HORIZONTAL + vertical]));
  }
  return span;
}

/* A color or depth target as the registers have it, all layers of it. */
typedef struct Target {
  uint64_t gpu_va;
  uint32_t width, height; /* pixels */
  uint32_t pixel_bytes, format;
  bool is_pitch;
  int32_t pitch;
  uint32_t block;
  uint32_t base_layer;
  uint64_t layer_stride; /* bytes */
} Target;

#define BLOCK_MASK                                              \
  (MAXWELL_BLOCK_FIELD_MASK << MAXWELL_BLOCK_WIDTH_SHIFT |      \
   MAXWELL_BLOCK_FIELD_MASK << MAXWELL_BLOCK_HEIGHT_SHIFT |     \
   MAXWELL_BLOCK_FIELD_MASK << MAXWELL_BLOCK_DEPTH_SHIFT)

static Target color_target(const uint32_t *target, uint32_t pixel_bytes) {
  const uint32_t memory = target[MAXWELL_3D_TARGET_MEMORY];
  const uint32_t width = target[MAXWELL_3D_TARGET_WIDTH];
  const bool is_pitch = (memory & MAXWELL_3D_TARGET_MEMORY_PITCH) != 0;
  return (Target){.gpu_va = address_at(target, MAXWELL_3D_TARGET_ADDRESS_HIGH),
                  .width = width / (is_pitch ? pixel_bytes : 1u),
                  .height = target[MAXWELL_3D_TARGET_HEIGHT],
                  .pixel_bytes = pixel_bytes,
                  .format = target[MAXWELL_3D_TARGET_FORMAT],
                  .is_pitch = is_pitch,
                  .pitch = (int32_t)width,
                  .block = memory & BLOCK_MASK,
                  .base_layer = target[MAXWELL_3D_TARGET_BASE_LAYER],
                  .layer_stride = (uint64_t)target[MAXWELL_3D_TARGET_LAYER_STRIDE] * WORD_BYTES};
}

/* Of the one format that is implemented. Its address is layer 0's. */
static Target depth_target(const uint32_t *registers) {
  return (Target){.gpu_va = address_at(registers, MAXWELL_3D_DEPTH_ADDRESS_HIGH),
                  .width = registers[MAXWELL_3D_DEPTH_WIDTH],
                  .height = registers[MAXWELL_3D_DEPTH_HEIGHT],
                  .pixel_bytes = DEPTH_PIXEL_BYTES,
                  .format = registers[MAXWELL_3D_DEPTH_FORMAT],
                  .block = registers[MAXWELL_3D_DEPTH_MEMORY] & BLOCK_MASK,
                  .layer_stride =
                      (uint64_t)registers[MAXWELL_3D_DEPTH_LAYER_STRIDE] * WORD_BYTES};
}

/* The pixels x, y of a target's layer, which are not none. False if the layer
 * is nowhere: logged. */
static bool target_surface(Gpu_Channel *channel, const Target *target, uint32_t layer_in_target,
                           Span x, Span y, Surface *out) {
  const uint64_t layer = (uint64_t)target->base_layer + layer_in_target;
  if (layer != 0 && target->layer_stride > ADDRESS_LIMIT / layer) {
    log_once(channel, LOG_SURFACE, "layer outside the address space", (uint32_t)layer);
    return false;
  }
  const uint32_t pixel_bytes = target->pixel_bytes;
  *out = (Surface){
      .gpu_va = target->gpu_va + layer * target->layer_stride,
      .is_pitch = target->is_pitch,
      .pitch = target->pitch,
      .block = target->block,
      /* Wider than the clip can reach is as good as endless. */
      .width_bytes =
          target->width > INT32_MAX / pixel_bytes ? INT32_MAX : target->width * pixel_bytes,
      .height = target->height,
      .x_bytes = x.first * pixel_bytes,
      .y = y.first,
      .rect_bytes = (x.end - x.first) * pixel_bytes,
      .rect_rows = y.end - y.first,
  };
  return true;
}

/* The part of a target that a clear covers, in guest memory. Its ranges are
 * in decoder->ranges. */
typedef struct Clear_Area {
  Gpu_Surface surface;
  uint32_t x, y, width, height; /* pixels */
  uint32_t range_bytes;
} Clear_Area;

/* False if there is nothing to clear, or it cannot be: logged. */
static bool find_clear_area(Gpu_Decoder *decoder, Gpu_Channel *channel, const Target *target,
                            uint32_t value, Clear_Area *out) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  const Span x = clear_span(registers, 0, target->width);
  const Span y = clear_span(registers, 1, target->height);
  if (x.first >= x.end || y.first >= y.end) return false;
  const uint32_t layer = value >> MAXWELL_3D_CLEAR_LAYER_SHIFT & MAXWELL_3D_CLEAR_LAYER_MASK;
  Surface surface;
  Placement place;
  /* Clip registers are 16 bits wide, so no product of pixels overflows. */
  if (!target_surface(channel, target, layer, x, y, &surface) ||
      !resolve_surface(decoder, channel, &surface, VMM_PERM_RW, 0, &place)) {
    return false;
  }
  *out = (Clear_Area){.surface = place.surface,
                      .x = place.x_bytes / target->pixel_bytes,
                      .y = place.y,
                      .width = x.end - x.first,
                      .height = y.end - y.first,
                      .range_bytes = place.surface.range_count * (uint32_t)sizeof(Gpu_Range)};
  return true;
}

static bool has_stencil(uint32_t depth_format) {
  return depth_format == MAXWELL_DEPTH_S8_D24_UNORM || depth_format == MAXWELL_DEPTH_D24_S8_UNORM ||
         depth_format == MAXWELL_DEPTH_D32_FLOAT_S8;
}

/* There is room for the record. */
static void clear_depth(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t value) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  if (!(registers[MAXWELL_3D_DEPTH_TARGET_SELECT] & 1u)) return;
  const Target target = depth_target(registers);
  if ((value & MAXWELL_3D_CLEAR_STENCIL) && has_stencil(target.format)) {
    log_once(channel, LOG_DEPTH_CLEAR, "stencil clear not implemented", target.format);
  }
  if (!(value & MAXWELL_3D_CLEAR_DEPTH)) return;
  if (target.format != MAXWELL_DEPTH_D32_FLOAT ||
      (registers[MAXWELL_3D_DEPTH_LAYERS] & MAXWELL_3D_DEPTH_LAYERS_3D)) {
    log_once(channel, LOG_DEPTH_CLEAR, "clear of a depth target not implemented", target.format);
    return;
  }
  Clear_Area area;
  if (!find_clear_area(decoder, channel, &target, value, &area)) return;
  Gpu_Command_Clear_Depth *record =
      gpu_ring_reserve(GPU_COMMAND_CLEAR_DEPTH, (uint32_t)sizeof *record + area.range_bytes);
  if (!record) return; /* cannot be: the caller made sure of the room */
  record->target = area.surface;
  record->format = target.format;
  memcpy(&record->value, registers + MAXWELL_3D_CLEAR_DEPTH_VALUE, sizeof record->value);
  record->x = area.x;
  record->y = area.y;
  record->width = area.width;
  record->height = area.height;
  memcpy(record + 1, decoder->ranges, area.range_bytes);
  gpu_ring_commit();
}

/* As above. */
static void clear_color(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t value) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  const uint32_t channels = value >> MAXWELL_3D_CLEAR_CHANNELS_SHIFT & MAXWELL_3D_CLEAR_CHANNELS_MASK;
  const uint32_t index = value >> MAXWELL_3D_CLEAR_TARGET_SHIFT & MAXWELL_3D_CLEAR_TARGET_MASK;
  if (channels == 0 || index >= MAXWELL_3D_TARGET_COUNT) return;
  const uint32_t *target_registers = registers + index * MAXWELL_3D_TARGET_STRIDE;
  const uint32_t format = target_registers[MAXWELL_3D_TARGET_FORMAT];
  if (format == MAXWELL_COLOR_DISABLED) return;
  const uint32_t pixel_bytes = color_bytes(format);
  if (pixel_bytes == 0) {
    log_once(channel, LOG_CLEAR_FORMAT, "clear of a format not implemented", format);
    return;
  }
  const Target target = color_target(target_registers, pixel_bytes);
  Clear_Area area;
  if (!find_clear_area(decoder, channel, &target, value, &area)) return;
  Gpu_Command_Clear_Color *record =
      gpu_ring_reserve(GPU_COMMAND_CLEAR_COLOR, (uint32_t)sizeof *record + area.range_bytes);
  if (!record) return; /* as above */
  record->target = area.surface;
  record->format = format;
  record->channels = channels;
  memcpy(record->value, registers + MAXWELL_3D_CLEAR_COLOR, sizeof record->value);
  record->x = area.x;
  record->y = area.y;
  record->width = area.width;
  record->height = area.height;
  memcpy(record + 1, decoder->ranges, area.range_bytes);
  gpu_ring_commit();
}

static bool clear(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t value) {
  if (!room_for(2)) return false;
  clear_depth(decoder, channel, value);
  clear_color(decoder, channel, value);
  return true;
}

/* ------------------------------------------------------------------ */
/* Draws. One is recorded with all its state, or skipped and logged.    */
/* ------------------------------------------------------------------ */

#define VERTEX_GROUP 0u
#define FRAGMENT_GROUP 4u
/* The widest attribute: four words. */
#define ATTRIBUTE_MAX_BYTES 16u
/* Scissor registers are 16 bits wide. */
#define TARGET_MAX_PIXELS 0xFFFFu
#define FLOAT_ONE 0x3F800000u
/* 2^-20: what a program's float arithmetic for a depth range can be off by. */
#define DEPTH_ROUNDING (1.0 / (1u << 20))
/* Of every format that can be drawn to. */
#define DRAW_PIXEL_BYTES 4u

static bool is_triangles(uint32_t topology) {
  return topology == MAXWELL_TOPOLOGY_TRIANGLES || topology == MAXWELL_TOPOLOGY_TRIANGLE_STRIP ||
         topology == MAXWELL_TOPOLOGY_TRIANGLE_FAN;
}
static bool is_lines(uint32_t topology) {
  return topology == MAXWELL_TOPOLOGY_LINES || topology == MAXWELL_TOPOLOGY_LINE_STRIP;
}

static void begin(Gpu_Channel *channel, uint32_t value) {
  switch (value >> MAXWELL_3D_BEGIN_INSTANCE_SHIFT & MAXWELL_3D_BEGIN_INSTANCE_MASK) {
    case MAXWELL_3D_BEGIN_INSTANCE_FIRST: channel->instance = 0; break;
    case MAXWELL_3D_BEGIN_INSTANCE_NEXT: channel->instance++; break;
    default: break;
  }
}

static void bind_constants(Gpu_Channel *channel, uint32_t group, uint32_t value) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  const uint32_t slot = value >> MAXWELL_3D_BIND_SLOT_SHIFT & MAXWELL_3D_BIND_SLOT_MASK;
  if (slot >= MAXWELL_3D_BIND_SLOT_COUNT) return;
  channel->constants[group][slot] =
      value & MAXWELL_3D_BIND_VALID
          ? (Gpu_Constant_Binding){address_at(registers, MAXWELL_3D_CONSTANT_ADDRESS_HIGH),
                                   registers[MAXWELL_3D_CONSTANT_SIZE]}
          : (Gpu_Constant_Binding){0};
}

/* State a draw is skipped for: a register with any bit of `mask` set, unless
 * it holds `harmless`. A register nobody wrote is 0 here, and harmless too. */
typedef enum Applies { TO_ALL, TO_TRIANGLES, TO_LINES, TO_POINTS, TO_INDEXED } Applies;
typedef struct Unsupported_State {
  uint32_t method, mask, harmless;
  Applies applies;
  const char *message;
} Unsupported_State;

static const Unsupported_State k_unsupported_state[] = {
    {MAXWELL_3D_ALPHA_TEST, 1, 0, TO_ALL, "draw skipped: alpha test"},
    {MAXWELL_3D_LOGIC_OPERATION, 1, 0, TO_ALL, "draw skipped: logic operation"},
    {MAXWELL_3D_SAMPLES, MAXWELL_3D_SAMPLES_MASK, 0, TO_ALL, "draw skipped: multisampling"},
    {MAXWELL_3D_ALPHA_TO_COVERAGE, 1, 0, TO_ALL, "draw skipped: alpha to coverage"},
    {MAXWELL_3D_WINDOW_CLIP, 1, 0, TO_ALL, "draw skipped: window clip rectangles"},
    {MAXWELL_3D_CONDITION, MAXWELL_3D_CONDITION_ASKS, 0, TO_ALL, "draw skipped: conditional"},
    {MAXWELL_3D_SEPARATE_TOPOLOGY, 1, 0, TO_ALL, "draw skipped: separate topology"},
    {MAXWELL_3D_WINDOW_ORIGIN, MAXWELL_3D_WINDOW_ORIGIN_LOWER_LEFT, 0, TO_ALL,
     "draw skipped: origin in the lower left"},
    {MAXWELL_3D_VIEWPORT_SWIZZLE, UINT32_MAX, MAXWELL_3D_VIEWPORT_SWIZZLE_NONE, TO_ALL,
     "draw skipped: viewport swizzle"},
    {MAXWELL_3D_PRIMITIVE_RESTART, 1, 0, TO_INDEXED, "draw skipped: primitive restart"},
    {MAXWELL_3D_POLYGON_MODE_FRONT, UINT32_MAX, MAXWELL_3D_POLYGON_MODE_FILL, TO_TRIANGLES,
     "draw skipped: polygon mode"},
    {MAXWELL_3D_POLYGON_MODE_BACK, UINT32_MAX, MAXWELL_3D_POLYGON_MODE_FILL, TO_TRIANGLES,
     "draw skipped: polygon mode of back faces"},
    {MAXWELL_3D_POLYGON_STIPPLE, 1, 0, TO_TRIANGLES, "draw skipped: polygon stipple"},
    {MAXWELL_3D_FILL_RECTANGLE, 3, 0, TO_TRIANGLES, "draw skipped: rectangles from triangles"},
    {MAXWELL_3D_LINE_STIPPLE, 1, 0, TO_LINES, "draw skipped: line stipple"},
    {MAXWELL_3D_LINE_WIDTH, UINT32_MAX, FLOAT_ONE, TO_LINES, "draw skipped: line width"},
    {MAXWELL_3D_POINT_SIZE, UINT32_MAX, FLOAT_ONE, TO_POINTS, "draw skipped: point size"},
};
#define UNSUPPORTED_STATE_COUNT \
  ((uint32_t)(sizeof k_unsupported_state / sizeof k_unsupported_state[0]))
_Static_assert(LOG_STATE + sizeof k_unsupported_state / sizeof k_unsupported_state[0] <= 64,
               "a bit of `logged` for each");

static bool state_applies(Applies applies, uint32_t topology, bool indexed) {
  switch (applies) {
    case TO_TRIANGLES: return is_triangles(topology);
    case TO_LINES: return is_lines(topology);
    case TO_POINTS: return topology == MAXWELL_TOPOLOGY_POINTS;
    case TO_INDEXED: return indexed;
    case TO_ALL:
    default: return true;
  }
}

static bool state_is_supported(Gpu_Channel *channel, uint32_t topology, bool indexed) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  if (!is_triangles(topology) && !is_lines(topology) && topology != MAXWELL_TOPOLOGY_POINTS) {
    log_once(channel, LOG_TOPOLOGY, "draw skipped: topology", topology);
    return false;
  }
  for (uint32_t i = 0; i < UNSUPPORTED_STATE_COUNT; i++) {
    const Unsupported_State *state = &k_unsupported_state[i];
    const uint32_t value = registers[state->method];
    if ((value & state->mask) != 0 && value != state->harmless &&
        state_applies(state->applies, topology, indexed)) {
      log_once(channel, LOG_STATE + i, state->message, value);
      return false;
    }
  }
  if (!(registers[MAXWELL_3D_VIEWPORT_TRANSFORM] & 1u)) {
    log_once(channel, LOG_CLIP, "draw skipped: positions in pixels", 0);
    return false;
  }
  if ((registers[MAXWELL_3D_DEPTH_TARGET_SELECT] & 1u) &&
      (registers[MAXWELL_3D_STENCIL_TEST] & 1u)) {
    log_once(channel, LOG_TARGET, "draw skipped: stencil test", 0);
    return false;
  }
  for (uint32_t i = 0; i < MAXWELL_3D_PROGRAM_COUNT; i++) {
    const bool on = (registers[MAXWELL_3D_PROGRAM + i * MAXWELL_3D_PROGRAM_REGISTERS +
                               MAXWELL_3D_PROGRAM_CONTROL] &
                     MAXWELL_3D_PROGRAM_ENABLE) != 0;
    if (on != (i == MAXWELL_3D_PROGRAM_VERTEX || i == MAXWELL_3D_PROGRAM_FRAGMENT)) {
      log_once(channel, LOG_PROGRAM, "draw skipped: not a vertex and a fragment program", i);
      return false;
    }
  }
  return true;
}

/* False: not implemented, and logged. */
static bool depth_clip(Gpu_Channel *channel, uint32_t *out) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  const uint32_t control = registers[MAXWELL_3D_CLIP_CONTROL];
  const uint32_t geometry =
      control >> MAXWELL_3D_CLIP_GEOMETRY_SHIFT & MAXWELL_3D_CLIP_GEOMETRY_MASK;
  if (geometry == MAXWELL_3D_CLIP_GEOMETRY_XYZ || geometry == MAXWELL_3D_CLIP_GEOMETRY_Z) {
    *out = registers[MAXWELL_3D_CLIP_Z_RANGE] & MAXWELL_3D_CLIP_Z_ZERO_TO_ONE
               ? GPU_DRAW_CLIP_ZERO_TO_ONE
               : GPU_DRAW_CLIP_MINUS_ONE_TO_ONE;
    return true;
  }
  *out = GPU_DRAW_CLIP_NONE;
  if ((control & MAXWELL_3D_CLIP_CLAMP_Z) == MAXWELL_3D_CLIP_CLAMP_Z) return true;
  log_once(channel, LOG_CLIP, "draw skipped: clip mode", control);
  return false;
}

/* The one color target; NULL if there is not exactly one, or its format is
 * not implemented: logged. */
static const uint32_t *draw_target(Gpu_Channel *channel) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  const uint32_t select = registers[MAXWELL_3D_TARGET_SELECT];
  const uint32_t count = select & MAXWELL_3D_TARGET_SELECT_COUNT_MASK;
  const uint32_t *found = NULL;
  for (uint32_t output = 0; output < count && output < MAXWELL_3D_TARGET_COUNT; output++) {
    const uint32_t index =
        select >> (MAXWELL_3D_TARGET_SELECT_SHIFT + output * MAXWELL_3D_TARGET_SELECT_BITS) &
        MAXWELL_3D_TARGET_SELECT_MASK;
    const uint32_t *target = registers + index * MAXWELL_3D_TARGET_STRIDE;
    if (target[MAXWELL_3D_TARGET_FORMAT] == MAXWELL_COLOR_DISABLED) continue;
    if (output != 0) {
      log_once(channel, LOG_TARGET, "draw skipped: other color targets than the first", select);
      return NULL;
    }
    found = target;
  }
  if (!found) {
    log_once(channel, LOG_TARGET, "draw skipped: no color target", select);
  } else if (color_bytes(found[MAXWELL_3D_TARGET_FORMAT]) != DRAW_PIXEL_BYTES) {
    log_once(channel, LOG_TARGET, "draw skipped: color target format",
             found[MAXWELL_3D_TARGET_FORMAT]);
    found = NULL;
  }
  return found;
}

static uint32_t color_mask(const uint32_t *registers) {
  const uint32_t write = registers[MAXWELL_3D_COLOR_WRITE];
  uint32_t mask = 0;
  for (uint32_t i = 0; i < MAXWELL_3D_COLOR_WRITE_CHANNELS; i++) {
    mask |= (write >> i * MAXWELL_3D_COLOR_WRITE_SHIFT & 1u) << i;
  }
  return mask;
}

static Span scissor_span(const uint32_t *registers, uint32_t vertical, uint32_t size) {
  Span span = intersect((Span){0, size},
                        first_and_size(registers[MAXWELL_3D_SURFACE_CLIP_HORIZONTAL + vertical]));
  span = intersect(span, first_and_size(registers[MAXWELL_3D_VIEWPORT_CLIP_HORIZONTAL + vertical]));
  if (registers[MAXWELL_3D_SCISSOR_ENABLE]) {
    span = intersect(span, first_and_end(registers[MAXWELL_3D_SCISSOR_HORIZONTAL + vertical]));
  }
  return span;
}

/* The arrays behind the record, as they come together. */
typedef struct Draw_Parts {
  uint32_t range_count; /* in decoder->ranges */
  bool overflow;        /* there was no room in them */
  Gpu_Draw_Constant constants[GPU_DRAW_STAGE_COUNT * MAXWELL_3D_BIND_SLOT_COUNT];
  Gpu_Draw_Stream streams[MAXWELL_3D_STREAM_COUNT];
  Gpu_Draw_Attribute attributes[MAXWELL_3D_ATTRIBUTE_COUNT];
  uint32_t constant_count, stream_count, attribute_count;
} Draw_Parts;

/* How many of `bytes` from gpu_va on are mapped without a gap. */
static uint64_t mapped_bytes(const Gpu_Decoder *decoder, uint32_t space, uint64_t gpu_va,
                             uint64_t bytes) {
  uint64_t done = 0;
  while (done < bytes) {
    const Gmmu_Mapping *mapping = gmmu_find(&decoder->gmmu, space, gpu_va + done);
    if (!mapping) return done;
    done = mapping->gpu_va + mapping->size - gpu_va;
  }
  return bytes;
}

/* What a program reads at gpu_va: up to `bytes`, less if the mapping ends
 * before. `out` is empty if nothing is there; false, and logged, if that is
 * not because `bytes` is 0. */
static bool add_memory(Gpu_Decoder *decoder, Gpu_Channel *channel, Draw_Parts *parts,
                       uint64_t gpu_va, uint64_t bytes, Gpu_Memory *out) {
  *out = (Gpu_Memory){.first_range = parts->range_count};
  if (bytes == 0) return true;
  const uint64_t size =
      mapped_bytes(decoder, channel->space, gpu_va, bytes < UINT32_MAX ? bytes : UINT32_MAX);
  const Result result =
      size == 0 ? RESULT_MEMORY_FAULT
                : gmmu_translate(&decoder->gmmu, decoder->vmm, channel->space, gpu_va, size,
                                 VMM_PERM_R, decoder->ranges + parts->range_count,
                                 GPU_DECODER_RECORD_RANGES - parts->range_count, &out->range_count)
                      .code;
  if (result != RESULT_OK) {
    parts->overflow |= result == RESULT_NOT_CONTIGUOUS;
    *out = (Gpu_Memory){.first_range = parts->range_count};
    log_once(channel, LOG_BUFFER, "buffer of a draw outside mapped memory", (uint32_t)gpu_va);
    return false;
  }
  out->size = (uint32_t)size;
  parts->range_count += out->range_count;
  return true;
}

static void add_constants(Gpu_Decoder *decoder, Gpu_Channel *channel, Draw_Parts *parts,
                          uint32_t group, uint32_t stage) {
  for (uint32_t slot = 0; slot < MAXWELL_3D_BIND_SLOT_COUNT; slot++) {
    const Gpu_Constant_Binding *binding = &channel->constants[group][slot];
    if (binding->size == 0) continue;
    Gpu_Draw_Constant *constant = &parts->constants[parts->constant_count++];
    *constant = (Gpu_Draw_Constant){.stage = stage, .slot = slot};
    /* Without memory it reads as 0. The program may not even use it. */
    (void)add_memory(decoder, channel, parts, binding->gpu_va, binding->size, &constant->memory);
  }
}

/* The bytes from the address in one pair of registers to the last one, which
 * another pair names. */
static uint64_t bytes_to_limit(const uint32_t *registers, uint32_t address, uint32_t limit) {
  const uint64_t first = address_at(registers, address);
  const uint64_t last = address_at(registers, limit);
  return last >= first ? last - first + 1u : 0u;
}

/* The attributes in use, and the streams they come from. False: skip. */
static bool add_vertices(Gpu_Decoder *decoder, Gpu_Channel *channel, Draw_Parts *parts,
                         bool indexed, uint64_t vertices) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  uint32_t reach[MAXWELL_3D_STREAM_COUNT] = {0}; /* into one vertex; 0: stream not used */
  for (uint32_t i = 0; i < MAXWELL_3D_ATTRIBUTE_COUNT; i++) {
    const uint32_t value = registers[MAXWELL_3D_ATTRIBUTE + i];
    /* No format: nobody ever set it. */
    const uint32_t size = value >> MAXWELL_ATTRIBUTE_SIZE_SHIFT & MAXWELL_ATTRIBUTE_SIZE_MASK;
    if ((value & MAXWELL_ATTRIBUTE_INACTIVE) || size == 0) continue;
    parts->attributes[parts->attribute_count++] = (Gpu_Draw_Attribute){i, value};
    const uint32_t end = (value >> MAXWELL_ATTRIBUTE_OFFSET_SHIFT & MAXWELL_ATTRIBUTE_OFFSET_MASK) +
                         ATTRIBUTE_MAX_BYTES;
    uint32_t *stream_reach = &reach[value & MAXWELL_ATTRIBUTE_STREAM_MASK];
    if (*stream_reach < end) *stream_reach = end;
  }
  for (uint32_t i = 0; i < MAXWELL_3D_STREAM_COUNT; i++) {
    if (reach[i] == 0) continue;
    const uint32_t stream = MAXWELL_3D_STREAM + i * MAXWELL_3D_STREAM_REGISTERS;
    const uint32_t control = registers[stream];
    Gpu_Draw_Stream *out = &parts->streams[parts->stream_count++];
    *out = (Gpu_Draw_Stream){.index = i, .stride = control & MAXWELL_3D_STREAM_STRIDE_MASK};
    if (!(control & MAXWELL_3D_STREAM_ENABLE)) continue;
    if (registers[MAXWELL_3D_STREAM_PER_INSTANCE + i] & 1u) {
      log_once(channel, LOG_STREAM_STEP, "draw skipped: vertex data per instance", i);
      return false;
    }
    const uint32_t address = stream + MAXWELL_3D_STREAM_ADDRESS;
    const uint32_t limit = MAXWELL_3D_STREAM_LIMIT + i * MAXWELL_3D_STREAM_LIMIT_REGISTERS;
    uint64_t bytes = bytes_to_limit(registers, address, limit);
    const uint64_t read = (vertices - 1u) * out->stride + reach[i];
    if (!indexed && read < bytes) bytes = read;
    /* Without memory it reads as 0. */
    (void)add_memory(decoder, channel, parts, address_at(registers, address), bytes, &out->memory);
  }
  return true;
}

static bool add_indices(Gpu_Decoder *decoder, Gpu_Channel *channel, Draw_Parts *parts,
                        Gpu_Command_Draw *draw) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  const uint32_t size_log2 = registers[MAXWELL_3D_INDEX_SIZE];
  if (size_log2 > MAXWELL_3D_INDEX_SIZE_MAX) {
    log_once(channel, LOG_SIZE, "draw skipped: index size", size_log2);
    return false;
  }
  draw->index_bytes = 1u << size_log2;
  const uint64_t before = (uint64_t)registers[MAXWELL_3D_INDEX_FIRST] * draw->index_bytes;
  const uint64_t bytes = (uint64_t)draw->count * draw->index_bytes;
  const uint64_t available =
      bytes_to_limit(registers, MAXWELL_3D_INDEX_ADDRESS_HIGH, MAXWELL_3D_INDEX_LIMIT_HIGH);
  if (before + bytes > available || bytes > UINT32_MAX) {
    log_once(channel, LOG_SIZE, "draw skipped: indices past their buffer", draw->count);
    return false;
  }
  const uint64_t gpu_va = address_at(registers, MAXWELL_3D_INDEX_ADDRESS_HIGH) + before;
  if (!add_memory(decoder, channel, parts, gpu_va, bytes, &draw->indices)) return false;
  if (draw->indices.size == bytes) return true;
  log_once(channel, LOG_BUFFER, "draw skipped: indices past mapped memory", (uint32_t)gpu_va);
  return false;
}

static bool add_program(Gpu_Decoder *decoder, Gpu_Channel *channel, Draw_Parts *parts,
                        uint32_t index, Gpu_Memory *out) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  const uint64_t gpu_va = address_at(registers, MAXWELL_3D_PROGRAM_REGION_HIGH) +
                          registers[MAXWELL_3D_PROGRAM + index * MAXWELL_3D_PROGRAM_REGISTERS +
                                    MAXWELL_3D_PROGRAM_OFFSET];
  return add_memory(decoder, channel, parts, gpu_va, SHADER_MAX_BYTES, out);
}

static void set_vertex_numbers(const uint32_t *registers, bool indexed, uint32_t count,
                               Gpu_Command_Draw *draw) {
  draw->count = count;
  const uint32_t added = registers[MAXWELL_3D_VERTEX_NUMBER_OFFSET];
  if (indexed) {
    const uint32_t offset = registers[MAXWELL_3D_VERTEX_OFFSET];
    draw->vertex_offset = (int32_t)offset;
    draw->vertex_number_offset = (int32_t)(added - offset);
    return;
  }
  draw->first = registers[MAXWELL_3D_VERTEX_FIRST];
  const bool has_first =
      (registers[MAXWELL_3D_VERTEX_NUMBER] & MAXWELL_3D_VERTEX_NUMBER_HAS_FIRST) != 0;
  draw->vertex_number_offset = (int32_t)(has_first ? added : added - draw->first);
}

/* False if every triangle is culled. */
static bool set_culling(const uint32_t *registers, Gpu_Command_Draw *draw) {
  const bool flip = (registers[MAXWELL_3D_WINDOW_ORIGIN] & MAXWELL_3D_WINDOW_ORIGIN_FLIP) != 0;
  const bool clockwise = registers[MAXWELL_3D_FRONT_FACE] == MAXWELL_3D_FRONT_FACE_CLOCKWISE;
  draw->front_is_clockwise = clockwise != flip ? 1u : 0u;
  draw->cull = GPU_DRAW_CULL_NONE;
  if (!is_triangles(draw->topology) || !(registers[MAXWELL_3D_CULL_ENABLE] & 1u)) return true;
  const uint32_t face = registers[MAXWELL_3D_CULL_FACE];
  if (face == MAXWELL_3D_CULL_FACE_BOTH) return false;
  draw->cull = face == MAXWELL_3D_CULL_FACE_FRONT ? GPU_DRAW_CULL_FRONT : GPU_DRAW_CULL_BACK;
  return true;
}

static bool tests_depth(const uint32_t *registers) {
  return (registers[MAXWELL_3D_DEPTH_TARGET_SELECT] & registers[MAXWELL_3D_DEPTH_TEST] & 1u) != 0;
}

/* Gpu_Draw_Compare; NONE for a number that means nothing. */
static uint32_t depth_compare(uint32_t value) {
  if (value >= MAXWELL_3D_DEPTH_COMPARE_GL) value -= MAXWELL_3D_DEPTH_COMPARE_GL - 1u;
  return value <= GPU_DRAW_COMPARE_ALWAYS ? value : (uint32_t)GPU_DRAW_COMPARE_NONE;
}

static bool has_depth_bias(const uint32_t *registers, uint32_t topology) {
  const uint32_t method = is_triangles(topology) ? MAXWELL_3D_DEPTH_BIAS_TRIANGLES
                          : is_lines(topology)   ? MAXWELL_3D_DEPTH_BIAS_LINES
                                                 : MAXWELL_3D_DEPTH_BIAS_POINTS;
  return (registers[method] & 1u) != 0;
}

/* The depths that the viewport makes of what is not clipped are in [0, 1],
 * and its limits leave them alone: apart from rounding. */
static bool depth_range_is_plain(const uint32_t *registers, const Gpu_Command_Draw *draw) {
  const double offset = draw->viewport_offset[2], scale = draw->viewport_scale[2];
  const double first = draw->depth_clip == GPU_DRAW_CLIP_MINUS_ONE_TO_ONE ? offset - scale : offset;
  const double last = offset + scale;
  const double lowest = first < last ? first : last, highest = first < last ? last : first;
  float limits[2];
  memcpy(limits, registers + MAXWELL_3D_VIEWPORT_DEPTH_NEAR, sizeof limits);
  const bool in_order = limits[0] <= limits[1];
  const double low_limit = limits[in_order ? 0 : 1], high_limit = limits[in_order ? 1 : 0];
  /* A NaN anywhere fails one of these. */
  return lowest >= -DEPTH_ROUNDING && highest <= 1.0 + DEPTH_ROUNDING &&
         low_limit <= lowest + DEPTH_ROUNDING && high_limit >= highest - DEPTH_ROUNDING;
}

/* Why a record cannot name the depth target; NULL if it can. */
static const char *depth_target_problem(const uint32_t *registers, const Target *depth,
                                        const Gpu_Command_Draw *draw) {
  if (depth->format != MAXWELL_DEPTH_D32_FLOAT) return "draw skipped: depth target format";
  if (registers[MAXWELL_3D_DEPTH_LAYERS] & MAXWELL_3D_DEPTH_LAYERS_3D) {
    return "draw skipped: 3D depth target";
  }
  if (depth->width < draw->width || depth->height < draw->height) {
    return "draw skipped: depth target smaller than the color target";
  }
  if (depth->width > TARGET_MAX_PIXELS || depth->height > TARGET_MAX_PIXELS) {
    return "draw skipped: size of the depth target";
  }
  return NULL;
}

/* Why the draw's depth test is not implemented; NULL if it is. */
static const char *depth_test_problem(const uint32_t *registers, const Gpu_Command_Draw *draw) {
  if (depth_compare(registers[MAXWELL_3D_DEPTH_COMPARE]) == GPU_DRAW_COMPARE_NONE) {
    return "draw skipped: depth comparison";
  }
  if (registers[MAXWELL_3D_DEPTH_BOUNDS] & 1u) return "draw skipped: depth bounds";
  if (has_depth_bias(registers, draw->topology)) return "draw skipped: depth bias";
  if (draw->depth_clip == GPU_DRAW_CLIP_NONE) return "draw skipped: depth clamping";
  if (!depth_range_is_plain(registers, draw)) return "draw skipped: depth range";
  return NULL;
}

/* GPU_DRAW_BLEND_NONE: there is no such operation. */
static uint32_t blend_operation(uint32_t value) {
  switch (value) {
    case MAXWELL_BLEND_GL_ADD: return GPU_DRAW_BLEND_ADD;
    case MAXWELL_BLEND_GL_SUBTRACT: return GPU_DRAW_BLEND_SUBTRACT;
    case MAXWELL_BLEND_GL_REVERSE_SUBTRACT: return GPU_DRAW_BLEND_REVERSE_SUBTRACT;
    case MAXWELL_BLEND_GL_MINIMUM: return GPU_DRAW_BLEND_MINIMUM;
    case MAXWELL_BLEND_GL_MAXIMUM: return GPU_DRAW_BLEND_MAXIMUM;
    default: return value <= GPU_DRAW_BLEND_MAXIMUM ? value : GPU_DRAW_BLEND_NONE;
  }
}

/* GPU_DRAW_FACTOR_NONE: not implemented, or there is no such factor. */
static uint32_t blend_factor(uint32_t value) {
  if (value <= GPU_DRAW_FACTOR_SOURCE_ALPHA_SATURATED) return value;
  if (value >= MAXWELL_BLEND_GL_SOURCE_COLOR && value <= MAXWELL_BLEND_GL_SATURATE) {
    return GPU_DRAW_FACTOR_SOURCE_COLOR + (value - MAXWELL_BLEND_GL_SOURCE_COLOR);
  }
  switch (value) {
    case MAXWELL_BLEND_GL_ZERO: return GPU_DRAW_FACTOR_ZERO;
    case MAXWELL_BLEND_GL_ONE: return GPU_DRAW_FACTOR_ONE;
    case MAXWELL_BLEND_CONSTANT_COLOR:
    case MAXWELL_BLEND_GL_CONSTANT_COLOR: return GPU_DRAW_FACTOR_CONSTANT_COLOR;
    case MAXWELL_BLEND_INVERSE_CONSTANT_COLOR:
    case MAXWELL_BLEND_GL_INVERSE_CONSTANT_COLOR: return GPU_DRAW_FACTOR_INVERSE_CONSTANT_COLOR;
    case MAXWELL_BLEND_GL_CONSTANT_ALPHA: return GPU_DRAW_FACTOR_CONSTANT_ALPHA;
    case MAXWELL_BLEND_GL_INVERSE_CONSTANT_ALPHA: return GPU_DRAW_FACTOR_INVERSE_CONSTANT_ALPHA;
    default: return GPU_DRAW_FACTOR_NONE;
  }
}

/* Three registers into a function. False: not implemented, and logged. */
static bool blend_function(Gpu_Channel *channel, uint32_t operation, uint32_t source,
                           uint32_t destination, Gpu_Draw_Blend_Function *out) {
  out->operation = blend_operation(operation);
  if (out->operation == GPU_DRAW_BLEND_NONE) {
    log_once(channel, LOG_BLEND, "draw skipped: blend operation", operation);
    return false;
  }
  if (out->operation == GPU_DRAW_BLEND_MINIMUM || out->operation == GPU_DRAW_BLEND_MAXIMUM) {
    out->source = out->destination = GPU_DRAW_FACTOR_ONE; /* the registers do not count */
    return true;
  }
  out->source = blend_factor(source);
  out->destination = blend_factor(destination);
  if (out->source != GPU_DRAW_FACTOR_NONE && out->destination != GPU_DRAW_FACTOR_NONE) return true;
  log_once(channel, LOG_BLEND, "draw skipped: blend factor",
           out->source == GPU_DRAW_FACTOR_NONE ? source : destination);
  return false;
}

static bool uses_constant(const Gpu_Draw_Blend_Function *function) {
  return function->source >= GPU_DRAW_FACTOR_CONSTANT_COLOR ||
         function->destination >= GPU_DRAW_FACTOR_CONSTANT_COLOR;
}

/* How output 0 is blended. False: not implemented, and logged. */
static bool add_blend(Gpu_Channel *channel, Gpu_Command_Draw *draw) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  if (!(registers[MAXWELL_3D_BLEND] & 1u) || draw->color_mask == 0) return true;
  if (registers[MAXWELL_3D_ADVANCED_BLEND] & 1u) {
    log_once(channel, LOG_BLEND, "draw skipped: advanced blending", 0);
    return false;
  }
  const bool per_target = registers[MAXWELL_3D_BLEND_PER_TARGET] & 1u;
  const uint32_t *own = registers + MAXWELL_3D_BLEND_TARGET;
#define BLEND_REGISTER(name) \
  (per_target ? own[MAXWELL_3D_BLEND_TARGET_##name] : registers[MAXWELL_3D_BLEND_##name])
  Gpu_Draw_Blend *blend = &draw->blend;
  if (!blend_function(channel, BLEND_REGISTER(COLOR_OPERATION), BLEND_REGISTER(COLOR_SOURCE),
                      BLEND_REGISTER(COLOR_DESTINATION), &blend->color)) {
    return false;
  }
  if (!(BLEND_REGISTER(SEPARATE_ALPHA) & 1u)) {
    blend->alpha = blend->color;
  } else if (!blend_function(channel, BLEND_REGISTER(ALPHA_OPERATION),
                             BLEND_REGISTER(ALPHA_SOURCE), BLEND_REGISTER(ALPHA_DESTINATION),
                             &blend->alpha)) {
    return false;
  }
#undef BLEND_REGISTER
  if (uses_constant(&blend->color) || uses_constant(&blend->alpha)) {
    memcpy(blend->constant, registers + MAXWELL_3D_BLEND_CONSTANT, sizeof blend->constant);
  }
  return true;
}

/* The depth target, if there is one and the record can say it. Its ranges go
 * behind the others. False: the draw tests it, and is skipped. */
static bool add_depth(Gpu_Decoder *decoder, Gpu_Channel *channel, Draw_Parts *parts,
                      Gpu_Command_Draw *draw) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  if (!(registers[MAXWELL_3D_DEPTH_TARGET_SELECT] & 1u)) return true;
  const bool tests = tests_depth(registers);
  const Target depth = depth_target(registers);
  const char *problem = depth_target_problem(registers, &depth, draw);
  if (problem && !tests) return true;
  if (!problem && tests) problem = depth_test_problem(registers, draw);
  if (problem) {
    log_once(channel, LOG_DEPTH, problem, depth.format);
    return false;
  }
  Surface surface;
  Placement place;
  if (!target_surface(channel, &depth, 0, (Span){0, depth.width}, (Span){0, depth.height},
                      &surface) ||
      !resolve_surface(decoder, channel, &surface, VMM_PERM_RW, parts->range_count, &place)) {
    return !tests;
  }
  parts->range_count += place.surface.range_count;
  draw->depth.surface = place.surface;
  draw->depth.format = depth.format;
  if (tests) {
    draw->depth.compare = depth_compare(registers[MAXWELL_3D_DEPTH_COMPARE]);
    draw->depth.write = registers[MAXWELL_3D_DEPTH_WRITE] & 1u;
  }
  return true;
}

static void *append(void *at, const void *items, size_t bytes) {
  memcpy(at, items, bytes);
  return (uint8_t *)at + bytes;
}

/* There is room for it. */
static void write_draw(Gpu_Decoder *decoder, const Draw_Parts *parts, Gpu_Command_Draw *draw) {
  draw->constant_count = parts->constant_count;
  draw->stream_count = parts->stream_count;
  draw->attribute_count = parts->attribute_count;
  draw->range_count = parts->range_count;
  const size_t range_bytes = parts->range_count * sizeof decoder->ranges[0];
  const size_t constant_bytes = parts->constant_count * sizeof parts->constants[0];
  const size_t stream_bytes = parts->stream_count * sizeof parts->streams[0];
  const size_t attribute_bytes = parts->attribute_count * sizeof parts->attributes[0];
  Gpu_Command_Draw *record = gpu_ring_reserve(
      GPU_COMMAND_DRAW,
      (uint32_t)(sizeof *record + range_bytes + constant_bytes + stream_bytes + attribute_bytes));
  if (!record) return; /* as above */
  draw->header = record->header;
  *record = *draw;
  void *at = append(record + 1, decoder->ranges, range_bytes);
  at = append(at, parts->constants, constant_bytes);
  at = append(at, parts->streams, stream_bytes);
  (void)append(at, parts->attributes, attribute_bytes);
  gpu_ring_commit();
  decoder->unsettled = true;
}

/* The first part of a change that one record can say, into decoder->ranges:
 * all of it mapped, or none of it (no ranges). The answer is its size. */
static uint64_t first_part(Gpu_Decoder *decoder, const Gmmu_Change *change, uint32_t *out_count) {
  Gpu_Range *ranges = decoder->ranges;
  uint32_t count = 0;
  uint64_t done = 0;
  while (done < change->size) {
    const uint64_t gpu_va = change->gpu_va + done;
    const uint64_t left = change->size - done;
    const Gmmu_Mapping *mapping = gmmu_find_next(&decoder->gmmu, change->space, gpu_va);
    uint64_t hole = left;
    if (mapping && mapping->gpu_va <= gpu_va) {
      hole = 0;
    } else if (mapping && mapping->gpu_va - gpu_va < left) {
      hole = mapping->gpu_va - gpu_va;
    }
    Gpu_Range range = {0};
    if (hole == 0) {
      const uint64_t into = gpu_va - mapping->gpu_va;
      const uint64_t gva = mapping->gva + into;
      const uint64_t span = mapping->size - into < left ? mapping->size - into : left;
      if (vmm_guest_to_physical(decoder->vmm, gva, span, VMM_PERM_R, &range.guest_pa, &range.size)
              .code != RESULT_OK) {
        const uint64_t page = VMM_PAGE_SIZE - gva % VMM_PAGE_SIZE;
        hole = page < span ? page : span;
      }
    }
    if (hole > 0) {
      if (count > 0) break;
      done += hole;
      continue;
    }
    if (count == 0 && done > 0) break; /* behind a hole */
    if (count > 0 && ranges[count - 1u].guest_pa + ranges[count - 1u].size == range.guest_pa) {
      ranges[count - 1u].size += range.size;
    } else if (count < GPU_COMMAND_MAX_RANGES) {
      ranges[count++] = range;
    } else {
      break;
    }
    done += range.size;
  }
  *out_count = count;
  return done;
}

/* What changed in the address spaces since the last draw. False: the ring has
 * no room for all of it; what is recorded stays so. */
static bool publish_changes(Gpu_Decoder *decoder) {
  Gmmu_Change change;
  while (gmmu_next_change(&decoder->gmmu, &change)) {
    uint32_t count = 0;
    if (!room_for(1)) return false;
    const uint64_t size = first_part(decoder, &change, &count);
    const size_t range_bytes = count * sizeof decoder->ranges[0];
    Gpu_Command_Map *record =
        gpu_ring_reserve(GPU_COMMAND_MAP, (uint32_t)(sizeof *record + range_bytes));
    if (!record) return false;
    record->gpu_va = change.gpu_va;
    record->size = size;
    record->space = change.space;
    record->range_count = count;
    memcpy(record + 1, decoder->ranges, range_bytes);
    gpu_ring_commit();
    gmmu_change_published(&decoder->gmmu, size);
  }
  return true;
}

static void set_textures(const Gpu_Channel *channel, Gpu_Draw_Textures *out) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  out->header_pool = address_at(registers, MAXWELL_3D_HEADER_POOL_ADDRESS_HIGH);
  out->sampler_pool = address_at(registers, MAXWELL_3D_SAMPLER_POOL_ADDRESS_HIGH);
  out->header_last = registers[MAXWELL_3D_HEADER_POOL_LAST];
  out->sampler_last = registers[MAXWELL_3D_SAMPLER_POOL_LAST];
  out->space = channel->space;
  out->constant_slot = registers[MAXWELL_3D_TEXTURE_CONSTANTS] & MAXWELL_3D_TEXTURE_CONSTANTS_MASK;
  out->sampler_is_header =
      registers[MAXWELL_3D_SAMPLER_BINDING] & MAXWELL_3D_SAMPLER_BINDING_BY_HEADER;
}

static bool draw(Gpu_Decoder *decoder, Gpu_Channel *channel, bool indexed, uint32_t count) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  /* Nothing to see, whatever the rest of the state is. */
  if (count == 0 || !(registers[MAXWELL_3D_RASTER_ENABLE] & 1u)) return true;
  if (!publish_changes(decoder) || !room_for(1)) return false;

  Gpu_Command_Draw draw = {.topology =
                               registers[MAXWELL_3D_BEGIN] & MAXWELL_3D_BEGIN_TOPOLOGY_MASK,
                           .color_mask = color_mask(registers),
                           .instance = channel->instance,
                           .flat_takes_last = registers[MAXWELL_3D_PROVOKING_VERTEX_LAST] & 1u};
  const bool writes_depth = tests_depth(registers) && (registers[MAXWELL_3D_DEPTH_WRITE] & 1u);
  if ((draw.color_mask == 0 && !writes_depth) || !set_culling(registers, &draw)) return true;
  if (!state_is_supported(channel, draw.topology, indexed) ||
      !depth_clip(channel, &draw.depth_clip)) {
    return true;
  }
  const uint32_t *target_registers = draw_target(channel);
  if (!target_registers) return true;
  const Target target = color_target(target_registers, DRAW_PIXEL_BYTES);
  const Span x = scissor_span(registers, 0, target.width);
  const Span y = scissor_span(registers, 1, target.height);
  if (x.first >= x.end || y.first >= y.end) return true;
  if (target.width > TARGET_MAX_PIXELS || target.height > TARGET_MAX_PIXELS) {
    log_once(channel, LOG_SIZE, "draw skipped: size of the color target", target.width);
    return true;
  }
  if (!add_blend(channel, &draw)) return true;
  draw.format = target.format;
  draw.width = target.width;
  draw.height = target.height;
  draw.scissor_x = x.first;
  draw.scissor_y = y.first;
  draw.scissor_width = x.end - x.first;
  draw.scissor_height = y.end - y.first;
  memcpy(draw.viewport_scale, registers + MAXWELL_3D_VIEWPORT_SCALE, sizeof draw.viewport_scale);
  memcpy(draw.viewport_offset, registers + MAXWELL_3D_VIEWPORT_OFFSET, sizeof draw.viewport_offset);
  set_vertex_numbers(registers, indexed, count, &draw);
  set_textures(channel, &draw.textures);

  Surface surface;
  Placement place;
  if (!target_surface(channel, &target, 0, (Span){0, target.width}, (Span){0, target.height},
                      &surface) ||
      !resolve_surface(decoder, channel, &surface, VMM_PERM_RW, 0, &place)) {
    return true;
  }
  draw.target = place.surface;
  Draw_Parts parts = {.range_count = place.surface.range_count};
  if (!add_depth(decoder, channel, &parts, &draw) ||
      (indexed && !add_indices(decoder, channel, &parts, &draw)) ||
      !add_program(decoder, channel, &parts, MAXWELL_3D_PROGRAM_VERTEX, &draw.programs[0]) ||
      !add_program(decoder, channel, &parts, MAXWELL_3D_PROGRAM_FRAGMENT, &draw.programs[1]) ||
      !add_vertices(decoder, channel, &parts, indexed, (uint64_t)draw.first + count)) {
    return true;
  }
  add_constants(decoder, channel, &parts, VERTEX_GROUP, GPU_DRAW_STAGE_VERTEX);
  add_constants(decoder, channel, &parts, FRAGMENT_GROUP, GPU_DRAW_STAGE_FRAGMENT);
  if (parts.overflow) {
    log_once(channel, LOG_SIZE, "draw skipped: memory in too many pieces", parts.range_count);
    return true;
  }
  write_draw(decoder, &parts, &draw);
  return true;
}

/* ------------------------------------------------------------------ */
/* Copies.                                                              */
/* ------------------------------------------------------------------ */

static Surface copy_surface(const uint32_t *registers, uint32_t address, uint32_t pitch,
                            uint32_t block, bool is_pitch) {
  const uint32_t origin = registers[block + MAXWELL_COPY_BLOCK_ORIGIN];
  return (Surface){
      .gpu_va = address_at(registers, address),
      .is_pitch = is_pitch,
      .pitch = (int32_t)registers[pitch],
      .block = registers[block],
      .width_bytes = registers[block + MAXWELL_COPY_BLOCK_WIDTH],
      .height = registers[block + MAXWELL_COPY_BLOCK_ROWS],
      .layer = registers[block + MAXWELL_COPY_BLOCK_LAYER],
      .x_bytes = is_pitch ? 0u : low_half(origin),
      .y = is_pitch ? 0u : high_half(origin),
      .rect_bytes = registers[MAXWELL_COPY_LINE_LENGTH],
  };
}

static void write_copy(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t launch) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_COPY];
  const uint32_t rows =
      launch & MAXWELL_COPY_LAUNCH_MULTI_LINE ? registers[MAXWELL_COPY_LINE_COUNT] : 1u;
  if (registers[MAXWELL_COPY_LINE_LENGTH] == 0 || rows == 0) return;
  if (launch & MAXWELL_COPY_LAUNCH_REMAP) {
    log_once(channel, LOG_REMAP, "copy that rearranges components not implemented",
             registers[MAXWELL_COPY_REMAP_COMPONENTS]);
    return;
  }
  if (launch & MAXWELL_COPY_LAUNCH_PHYSICAL) {
    log_once(channel, LOG_PHYSICAL, "copy by physical address not implemented", launch);
    return;
  }
  Surface source = copy_surface(registers, MAXWELL_COPY_SOURCE_ADDRESS_HIGH,
                                MAXWELL_COPY_SOURCE_PITCH, MAXWELL_COPY_SOURCE_BLOCK,
                                (launch & MAXWELL_COPY_LAUNCH_SOURCE_PITCH) != 0);
  Surface destination = copy_surface(registers, MAXWELL_COPY_DESTINATION_ADDRESS_HIGH,
                                     MAXWELL_COPY_DESTINATION_PITCH, MAXWELL_COPY_DESTINATION_BLOCK,
                                     (launch & MAXWELL_COPY_LAUNCH_DESTINATION_PITCH) != 0);
  source.rect_rows = destination.rect_rows = rows;
  Placement from, to;
  if (!resolve_surface(decoder, channel, &source, VMM_PERM_R, 0, &from) ||
      !resolve_surface(decoder, channel, &destination, VMM_PERM_W, from.surface.range_count,
                       &to)) {
    return;
  }
  const uint32_t range_bytes =
      (from.surface.range_count + to.surface.range_count) * (uint32_t)sizeof(Gpu_Range);
  Gpu_Command_Copy *record =
      gpu_ring_reserve(GPU_COMMAND_COPY, (uint32_t)sizeof *record + range_bytes);
  if (!record) return; /* as above */
  record->source = from.surface;
  record->destination = to.surface;
  record->source_x_bytes = from.x_bytes;
  record->source_y = from.y;
  record->destination_rect = (Gpu_Rect){to.x_bytes, to.y, source.rect_bytes, rows};
  memcpy(record + 1, decoder->ranges, range_bytes);
  gpu_ring_commit();
}

static bool launch_copy(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t launch) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_COPY];
  if (!room_for(2)) return false;
  if (launch & MAXWELL_COPY_LAUNCH_TRANSFER_MASK) write_copy(decoder, channel, launch);
  const uint32_t semaphore =
      launch >> MAXWELL_COPY_LAUNCH_SEMAPHORE_SHIFT & MAXWELL_COPY_LAUNCH_SEMAPHORE_MASK;
  if (semaphore == 0) return true;
  return release_semaphore(decoder, channel,
                           address_at(registers, MAXWELL_COPY_SEMAPHORE_ADDRESS_HIGH),
                           registers[MAXWELL_COPY_SEMAPHORE_PAYLOAD],
                           semaphore == MAXWELL_COPY_LAUNCH_SEMAPHORE_LONG);
}

/* ------------------------------------------------------------------ */
/* Methods. False: not now, offer it again.                             */
/* ------------------------------------------------------------------ */

static bool report(Gpu_Decoder *decoder, Gpu_Channel *channel, const uint32_t *registers,
                   uint32_t value) {
  const uint64_t gpu_va = address_at(registers, MAXWELL_REPORT_ADDRESS_HIGH);
  const uint32_t payload = registers[MAXWELL_REPORT_PAYLOAD];
  const bool with_timestamp = (value & MAXWELL_REPORT_4_BYTES) == 0;
  switch (value & MAXWELL_REPORT_OPERATION_MASK) {
    case MAXWELL_REPORT_RELEASE:
      if (value & MAXWELL_REPORT_REDUCTION) {
        log_once(channel, LOG_REDUCTION, "semaphore arithmetic not implemented", value);
        return true;
      }
      return release_semaphore(decoder, channel, gpu_va, payload, with_timestamp);
    case MAXWELL_REPORT_ACQUIRE:
      return acquire_semaphore(decoder, channel, gpu_va, payload,
                               value & MAXWELL_REPORT_ACQUIRE_GEQUAL ? ACQUIRE_GEQUAL
                                                                     : ACQUIRE_EQUAL);
    case MAXWELL_REPORT_COUNTER:
      log_once(channel, LOG_REPORT, "counters are always 0", value);
      return release_semaphore(decoder, channel, gpu_va, 0, with_timestamp);
    default: return true; /* TRAP */
  }
}

/* The registers inline uploads and reports share between engines. */
static bool shared_method(Gpu_Decoder *decoder, Gpu_Channel *channel, Gpu_Engine engine,
                          uint32_t method, uint32_t value) {
  switch (method) {
    case MAXWELL_INLINE_LAUNCH: begin_upload(channel, engine, value); return true;
    case MAXWELL_INLINE_DATA: return upload_data(decoder, channel, value);
    case MAXWELL_REPORT_EXECUTE:
      return engine == GPU_ENGINE_INLINE ||
             report(decoder, channel, channel->registers[engine], value);
    default: return true;
  }
}

static void firmware_call(Gpu_Channel *channel, uint32_t call) {
  if (call == MAXWELL_3D_FIRMWARE_CALL_WRITE_REGISTER) {
    channel->registers[GPU_ENGINE_3D][MAXWELL_3D_SCRATCH] = MAXWELL_3D_FIRMWARE_DONE;
    channel->shadow[MAXWELL_3D_SCRATCH] = MAXWELL_3D_FIRMWARE_DONE;
    return;
  }
  log_once(channel, LOG_FIRMWARE, "firmware call not implemented", call);
}

/* What a write to a 3D register does, once the register holds it. */
static bool method_3d_effect(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t method,
                             uint32_t value) {
  if (method >= MAXWELL_3D_CONSTANT_DATA &&
      method < MAXWELL_3D_CONSTANT_DATA + MAXWELL_3D_CONSTANT_DATA_COUNT) {
    return constant_data(decoder, channel, value);
  }
  if (method >= MAXWELL_3D_FIRMWARE_CALL &&
      method < MAXWELL_3D_FIRMWARE_CALL + MAXWELL_3D_FIRMWARE_CALL_COUNT) {
    firmware_call(channel, method - MAXWELL_3D_FIRMWARE_CALL);
    return true;
  }
  if (method - MAXWELL_3D_COMPACT_VERTEX_DRAW < MAXWELL_3D_COMPACT_VERTEX_DRAW_COUNT ||
      method - MAXWELL_3D_COMPACT_INDEX_DRAW < MAXWELL_3D_COMPACT_INDEX_DRAW_COUNT) {
    log_once(channel, LOG_DRAW, "draw in one method not implemented", method);
    return true;
  }
  const uint32_t bind = method - MAXWELL_3D_BIND;
  if (bind < MAXWELL_3D_BIND_GROUP_COUNT * MAXWELL_3D_BIND_REGISTERS &&
      bind % MAXWELL_3D_BIND_REGISTERS == 0) {
    bind_constants(channel, bind / MAXWELL_3D_BIND_REGISTERS, value);
    return true;
  }
  switch (method) {
    case MAXWELL_3D_MACRO_CODE_POINTER: channel->macro_memory.code_pointer = value; return true;
    case MAXWELL_3D_MACRO_CODE: macro_load_code(&channel->macro_memory, value); return true;
    case MAXWELL_3D_MACRO_START_POINTER: channel->macro_memory.start_pointer = value; return true;
    case MAXWELL_3D_MACRO_START: macro_load_start(&channel->macro_memory, value); return true;
    case MAXWELL_3D_SYNCPOINT:
      return increment_syncpoint(decoder, channel, value & MAXWELL_3D_SYNCPOINT_ID_MASK);
    case MAXWELL_3D_CLEAR: return clear(decoder, channel, value);
    case MAXWELL_3D_BEGIN: begin(channel, value); return true;
    case MAXWELL_3D_DRAW_VERTEX_ARRAY: return draw(decoder, channel, false, value);
    case MAXWELL_3D_DRAW_INDEX_BUFFER: return draw(decoder, channel, true, value);
    default: return shared_method(decoder, channel, GPU_ENGINE_3D, method, value);
  }
}

/* A 3D register written by the pushbuffer or a macro. */
static bool method_3d(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t method,
                      uint32_t value) {
  uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  if (method != MAXWELL_3D_SHADOW_CONTROL) {
    const uint32_t control = registers[MAXWELL_3D_SHADOW_CONTROL];
    if (control == MAXWELL_3D_SHADOW_REPLAY) {
      value = channel->shadow[method];
    } else if (control != MAXWELL_3D_SHADOW_PASSTHROUGH) {
      channel->shadow[method] = value;
    }
  }
  registers[method] = value;
  return method_3d_effect(decoder, channel, method, value);
}

typedef struct Macro_Userdata {
  Gpu_Decoder *decoder;
  Gpu_Channel *channel;
} Macro_Userdata;

static bool macro_write(void *userdata, uint32_t method, uint32_t value) {
  const Macro_Userdata *user = userdata;
  if (method < MAXWELL_CHANNEL_METHOD_LIMIT || method >= MAXWELL_ENGINE_REGISTER_COUNT) {
    log_once(user->channel, LOG_MACRO, "macro write outside the engine", method);
    return true;
  }
  return method_3d(user->decoder, user->channel, method, value);
}

static uint32_t macro_read(void *userdata, uint32_t method) {
  const Macro_Userdata *user = userdata;
  return method < MAXWELL_ENGINE_REGISTER_COUNT ? user->channel->shadow[method] : 0u;
}

/* False if it did not come to its end or to a missing parameter. */
static bool run_macro(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t *steps) {
  Macro_Userdata user = {decoder, channel};
  const Macro_Host host = {&user, macro_write, macro_read};
  uint32_t executed = 0;
  (void)macro_run(&channel->macro, &channel->macro_memory, &host, *steps, &executed);
  *steps -= executed;
  return channel->macro.status != MACRO_RUNNING;
}

/* Calls: an even method starts macro n with its first parameter, the odd one
 * after it brings the rest. */
static void macro_method(Gpu_Channel *channel, uint32_t method, uint32_t value) {
  const uint32_t offset = method - MAXWELL_3D_MACRO_CALL;
  if (offset % 2u == 0) {
    if (channel->macro.status != MACRO_IDLE) {
      log_once(channel, LOG_MACRO, "macro dropped: a parameter never came", method);
    }
    macro_start(&channel->macro, &channel->macro_memory, offset / 2u, value);
  } else if (channel->macro.status == MACRO_NEEDS_PARAMETER) {
    macro_parameter(&channel->macro, value);
  } else {
    log_once(channel, LOG_MACRO, "macro parameter too many", method);
  }
}

static Gpu_Engine engine_of_class(uint32_t object_class) {
  switch (object_class) {
    case MAXWELL_CLASS_3D: return GPU_ENGINE_3D;
    case MAXWELL_CLASS_COMPUTE: return GPU_ENGINE_COMPUTE;
    case MAXWELL_CLASS_2D: return GPU_ENGINE_2D;
    case MAXWELL_CLASS_INLINE: return GPU_ENGINE_INLINE;
    case MAXWELL_CLASS_COPY: return GPU_ENGINE_COPY;
    default: return GPU_ENGINE_NONE;
  }
}

static bool channel_semaphore(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t value) {
  const uint32_t *registers = channel->channel_registers;
  const uint64_t gpu_va = address_at(registers, MAXWELL_CHANNEL_SEMAPHORE_ADDRESS_HIGH);
  const uint32_t payload = registers[MAXWELL_CHANNEL_SEMAPHORE_PAYLOAD];
  switch (value & MAXWELL_CHANNEL_SEMAPHORE_OPERATION_MASK) {
    case MAXWELL_CHANNEL_SEMAPHORE_ACQUIRE:
      return acquire_semaphore(decoder, channel, gpu_va, payload, ACQUIRE_EQUAL);
    case MAXWELL_CHANNEL_SEMAPHORE_ACQUIRE_GEQUAL:
      return acquire_semaphore(decoder, channel, gpu_va, payload, ACQUIRE_GEQUAL);
    case MAXWELL_CHANNEL_SEMAPHORE_ACQUIRE_AND:
      return acquire_semaphore(decoder, channel, gpu_va, payload, ACQUIRE_AND);
    case MAXWELL_CHANNEL_SEMAPHORE_RELEASE:
      return release_semaphore(decoder, channel, gpu_va, payload,
                               (value & MAXWELL_CHANNEL_SEMAPHORE_RELEASE_4_BYTES) == 0);
    case MAXWELL_CHANNEL_SEMAPHORE_REDUCTION:
      log_once(channel, LOG_REDUCTION, "semaphore arithmetic not implemented", value);
      return true;
    default: return true;
  }
}

static bool channel_syncpoint(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t value) {
  const uint32_t id =
      value >> MAXWELL_CHANNEL_SYNCPOINT_ID_SHIFT & MAXWELL_CHANNEL_SYNCPOINT_ID_MASK;
  if (value & MAXWELL_CHANNEL_SYNCPOINT_INCREMENT) return increment_syncpoint(decoder, channel, id);
  if (!syncpoint_id_valid(id)) {
    log_once(channel, LOG_SYNCPOINT, "wait for a syncpoint that does not exist", id);
    return true;
  }
  const bool reached = syncpoint_reached(
      decoder->syncpoints, id, channel->channel_registers[MAXWELL_CHANNEL_SYNCPOINT_PAYLOAD]);
  if (!reached) channel->waiting = true;
  return reached;
}

static bool channel_method(Gpu_Decoder *decoder, Gpu_Channel *channel,
                           const Push_Buffer_Method *call) {
  channel->channel_registers[call->method] = call->value;
  switch (call->method) {
    case MAXWELL_SET_OBJECT: {
      const uint32_t object_class = call->value & MAXWELL_SET_OBJECT_CLASS_MASK;
      const Gpu_Engine engine = engine_of_class(object_class);
      if (engine == GPU_ENGINE_NONE && object_class != MAXWELL_CLASS_CHANNEL) {
        log_once(channel, LOG_CLASS, "unknown engine class", object_class);
      }
      channel->bound[call->subchannel] = engine;
      return true;
    }
    case MAXWELL_CHANNEL_SEMAPHORE_EXECUTE: return channel_semaphore(decoder, channel, call->value);
    case MAXWELL_CHANNEL_SYNCPOINT: return channel_syncpoint(decoder, channel, call->value);
    default: return true;
  }
}

static bool dispatch(Gpu_Decoder *decoder, Gpu_Channel *channel, const Push_Buffer_Method *call) {
  if (call->method < MAXWELL_CHANNEL_METHOD_LIMIT) return channel_method(decoder, channel, call);
  const Gpu_Engine engine = channel->bound[call->subchannel];
  if (call->method >= MAXWELL_ENGINE_REGISTER_COUNT) {
    if (engine == GPU_ENGINE_3D) macro_method(channel, call->method, call->value);
    return true;
  }
  if (engine == GPU_ENGINE_3D) return method_3d(decoder, channel, call->method, call->value);
  channel->registers[engine][call->method] = call->value;
  switch (engine) {
    case GPU_ENGINE_COMPUTE:
      if (call->method == MAXWELL_COMPUTE_DISPATCH) {
        log_once(channel, LOG_DISPATCH, "compute not implemented", call->value);
      }
      return shared_method(decoder, channel, engine, call->method, call->value);
    case GPU_ENGINE_INLINE:
      return shared_method(decoder, channel, engine, call->method, call->value);
    case GPU_ENGINE_COPY:
      return call->method != MAXWELL_COPY_LAUNCH || launch_copy(decoder, channel, call->value);
    case GPU_ENGINE_2D:
      if (call->method == MAXWELL_2D_BLIT) {
        log_once(channel, LOG_BLIT, "2D blits not implemented", call->value);
      }
      return true;
    case GPU_ENGINE_NONE:
      log_once(channel, LOG_CLASS, "method without an engine", call->method);
      return true;
    case GPU_ENGINE_3D:
    case GPU_ENGINE_COUNT:
    default: return true;
  }
}

/* ------------------------------------------------------------------ */
/* Queues.                                                              */
/* ------------------------------------------------------------------ */

typedef enum Item_State {
  ITEM_DONE,
  ITEM_STOPPED, /* waiting, no room in the ring, or no steps left */
} Item_State;

/* The segment's next words into channel->chunk. False if they are not there. */
static bool load_chunk(Gpu_Decoder *decoder, Gpu_Channel *channel,
                       const Push_Buffer_Segment *segment) {
  if (channel->chunk_count > 0 &&
      channel->segment_word - channel->chunk_first < channel->chunk_count) {
    return true;
  }
  const uint32_t left = segment->word_count - channel->segment_word;
  const uint32_t count = left < GPU_SEGMENT_CHUNK_WORDS ? left : GPU_SEGMENT_CHUNK_WORDS;
  const uint64_t gpu_va = segment->gpu_va + (uint64_t)channel->segment_word * WORD_BYTES;
  if (gmmu_read(&decoder->gmmu, decoder->vmm, channel->space, gpu_va, channel->chunk,
                (uint64_t)count * WORD_BYTES)
          .code != RESULT_OK) {
    return false;
  }
  channel->chunk_first = channel->segment_word;
  channel->chunk_count = count;
  return true;
}

static Item_State run_segment(Gpu_Decoder *decoder, Gpu_Channel *channel, uint64_t entry,
                              uint32_t *steps) {
  const Push_Buffer_Segment segment = push_buffer_decode_entry(entry);
  if (segment.word_count == 0) return ITEM_DONE; /* a control entry */
  /* What the GPU wrote before this has to be in memory before it is read. */
  if (segment.sync && channel->chunk_count == 0 && !gpu_ring_is_empty()) return ITEM_STOPPED;
  while (channel->segment_word < segment.word_count) {
    if (channel->macro.status == MACRO_RUNNING && !run_macro(decoder, channel, steps)) {
      return ITEM_STOPPED;
    }
    if (*steps == 0) return ITEM_STOPPED;
    if (!load_chunk(decoder, channel, &segment)) {
      log_once(channel, LOG_SEGMENT, "pushbuffer outside mapped memory", (uint32_t)segment.gpu_va);
      channel->parser = (Push_Buffer_Parser){0};
      return ITEM_DONE;
    }
    const uint32_t word = channel->chunk[channel->segment_word - channel->chunk_first];
    Push_Buffer_Method call;
    const Push_Buffer_Step step = push_buffer_peek(&channel->parser, word, &call);
    if (step == PUSH_BUFFER_STEP_METHOD && !dispatch(decoder, channel, &call)) return ITEM_STOPPED;
    if (step == PUSH_BUFFER_STEP_INVALID) {
      log_once(channel, LOG_HEADER, "unknown pushbuffer header", word);
    }
    push_buffer_accept(&channel->parser, word);
    channel->segment_word++;
    (*steps)--;
    if (step == PUSH_BUFFER_STEP_END_SEGMENT) break;
  }
  return ITEM_DONE;
}

static Item_State run_finish(Gpu_Decoder *decoder, Gpu_Channel *channel, const Gpu_Work *work) {
  const uint32_t promised = (uint32_t)work->value;
  const uint32_t by_driver = (uint32_t)(work->value >> 32);
  const uint32_t issued = issued_value(decoder, work->syncpoint_id);
  if (!is_past(promised, issued)) return ITEM_DONE;
  if (!gpu_decoder_signal(decoder, work->syncpoint_id, promised)) return ITEM_STOPPED;
  if (promised - issued > by_driver) {
    log_once(channel, LOG_SHORT_FENCE, "a submission did not reach its fence by itself",
             promised - issued);
  }
  return ITEM_DONE;
}

static Item_State run_item(Gpu_Decoder *decoder, Gpu_Channel *channel, const Gpu_Work *work,
                           uint32_t *steps) {
  switch ((Gpu_Work_Kind)work->kind) {
    case GPU_WORK_SEGMENT: return run_segment(decoder, channel, work->value, steps);
    case GPU_WORK_WAIT:
      if (syncpoint_reached(decoder->syncpoints, work->syncpoint_id, (uint32_t)work->value)) {
        return ITEM_DONE;
      }
      channel->waiting = true;
      return ITEM_STOPPED;
    case GPU_WORK_FINISH: return run_finish(decoder, channel, work);
    default: return ITEM_DONE;
  }
}

static bool run_channel(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t *steps) {
  const uint32_t steps_before = *steps;
  const uint32_t read_before = channel->read;
  channel->waiting = false;
  while (*steps > 0) {
    /* A macro called by a segment's last word belongs to that segment. */
    if (channel->macro.status == MACRO_RUNNING && !run_macro(decoder, channel, steps)) break;
    if (channel->read == channel->committed || *steps == 0) break;
    const Gpu_Work *work = &channel->queue[channel->read % GPU_CHANNEL_QUEUE_CAPACITY];
    if (run_item(decoder, channel, work, steps) == ITEM_STOPPED) break;
    channel->read++;
    channel->segment_word = 0;
    channel->chunk_count = 0;
    if (*steps > 0) (*steps)--;
  }
  return *steps != steps_before || channel->read != read_before;
}

static bool pay_owed(Gpu_Decoder *decoder) {
  bool any = false;
  for (uint32_t id = 0; id < SYNCPOINT_COUNT; id++) {
    if (!decoder->owes[id]) continue;
    if (is_past(decoder->owed[id], issued_value(decoder, id)) &&
        !gpu_decoder_signal(decoder, id, decoder->owed[id])) {
      break;
    }
    decoder->owes[id] = false;
    any = true;
  }
  return any;
}

bool gpu_decoder_update(Gpu_Decoder *decoder, uint64_t gpu_time, uint32_t *steps) {
  decoder->gpu_time = gpu_time;
  bool any = pay_owed(decoder);
  const uint32_t first = decoder->next_channel;
  decoder->next_channel = (first + 1u) % GPU_CHANNEL_COUNT;
  for (uint32_t i = 0; i < GPU_CHANNEL_COUNT && *steps > 0; i++) {
    Gpu_Channel *channel = &decoder->channels[(first + i) % GPU_CHANNEL_COUNT];
    if (channel->in_use && run_channel(decoder, channel, steps)) any = true;
  }
  return any;
}

bool gpu_decoder_has_work(const Gpu_Decoder *decoder) {
  for (uint32_t i = 0; i < GPU_CHANNEL_COUNT; i++) {
    const Gpu_Channel *channel = &decoder->channels[i];
    if (channel->in_use && !channel->waiting &&
        (channel->read != channel->committed || channel->macro.status == MACRO_RUNNING)) {
      return true;
    }
  }
  return false;
}

void gpu_decoder_init(Gpu_Decoder *decoder, VMM_Context *vmm, const Syncpoint_Table *syncpoints) {
  memset(decoder, 0, sizeof *decoder);
  decoder->vmm = vmm;
  decoder->syncpoints = syncpoints;
}

void gpu_channel_open(Gpu_Decoder *decoder, uint32_t channel, uint32_t space) {
  memset(&decoder->channels[channel], 0, sizeof decoder->channels[channel]);
  decoder->channels[channel].in_use = true;
  decoder->channels[channel].space = space;
  for (uint32_t i = 0; i < MAXWELL_3D_TARGET_COUNT; i++) {
    const uint32_t method = MAXWELL_3D_BLEND_TARGET + i * MAXWELL_3D_BLEND_TARGET_REGISTERS +
                            MAXWELL_3D_BLEND_TARGET_SEPARATE_ALPHA;
    decoder->channels[channel].registers[GPU_ENGINE_3D][method] = 1;
    decoder->channels[channel].shadow[method] = 1;
  }
}

void gpu_channel_close(Gpu_Decoder *decoder, uint32_t channel_index) {
  Gpu_Channel *channel = &decoder->channels[channel_index];
  for (; channel->in_use && channel->read != channel->committed; channel->read++) {
    const Gpu_Work *work = &channel->queue[channel->read % GPU_CHANNEL_QUEUE_CAPACITY];
    if (work->kind != GPU_WORK_FINISH) continue;
    const uint32_t id = work->syncpoint_id;
    const uint32_t promised = (uint32_t)work->value;
    if (!decoder->owes[id] && is_past(promised, issued_value(decoder, id)) &&
        gpu_decoder_signal(decoder, id, promised)) {
      continue;
    }
    decoder->owes[id] = true;
    decoder->owed[id] = promised;
  }
  memset(channel, 0, sizeof *channel);
}

uint32_t gpu_channel_room(const Gpu_Decoder *decoder, uint32_t channel) {
  return GPU_CHANNEL_QUEUE_CAPACITY -
         (decoder->channels[channel].write - decoder->channels[channel].read);
}

void gpu_channel_append(Gpu_Decoder *decoder, uint32_t channel_index, Gpu_Work work) {
  Gpu_Channel *channel = &decoder->channels[channel_index];
  channel->queue[channel->write++ % GPU_CHANNEL_QUEUE_CAPACITY] = work;
}

void gpu_channel_commit(Gpu_Decoder *decoder, uint32_t channel) {
  decoder->channels[channel].committed = decoder->channels[channel].write;
}

void gpu_channel_discard(Gpu_Decoder *decoder, uint32_t channel) {
  decoder->channels[channel].write = decoder->channels[channel].committed;
}
