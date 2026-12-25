/**
 * npad: which controller a player's input is presented as, and what that
 * controller reports (DESIGN.md §12, §18). Pure functions over
 * input_region.h's Input_Pad; hid.h calls them and hid_shared_memory.h
 * publishes the result.
 *
 * A style is a kind of controller. The program says which it supports, the
 * player may ask for one, and npad_choose_style settles it. A program that
 * supports one Joy-Con per player gets one from an ordinary gamepad: the
 * player holds the pad normally and presses by position, and the state is
 * the Joy-Con's, held as the program asked.
 *
 *   Single Joy-Con, held upright: its own half of the pad, unchanged.
 *   Held sideways, rail up. "Pad" is what the player presses.
 *     Pad                 Left Joy-Con        Right Joy-Con
 *     top face button     Right               Y
 *     right face button   Down                X
 *     bottom face button  Left                A
 *     left face button    Up                  B
 *     L, R                SL, SR              SL, SR
 *     Plus or Minus       Minus               Plus
 *     left stick          x = y,  y = -x      x = -y, y = x
 *     left stick press    StickL              StickR
 *   Unconfirmed: that hid reports a sideways stick in the Joy-Con's own
 *   axes, as this does, instead of turning it for the program. One table
 *   decides it, so a test on hardware changes one place.
 */
#ifndef SWITCH_HLE_SERVICES_HID_NPAD_H
#define SWITCH_HLE_SERVICES_HID_NPAD_H

#include <stdbool.h>
#include <stdint.h>

#include "hle/services/hid/input_region.h"

/* The eight players, then the two special ids. */
#define NPAD_PLAYER_COUNT INPUT_SLOT_COUNT
#define NPAD_INDEX_HANDHELD 8u
#define NPAD_INDEX_OTHER 9u /* never connected */
#define NPAD_COUNT 10u
#define NPAD_ID_OTHER ((uint32_t)0x10)
#define NPAD_ID_HANDHELD ((uint32_t)0x20)

/* Style set bits. */
#define NPAD_STYLE_FULL_KEY ((uint32_t)1 << 0)
#define NPAD_STYLE_HANDHELD ((uint32_t)1 << 1)
#define NPAD_STYLE_JOY_DUAL ((uint32_t)1 << 2)
#define NPAD_STYLE_JOY_LEFT ((uint32_t)1 << 3)
#define NPAD_STYLE_JOY_RIGHT ((uint32_t)1 << 4)
#define NPAD_STYLE_SYSTEM_EXT ((uint32_t)1 << 29)
#define NPAD_STYLE_SYSTEM ((uint32_t)1 << 30)

/* Buttons beyond INPUT_BUTTON_*, which are the low 16 bits. */
#define NPAD_BUTTON_STICK_L_LEFT ((uint64_t)1 << 16)
#define NPAD_BUTTON_STICK_L_UP ((uint64_t)1 << 17)
#define NPAD_BUTTON_STICK_L_RIGHT ((uint64_t)1 << 18)
#define NPAD_BUTTON_STICK_L_DOWN ((uint64_t)1 << 19)
#define NPAD_BUTTON_STICK_R_LEFT ((uint64_t)1 << 20)
#define NPAD_BUTTON_STICK_R_UP ((uint64_t)1 << 21)
#define NPAD_BUTTON_STICK_R_RIGHT ((uint64_t)1 << 22)
#define NPAD_BUTTON_STICK_R_DOWN ((uint64_t)1 << 23)
#define NPAD_BUTTON_LEFT_SL ((uint64_t)1 << 24)
#define NPAD_BUTTON_LEFT_SR ((uint64_t)1 << 25)
#define NPAD_BUTTON_RIGHT_SL ((uint64_t)1 << 26)
#define NPAD_BUTTON_RIGHT_SR ((uint64_t)1 << 27)

/* The stick direction bits are set from half way out. Horizon's threshold
 * is not documented. */
#define NPAD_STICK_BUTTON_THRESHOLD 0x4000
#define NPAD_STICK_MAX 0x7FFF

/* Attributes of a state. */
#define NPAD_ATTRIBUTE_CONNECTED ((uint32_t)1 << 0)
#define NPAD_ATTRIBUTE_WIRED ((uint32_t)1 << 1)
#define NPAD_ATTRIBUTE_LEFT_CONNECTED ((uint32_t)1 << 2)
#define NPAD_ATTRIBUTE_LEFT_WIRED ((uint32_t)1 << 3)
#define NPAD_ATTRIBUTE_RIGHT_CONNECTED ((uint32_t)1 << 4)
#define NPAD_ATTRIBUTE_RIGHT_WIRED ((uint32_t)1 << 5)

/* Device type bits. */
#define NPAD_DEVICE_FULL_KEY ((uint32_t)1 << 0)
#define NPAD_DEVICE_HANDHELD_LEFT ((uint32_t)1 << 2)
#define NPAD_DEVICE_HANDHELD_RIGHT ((uint32_t)1 << 3)
#define NPAD_DEVICE_JOY_LEFT ((uint32_t)1 << 4)
#define NPAD_DEVICE_JOY_RIGHT ((uint32_t)1 << 5)

typedef enum Npad_Joy_Hold_Type {
  NPAD_JOY_HOLD_VERTICAL = 0,
  NPAD_JOY_HOLD_HORIZONTAL = 1,
} Npad_Joy_Hold_Type;

typedef struct Npad_State {
  uint64_t buttons;
  int32_t stick_l_x, stick_l_y;
  int32_t stick_r_x, stick_r_y;
  uint32_t attributes;
} Npad_State;

/* The array index of an npad id; NPAD_COUNT if it is not one. */
uint32_t npad_index_from_id(uint32_t id);

/* The one style bit `slot`'s controller gets, or 0 if the program supports
 * none it could be. `wanted` wins if it is supported. Otherwise the first
 * supported of: full key, dual Joy-Con, handheld, left, right. Handheld is
 * only ever for slot 0: there is one console. */
uint32_t npad_choose_style(uint32_t slot, Input_Style wanted, uint32_t supported_styles);

/* The npad that shows `slot`'s controller in `style`: NPAD_INDEX_HANDHELD
 * for handheld, else the slot itself. */
uint32_t npad_index_for(uint32_t slot, uint32_t style);

/* What a controller of `style` (one bit) reports for `pad`. `hold` matters
 * to single Joy-Cons only. */
Npad_State npad_compose(const Input_Pad *pad, uint32_t style, Npad_Joy_Hold_Type hold);

/* The device type bits of `style`. */
uint32_t npad_device_type(uint32_t style);

/* The player lights Horizon shows for player `slot`, bit 0 leftmost: one to
 * four lights for players 1 to 4, then four patterns more. */
uint32_t npad_led_pattern(uint32_t slot);

#endif /* SWITCH_HLE_SERVICES_HID_NPAD_H */
