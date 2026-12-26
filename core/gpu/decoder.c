#include "gpu/decoder.h"

#include <string.h>

#include "common/log.h"
#include "gpu/block_linear.h"

/* What is logged once per channel. */
#define LOG_SEGMENT (1u << 0)
#define LOG_HEADER (1u << 1)
#define LOG_CLASS (1u << 2)
#define LOG_DRAW (1u << 3)
#define LOG_DISPATCH (1u << 4)
#define LOG_BLIT (1u << 5)
#define LOG_DEPTH_CLEAR (1u << 6)
#define LOG_CLEAR_FORMAT (1u << 7)
#define LOG_REPORT (1u << 8)
#define LOG_REDUCTION (1u << 9)
#define LOG_REMAP (1u << 10)
#define LOG_PHYSICAL (1u << 11)
#define LOG_BLOCK (1u << 12)
#define LOG_SURFACE (1u << 13)
#define LOG_MACRO (1u << 14)
#define LOG_SHORT_FENCE (1u << 15)
#define LOG_SYNCPOINT (1u << 16)
#define LOG_SEMAPHORE (1u << 17)
#define LOG_FIRMWARE (1u << 18)
#define LOG_INLINE_SEMAPHORE (1u << 19)

#define WORD_BYTES ((uint32_t)sizeof(uint32_t))
#define SEMAPHORE_SHORT_BYTES 4u
#define SEMAPHORE_LONG_BYTES 16u
#define ADDRESS_HIGH_MASK 0xFFu
#define ADDRESS_LIMIT ((uint64_t)1 << GMMU_ADDRESS_BITS)

