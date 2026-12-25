/**
 * Framebuffer slots: the CPU -> GPU frame handoff. See docs/DESIGN.md
 * section 6 ("Frame handoff").
 *
 * Two pixel slots and two counters live in the layout's framebuffer
 * region. The CPU worker is the only writer of `publish`, the metadata and
 * the pixels; the GPU worker is the only writer of `consume`:
 *
 *   producer  framebuffer_begin() -> write the pixels -> framebuffer_publish()
 *   consumer  wait for publish != consume, read P = publish, show slot
 *             (P - 1) % 2, then store P into consume
 *
 * Frame n (counting from 0) goes into slot n % 2. A slot is free while
 * publish - consume < 2, so the producer never writes the slot the
 * consumer may be reading. When both are taken framebuffer_begin() returns
 * NULL and the frame stays in the guest's buffer queue: nothing here waits
 * (CLAUDE.md rule 3). Both counters wrap at 2^32, which is harmless: only
 * their difference and their parity are used.
 *
 * The slots are host memory, not guest memory: a producer copies guest
 * pixels in through vmm_* and converts them to linear, tightly packed rows.
 *
 * The web consumer is platform/web/src/presenter.ts over
 * bindings/framebuffer.ts, which mirrors the constants below. The two
 * consumer calls here are for native frontends and the tests.
 */
#ifndef SWITCH_GPU_FRAMEBUFFER_H
#define SWITCH_GPU_FRAMEBUFFER_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"

#define FRAMEBUFFER_SLOT_COUNT 2u

/* Region offsets, in bytes from Memory_Layout.framebuffer_slot_base. */
#define FRAMEBUFFER_PUBLISH_OFFSET 0u
#define FRAMEBUFFER_CONSUME_OFFSET 4u
#define FRAMEBUFFER_INFO_OFFSET 8u /* Framebuffer_Info x FRAMEBUFFER_SLOT_COUNT */
#define FRAMEBUFFER_INFO_BYTES 24u
/* Pixels of slot i: LAYOUT_FRAMEBUFFER_HEADER_BYTES + i * LAYOUT_FRAMEBUFFER_SLOT_BYTES */

typedef enum Framebuffer_Format {
  FRAMEBUFFER_FORMAT_NONE = 0,  /* never published */
  FRAMEBUFFER_FORMAT_RGBA8 = 1, /* bytes R, G, B, A; alpha is ignored */
} Framebuffer_Format;

/* One slot's metadata, stored in the region as is. */
typedef struct Framebuffer_Info {
  uint32_t width;  /* 1..LAYOUT_FRAMEBUFFER_MAX_WIDTH */
  uint32_t height; /* 1..LAYOUT_FRAMEBUFFER_MAX_HEIGHT */
  uint32_t format; /* Framebuffer_Format */
  uint32_t reserved;
  uint64_t guest_va; /* the guest buffer it was copied from, 0 if none (diagnostics) */
} Framebuffer_Info;

/* Pixels of the slot the next frame goes into
 * (LAYOUT_FRAMEBUFFER_SLOT_BYTES of them), or NULL if both slots are taken
 * or no layout is live. Calling it again before publishing returns the
 * same slot. */
uint8_t *framebuffer_begin(void);

/* Publishes the slot framebuffer_begin() returned: stores its metadata,
 * increments `publish` with release ordering and wakes the consumer.
 * RESULT_INVALID_ARGUMENT, with nothing published, for a NULL info, a size
 * or format out of range, no free slot, or no live layout. */
Error framebuffer_publish(const Framebuffer_Info *info);

/* Producer: publishes a fixed 1280x720 diagnostic picture (quadrants red,
 * green / blue, white) through the two calls above, so a frontend can show
 * that its path from the slots to the screen works before any guest frame
 * exists. Errors as framebuffer_publish(). */
#define FRAMEBUFFER_TEST_FRAME_WIDTH 1280u
#define FRAMEBUFFER_TEST_FRAME_HEIGHT 720u
Error framebuffer_publish_test_frame(void);

/* Consumer: the newest frame not yet consumed. False if there is none.
 * Otherwise fills *out_info and *out_pixels and sets *out_ticket, which goes
 * to framebuffer_consume() once the pixels have been read. Older
 * unconsumed frames are skipped. */
bool framebuffer_acquire(Framebuffer_Info *out_info, const uint8_t **out_pixels,
                         uint32_t *out_ticket);

/* Frames published so far: the counter itself, so it wraps at 2^32. 0 with
 * no live layout. */
uint32_t framebuffer_published_count(void);

/* Consumer: stores the ticket into `consume`, freeing every slot up to it.
 * The caller must not touch the pixels afterwards. */
void framebuffer_consume(uint32_t ticket);

#endif /* SWITCH_GPU_FRAMEBUFFER_H */
