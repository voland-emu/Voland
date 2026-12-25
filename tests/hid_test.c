/**
 * core/hle/services/hid: commands through SendSyncRequest, then the shared
 * memory read the way libnx's hid.c reads it. Offsets, bits and payloads are
 * literals from libnx, not from hid's headers.
 */
#define CHECK_NAME "hid_test"
#include "check.h"

#include <math.h>
#include <stdatomic.h>

#include "hle/services/service_handles.h"
#include "vi_client.h"

#define SVC_MAP_SHARED_MEMORY 0x13u
#define SAMPLE 5100000ull /* 5 ms of 1020 MHz */
#define SHARED_BYTES 0x40000u
#define IDS_GVA (g_scratch + 0x3000u)
#define VALUES_GVA (g_scratch + 0x4000u)

#define FULL 0x01u
#define HANDHELD 0x02u
#define DUAL 0x04u
#define LEFT 0x08u
#define RIGHT 0x10u
#define ID_HANDHELD 0x20u
#define ID_OTHER 0x10u

#define BAD_ID 0x58ACAu
#define BAD_ENUM 0xF001u
#define CMIF_INVALID_REQUEST 0x3480Bu
#define NOT_IMPLEMENTED 0x4201u

static uint32_t g_hid, g_resource;
static uint64_t g_shared;
static uint64_t g_samples; /* on the grid so far */

/* ------------------------------------------------------------------ */
/* The program's side.                                                  */
/* ------------------------------------------------------------------ */

static void map_shared(void) {
  uint32_t handle = 0;
  CHECK(get_event(g_resource, 0, NULL, 0, &handle) == 0);
  g_shared = emu.process.main_thread_stack.base + emu.process.main_thread_stack.size + 0x10000;
  regs()->x[0] = handle;
  regs()->x[1] = g_shared;
  regs()->x[2] = SHARED_BYTES;
  regs()->x[3] = 1;
  CHECK(svc(SVC_MAP_SHARED_MEMORY) == 0);
}

static void put_pad(uint32_t slot, uint32_t flags, uint32_t buttons, int16_t x) {
  Input_Pad pad;
  memset(&pad, 0, sizeof pad);
  pad.flags = flags;
  pad.buttons = buttons;
  pad.axes[0] = x;
  CHECK_OK(input_write_pad(slot, &pad));
}
#define CONNECTED 1u
#define AS(style) (CONNECTED | (style) << 1)

/* hidInitialize, for a console with no controllers. */
static void restart(void) {
  emulator_unload_program(&emu);
  for (uint32_t slot = 0; slot < 8; slot++) put_pad(slot, 0, 0, 0);
  const Input_Touch none = {.count = 0};
  CHECK_OK(input_write_touch(&none));
  load_program();
  g_samples = 0;
  g_hid = get_service("hid");
  const uint64_t user = 0;
  const Message create = {.command = 0, .data = &user, .data_size = 8, .send_pid = true};
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_hid, &create, NULL, 0, &view) == 0 && view.num_move_handles == 1);
  g_resource = view.move_handles[0];
  map_shared();
}

/* {u32, pad, u64 applet resource user id}, the usual payload. */
static uint32_t command_u32(uint32_t command, uint32_t value) {
  const uint32_t in[4] = {value, 0, 0, 0};
  return vi_simple(g_hid, command, in, 16);
}
/* {u64 applet resource user id, u64} */
static uint32_t command_u64(uint32_t command, uint64_t value) {
  const uint64_t in[2] = {0x5151515151515151ull, value};
  return vi_simple(g_hid, command, in, 16);
}
static uint32_t get(uint32_t command, uint32_t argument, void *out, uint32_t words) {
  const uint32_t in[4] = {argument, 0, 0, 0};
  const Message m = {.command = command, .data = in, .data_size = 16};
  Fixture_Libnx_Response view;
  return vi_command(g_hid, &m, out, words, &view);
}

static uint32_t set_ids(const uint32_t *ids, uint32_t count) {
  if (count) write_guest(IDS_GVA, ids, count * 4);
  const uint64_t user = 0;
  const Message m = {.command = 102, .data = &user, .data_size = 8, .in_count = 1,
                     .in = {{IDS_GVA, count * 4}}, .in_statics = true};
  Fixture_Libnx_Response view;
  return vi_command(g_hid, &m, NULL, 0, &view);
}

static uint32_t set_styles(uint32_t styles) { return command_u32(100, styles); }