static void log_once(Gpu_Channel *channel, uint32_t what, const char *message, uint32_t detail) {
  if (channel->logged & what) return;
  channel->logged |= what;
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

static Span intersect(Span a, uint32_t first, uint32_t end) {
  return (Span){a.first > first ? a.first : first, a.end < end ? a.end : end};
}

/* The part of the target a clear covers, in one direction. The registers for
 * the vertical one directly follow the horizontal ones. */
static Span clear_span(const uint32_t *registers, uint32_t vertical, uint32_t size) {
  const uint32_t control = registers[MAXWELL_3D_CLEAR_CONTROL];
  const uint32_t clip = registers[MAXWELL_3D_SURFACE_CLIP_HORIZONTAL + vertical];
  Span span = intersect((Span){0, size}, low_half(clip), low_half(clip) + high_half(clip));
  if (control & MAXWELL_3D_CLEAR_CONTROL_RECT) {
    const uint32_t rect = registers[MAXWELL_3D_CLEAR_RECT_HORIZONTAL + vertical];
    span = intersect(span, low_half(rect), high_half(rect));
  }
  if ((control & MAXWELL_3D_CLEAR_CONTROL_SCISSOR) && registers[MAXWELL_3D_SCISSOR_ENABLE]) {
    const uint32_t scissor = registers[MAXWELL_3D_SCISSOR_HORIZONTAL + vertical];
    span = intersect(span, low_half(scissor), high_half(scissor));
  }
  if (control & MAXWELL_3D_CLEAR_CONTROL_VIEWPORT) {
    const uint32_t view = registers[MAXWELL_3D_VIEWPORT_CLIP_HORIZONTAL + vertical];
    span = intersect(span, low_half(view), low_half(view) + high_half(view));
  }
  return span;
}

static bool clear(Gpu_Decoder *decoder, Gpu_Channel *channel, uint32_t value) {
  const uint32_t *registers = channel->registers[GPU_ENGINE_3D];
  if (value & (MAXWELL_3D_CLEAR_DEPTH | MAXWELL_3D_CLEAR_STENCIL)) {
    log_once(channel, LOG_DEPTH_CLEAR, "depth and stencil clears not implemented", value);
  }
  const uint32_t channels = value >> MAXWELL_3D_CLEAR_CHANNELS_SHIFT & MAXWELL_3D_CLEAR_CHANNELS_MASK;
  const uint32_t index = value >> MAXWELL_3D_CLEAR_TARGET_SHIFT & MAXWELL_3D_CLEAR_TARGET_MASK;
  if (channels == 0 || index >= MAXWELL_3D_TARGET_COUNT) return true;
  const uint32_t *target = registers + index * MAXWELL_3D_TARGET_STRIDE;
  const uint32_t format = target[MAXWELL_3D_TARGET_FORMAT];
  if (format == MAXWELL_COLOR_DISABLED) return true;
  const uint32_t pixel_bytes = color_bytes(format);
  if (pixel_bytes == 0) {
    log_once(channel, LOG_CLEAR_FORMAT, "clear of a format not implemented", format);
    return true;
  }
  if (!room_for(1)) return false;

  const uint32_t memory = target[MAXWELL_3D_TARGET_MEMORY];
  const bool is_pitch = (memory & MAXWELL_3D_TARGET_MEMORY_PITCH) != 0;
  const uint32_t width = target[MAXWELL_3D_TARGET_WIDTH] / (is_pitch ? pixel_bytes : 1u);
  const uint32_t height = target[MAXWELL_3D_TARGET_HEIGHT];
  const Span x = clear_span(registers, 0, width);
  const Span y = clear_span(registers, 1, height);
  if (x.first >= x.end || y.first >= y.end) return true;
  /* Clip registers are 16 bits wide, so none of these products overflow. */
  const uint64_t layer = (uint64_t)target[MAXWELL_3D_TARGET_BASE_LAYER] +
                         (value >> MAXWELL_3D_CLEAR_LAYER_SHIFT & MAXWELL_3D_CLEAR_LAYER_MASK);
  const uint64_t layer_stride = (uint64_t)target[MAXWELL_3D_TARGET_LAYER_STRIDE] * WORD_BYTES;
  if (layer != 0 && layer_stride > ADDRESS_LIMIT / layer) {
    log_once(channel, LOG_SURFACE, "layer outside the address space", (uint32_t)layer);
    return true;
  }
  const uint32_t block_mask = MAXWELL_BLOCK_FIELD_MASK << MAXWELL_BLOCK_WIDTH_SHIFT |
                              MAXWELL_BLOCK_FIELD_MASK << MAXWELL_BLOCK_HEIGHT_SHIFT |
                              MAXWELL_BLOCK_FIELD_MASK << MAXWELL_BLOCK_DEPTH_SHIFT;
  const Surface surface = {
      .gpu_va = address_at(target, MAXWELL_3D_TARGET_ADDRESS_HIGH) + layer * layer_stride,
      .is_pitch = is_pitch,
      .pitch = (int32_t)target[MAXWELL_3D_TARGET_WIDTH],
      .block = memory & block_mask,
      /* Wider than the clip can reach is as good as endless. */
      .width_bytes = width > INT32_MAX / pixel_bytes ? INT32_MAX : width * pixel_bytes,
      .height = height,
      .x_bytes = x.first * pixel_bytes,
      .y = y.first,
      .rect_bytes = (x.end - x.first) * pixel_bytes,
      .rect_rows = y.end - y.first,
  };
  Placement place;
  if (!resolve_surface(decoder, channel, &surface, VMM_PERM_RW, 0, &place)) return true;
  const uint32_t range_bytes = place.surface.range_count * (uint32_t)sizeof(Gpu_Range);
  Gpu_Command_Clear_Color *record =
      gpu_ring_reserve(GPU_COMMAND_CLEAR_COLOR, (uint32_t)sizeof *record + range_bytes);
  if (!record) return true; /* as above */
  record->target = place.surface;
  record->format = format;
  record->channels = channels;
  memcpy(record->value, registers + MAXWELL_3D_CLEAR_COLOR, sizeof record->value);
  record->x = place.x_bytes / pixel_bytes;
  record->y = place.y;
  record->width = x.end - x.first;
  record->height = y.end - y.first;
  memcpy(record + 1, decoder->ranges, range_bytes);
  gpu_ring_commit();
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
  switch (method) {
    case MAXWELL_3D_MACRO_CODE_POINTER: channel->macro_memory.code_pointer = value; return true;
    case MAXWELL_3D_MACRO_CODE: macro_load_code(&channel->macro_memory, value); return true;
    case MAXWELL_3D_MACRO_START_POINTER: channel->macro_memory.start_pointer = value; return true;
    case MAXWELL_3D_MACRO_START: macro_load_start(&channel->macro_memory, value); return true;
    case MAXWELL_3D_SYNCPOINT:
      return increment_syncpoint(decoder, channel, value & MAXWELL_3D_SYNCPOINT_ID_MASK);
    case MAXWELL_3D_CLEAR: return clear(decoder, channel, value);
    case MAXWELL_3D_BEGIN:
    case MAXWELL_3D_DRAW_VERTEX_ARRAY:
    case MAXWELL_3D_DRAW_INDEX_BUFFER:
      log_once(channel, LOG_DRAW, "drawing not implemented", method);
      return true;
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
