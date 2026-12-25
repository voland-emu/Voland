/**
 * Input and output regions: controller, motion, touch, rumble and LED
 * state shared with the main thread through linear memory. See
 * docs/DESIGN.md section 18 ("Transport: seqlock region in linear
 * memory") and section 25 Phase 1.
 *
 * Input region (main thread writes, CPU worker hid: reads): 8 slots of
 * INPUT_SLOT_BYTES, then one touch block. Output region (CPU worker hid:
 * writes, main thread reads): 8 slots of OUTPUT_SLOT_BYTES. Every slot and
 * the touch block start with a seqlock word (common/seqlock.h). Region
 * bases come from layout_get(); nothing here hardcodes an offset into
 * linear memory.
 *
 * The wire layout is little-endian and fixed by the INPUT_*_OFFSET
 * constants below; the C structs are decoded from it field by field, so
 * struct padding never leaks into the region. The writers exist for the
 * native platform and tests; on web the main thread writes the same bytes
 * from TypeScript (platform/web/src).
 *
 * Reads never block. A read that is still torn after
 * SEQLOCK_MAX_READ_RETRIES sets *out_consistent to false and leaves *out
 * untouched; the caller keeps its previous snapshot. The reader clamps a
 * touch point count above INPUT_TOUCH_MAX_POINTS, so a hostile writer
 * cannot steer a read outside the block.
 *
 * The guest never sees this region: npad.h turns it into controller states
 * and hid_shared_memory.h publishes them.
 */
#ifndef SWITCH_HLE_SERVICES_HID_INPUT_REGION_H
#define SWITCH_HLE_SERVICES_HID_INPUT_REGION_H

#include <stdbool.h>
#include <stdint.h>

#include "common/layout.h"
#include "common/result.h"

#define INPUT_SLOT_COUNT ((uint32_t)LAYOUT_INPUT_REGION_MAX_CONTROLLERS)
#define INPUT_SLOT_BYTES ((uint32_t)LAYOUT_INPUT_REGION_SLOT_BYTES)
#define INPUT_AXIS_COUNT ((uint32_t)8)
#define INPUT_TOUCH_MAX_POINTS ((uint32_t)10)
#define INPUT_TOUCH_POINT_BYTES ((uint32_t)12)
#define INPUT_TOUCH_BYTES ((uint32_t)LAYOUT_INPUT_REGION_TOUCH_BYTES)
#define OUTPUT_SLOT_BYTES ((uint32_t)LAYOUT_OUTPUT_REGION_SLOT_BYTES)

/* Pad slot wire offsets (§18). */
#define INPUT_PAD_SEQ_OFFSET 0u
#define INPUT_PAD_BUTTONS_OFFSET 4u
#define INPUT_PAD_AXES_OFFSET 8u
#define INPUT_PAD_FLAGS_OFFSET 24u
#define INPUT_PAD_MOTION_SAMPLE_OFFSET 28u
#define INPUT_PAD_ACCEL_OFFSET 32u
#define INPUT_PAD_GYRO_OFFSET 44u
#define INPUT_PAD_RESERVED_OFFSET 56u

/* Touch block wire offsets (§18); the block follows the 8 pad slots. */
#define INPUT_TOUCH_SEQ_OFFSET 0u
#define INPUT_TOUCH_COUNT_OFFSET 4u
#define INPUT_TOUCH_POINTS_OFFSET 8u

/* Output slot wire offsets (§18). */
#define OUTPUT_SEQ_OFFSET 0u
#define OUTPUT_LOW_BAND_OFFSET 4u
#define OUTPUT_HIGH_BAND_OFFSET 12u
#define OUTPUT_LEDS_OFFSET 20u
#define OUTPUT_RESERVED_OFFSET 24u

/* Bits of Input_Pad.flags: bit 0, then the controller the player chose to
 * be (Input_Style), then the host's profile id, which the core ignores. */
#define INPUT_FLAG_CONNECTED ((uint32_t)1)
#define INPUT_FLAG_STYLE_SHIFT 1u
#define INPUT_FLAG_STYLE_MASK ((uint32_t)7 << INPUT_FLAG_STYLE_SHIFT)
#define INPUT_FLAG_PROFILE_SHIFT 8u

