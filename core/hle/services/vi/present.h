/**
 * Copies a guest buffer into a framebuffer slot (gpu/framebuffer.h). See
 * docs/DESIGN.md section 6 ("Frame handoff") and section 13 ("The present
 * path is vi:").
 *
 * Reads the pixels through vmm_*, untiles them, crops, flips and converts
 * them to RGBA8. The published frame is as large as the crop; the frontend
 * scales it to the screen.
 *
 * Until the GPU command ring draws (Phase 4), only pixels the CPU wrote are
 * there to copy.
 */
#ifndef SWITCH_HLE_SERVICES_VI_PRESENT_H
#define SWITCH_HLE_SERVICES_VI_PRESENT_H

#include "common/vmm.h"
#include "hle/services/nvdrv/nvmap.h"
#include "hle/services/vi/buffer_queue.h"

typedef enum Present_Result {
  PRESENT_OK = 0,
  PRESENT_BUSY,        /* no free framebuffer slot: try again at the next vsync */
  PRESENT_UNSUPPORTED, /* format, layout or size: logged; drop the frame */
  PRESENT_BAD_MEMORY,  /* outside the nvmap object, or unmapped: logged; drop the frame */
} Present_Result;

/* `slot` is QUEUED and `object` is the nvmap object its buffer names.
 * Nothing is published except on PRESENT_OK.
 *
 * Unsupported: any format not in Pixel_Format, any layout not in
 * Surface_Layout, a frame above LAYOUT_FRAMEBUFFER_MAX_WIDTH by _HEIGHT.
 * Deviation: ROTATE_90 is ignored, logged; the flips work. */
Present_Result present_buffer(VMM_Context *vmm, const Buffer_Slot *slot,
                              const Nvmap_Object *object);

#endif /* SWITCH_HLE_SERVICES_VI_PRESENT_H */
