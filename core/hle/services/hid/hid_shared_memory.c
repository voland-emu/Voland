#include "hle/services/hid/hid_shared_memory.h"

#include <stdatomic.h>
#include <string.h>

/* 0xAABBGGRR: the first console's grey Joy-Con, and the Pro Controller. */
#define COLOR_JOY_BODY ((uint32_t)0xFF828282)
#define COLOR_JOY_BUTTONS ((uint32_t)0xFF0F0F0F)
#define COLOR_FULL_KEY_BODY ((uint32_t)0xFF2D2D2D)
#define COLOR_FULL_KEY_BUTTONS ((uint32_t)0xFFE6E6E6)

/* System properties. */
#define PROPERTY_ABXY_ORIENTED ((uint64_t)1 << 11)
#define PROPERTY_SL_SR_ORIENTED ((uint64_t)1 << 12)
#define PROPERTY_PLUS_AVAILABLE ((uint64_t)1 << 13)
#define PROPERTY_MINUS_AVAILABLE ((uint64_t)1 << 14)
#define PROPERTY_DIRECTIONAL_AVAILABLE ((uint64_t)1 << 15)

#define TOUCH_ATTRIBUTE_BEGAN ((uint32_t)1 << 0)
#define TOUCH_ATTRIBUTE_ENDED ((uint32_t)1 << 1)
#define TOUCH_WIDTH 1280u
#define TOUCH_HEIGHT 720u
/* The input region carries no contact size: a plausible fingertip. */
#define TOUCH_DIAMETER 15u

#define BATTERY_COUNT 3u

/* ------------------------------------------------------------------ */
/* Lifos.                                                              */
/* ------------------------------------------------------------------ */

static void store_release(uint64_t *word, uint64_t value) {
  atomic_store_explicit((_Atomic uint64_t *)word, value, memory_order_release);
}

/* Where the next entry goes: the oldest one, which no reader is offered. */
static uint32_t next_entry(const Hid_Lifo_Header *header) {
  return (uint32_t)((header->tail + 1u) % HID_LIFO_ENTRIES);
}

/* Turns readers to the entry just written. */
static void publish(Hid_Lifo_Header *header, uint32_t entry) {
  store_release(&header->tail, entry);
  if (header->count < HID_LIFO_ENTRIES - 1u) store_release(&header->count, header->count + 1u);
}

/* An entry's number goes first and its state's own copy with the state, so
 * that a reader caught in between sees two numbers that differ. */
static void begin_entry(uint64_t *number, uint64_t sampling_number) {
  store_release(number, sampling_number);
  atomic_thread_fence(memory_order_release);
}

/* ------------------------------------------------------------------ */
/* Controllers.                                                        */
/* ------------------------------------------------------------------ */

static uint8_t *npad_bytes(uint8_t *block, uint32_t index) {
  return block + HID_NPAD_OFFSET + (size_t)index * HID_NPAD_STRIDE;
}

static Hid_Npad *npad_at(uint8_t *block, uint32_t index) {
  return (Hid_Npad *)(void *)npad_bytes(block, index);
}

static Hid_Npad_Lifo *lifo_of(Hid_Npad *npad, uint32_t style) {
  switch (style) {
    case NPAD_STYLE_FULL_KEY: return &npad->full_key;
    case NPAD_STYLE_HANDHELD: return &npad->handheld;
    case NPAD_STYLE_JOY_DUAL: return &npad->joy_dual;
    case NPAD_STYLE_JOY_LEFT: return &npad->joy_left;
    case NPAD_STYLE_JOY_RIGHT: return &npad->joy_right;
    default: return NULL;
  }
}

static void clear_lifo(Hid_Npad_Lifo *lifo) {
  store_release(&lifo->header.count, 0);
  memset(lifo->entries, 0, sizeof lifo->entries);
  lifo->header.buffer_count = HID_LIFO_ENTRIES;
  store_release(&lifo->header.tail, 0);
}

static void clear_lifos(Hid_Npad *npad) {
  Hid_Npad_Lifo *const lifos[] = {&npad->full_key,  &npad->handheld, &npad->joy_dual,
                                  &npad->joy_left,  &npad->joy_right, &npad->palma,
                                  &npad->system_ext};
  for (uint32_t i = 0; i < sizeof(lifos) / sizeof(lifos[0]); i++) clear_lifo(lifos[i]);
}

static void set_colors(Hid_Npad *npad, uint32_t style) {
  const bool full_key = style == NPAD_STYLE_FULL_KEY;
  const bool pair = style == NPAD_STYLE_HANDHELD || style == NPAD_STYLE_JOY_DUAL;
  const bool left = pair || style == NPAD_STYLE_JOY_LEFT;
  const bool right = pair || style == NPAD_STYLE_JOY_RIGHT;
  npad->full_key_color_attribute = full_key ? HID_COLOR_OK : HID_COLOR_NO_CONTROLLER;
  npad->full_key_color_main = full_key ? COLOR_FULL_KEY_BODY : 0;
  npad->full_key_color_sub = full_key ? COLOR_FULL_KEY_BUTTONS : 0;
  npad->joy_color_attribute = left || right ? HID_COLOR_OK : HID_COLOR_NO_CONTROLLER;
  npad->joy_left_color_main = left ? COLOR_JOY_BODY : 0;
  npad->joy_left_color_sub = left ? COLOR_JOY_BUTTONS : 0;
  npad->joy_right_color_main = right ? COLOR_JOY_BODY : 0;
  npad->joy_right_color_sub = right ? COLOR_JOY_BUTTONS : 0;
}

