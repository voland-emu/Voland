/**
 * hid's shared memory: the block a program reads its controllers from
 * (DESIGN.md §12, §18). This file is the layout and the writer; hid.h
 * decides what to write and when. Layout from switchbrew "HID services" and
 * libnx's public hid.h, checked by the asserts below.
 *
 * Every input kind has a "lifo": a header and a ring of the last
 * HID_LIFO_ENTRIES states, each with its sampling number. A reader takes
 * the newest entries and starts again if their numbers are not consecutive.
 * So a push writes the entry's number and state, and only then moves the
 * tail and count, with release ordering: a reader on another thread (the
 * Phase 5 execution workers) sees either the old newest state or the new
 * one, never half of one.
 *
 * Written: controllers and touch. The rest stays zero, which reads as "no
 * states yet": debug pad, mouse, keyboard, system buttons, gestures, and
 * the motion sensor lifos, which need sensor fusion and a host source first.
 */
#ifndef SWITCH_HLE_SERVICES_HID_HID_SHARED_MEMORY_H
#define SWITCH_HLE_SERVICES_HID_HID_SHARED_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hle/services/hid/input_region.h"
#include "hle/services/hid/npad.h"

#define HID_SHARED_MEMORY_BYTES ((uint64_t)0x40000)
#define HID_LIFO_ENTRIES 17u
#define HID_TOUCH_MAX 16u

/* Offsets from the start of the block. */
#define HID_TOUCH_OFFSET 0x400u
#define HID_NPAD_OFFSET 0x9A00u
#define HID_NPAD_STRIDE 0x5000u

typedef struct Hid_Lifo_Header {
  uint64_t unused;
  uint64_t buffer_count; /* HID_LIFO_ENTRIES */
  uint64_t tail;         /* index of the newest entry */
  uint64_t count;        /* valid entries; at most buffer_count - 1 */
} Hid_Lifo_Header;

typedef struct Hid_Npad_Entry {
  uint64_t sampling_number;
  struct {
    uint64_t sampling_number;
    uint64_t buttons;
    int32_t stick_l_x, stick_l_y;
    int32_t stick_r_x, stick_r_y;
    uint32_t attributes;
    uint32_t reserved;
  } state;
} Hid_Npad_Entry;

typedef struct Hid_Npad_Lifo {
  Hid_Lifo_Header header;
  Hid_Npad_Entry entries[HID_LIFO_ENTRIES];
} Hid_Npad_Lifo;

typedef enum Hid_Color_Attribute {
  HID_COLOR_OK = 0,
  HID_COLOR_READ_ERROR = 1,
  HID_COLOR_NO_CONTROLLER = 2,
} Hid_Color_Attribute;

/* The start of one npad, up to the end of its controller lifos. */
typedef struct Hid_Npad {
  uint32_t style_set;           /* 0: not connected */
  uint32_t joy_assignment_mode; /* 0 dual, 1 single */
  uint32_t full_key_color_attribute;
  uint32_t full_key_color_main, full_key_color_sub;
  uint32_t joy_color_attribute;
  uint32_t joy_left_color_main, joy_left_color_sub;
  uint32_t joy_right_color_main, joy_right_color_sub;
  Hid_Npad_Lifo full_key;
  Hid_Npad_Lifo handheld;
  Hid_Npad_Lifo joy_dual;
  Hid_Npad_Lifo joy_left;
  Hid_Npad_Lifo joy_right;
  Hid_Npad_Lifo palma;
  Hid_Npad_Lifo system_ext; /* what SYSTEM and SYSTEM_EXT read: any style */
} Hid_Npad;

/* The motion lifos sit between Hid_Npad and these. */
#define HID_NPAD_DEVICE_TYPE_OFFSET 0x4188u
#define HID_NPAD_SYSTEM_PROPERTIES_OFFSET 0x4190u
#define HID_NPAD_BATTERY_LEVEL_OFFSET 0x419Cu /* 3 x u32: whole, left, right; 0 to 4 */
#define HID_NPAD_BATTERY_FULL ((uint32_t)4)

typedef struct Hid_Touch {
  uint64_t delta_time;
  uint32_t attributes; /* bit 0 this touch began, bit 1 it ended */
  uint32_t finger_id;
  uint32_t x, y; /* 0..1279, 0..719 */
  uint32_t diameter_x, diameter_y;
  uint32_t rotation_angle;
  uint32_t reserved;
} Hid_Touch;

typedef struct Hid_Touch_Entry {
  uint64_t entry_sampling_number;
  uint64_t sampling_number;
  int32_t count;
  uint32_t reserved;
  Hid_Touch touches[HID_TOUCH_MAX];
} Hid_Touch_Entry;

typedef struct Hid_Touch_Lifo {
  Hid_Lifo_Header header;
  Hid_Touch_Entry entries[HID_LIFO_ENTRIES];
} Hid_Touch_Lifo;

_Static_assert(sizeof(Hid_Npad_Entry) == 0x30, "npad entries are wire format");
_Static_assert(sizeof(Hid_Npad_Lifo) == 0x350, "npad lifos are wire format");
_Static_assert(offsetof(Hid_Npad, full_key) == 0x28, "npads are wire format");
_Static_assert(offsetof(Hid_Npad, handheld) == 0x378, "npads are wire format");
_Static_assert(offsetof(Hid_Npad, joy_right) == 0xD68, "npads are wire format");
_Static_assert(offsetof(Hid_Npad, system_ext) == 0x1408, "npads are wire format");
_Static_assert(sizeof(Hid_Npad) == 0x1758, "the motion lifos start here");
_Static_assert(sizeof(Hid_Touch) == 0x28, "touches are wire format");
_Static_assert(sizeof(Hid_Touch_Entry) == 0x298, "touch entries are wire format");
_Static_assert(sizeof(Hid_Touch_Lifo) <= 0x3000, "touch must end before the mouse");
_Static_assert(HID_NPAD_OFFSET + NPAD_COUNT * HID_NPAD_STRIDE <= HID_SHARED_MEMORY_BYTES,
               "every npad must lie inside the block");

/* `block` below is HID_SHARED_MEMORY_BYTES of the object's own bytes
 * (service_shared_memory_bytes), 8-aligned. */

/* A zeroed block becomes one with every lifo empty and no controllers. */
void hid_shared_memory_init(uint8_t *block);

/* npad `index` is now a controller of `style` (one style bit), or with 0 is
 * gone. Writes its style set, colors, device type, battery and properties,
 * and empties its lifos: the first state of a new controller must not follow
 * its predecessor's. */
void hid_shared_memory_set_npad(uint8_t *block, uint32_t index, uint32_t style);

/* The Joy-Con assignment the program chose, kept across controllers. */
void hid_shared_memory_set_joy_assignment(uint8_t *block, uint32_t index, uint32_t mode);

/* Pushes one state to the lifo of `style` and to system_ext. */
void hid_shared_memory_push_npad(uint8_t *block, uint32_t index, uint32_t style,
                                 uint64_t sampling_number, const Npad_State *state);

/* Pushes one touch state. `previous` (NULL for none) is the last one pushed:
 * a finger it lacks has just begun, and a finger only it has is reported once
 * more, as ended. Positions are clamped to the screen. */
void hid_shared_memory_push_touch(uint8_t *block, uint64_t sampling_number,
                                  const Input_Touch *touch, const Input_Touch *previous);

#endif /* SWITCH_HLE_SERVICES_HID_HID_SHARED_MEMORY_H */