/* padConfigureInput. */
static void configure(uint32_t players, uint32_t styles) {
  uint32_t ids[9];
  uint32_t count = 0;
  while (count < players) {
    ids[count] = count;
    count++;
  }
  if (styles & HANDHELD) ids[count++] = ID_HANDHELD;
  CHECK(command_u32(109, 5) == 0); /* revision 5, for 18.0.0 */
  CHECK(set_ids(ids, count) == 0);
  CHECK(set_styles(styles) == 0);
}

/* ------------------------------------------------------------------ */
/* Reading the shared memory.                                           */
/* ------------------------------------------------------------------ */

typedef struct Lifo {
  uint64_t unused, buffer_count, tail, count;
} Lifo;
typedef struct State {
  uint64_t number, buttons;
  int32_t lx, ly, rx, ry;
  uint32_t attributes, reserved;
} State;
typedef struct Finger {
  uint64_t delta;
  uint32_t attributes, id, x, y, dx, dy, angle, reserved;
} Finger;
typedef struct Touches {
  uint64_t number;
  int32_t count;
  uint32_t reserved;
  Finger fingers[16];
} Touches;
_Static_assert(sizeof(State) == 0x28 && sizeof(Touches) == 0x290, "libnx's states");

static uint64_t npad_gva(uint32_t index) { return g_shared + 0x9A00 + index * 0x5000ull; }

static uint32_t shared_u32(uint64_t gva) {
  uint32_t value = 0;
  read_guest(gva, &value, 4);
  return value;
}

/* _hidGetStates: newest first. Its retry can only mean a bug here. */
static uint32_t read_states(uint64_t lifo, uint32_t size, void *out, uint32_t wanted) {
  Lifo header;
  read_guest(lifo, &header, sizeof header);
  CHECK(header.buffer_count == 17 && header.count <= 16 && header.tail < 17);
  const uint32_t total = header.count < wanted ? (uint32_t)header.count : wanted;
  uint64_t previous = 0;
  for (uint32_t i = 0; i < total; i++) {
    const uint64_t slot = (header.tail + 18 - total + i) % 17;
    const uint64_t at = lifo + 0x20 + slot * (size + 8u);
    uint8_t *state = (uint8_t *)out + (total - 1 - i) * size;
    uint64_t number = 0, inner = 0;
    read_guest(at, &number, 8);
    read_guest(at + 8, state, size);
    memcpy(&inner, state, 8);
    CHECK(number == inner && (i == 0 || number == previous + 1));
    previous = number;
  }
  return total;
}

static uint64_t lifo_gva(uint32_t index, uint32_t style) {
  uint32_t place = 6; /* system ext */
  if (style == FULL) place = 0;
  if (style == HANDHELD) place = 1;
  if (style == DUAL) place = 2;
  if (style == LEFT) place = 3;
  if (style == RIGHT) place = 4;
  return npad_gva(index) + 0x28 + place * 0x350ull;
}

static uint32_t npad_states(uint32_t index, uint32_t style, State *out, uint32_t wanted) {
  return read_states(lifo_gva(index, style), sizeof(State), out, wanted);
}

static State newest(uint32_t index, uint32_t style) {
  State state, system;
  CHECK(npad_states(index, style, &state, 1) == 1);
  CHECK(npad_states(index, 0, &system, 1) == 1); /* the system lifo has every style */
  CHECK(memcmp(&state, &system, sizeof state) == 0);
  return state;
}

static uint32_t style_of(uint32_t index) { return shared_u32(npad_gva(index)); }

/* `count` samples pass at once. */
static void pass(uint64_t count) {
  g_samples += count;
  hid_update(emu.hid, g_samples * SAMPLE);
}

static Output_Pad output(uint32_t slot) {
  Output_Pad out;
  bool consistent = false;
  CHECK_OK(output_read_pad(slot, &out, &consistent));
  CHECK(consistent);
  return out;
}

static bool signaled(uint32_t handle) {
  const uint32_t result = wait_handle(handle, 0);
  CHECK(result == 0 || result == KERNEL_TIMED_OUT);
  return result == 0;
}

static uint32_t style_event(uint32_t id) {
  const uint32_t in[6] = {id};
  uint32_t event = 0;
  CHECK(get_event(g_hid, 106, in, 24, &event) == 0);
  return event;
}

static void reset_event(uint32_t handle) {
  regs()->x[0] = handle;
  CHECK(svc(0x17) == 0);
}