/* Which buttons a system menu may name for this controller. */
static uint64_t properties_of(uint32_t style) {
  const uint64_t left = PROPERTY_MINUS_AVAILABLE | PROPERTY_DIRECTIONAL_AVAILABLE;
  const uint64_t right = PROPERTY_PLUS_AVAILABLE | PROPERTY_ABXY_ORIENTED;
  switch (style) {
    case 0: return 0;
    case NPAD_STYLE_JOY_LEFT: return left | PROPERTY_SL_SR_ORIENTED;
    case NPAD_STYLE_JOY_RIGHT: return right | PROPERTY_SL_SR_ORIENTED;
    default: return left | right;
  }
}

void hid_shared_memory_init(uint8_t *block) {
  for (uint32_t index = 0; index < NPAD_COUNT; index++) hid_shared_memory_set_npad(block, index, 0);
  ((Hid_Touch_Lifo *)(void *)(block + HID_TOUCH_OFFSET))->header.buffer_count = HID_LIFO_ENTRIES;
}

void hid_shared_memory_set_npad(uint8_t *block, uint32_t index, uint32_t style) {
  Hid_Npad *npad = npad_at(block, index);
  uint8_t *bytes = npad_bytes(block, index);
  clear_lifos(npad);
  set_colors(npad, style);
  const uint32_t device_type = npad_device_type(style);
  memcpy(bytes + HID_NPAD_DEVICE_TYPE_OFFSET, &device_type, sizeof device_type);
  const uint64_t properties = properties_of(style);
  memcpy(bytes + HID_NPAD_SYSTEM_PROPERTIES_OFFSET, &properties, sizeof properties);
  for (uint32_t i = 0; i < BATTERY_COUNT; i++) {
    const uint32_t level = style ? HID_NPAD_BATTERY_FULL : 0;
    memcpy(bytes + HID_NPAD_BATTERY_LEVEL_OFFSET + i * sizeof level, &level, sizeof level);
  }
  /* Last: a reader that sees the style finds the rest in place. */
  atomic_store_explicit((_Atomic uint32_t *)&npad->style_set, style, memory_order_release);
}

void hid_shared_memory_set_joy_assignment(uint8_t *block, uint32_t index, uint32_t mode) {
  npad_at(block, index)->joy_assignment_mode = mode;
}

static void push_state(Hid_Npad_Lifo *lifo, uint64_t sampling_number, const Npad_State *state) {
  const uint32_t next = next_entry(&lifo->header);
  Hid_Npad_Entry *entry = &lifo->entries[next];
  begin_entry(&entry->sampling_number, sampling_number);
  entry->state.sampling_number = sampling_number;
  entry->state.buttons = state->buttons;
  entry->state.stick_l_x = state->stick_l_x;
  entry->state.stick_l_y = state->stick_l_y;
  entry->state.stick_r_x = state->stick_r_x;
  entry->state.stick_r_y = state->stick_r_y;
  entry->state.attributes = state->attributes;
  publish(&lifo->header, next);
}

void hid_shared_memory_push_npad(uint8_t *block, uint32_t index, uint32_t style,
                                 uint64_t sampling_number, const Npad_State *state) {
  Hid_Npad *npad = npad_at(block, index);
  Hid_Npad_Lifo *lifo = lifo_of(npad, style);
  if (!lifo) return;
  push_state(lifo, sampling_number, state);
  push_state(&npad->system_ext, sampling_number, state);
}

/* ------------------------------------------------------------------ */
/* Touch.                                                              */
/* ------------------------------------------------------------------ */

/* NaN and everything left of the screen is 0. */
static uint32_t clamp_position(float value, uint32_t extent) {
  if (!(value > 0.0f)) return 0;
  return value >= (float)extent ? extent - 1u : (uint32_t)value;
}

static bool has_finger(const Input_Touch *touch, uint32_t id) {
  for (uint32_t i = 0; touch && i < touch->count; i++) {
    if (touch->points[i].id == id) return true;
  }
  return false;
}

static void add_touch(Hid_Touch_Entry *entry, const Input_TouchPoint *point, uint32_t attributes) {
  if (entry->count >= (int32_t)HID_TOUCH_MAX) return;
  entry->touches[entry->count++] = (Hid_Touch){
      .attributes = attributes,
      .finger_id = point->id,
      .x = clamp_position(point->x, TOUCH_WIDTH),
      .y = clamp_position(point->y, TOUCH_HEIGHT),
      .diameter_x = TOUCH_DIAMETER,
      .diameter_y = TOUCH_DIAMETER,
  };
}

void hid_shared_memory_push_touch(uint8_t *block, uint64_t sampling_number,
                                  const Input_Touch *touch, const Input_Touch *previous) {
  Hid_Touch_Lifo *lifo = (Hid_Touch_Lifo *)(void *)(block + HID_TOUCH_OFFSET);
  const uint32_t next = next_entry(&lifo->header);
  Hid_Touch_Entry *entry = &lifo->entries[next];
  begin_entry(&entry->entry_sampling_number, sampling_number);
  entry->sampling_number = sampling_number;
  entry->count = 0;
  memset(entry->touches, 0, sizeof entry->touches);
  for (uint32_t i = 0; i < touch->count; i++) {
    const Input_TouchPoint *point = &touch->points[i];
    add_touch(entry, point, has_finger(previous, point->id) ? 0 : TOUCH_ATTRIBUTE_BEGAN);
  }
  for (uint32_t i = 0; previous && i < previous->count; i++) {
    const Input_TouchPoint *point = &previous->points[i];
    if (!has_finger(touch, point->id)) add_touch(entry, point, TOUCH_ATTRIBUTE_ENDED);
  }
  publish(&lifo->header, next);
}