typedef enum Input_Style {
  INPUT_STYLE_AUTO = 0, /* the best one the program supports (npad.h) */
  INPUT_STYLE_PRO = 1,
  INPUT_STYLE_HANDHELD = 2,
  INPUT_STYLE_JOY_DUAL = 3,
  INPUT_STYLE_JOY_LEFT = 4,
  INPUT_STYLE_JOY_RIGHT = 5,
} Input_Style;

/* Bits of Input_Pad.buttons, by the Switch's own labels: the writer has
 * already swapped A/B and X/Y for other pads (§18). The numbering is hid's,
 * so the common case copies them. Other bits are ignored. */
#define INPUT_BUTTON_A ((uint32_t)1 << 0)
#define INPUT_BUTTON_B ((uint32_t)1 << 1)
#define INPUT_BUTTON_X ((uint32_t)1 << 2)
#define INPUT_BUTTON_Y ((uint32_t)1 << 3)
#define INPUT_BUTTON_STICK_L ((uint32_t)1 << 4)
#define INPUT_BUTTON_STICK_R ((uint32_t)1 << 5)
#define INPUT_BUTTON_L ((uint32_t)1 << 6)
#define INPUT_BUTTON_R ((uint32_t)1 << 7)
#define INPUT_BUTTON_ZL ((uint32_t)1 << 8)
#define INPUT_BUTTON_ZR ((uint32_t)1 << 9)
#define INPUT_BUTTON_PLUS ((uint32_t)1 << 10)
#define INPUT_BUTTON_MINUS ((uint32_t)1 << 11)
#define INPUT_BUTTON_LEFT ((uint32_t)1 << 12)
#define INPUT_BUTTON_UP ((uint32_t)1 << 13)
#define INPUT_BUTTON_RIGHT ((uint32_t)1 << 14)
#define INPUT_BUTTON_DOWN ((uint32_t)1 << 15)

/* Input_Pad.axes: +x right, +y up, full scale 32767. The rest are 0. */
#define INPUT_AXIS_LEFT_X 0u
#define INPUT_AXIS_LEFT_Y 1u
#define INPUT_AXIS_RIGHT_X 2u
#define INPUT_AXIS_RIGHT_Y 3u

typedef struct Input_Pad {
  uint32_t buttons;
  int16_t axes[INPUT_AXIS_COUNT];
  uint32_t flags;
  uint32_t motion_sample; /* increments per new IMU sample; 0 = no sensor */
  float accel[3];         /* g */
  float gyro[3];          /* rad/s */
} Input_Pad;

typedef struct Input_TouchPoint {
  uint32_t id;
  float x; /* 1280x720 screen space */
  float y;
} Input_TouchPoint;

typedef struct Input_Touch {
  uint32_t count; /* <= INPUT_TOUCH_MAX_POINTS */
  Input_TouchPoint points[INPUT_TOUCH_MAX_POINTS];
} Input_Touch;

typedef struct Output_Band {
  float amplitude;
  float frequency_hz;
} Output_Band;

typedef struct Output_Pad {
  Output_Band low;
  Output_Band high;
  uint32_t leds; /* player LED bitmask */
} Output_Pad;

/* Reader side. INVALID_ARGUMENT for a slot >= INPUT_SLOT_COUNT, a NULL
 * pointer, or when no layout is live. */
Error input_read_pad(uint32_t slot, Input_Pad* out, bool* out_consistent);
Error input_read_touch(Input_Touch* out, bool* out_consistent);
Error output_read_pad(uint32_t slot, Output_Pad* out, bool* out_consistent);

/* Writer side. Same argument errors. input_write_touch also rejects a
 * count above INPUT_TOUCH_MAX_POINTS. */
Error input_write_pad(uint32_t slot, const Input_Pad* in);
Error input_write_touch(const Input_Touch* in);
Error output_write_pad(uint32_t slot, const Output_Pad* in);

#endif /* SWITCH_HLE_SERVICES_HID_INPUT_REGION_H */