/* ------------------------------------------------------------------ */
/* Tests.                                                               */
/* ------------------------------------------------------------------ */

static void test_startup(void) {
  restart();
  /* Nothing yet, in a form libnx can read. */
  State states[17];
  for (uint32_t i = 0; i < 10; i++) {
    CHECK(style_of(i) == 0 && npad_states(i, FULL, states, 17) == 0);
    CHECK(shared_u32(npad_gva(i) + 0x08) == 2 && shared_u32(npad_gva(i) + 0x14) == 2);
  }
  CHECK(!error_is_ok(vmm_write_block(emu.vmm, g_shared, "x", 1)));
  uint32_t again = 0;
  CHECK(get_event(g_resource, 0, NULL, 0, &again) == 0);
  CHECK(shared_memory_pool_get(&emu.hle.shared_memory, 1) == NULL); /* the same object */

  put_pad(0, CONNECTED, 1u | 1u << 13, 1234);
  configure(1, 0x1F);
  CHECK(style_of(0) == FULL && npad_states(0, FULL, states, 17) == 0); /* before a sample */
  pass(1);
  State s = newest(0, FULL);
  CHECK(s.number == 1 && s.buttons == (1u | 1u << 13) && s.lx == 1234 && s.attributes == 1);
  CHECK(npad_states(0, DUAL, states, 17) == 0 && npad_states(8, HANDHELD, states, 17) == 0);

  /* The rest of the description. */
  const uint64_t npad = npad_gva(0);
  CHECK(shared_u32(npad + 0x04) == 0 && shared_u32(npad + 0x08) == 0);
  CHECK(shared_u32(npad + 0x0C) != 0 && shared_u32(npad + 0x14) == 2);
  CHECK(shared_u32(npad + 0x4188) == 1);
  CHECK(shared_u32(npad + 0x4190) == 0xE800);
  for (uint32_t i = 0; i < 3; i++) CHECK(shared_u32(npad + 0x419C + 4 * i) == 4);

  /* Every state is kept, newest first. */
  for (uint32_t i = 2; i <= 40; i++) {
    put_pad(0, CONNECTED, i, 0);
    pass(1);
    const uint32_t count = npad_states(0, FULL, states, 17);
    CHECK(count == (i < 16 ? i : 16));
    for (uint32_t j = 0; j + 1 < count; j++) CHECK(states[j].number == i - j);
    CHECK(states[0].buttons == i && states[1].buttons == (i == 2 ? (1u | 1u << 13) : i - 1));
  }

  uint32_t styles = 0;
  CHECK(get(101, 0, &styles, 1) == 0 && styles == 0x1F);
}

static void test_sampling(void) {
  restart();
  put_pad(0, CONNECTED, 0, 0);
  configure(1, FULL);
  State states[17];
  hid_update(emu.hid, SAMPLE - 1);
  CHECK(npad_states(0, FULL, states, 17) == 0);
  hid_update(emu.hid, SAMPLE);
  CHECK(npad_states(0, FULL, states, 17) == 1);
  hid_update(emu.hid, 2 * SAMPLE - 1); /* the same one */
  CHECK(npad_states(0, FULL, states, 17) == 1);
  /* Several at once are the same state under numbers of their own. */
  put_pad(0, CONNECTED, 2, 0);
  hid_update(emu.hid, 4 * SAMPLE + SAMPLE / 2);
  CHECK(npad_states(0, FULL, states, 17) == 4 && states[0].number == 4 && states[3].number == 1);
  CHECK(states[0].buttons == 2 && states[2].buttons == 2 && states[3].buttons == 0);
  hid_update(emu.hid, 5 * SAMPLE); /* half a period later: no drift */
  CHECK(npad_states(0, FULL, states, 17) == 5);
  /* An hour idle fills the ring, no more. */
  put_pad(0, CONNECTED, 4, 0);
  hid_update(emu.hid, 720000 * SAMPLE);
  CHECK(npad_states(0, FULL, states, 17) == 16 && states[0].number == 720000);
  for (uint32_t i = 0; i < 16; i++) CHECK(states[i].buttons == 4);
  hid_update(emu.hid, 720000 * SAMPLE);
  CHECK(newest(0, FULL).number == 720000);

  /* A write in progress on the host leaves the last state in place. */
  g_samples = 720000;
  _Atomic uint32_t *sequence =
      (_Atomic uint32_t *)(uintptr_t)layout_get()->input_region_base;
  put_pad(0, CONNECTED, 8, 0);
  atomic_fetch_add(sequence, 1);
  pass(1);
  CHECK(newest(0, FULL).buttons == 4 && newest(0, FULL).number == 720001);
  atomic_fetch_add(sequence, 1);
  pass(1);
  CHECK(newest(0, FULL).buttons == 8);

  /* The whole path: a slice of the scheduler samples by itself. */
  restart();
  emulator_unload_program(&emu);
  emu.deterministic_time = true;
  load_program();
  put_pad(0, CONNECTED, 0, 0);
  g_hid = get_service("hid");
  configure(1, FULL);
  for (uint32_t i = 0; i < 5; i++) (void)emulator_run_slice(&emu, 4, 0);
  /* A slice ends as a round does: what is due right then is the next round's. */
  CHECK(emu.scheduler.vt % SAMPLE == 0 && emu.hid->sample_count == emu.scheduler.vt / SAMPLE - 1);
  CHECK(emu.hid->sample_count >= 2);
  emu.deterministic_time = false;
}

