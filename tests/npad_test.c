/** core/hle/services/hid/npad.h: tables, against literals from libnx's hid.h
 * and the picture in npad.h. */
#define CHECK_NAME "npad_test"
#include "check.h"

#include <string.h>

#include "hle/services/hid/npad.h"

#define FULL 0x01u
#define HANDHELD 0x02u
#define DUAL 0x04u
#define LEFT 0x08u
#define RIGHT 0x10u

static void test_ids(void) {
  for (uint32_t id = 0; id < 8; id++) CHECK(npad_index_from_id(id) == id);
  CHECK(npad_index_from_id(0x20) == 8 && npad_index_from_id(0x10) == 9);
  static const uint32_t k_bad[] = {8, 9, 0x0F, 0x11, 0x1F, 0x21, 0xFFFFFFFFu};
  for (uint32_t i = 0; i < 7; i++) CHECK(npad_index_from_id(k_bad[i]) == 10);
  CHECK(npad_index_for(0, HANDHELD) == 8);
  CHECK(npad_index_for(0, FULL) == 0 && npad_index_for(5, LEFT) == 5);
}

/* Every wanted style against every supported set, for the first slot and the
 * others. */
static void test_choose_style(void) {
  static const uint32_t k_wanted[8] = {0, FULL, HANDHELD, DUAL, LEFT, RIGHT, 0, 0};
  static const uint32_t k_order[5] = {FULL, DUAL, HANDHELD, LEFT, RIGHT};
  for (uint32_t slot = 0; slot < 8; slot++) {
    for (uint32_t wanted = 0; wanted < 8; wanted++) {
      for (uint32_t set = 0; set < 32; set++) {
        uint32_t expected = 0;
        for (uint32_t i = 5; i-- > 0;) {
          const bool allowed = k_order[i] != HANDHELD || slot == 0;
          if ((set & k_order[i]) && allowed) expected = k_order[i];
        }
        const uint32_t asked = k_wanted[wanted];
        if ((set & asked) && (asked != HANDHELD || slot == 0)) expected = asked;
        CHECK(npad_choose_style(slot, (Input_Style)wanted, set) == expected);
      }
    }
  }
  /* The system styles alone are no controller. */
  CHECK(npad_choose_style(0, INPUT_STYLE_AUTO, 0x60000000u) == 0);
  CHECK(npad_choose_style(8, INPUT_STYLE_AUTO, FULL) == 0);
}

static Input_Pad pad_with(uint32_t buttons, int16_t lx, int16_t ly, int16_t rx, int16_t ry) {
  Input_Pad pad;
  memset(&pad, 0, sizeof pad);
  pad.buttons = buttons;
  pad.axes[0] = lx;
  pad.axes[1] = ly;
  pad.axes[2] = rx;
  pad.axes[3] = ry;
  return pad;
}

static void test_upright(void) {
  /* One button at a time: a whole controller passes it on, a half its own. */
  const uint32_t left_half = 0xF000u | 1u << 11 | 1u << 8 | 1u << 6 | 1u << 4;
  static const uint32_t k_whole[3] = {FULL, HANDHELD, DUAL};
  for (uint32_t bit = 0; bit < 32; bit++) {
    const Input_Pad pad = pad_with((uint32_t)1 << bit, 0, 0, 0, 0);
    const uint64_t known = bit < 16 ? (uint64_t)1 << bit : 0;
    for (uint32_t i = 0; i < 3; i++) {
      CHECK(npad_compose(&pad, k_whole[i], NPAD_JOY_HOLD_VERTICAL).buttons == known);
      CHECK(npad_compose(&pad, k_whole[i], NPAD_JOY_HOLD_HORIZONTAL).buttons == known);
    }
    CHECK(npad_compose(&pad, LEFT, NPAD_JOY_HOLD_VERTICAL).buttons == (known & left_half));
    CHECK(npad_compose(&pad, RIGHT, NPAD_JOY_HOLD_VERTICAL).buttons == (known & ~left_half));
  }
  const Input_Pad pad = pad_with(0, 1, -2, 3, -4);
  Npad_State s = npad_compose(&pad, FULL, NPAD_JOY_HOLD_VERTICAL);
  CHECK(s.stick_l_x == 1 && s.stick_l_y == -2 && s.stick_r_x == 3 && s.stick_r_y == -4);
  s = npad_compose(&pad, LEFT, NPAD_JOY_HOLD_VERTICAL);
  CHECK(s.stick_l_x == 1 && s.stick_l_y == -2 && s.stick_r_x == 0 && s.stick_r_y == 0);
  s = npad_compose(&pad, RIGHT, NPAD_JOY_HOLD_VERTICAL);
  CHECK(s.stick_l_x == 0 && s.stick_l_y == 0 && s.stick_r_x == 3 && s.stick_r_y == -4);
}

