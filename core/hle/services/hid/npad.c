#include "hle/services/hid/npad.h"

/* The buttons of each half of a pair, the same way up as on a pad. */
#define LEFT_HALF_BUTTONS                                                                \
  (INPUT_BUTTON_STICK_L | INPUT_BUTTON_L | INPUT_BUTTON_ZL | INPUT_BUTTON_MINUS |        \
   INPUT_BUTTON_LEFT | INPUT_BUTTON_UP | INPUT_BUTTON_RIGHT | INPUT_BUTTON_DOWN)
#define RIGHT_HALF_BUTTONS                                                               \
  (INPUT_BUTTON_A | INPUT_BUTTON_B | INPUT_BUTTON_X | INPUT_BUTTON_Y |                   \
   INPUT_BUTTON_STICK_R | INPUT_BUTTON_R | INPUT_BUTTON_ZR | INPUT_BUTTON_PLUS)

uint32_t npad_index_from_id(uint32_t id) {
  if (id < NPAD_PLAYER_COUNT) return id;
  if (id == NPAD_ID_HANDHELD) return NPAD_INDEX_HANDHELD;
  if (id == NPAD_ID_OTHER) return NPAD_INDEX_OTHER;
  return NPAD_COUNT;
}

static uint32_t style_bit(Input_Style style) {
  switch (style) {
    case INPUT_STYLE_PRO: return NPAD_STYLE_FULL_KEY;
    case INPUT_STYLE_HANDHELD: return NPAD_STYLE_HANDHELD;
    case INPUT_STYLE_JOY_DUAL: return NPAD_STYLE_JOY_DUAL;
    case INPUT_STYLE_JOY_LEFT: return NPAD_STYLE_JOY_LEFT;
    case INPUT_STYLE_JOY_RIGHT: return NPAD_STYLE_JOY_RIGHT;
    case INPUT_STYLE_AUTO: break;
  }
  return 0;
}

uint32_t npad_choose_style(uint32_t slot, Input_Style wanted, uint32_t supported_styles) {
  static const uint32_t k_preference[] = {NPAD_STYLE_FULL_KEY, NPAD_STYLE_JOY_DUAL,
                                          NPAD_STYLE_HANDHELD, NPAD_STYLE_JOY_LEFT,
                                          NPAD_STYLE_JOY_RIGHT};
  if (slot >= NPAD_PLAYER_COUNT) return 0;
  const uint32_t possible = slot == 0 ? supported_styles : supported_styles & ~NPAD_STYLE_HANDHELD;
  const uint32_t asked = style_bit(wanted);
  if (possible & asked) return asked;
  for (uint32_t i = 0; i < sizeof(k_preference) / sizeof(k_preference[0]); i++) {
    if (possible & k_preference[i]) return k_preference[i];
  }
  return 0;
}

uint32_t npad_index_for(uint32_t slot, uint32_t style) {
  return style == NPAD_STYLE_HANDHELD ? NPAD_INDEX_HANDHELD : slot;
}

/* ------------------------------------------------------------------ */
/* Composing a state.                                                  */
/* ------------------------------------------------------------------ */

typedef struct Button_Map {
  uint32_t from; /* any of these on the pad... */
  uint64_t to;   /* ...is this on the controller */
} Button_Map;

/* The tables in npad.h: a Joy-Con held sideways, rail up. */
static const Button_Map k_left_sideways[] = {
    {INPUT_BUTTON_X, INPUT_BUTTON_RIGHT},
    {INPUT_BUTTON_A, INPUT_BUTTON_DOWN},
    {INPUT_BUTTON_B, INPUT_BUTTON_LEFT},
    {INPUT_BUTTON_Y, INPUT_BUTTON_UP},
    {INPUT_BUTTON_L, NPAD_BUTTON_LEFT_SL},
    {INPUT_BUTTON_R, NPAD_BUTTON_LEFT_SR},
    {INPUT_BUTTON_PLUS | INPUT_BUTTON_MINUS, INPUT_BUTTON_MINUS},
    {INPUT_BUTTON_STICK_L, INPUT_BUTTON_STICK_L},
};
static const Button_Map k_right_sideways[] = {
    {INPUT_BUTTON_X, INPUT_BUTTON_Y},
    {INPUT_BUTTON_A, INPUT_BUTTON_X},
    {INPUT_BUTTON_B, INPUT_BUTTON_A},
    {INPUT_BUTTON_Y, INPUT_BUTTON_B},
    {INPUT_BUTTON_L, NPAD_BUTTON_RIGHT_SL},
    {INPUT_BUTTON_R, NPAD_BUTTON_RIGHT_SR},
    {INPUT_BUTTON_PLUS | INPUT_BUTTON_MINUS, INPUT_BUTTON_PLUS},
    {INPUT_BUTTON_STICK_L, INPUT_BUTTON_STICK_R},
};
#define SIDEWAYS_COUNT (sizeof(k_left_sideways) / sizeof(k_left_sideways[0]))
_Static_assert(sizeof(k_left_sideways) == sizeof(k_right_sideways), "one loop reads both");