static void test_connection(void) {
  restart();
  put_pad(0, CONNECTED, 0, 0);
  put_pad(1, CONNECTED, 0, 0);
  /* Each condition on its own is not enough, in libnx's order. */
  CHECK(command_u32(109, 5) == 0 && style_of(0) == 0);
  const uint32_t ids[] = {0, 1, ID_HANDHELD};
  CHECK(set_ids(ids, 3) == 0 && style_of(0) == 0);
  CHECK(set_styles(FULL | HANDHELD) == 0 && style_of(0) == FULL && style_of(1) == FULL);
  pass(3);

  /* And each one lost removes it: the program's three... */
  CHECK(set_styles(0) == 0 && style_of(0) == 0);
  CHECK(set_styles(FULL | HANDHELD) == 0 && style_of(0) == FULL);
  State states[17];
  CHECK(npad_states(0, FULL, states, 17) == 0); /* a new controller */
  CHECK(set_ids(ids + 1, 1) == 0 && style_of(0) == 0 && style_of(1) == FULL);
  CHECK(set_ids(ids, 0) == 0 && style_of(1) == 0);
  CHECK(set_ids(ids, 3) == 0 && style_of(0) == FULL);
  const uint32_t bad[] = {1, 8};
  CHECK(set_ids(bad, 2) == BAD_ID && style_of(0) == FULL); /* nothing changed */
  CHECK(command_u32(104, 0) == 0 && style_of(0) == 0);
  CHECK(command_u32(103, 0) == 0 && style_of(0) == FULL);
  /* ...and the player's. */
  put_pad(0, 0, 0, 0);
  CHECK(style_of(0) == FULL);
  pass(1);
  CHECK(style_of(0) == 0 && style_of(1) == FULL);
  CHECK(shared_u32(npad_gva(0) + 0x08) == 2 && shared_u32(npad_gva(0) + 0x4188) == 0);
  CHECK(shared_u32(npad_gva(0) + 0x419C) == 0);

  /* Only the handheld id: the styles that need a player id do not count. */
  put_pad(0, CONNECTED, 0, 0);
  CHECK(set_ids(ids + 2, 1) == 0 && style_of(0) == 0 && style_of(8) == HANDHELD && style_of(1) == 0);
  CHECK(set_ids(ids, 1) == 0 && style_of(8) == 0 && style_of(0) == FULL);
  /* And the other way round, for a player who asked to be handheld. */
  put_pad(0, AS(2u), 0, 0);
  pass(1);
  CHECK(style_of(8) == 0 && style_of(0) == FULL);
  /* A refused list leaves nothing behind for the next sample either. */
  CHECK(set_ids(bad, 2) == BAD_ID);
  pass(1);
  CHECK(style_of(0) == FULL && style_of(1) == 0);

  /* DisconnectNpad does not unplug the player's controller. */
  CHECK(command_u32(107, 0) == 0 && style_of(0) == FULL);

  /* What was set up before the memory was asked for is in it. */
  restart();
  emulator_unload_program(&emu);
  load_program();
  put_pad(2, CONNECTED, 0, 0);
  g_hid = get_service("hid");
  configure(4, DUAL);
  CHECK(command_u32(122, 2) == 0);
  CHECK(get_session(g_hid, 0, &(uint64_t){0}, 8, &g_resource) == 0);
  map_shared();
  CHECK(style_of(2) == DUAL && shared_u32(npad_gva(2) + 0x04) == 1 && style_of(1) == 0);
}