static void test_sideways(void) {
  /* Pad button, then what each Joy-Con reports; all others report nothing. */
  static const uint64_t k_expected[16][2] = {
      [0] = {1u << 15, 1u << 2},           /* A, right: Down, X */
      [1] = {1u << 12, 1u << 0},           /* B, bottom: Left, A */
      [2] = {1u << 14, 1u << 3},           /* X, top: Right, Y */
      [3] = {1u << 13, 1u << 1},           /* Y, left: Up, B */
      [4] = {1u << 4, 1u << 5},            /* left stick press */
      [6] = {1u << 24, 1u << 26},          /* L: SL */
      [7] = {1u << 25, 1u << 27},          /* R: SR */
      [10] = {1u << 11, 1u << 10},         /* Plus: Minus, Plus */
      [11] = {1u << 11, 1u << 10},         /* Minus: Minus, Plus */
  };
  for (uint32_t bit = 0; bit < 16; bit++) {
    const Input_Pad pad = pad_with((uint32_t)1 << bit, 0, 0, 0, 0);
    CHECK(npad_compose(&pad, LEFT, NPAD_JOY_HOLD_HORIZONTAL).buttons == k_expected[bit][0]);
    CHECK(npad_compose(&pad, RIGHT, NPAD_JOY_HOLD_HORIZONTAL).buttons == k_expected[bit][1]);
  }
  const Input_Pad pad = pad_with(0, 100, 200, 300, 400);
  Npad_State s = npad_compose(&pad, LEFT, NPAD_JOY_HOLD_HORIZONTAL);
  CHECK(s.stick_l_x == 200 && s.stick_l_y == -100 && s.stick_r_x == 0 && s.stick_r_y == 0);
  s = npad_compose(&pad, RIGHT, NPAD_JOY_HOLD_HORIZONTAL);
  CHECK(s.stick_r_x == -200 && s.stick_r_y == 100 && s.stick_l_x == 0 && s.stick_l_y == 0);
  /* The direction bits follow the stick as reported: up on the pad. */
  const Input_Pad up = pad_with(0, 0, 32767, 0, 0);
  CHECK(npad_compose(&up, LEFT, NPAD_JOY_HOLD_HORIZONTAL).buttons == 1u << 18);
  CHECK(npad_compose(&up, RIGHT, NPAD_JOY_HOLD_HORIZONTAL).buttons == 1u << 20);
}

static void test_sticks(void) {
  static const struct {
    int16_t x, y;
    uint32_t bits; /* left, up, right, down */
  } k_rows[] = {
      {-0x3FFF, 0, 0}, {-0x4000, 0, 1}, {0, 0x3FFF, 0},      {0, 0x4000, 2},
      {0x3FFF, 0, 0},  {0x4000, 0, 4},  {0, -0x3FFF, 0},     {0, -0x4000, 8},
      {-32768, 32767, 3},
  };
  for (uint32_t i = 0; i < sizeof(k_rows) / sizeof(k_rows[0]); i++) {
    const Input_Pad left = pad_with(0, k_rows[i].x, k_rows[i].y, 0, 0);
    const Input_Pad right = pad_with(0, 0, 0, k_rows[i].x, k_rows[i].y);
    CHECK(npad_compose(&left, FULL, NPAD_JOY_HOLD_VERTICAL).buttons == (uint64_t)k_rows[i].bits << 16);
    CHECK(npad_compose(&right, FULL, NPAD_JOY_HOLD_VERTICAL).buttons == (uint64_t)k_rows[i].bits << 20);
  }
  /* -32768 stays inside the range, turned round or not. */
  const Input_Pad edge = pad_with(0, -32768, -32768, -32768, -32768);
  Npad_State s = npad_compose(&edge, FULL, NPAD_JOY_HOLD_VERTICAL);
  CHECK(s.stick_l_x == -32767 && s.stick_l_y == -32767 && s.stick_r_x == -32767 && s.stick_r_y == -32767);
  s = npad_compose(&edge, LEFT, NPAD_JOY_HOLD_HORIZONTAL);
  CHECK(s.stick_l_x == -32767 && s.stick_l_y == 32767);
  s = npad_compose(&edge, RIGHT, NPAD_JOY_HOLD_HORIZONTAL);
  CHECK(s.stick_r_x == 32767 && s.stick_r_y == -32767);
}

static void test_descriptions(void) {
  static const uint32_t k_styles[6] = {FULL, HANDHELD, DUAL, LEFT, RIGHT, 0};
  static const uint32_t k_devices[6] = {0x01, 0x0C, 0x30, 0x10, 0x20, 0};
  static const uint32_t k_attributes[5] = {0x01, 0x3F, 0x15, 0x05, 0x11};
  const Input_Pad pad = pad_with(0, 0, 0, 0, 0);
  for (uint32_t i = 0; i < 6; i++) CHECK(npad_device_type(k_styles[i]) == k_devices[i]);
  for (uint32_t i = 0; i < 5; i++) {
    CHECK(npad_compose(&pad, k_styles[i], NPAD_JOY_HOLD_VERTICAL).attributes == k_attributes[i]);
  }
  static const uint32_t k_lights[8] = {1, 3, 7, 15, 9, 5, 13, 6};
  for (uint32_t slot = 0; slot < 8; slot++) CHECK(npad_led_pattern(slot) == k_lights[slot]);
  CHECK(npad_led_pattern(8) == 0 && npad_led_pattern(9) == 0);
}

int main(void) {
  test_ids();
  test_choose_style();
  test_upright();
  test_sideways();
  test_sticks();
  test_descriptions();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