static uint64_t map_buttons(const Button_Map *map, uint32_t pressed) {
  uint64_t buttons = 0;
  for (uint32_t i = 0; i < SIDEWAYS_COUNT; i++) {
    if (pressed & map[i].from) buttons |= map[i].to;
  }
  return buttons;
}

/* -32768 has no positive twin, so the range is made symmetric first. */
static int32_t axis(const Input_Pad *pad, uint32_t index) {
  const int32_t value = pad->axes[index];
  return value < -NPAD_STICK_MAX ? -NPAD_STICK_MAX : value;
}

/* `left` is NPAD_BUTTON_STICK_*_LEFT; up, right and down follow it. */
static uint64_t stick_buttons(int32_t x, int32_t y, uint64_t left) {
  uint64_t buttons = 0;
  if (x <= -NPAD_STICK_BUTTON_THRESHOLD) buttons |= left;
  if (y >= NPAD_STICK_BUTTON_THRESHOLD) buttons |= left << 1;
  if (x >= NPAD_STICK_BUTTON_THRESHOLD) buttons |= left << 2;
  if (y <= -NPAD_STICK_BUTTON_THRESHOLD) buttons |= left << 3;
  return buttons;
}

static uint32_t attributes_of(uint32_t style) {
  switch (style) {
    case NPAD_STYLE_HANDHELD:
      return NPAD_ATTRIBUTE_CONNECTED | NPAD_ATTRIBUTE_WIRED | NPAD_ATTRIBUTE_LEFT_CONNECTED |
             NPAD_ATTRIBUTE_LEFT_WIRED | NPAD_ATTRIBUTE_RIGHT_CONNECTED |
             NPAD_ATTRIBUTE_RIGHT_WIRED;
    case NPAD_STYLE_JOY_DUAL:
      return NPAD_ATTRIBUTE_CONNECTED | NPAD_ATTRIBUTE_LEFT_CONNECTED |
             NPAD_ATTRIBUTE_RIGHT_CONNECTED;
    case NPAD_STYLE_JOY_LEFT: return NPAD_ATTRIBUTE_CONNECTED | NPAD_ATTRIBUTE_LEFT_CONNECTED;
    case NPAD_STYLE_JOY_RIGHT: return NPAD_ATTRIBUTE_CONNECTED | NPAD_ATTRIBUTE_RIGHT_CONNECTED;
    default: return NPAD_ATTRIBUTE_CONNECTED;
  }
}

Npad_State npad_compose(const Input_Pad *pad, uint32_t style, Npad_Joy_Hold_Type hold) {
  const bool left = style == NPAD_STYLE_JOY_LEFT;
  const bool right = style == NPAD_STYLE_JOY_RIGHT;
  const int32_t left_x = axis(pad, INPUT_AXIS_LEFT_X);
  const int32_t left_y = axis(pad, INPUT_AXIS_LEFT_Y);
  Npad_State state = {.attributes = attributes_of(style)};

  if ((left || right) && hold == NPAD_JOY_HOLD_HORIZONTAL) {
    state.buttons = map_buttons(left ? k_left_sideways : k_right_sideways, pad->buttons);
    if (left) {
      state.stick_l_x = left_y;
      state.stick_l_y = -left_x;
    } else {
      state.stick_r_x = -left_y;
      state.stick_r_y = left_x;
    }
  } else {
    if (!right) {
      state.buttons |= pad->buttons & LEFT_HALF_BUTTONS;
      state.stick_l_x = left_x;
      state.stick_l_y = left_y;
    }
    if (!left) {
      state.buttons |= pad->buttons & RIGHT_HALF_BUTTONS;
      state.stick_r_x = axis(pad, INPUT_AXIS_RIGHT_X);
      state.stick_r_y = axis(pad, INPUT_AXIS_RIGHT_Y);
    }
  }
  state.buttons |= stick_buttons(state.stick_l_x, state.stick_l_y, NPAD_BUTTON_STICK_L_LEFT);
  state.buttons |= stick_buttons(state.stick_r_x, state.stick_r_y, NPAD_BUTTON_STICK_R_LEFT);
  return state;
}

uint32_t npad_device_type(uint32_t style) {
  switch (style) {
    case NPAD_STYLE_FULL_KEY: return NPAD_DEVICE_FULL_KEY;
    case NPAD_STYLE_HANDHELD: return NPAD_DEVICE_HANDHELD_LEFT | NPAD_DEVICE_HANDHELD_RIGHT;
    case NPAD_STYLE_JOY_DUAL: return NPAD_DEVICE_JOY_LEFT | NPAD_DEVICE_JOY_RIGHT;
    case NPAD_STYLE_JOY_LEFT: return NPAD_DEVICE_JOY_LEFT;
    case NPAD_STYLE_JOY_RIGHT: return NPAD_DEVICE_JOY_RIGHT;
    default: return 0;
  }
}

uint32_t npad_led_pattern(uint32_t slot) {
  static const uint8_t k_patterns[NPAD_PLAYER_COUNT] = {0x1, 0x3, 0x7, 0xF, 0x9, 0x5, 0xD, 0x6};
  return slot < NPAD_PLAYER_COUNT ? k_patterns[slot] : 0;
}