static void test_players(void) {
  restart();
  static const struct {
    uint32_t flags, style, attributes, device;
  } k_players[8] = {
      {AS(2u), HANDHELD, 0x3F, 0x0C}, {AS(0u), FULL, 0x01, 0x01}, {AS(1u), FULL, 0x01, 0x01},
      {AS(3u), DUAL, 0x15, 0x30},     {AS(4u), LEFT, 0x05, 0x10}, {AS(5u), RIGHT, 0x11, 0x20},
      {AS(2u), FULL, 0x01, 0x01} /* there is one console */,     {AS(7u), FULL, 0x01, 0x01},
  };
  for (uint32_t slot = 0; slot < 8; slot++) {
    put_pad(slot, k_players[slot].flags, 1u << 6 | 1u << 7, (int16_t)(100 * (int)slot));
  }
  configure(8, 0x1F);
  pass(1);
  static const uint32_t k_lights[8] = {1, 3, 7, 15, 9, 5, 13, 6};
  for (uint32_t slot = 0; slot < 8; slot++) {
    const uint32_t index = slot == 0 ? 8 : slot;
    CHECK(style_of(index) == k_players[slot].style);
    CHECK(shared_u32(npad_gva(index) + 0x4188) == k_players[slot].device);
    const State s = newest(index, k_players[slot].style);
    CHECK(s.attributes == k_players[slot].attributes);
    CHECK(s.lx == (k_players[slot].style == RIGHT ? 0 : 100 * (int32_t)slot));
    CHECK(output(slot).leds == k_lights[slot]);
  }
  CHECK(style_of(0) == 0 && style_of(9) == 0);
  /* Colors: the halves that are there. */
  CHECK(shared_u32(npad_gva(4) + 0x14) == 0 && shared_u32(npad_gva(4) + 0x18) != 0);
  CHECK(shared_u32(npad_gva(4) + 0x20) == 0 && shared_u32(npad_gva(5) + 0x18) == 0);
  CHECK(shared_u32(npad_gva(5) + 0x20) != 0 && shared_u32(npad_gva(4) + 0x08) == 2);

  /* Sideways. */
  uint64_t hold = 7;
  CHECK(get(121, 0, &hold, 2) == 0 && hold == 0);
  CHECK(newest(4, LEFT).buttons == 1u << 6);
  CHECK(command_u64(120, 1) == 0 && get(121, 0, &hold, 2) == 0 && hold == 1);
  CHECK(command_u64(120, 2) == BAD_ENUM && get(121, 0, &hold, 2) == 0 && hold == 1);
  pass(1);
  CHECK(newest(4, LEFT).buttons == (1u << 24 | 1u << 25) && newest(4, LEFT).ly == -400);
  CHECK(newest(5, RIGHT).buttons == (1u << 26 | 1u << 27) && newest(5, RIGHT).ry == 500);
  CHECK(newest(3, DUAL).buttons == (1u << 6 | 1u << 7));

  /* A player leaves; the others stay. */
  put_pad(3, 0, 0, 0);
  pass(1);
  CHECK(style_of(3) == 0 && output(3).leds == 0 && style_of(4) == LEFT && output(4).leds == 9);
}

