/**
 * Framebuffer slots: finished frames from the CPU worker to whoever shows
 * them, through linear memory. See docs/DESIGN.md section 6 ("Frame
 * handoff").
 *
 * One producer (the CPU worker's core) and one consumer (the GPU worker on
 * web, voland-cli on native) share two pixel slots and two counters. The
 * producer fills the slot named by the publish counter, then increments
 * it. The consumer shows the newest published frame, then stores the
 * publish value it read into the consume counter. A slot may be written
 * only while publish - consume < FRAME_SLOT_COUNT, so the producer never
 * touches the slot the consumer is reading. Counters wrap at 2^32.
 *
 * Nothing here blocks. With both slots in use, frame_slots_begin reports
 * no free slot and the frame stays in the guest's buffer queue (§13).
 * The producer retries when the consumer bumps the wake word (§6).
 *
 * The counters are never reset while a layout is live, loading another
 * program included: the consumer keeps its position across loads.
 *
 * Pixels are what the display shows: top row first, rows tightly packed,
 * crop and flip already applied, linear (not block-linear), bytes already
 * display-encoded. The producer does that work while copying out of guest
 * memory, so the consumer uploads the slot as is.
 *
 * platform/web/bindings/frame_slots.ts mirrors the offsets below.
 */
#ifndef SWITCH_GPU_FRAME_SLOTS_H
#define SWITCH_GPU_FRAME_SLOTS_H

#include <stdbool.h>
#include <stdint.h>

#include "common/layout.h"
#include "common/result.h"

#define FRAME_SLOT_COUNT ((uint32_t)2)
#define FRAME_SLOT_MAX_WIDTH ((uint32_t)LAYOUT_FRAMEBUFFER_MAX_WIDTH)
#define FRAME_SLOT_MAX_HEIGHT ((uint32_t)LAYOUT_FRAMEBUFFER_MAX_HEIGHT)
#define FRAME_SLOT_BYTES_PER_PIXEL ((uint32_t)LAYOUT_FRAMEBUFFER_BYTES_PER_PIXEL)

/* Region wire offsets, little-endian. Slot i's metadata is at
 * METADATA + i * METADATA_BYTES, its pixels at
 * PIXELS + i * LAYOUT_FRAMEBUFFER_SLOT_BYTES. */
#define FRAME_SLOTS_PUBLISH_OFFSET 0u
#define FRAME_SLOTS_CONSUME_OFFSET 4u
#define FRAME_SLOTS_METADATA_OFFSET 8u
#define FRAME_SLOTS_METADATA_BYTES 16u
#define FRAME_SLOTS_PIXELS_OFFSET ((uint32_t)LAYOUT_FRAMEBUFFER_HEADER_BYTES)

/* Slot metadata wire offsets. The fourth word is reserved and zero. */
#define FRAME_METADATA_WIDTH_OFFSET 0u
#define FRAME_METADATA_HEIGHT_OFFSET 4u
#define FRAME_METADATA_FORMAT_OFFSET 8u

/* Wire values. 0 is never published, so a zeroed slot is not a frame. */
typedef enum Frame_Format {
  FRAME_FORMAT_INVALID = 0,
  FRAME_FORMAT_RGBA8 = 1, /* bytes R, G, B, A; alpha is ignored */
} Frame_Format;

typedef struct Frame_Info {
  uint32_t width;  /* 1..FRAME_SLOT_MAX_WIDTH */
  uint32_t height; /* 1..FRAME_SLOT_MAX_HEIGHT */
  Frame_Format format;
} Frame_Info;

typedef struct Frame_View {
  Frame_Info info;
  const uint8_t* pixels; /* width * height * FRAME_SLOT_BYTES_PER_PIXEL bytes */
  uint32_t sequence;     /* publish value read; pass to frame_slots_release */
} Frame_View;

/* Every function returns INVALID_ARGUMENT for a NULL pointer or when no
 * layout is live. */

/* Producer. Sets *out_pixels to the next slot's LAYOUT_FRAMEBUFFER_SLOT_BYTES
 * writable bytes, or to NULL (still OK) when no slot is free. Changes
 * nothing: a frame abandoned before frame_slots_publish needs no cleanup,
 * and calling again returns the same slot. */
Error frame_slots_begin(uint8_t** out_pixels);

/* Producer. Publishes the slot frame_slots_begin returned and wakes a
 * consumer waiting on the publish counter. INVALID_ARGUMENT, with nothing
 * published, if a dimension is out of range, the format is unknown, or no
 * slot is free. */
Error frame_slots_publish(const Frame_Info* info);

/* Consumer. Sets *out_available, and fills *out with the newest published
 * frame when there is one not yet released. Older unreleased frames are
 * skipped. The pixels stay valid until frame_slots_release. */
Error frame_slots_acquire_newest(Frame_View* out, bool* out_available);

/* Consumer. Stores `sequence` into the consume counter, freeing that frame
 * and every older one. INVALID_ARGUMENT if it is not an unreleased
 * published frame. Bumping the CPU worker's wake word afterwards is the
 * caller's job. */
Error frame_slots_release(uint32_t sequence);

#endif /* SWITCH_GPU_FRAME_SLOTS_H */
