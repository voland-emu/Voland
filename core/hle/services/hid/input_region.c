#include "hle/services/hid/input_region.h"

#include <string.h>

#include "common/seqlock.h"

/* Payload sizes: everything after the sequence word. */
#define PAD_PAYLOAD_BYTES (INPUT_SLOT_BYTES - INPUT_PAD_BUTTONS_OFFSET)
#define TOUCH_PAYLOAD_BYTES (INPUT_TOUCH_BYTES - INPUT_TOUCH_COUNT_OFFSET)
#define OUTPUT_PAYLOAD_BYTES (OUTPUT_SLOT_BYTES - OUTPUT_LOW_BAND_OFFSET)

_Static_assert(INPUT_PAD_RESERVED_OFFSET + 8u == INPUT_SLOT_BYTES, "pad slot is 64 bytes (§18)");
_Static_assert(INPUT_TOUCH_POINTS_OFFSET + INPUT_TOUCH_MAX_POINTS * INPUT_TOUCH_POINT_BYTES ==
                   INPUT_TOUCH_BYTES,
               "touch block is 128 bytes (§18)");
_Static_assert(OUTPUT_RESERVED_OFFSET + 8u == OUTPUT_SLOT_BYTES, "output slot is 32 bytes (§18)");
_Static_assert(sizeof(float) == 4, "wire format assumes 32-bit float");

static uint8_t* region_at(uint64_t base, uint32_t offset) {
  return (uint8_t*)(uintptr_t)(base + offset);
}

static uint8_t* pad_slot(uint32_t slot) {
  const Memory_Layout* layout = layout_get();
  if (!layout || slot >= INPUT_SLOT_COUNT) return NULL;
  return region_at(layout->input_region_base, slot * INPUT_SLOT_BYTES);
}

static uint8_t* touch_block(void) {
  const Memory_Layout* layout = layout_get();
  if (!layout) return NULL;
  return region_at(layout->input_region_base, INPUT_SLOT_COUNT * INPUT_SLOT_BYTES);
}

static uint8_t* output_slot(uint32_t slot) {
  const Memory_Layout* layout = layout_get();
  if (!layout || slot >= INPUT_SLOT_COUNT) return NULL;
  return region_at(layout->output_region_base, slot * OUTPUT_SLOT_BYTES);
}

static void put(uint8_t* base, uint32_t offset, const void* src, size_t bytes) {
  memcpy(base + offset, src, bytes);
}

static void get(const uint8_t* base, uint32_t offset, void* dst, size_t bytes) {
  memcpy(dst, base + offset, bytes);
}

#define BAD_ARGS(what) ERR(RESULT_INVALID_ARGUMENT, what ": bad slot, NULL argument or no live layout")

Error input_read_pad(uint32_t slot, Input_Pad* out, bool* out_consistent) {
  uint8_t* base = pad_slot(slot);
  if (!base || !out || !out_consistent) return BAD_ARGS("input_read_pad");

  uint8_t raw[INPUT_SLOT_BYTES];
  *out_consistent = seqlock_read((const Seqlock_Word*)base, base + INPUT_PAD_BUTTONS_OFFSET,
                                 raw + INPUT_PAD_BUTTONS_OFFSET, PAD_PAYLOAD_BYTES, NULL);
  if (!*out_consistent) return OK;

  const uint8_t* r = raw;
  Input_Pad pad;
  get(r, INPUT_PAD_BUTTONS_OFFSET, &pad.buttons, sizeof pad.buttons);
  get(r, INPUT_PAD_AXES_OFFSET, pad.axes, sizeof pad.axes);
  get(r, INPUT_PAD_FLAGS_OFFSET, &pad.flags, sizeof pad.flags);
  get(r, INPUT_PAD_MOTION_SAMPLE_OFFSET, &pad.motion_sample, sizeof pad.motion_sample);
  get(r, INPUT_PAD_ACCEL_OFFSET, pad.accel, sizeof pad.accel);
  get(r, INPUT_PAD_GYRO_OFFSET, pad.gyro, sizeof pad.gyro);
  *out = pad;
  return OK;
}