static void test_settings(void) {
  restart();
  uint64_t value = 1;
  CHECK(get(129, 0, &value, 2) == 0 && value == 0);
  CHECK(command_u64(128, 2) == 0 && get(129, 0, &value, 2) == 0 && value == 2);

  static const uint32_t k_assignments[][2] = {{122, 1}, {124, 0}, {123, 1}};
  for (uint32_t i = 0; i < 3; i++) {
    CHECK(command_u32(k_assignments[i][0], 3) == 0);
    CHECK(shared_u32(npad_gva(3) + 0x04) == k_assignments[i][1]);
    CHECK(command_u32(k_assignments[i][0], 9) == BAD_ID);
  }
  put_pad(3, CONNECTED, 0, 0);
  configure(4, FULL);
  CHECK(style_of(3) == FULL && shared_u32(npad_gva(3) + 0x04) == 1); /* outlives a controller */

  static const uint32_t k_accepted[] = {1, 21, 31, 66, 67, 91, 107, 125};
  for (uint32_t i = 0; i < 8; i++) CHECK(command_u32(k_accepted[i], 0) == 0);
  uint64_t pattern = 0;
  CHECK(get(108, 4, &pattern, 2) == 0 && pattern == 9);
  CHECK(get(108, ID_HANDHELD, &pattern, 2) == 0 && pattern == 0);
  CHECK(get(108, 8, &pattern, 2) == BAD_ID);

  static const uint32_t k_need_data[] = {100, 104 + 2, 108, 120, 122, 128, 200, 201, 202, 204, 211};
  Fixture_Libnx_Response view;
  for (uint32_t i = 0; i < sizeof(k_need_data) / sizeof(k_need_data[0]); i++) {
    const Message empty = {.command = k_need_data[i], .no_slack = true};
    CHECK(vi_command(g_hid, &empty, NULL, 0, &view) == CMIF_INVALID_REQUEST);
  }
  const Message no_list = {.command = 102};
  CHECK(vi_command(g_hid, &no_list, NULL, 0, &view) == CMIF_INVALID_REQUEST);
  CHECK(vi_simple(g_hid, 9999, NULL, 0) == NOT_IMPLEMENTED);
  CHECK(vi_simple(g_resource, 1, NULL, 0) == NOT_IMPLEMENTED);

  restart();
  CHECK(get(129, 0, &value, 2) == 0 && value == 0 && shared_u32(npad_gva(3) + 0x04) == 0);
}

static void test_style_event(void) {
  restart();
  configure(2, FULL);
  CHECK(hid_next_deadline(emu.hid, 0) == SCHEDULER_NO_DEADLINE);
  const uint32_t event = style_event(1);
  CHECK(signaled(event)); /* read the styles now */
  reset_event(event);
  CHECK(hid_next_deadline(emu.hid, 0) == SAMPLE);
  CHECK(hid_next_deadline(emu.hid, SAMPLE - 1) == SAMPLE);
  CHECK(hid_next_deadline(emu.hid, SAMPLE) == 2 * SAMPLE);

  put_pad(0, CONNECTED, 0, 0);
  pass(1);
  CHECK(!signaled(event)); /* another player's */
  put_pad(1, CONNECTED, 0, 0);
  (void)wait_handle(event, UINT64_MAX);
  CHECK(g_thread->run_state == THREAD_WAITING);
  pass(1);
  CHECK(g_thread->run_state != THREAD_WAITING && g_thread->wait_status == THREAD_WAIT_SIGNALED);
  CHECK(style_of(1) == FULL);
  reset_event(event);
  pass(1);
  CHECK(!signaled(event)); /* no change */
  put_pad(1, 0, 0, 0);
  pass(1);
  CHECK(signaled(event));

  const uint32_t in[6] = {8};
  uint32_t none = 0;
  CHECK(get_event(g_hid, 106, in, 24, &none) == BAD_ID);
  CHECK(close_handle(event) == 0);
  CHECK(hid_next_deadline(emu.hid, 0) == SCHEDULER_NO_DEADLINE);
  /* The device deadline is the earlier of the two. */
  (void)style_event(ID_HANDHELD);
  const Scheduler_Config *config = &emu.scheduler.config;
  emu.scheduler.vt = 0;
  CHECK(config->deadline_handler(&emu.scheduler, config->round_userdata) == SAMPLE);
}

static void put_touch(uint32_t count, const Input_TouchPoint *points) {
  Input_Touch touch;
  memset(&touch, 0, sizeof touch);
  touch.count = count;
  memcpy(touch.points, points, count * sizeof points[0]);
  CHECK_OK(input_write_touch(&touch));
}

static uint32_t touches(Touches *out, uint32_t wanted) {
  return read_states(g_shared + 0x400, sizeof(Touches), out, wanted);
}

static void test_touch(void) {
  restart();
  static Touches t[17];
  Input_TouchPoint points[10] = {{.id = 7, .x = 10.9f, .y = 20.0f}};
  put_touch(1, points);
  pass(1);
  CHECK(touches(t, 17) == 0); /* not activated */
  CHECK(command_u32(11, 0) == 0);
  pass(1);
  CHECK(touches(t, 17) == 1 && t[0].number == 2 && t[0].count == 1);
  CHECK(t[0].fingers[0].id == 7 && t[0].fingers[0].x == 10 && t[0].fingers[0].y == 20);
  CHECK(t[0].fingers[0].attributes == 1 && t[0].fingers[0].dx > 0 && t[0].fingers[0].dy > 0);
  /* It moves, off the screen on both sides; several samples begin it once. */
  points[0].x = 5000.0f;
  points[0].y = -3.0f;
  put_touch(1, points);
  pass(1);
  CHECK(touches(t, 1) == 1 && t[0].fingers[0].attributes == 0);
  CHECK(t[0].fingers[0].x == 1279 && t[0].fingers[0].y == 0);
  points[0].x = NAN;
  points[0].y = 720.0f;
  put_touch(1, points);
  pass(1);
  CHECK(touches(t, 1) == 1 && t[0].fingers[0].x == 0 && t[0].fingers[0].y == 719);
  /* A second finger begins as the first ends. */
  points[1] = (Input_TouchPoint){.id = 8, .x = 1.0f, .y = 2.0f};
  put_touch(1, points + 1);
  pass(2);
  CHECK(touches(t, 2) == 2 && t[1].count == 2 && t[0].count == 1);
  CHECK(t[1].fingers[0].id == 8 && t[1].fingers[0].attributes == 1);
  CHECK(t[1].fingers[1].id == 7 && t[1].fingers[1].attributes == 2 && t[1].fingers[1].y == 719);
  CHECK(t[0].fingers[0].id == 8 && t[0].fingers[0].attributes == 0);
  CHECK(t[0].fingers[1].id == 0 && t[0].fingers[1].attributes == 0);
  /* Ten fingers, then ten others: sixteen fit. */
  for (uint32_t i = 0; i < 10; i++) points[i] = (Input_TouchPoint){.id = 20 + i, .x = 1.0f + (float)i};
  put_touch(10, points);
  pass(1);
  CHECK(touches(t, 1) == 1 && t[0].count == 11);
  for (uint32_t i = 0; i < 10; i++) CHECK(t[0].fingers[i].id == 20 + i && t[0].fingers[i].x == 1 + i);
  for (uint32_t i = 0; i < 10; i++) points[i].id = 40 + i;
  put_touch(10, points);
  pass(1);
  CHECK(touches(t, 1) == 1 && t[0].count == 16 && t[0].fingers[15].id == 25);
  put_touch(0, points);
  pass(2);
  CHECK(touches(t, 2) == 2 && t[1].count == 10 && t[0].count == 0);
}

typedef struct Vibration {
  float amplitude_low, frequency_low, amplitude_high, frequency_high;
} Vibration;

static uint32_t motor(uint32_t id, uint32_t side) { return 3u | id << 8 | side << 16; }

static uint32_t vibrate(uint32_t handle, Vibration value) {
  uint32_t in[8] = {handle};
  memcpy(in + 1, &value, 16);
  return vi_simple(g_hid, 201, in, 32);
}

static uint32_t vibrate_all(const uint32_t *handles, uint32_t handle_count, const Vibration *values,
                            uint32_t value_count) {
  write_guest(IDS_GVA, handles, handle_count * 4);
  write_guest(VALUES_GVA, values, value_count * 16);
  const uint64_t user = 0;
  const Message m = {.command = 206, .data = &user, .data_size = 8, .in_count = 2,
                     .in = {{IDS_GVA, handle_count * 4}, {VALUES_GVA, value_count * 16}},
                     .in_statics = true};
  Fixture_Libnx_Response view;
  return vi_command(g_hid, &m, NULL, 0, &view);
}