Error input_write_pad(uint32_t slot, const Input_Pad* in) {
  uint8_t* base = pad_slot(slot);
  if (!base || !in) return BAD_ARGS("input_write_pad");

  Seqlock_Word* seq = (Seqlock_Word*)base;
  seqlock_write_begin(seq);
  put(base, INPUT_PAD_BUTTONS_OFFSET, &in->buttons, sizeof in->buttons);
  put(base, INPUT_PAD_AXES_OFFSET, in->axes, sizeof in->axes);
  put(base, INPUT_PAD_FLAGS_OFFSET, &in->flags, sizeof in->flags);
  put(base, INPUT_PAD_MOTION_SAMPLE_OFFSET, &in->motion_sample, sizeof in->motion_sample);
  put(base, INPUT_PAD_ACCEL_OFFSET, in->accel, sizeof in->accel);
  put(base, INPUT_PAD_GYRO_OFFSET, in->gyro, sizeof in->gyro);
  seqlock_write_end(seq);
  return OK;
}

Error input_read_touch(Input_Touch* out, bool* out_consistent) {
  uint8_t* base = touch_block();
  if (!base || !out || !out_consistent) return BAD_ARGS("input_read_touch");

  uint8_t raw[INPUT_TOUCH_BYTES];
  *out_consistent = seqlock_read((const Seqlock_Word*)base, base + INPUT_TOUCH_COUNT_OFFSET,
                                 raw + INPUT_TOUCH_COUNT_OFFSET, TOUCH_PAYLOAD_BYTES, NULL);
  if (!*out_consistent) return OK;

  const uint8_t* r = raw;
  Input_Touch touch;
  memset(&touch, 0, sizeof touch);
  get(r, INPUT_TOUCH_COUNT_OFFSET, &touch.count, sizeof touch.count);
  if (touch.count > INPUT_TOUCH_MAX_POINTS) touch.count = INPUT_TOUCH_MAX_POINTS;
  for (uint32_t i = 0; i < touch.count; i++) {
    const uint32_t at = INPUT_TOUCH_POINTS_OFFSET + i * INPUT_TOUCH_POINT_BYTES;
    get(r, at, &touch.points[i].id, 4);
    get(r, at + 4u, &touch.points[i].x, 4);
    get(r, at + 8u, &touch.points[i].y, 4);
  }
  *out = touch;
  return OK;
}

Error input_write_touch(const Input_Touch* in) {
  uint8_t* base = touch_block();
  if (!base || !in) return BAD_ARGS("input_write_touch");
  if (in->count > INPUT_TOUCH_MAX_POINTS) {
    return ERR(RESULT_INVALID_ARGUMENT, "input_write_touch: more than INPUT_TOUCH_MAX_POINTS points");
  }

  Seqlock_Word* seq = (Seqlock_Word*)base;
  seqlock_write_begin(seq);
  put(base, INPUT_TOUCH_COUNT_OFFSET, &in->count, sizeof in->count);
  for (uint32_t i = 0; i < in->count; i++) {
    const uint32_t at = INPUT_TOUCH_POINTS_OFFSET + i * INPUT_TOUCH_POINT_BYTES;
    put(base, at, &in->points[i].id, 4);
    put(base, at + 4u, &in->points[i].x, 4);
    put(base, at + 8u, &in->points[i].y, 4);
  }
  seqlock_write_end(seq);
  return OK;
}

Error output_read_pad(uint32_t slot, Output_Pad* out, bool* out_consistent) {
  uint8_t* base = output_slot(slot);
  if (!base || !out || !out_consistent) return BAD_ARGS("output_read_pad");

  uint8_t raw[OUTPUT_SLOT_BYTES];
  *out_consistent = seqlock_read((const Seqlock_Word*)base, base + OUTPUT_LOW_BAND_OFFSET,
                                 raw + OUTPUT_LOW_BAND_OFFSET, OUTPUT_PAYLOAD_BYTES, NULL);
  if (!*out_consistent) return OK;

  const uint8_t* r = raw;
  Output_Pad pad;
  get(r, OUTPUT_LOW_BAND_OFFSET, &pad.low, 8);
  get(r, OUTPUT_HIGH_BAND_OFFSET, &pad.high, 8);
  get(r, OUTPUT_LEDS_OFFSET, &pad.leds, sizeof pad.leds);
  *out = pad;
  return OK;
}

Error output_write_pad(uint32_t slot, const Output_Pad* in) {
  uint8_t* base = output_slot(slot);
  if (!base || !in) return BAD_ARGS("output_write_pad");

  Seqlock_Word* seq = (Seqlock_Word*)base;
  seqlock_write_begin(seq);
  put(base, OUTPUT_LOW_BAND_OFFSET, &in->low, 8);
  put(base, OUTPUT_HIGH_BAND_OFFSET, &in->high, 8);
  put(base, OUTPUT_LEDS_OFFSET, &in->leds, sizeof in->leds);
  seqlock_write_end(seq);
  return OK;
}