static void test_vibration(void) {
  restart();
  put_pad(0, CONNECTED, 0, 0);
  put_pad(1, CONNECTED, 0, 0);
  configure(2, FULL);
  uint32_t list = 0;
  CHECK(get_session(g_hid, 203, NULL, 0, &list) == 0);
  uint32_t info[2];
  for (uint32_t side = 0; side < 2; side++) {
    const uint32_t handle = motor(1, side);
    CHECK(vi_simple(list, 0, &handle, 4) == 0);
    CHECK(get(200, handle, info, 2) == 0 && info[0] == 1 && info[1] == 1 + side);
  }
  uint8_t flag[4];
  CHECK(get(211, motor(1, 0), flag, 1) == 0 && flag[0] == 1);
  CHECK(get(211, motor(2, 0), flag, 1) == 0 && flag[0] == 0);
  static const uint32_t k_bad[] = {3u | 8u << 8, 3u | 2u << 16};
  for (uint32_t i = 0; i < 2; i++) {
    CHECK(vi_simple(list, 0, &k_bad[i], 4) == BAD_ID && get(200, k_bad[i], info, 2) == BAD_ID);
    CHECK(vibrate(k_bad[i], (Vibration){0}) == BAD_ID && get(211, k_bad[i], flag, 1) == BAD_ID);
  }

  /* Each band is the stronger of the two motors. */
  const Vibration left = {0.5f, 100.0f, 0.25f, 200.0f};
  const Vibration right = {0.25f, 110.0f, 0.75f, 210.0f};
  Vibration got;
  CHECK(vibrate(motor(1, 0), left) == 0);
  CHECK(output(1).low.amplitude == 0.5f && output(1).low.frequency_hz == 100.0f);
  CHECK(output(1).high.amplitude == 0.25f && output(1).high.frequency_hz == 200.0f);
  CHECK(vibrate(motor(1, 1), right) == 0);
  CHECK(output(1).low.amplitude == 0.5f && output(1).low.frequency_hz == 100.0f);
  CHECK(output(1).high.amplitude == 0.75f && output(1).high.frequency_hz == 210.0f);
  CHECK(output(0).low.amplitude == 0.0f && output(1).leds == 3);
  CHECK(get(202, motor(1, 1), &got, 4) == 0 && memcmp(&got, &right, 16) == 0);
  CHECK(get(202, motor(1, 0), &got, 4) == 0 && memcmp(&got, &left, 16) == 0);
  pass(1);
  CHECK(output(1).high.amplitude == 0.75f); /* it goes on */
  CHECK(vibrate(motor(1, 0), (Vibration){2.0f, 1.0f, NAN, 1.0f}) == 0);
  CHECK(output(1).low.amplitude == 1.0f && output(1).high.amplitude == 0.75f);
  CHECK(vibrate(motor(1, 1), (Vibration){-1.0f, 1.0f, NAN, 1.0f}) == 0);
  CHECK(output(1).high.amplitude == 0.0f);

  /* Lists. */
  const uint32_t handles[3] = {motor(0, 0), motor(1, 0), motor(0, 5)};
  const Vibration values[3] = {left, right, left};
  CHECK(vibrate_all(handles, 2, values, 2) == 0);
  CHECK(output(0).low.amplitude == 0.5f && output(1).high.amplitude == 0.75f);
  CHECK(vibrate_all(handles, 2, values + 1, 1) == CMIF_INVALID_REQUEST);
  CHECK(vibrate_all(handles, 1, values + 1, 2) == CMIF_INVALID_REQUEST);
  CHECK(output(0).low.amplitude == 0.5f); /* neither did anything */
  CHECK(vibrate_all(handles, 3, values, 3) == BAD_ID);

  /* Permission. */
  const uint8_t off = 0, on = 1;
  CHECK(get(205, 0, flag, 1) == 0 && flag[0] == 1);
  CHECK(vi_simple(g_hid, 204, &off, 1) == 0 && get(205, 0, flag, 1) == 0 && flag[0] == 0);
  CHECK(output(0).low.amplitude == 0.0f && output(0).leds == 1);
  CHECK(vi_simple(g_hid, 204, &on, 1) == 0 && output(0).low.amplitude == 0.5f);

  /* A controller that comes back is at rest; one that is not there is mute. */
  put_pad(0, 0, 0, 0);
  pass(1);
  CHECK(output(0).low.amplitude == 0.0f && output(0).leds == 0);
  CHECK(vibrate(motor(0, 0), left) == 0 && output(0).low.amplitude == 0.0f);
  put_pad(0, CONNECTED, 0, 0);
  pass(1);
  CHECK(output(0).low.amplitude == 0.0f && output(0).leds == 1);

  /* The console's own motors are player 1's; no other npad's are. */
  put_pad(0, AS(2u), 0, 0);
  configure(2, FULL | HANDHELD);
  CHECK(vibrate(motor(ID_HANDHELD, 1), left) == 0 && output(0).low.amplitude == 0.5f);
  CHECK(vibrate(motor(ID_OTHER, 0), left) == 0);

  emulator_unload_program(&emu);
  for (uint32_t slot = 0; slot < 8; slot++) {
    const Output_Pad out = output(slot);
    CHECK(out.low.amplitude == 0.0f && out.high.amplitude == 0.0f && out.leds == 0);
  }
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  test_startup();
  test_sampling();
  test_connection();
  test_players();
  test_settings();
  test_style_event();
  test_touch();
  test_vibration();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
