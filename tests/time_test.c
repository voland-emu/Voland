/**
 * core/hle/services/time: time:u through SendSyncRequest, its shared memory
 * read the way libnx's timeGetCurrentTime reads it, and the calendar.
 */
#define CHECK_NAME "time_test"
#include "check.h"

#include "hle/services/service_handles.h"
#include "vi_client.h"

#define SVC_MAP_SHARED_MEMORY 0x13u

#define CMIF_INVALID_REQUEST 0x3480Bu
#define NOT_IMPLEMENTED 0x4201u
#define NO_CAPABILITY 0x274u
#define OUT_OF_RANGE 0x70C74u

#define EPOCH 1577836800ll /* 2020-01-01 */
#define CYCLES_PER_SECOND 1020000000ull
#define SHARED_BYTES 0x1000u

static uint32_t g_time, g_user, g_network, g_steady, g_zone, g_local;
static uint64_t g_shared; /* where it is mapped */

static uint32_t open_clock(uint32_t command) {
  uint32_t session = 0;
  CHECK(get_session(g_time, command, NULL, 0, &session) == 0);
  return session;
}

/* timeInitialize's order, without the shared memory. */
static void restart(void) {
  emulator_unload_program(&emu);
  load_program();
  g_time = get_service("time:u");
  g_user = open_clock(0);
  g_network = open_clock(1);
  g_steady = open_clock(2);
  g_zone = open_clock(3);
  g_local = open_clock(4);
  g_shared = 0;
}

static void map_shared(void) {
  uint32_t handle = 0;
  CHECK(get_event(g_time, 20, NULL, 0, &handle) == 0); /* one copied handle */
  const uint64_t gva = emu.process.main_thread_stack.base + emu.process.main_thread_stack.size + 0x10000;
  regs()->x[0] = handle;
  regs()->x[1] = gva;
  regs()->x[2] = SHARED_BYTES;
  regs()->x[3] = 1;
  CHECK(svc(SVC_MAP_SHARED_MEMORY) == 0);
  g_shared = gva;
}

static void set_vt(uint64_t cycles) {
  emu.scheduler.vt = cycles;
  emu.scheduler.current_base = cycles; /* what an SVC of the thread sees */
}

static uint32_t read_u32(uint64_t gva) {
  uint32_t value = 0;
  read_guest(gva, &value, 4);
  return value;
}

typedef struct Context {
  int64_t offset, seconds;
  uint8_t id[16];
} Context;

/* libnx's _timeReadSharedmemObj. */
static void read_object(uint32_t offset, void *out, uint32_t size) {
  const uint32_t counter = read_u32(g_shared + offset);
  read_guest(g_shared + offset + 8 + (counter & 1) * size, out, size);
}

/* libnx's timeGetCurrentTime from 6.0 on, `offset` choosing the clock. */
static int64_t shared_time(uint32_t offset) {
  struct {
    int64_t base;
    uint8_t id[16];
  } steady;
  Context context;
  read_object(0, &steady, sizeof steady);
  read_object(offset, &context, sizeof context);
  CHECK(memcmp(steady.id, context.id, 16) == 0);
  static const uint8_t k_zero[16];
  CHECK(memcmp(steady.id, k_zero, 16) != 0);
  /* CNTPCT_EL0, 19.2 MHz over 1020 MHz, and armTicksToNs. */
  const uint64_t ticks = emu.scheduler.vt * 8 / 425;
  const int64_t ns = (int64_t)(ticks * 625 / 12);
  return (steady.base + ns) / 1000000000 + context.offset;
}

static int64_t command_time(uint32_t clock) {
  const Message m = {.command = 0};
  int64_t seconds = 0;
  Fixture_Libnx_Response view;
  CHECK(vi_command(clock, &m, &seconds, 2, &view) == 0);
  return seconds;
}

static void check_clocks(int64_t expected) {
  CHECK(command_time(g_user) == expected && command_time(g_network) == expected);
  CHECK(command_time(g_local) == expected);
  if (g_shared == 0) return;
  CHECK(shared_time(0x38) == expected && shared_time(0x80) == expected);
}

static void test_clocks(void) {
  restart();
  set_vt(0);
  check_clocks(EPOCH);
  map_shared();
  check_clocks(EPOCH);
  /* Around whole seconds, and far along: the two ways never differ. */
  static const uint64_t k_seconds[] = {1, 2, 59, 3600, 86400, 1000000};
  for (uint32_t i = 0; i < 6; i++) {
    const uint64_t at = k_seconds[i] * CYCLES_PER_SECOND;
    set_vt(at - 1);
    check_clocks(EPOCH + (int64_t)k_seconds[i] - 1);
    set_vt(at);
    check_clocks(EPOCH + (int64_t)k_seconds[i]);
    Context point;
    const Message m = {.command = 0};
    Fixture_Libnx_Response view;
    CHECK(vi_command(g_steady, &m, &point.seconds, 6, &view) == 0);
    CHECK(point.seconds == (int64_t)k_seconds[i]);
  }
  uint8_t flag = 0;
  read_object(0xC8, &flag, 1);
  CHECK(flag == 1);

  /* The mapping is the guest's to read only, and every handle is the same. */
  CHECK(!error_is_ok(vmm_write_block(emu.vmm, g_shared, "x", 1)));
  uint32_t again = 0;
  CHECK(get_event(g_time, 20, NULL, 0, &again) == 0);
  CHECK(shared_memory_pool_get(&emu.hle.shared_memory, 1) == NULL);
}

static void test_wall_clock(void) {
  restart();
  /* Before the memory exists. */
  set_vt(5 * CYCLES_PER_SECOND);
  emulator_set_wall_clock(&emu, 1700000000);
  check_clocks(1700000000);
  map_shared();
  check_clocks(1700000000);
  /* After: the copy in use is never the one written. */
  set_vt(9 * CYCLES_PER_SECOND);
  check_clocks(1700000004);
  for (uint32_t i = 0; i < 3; i++) {
    static const uint32_t k_clocks[2] = {0x38, 0x80};
    Context before[2], after[2];
    uint32_t counters[2];
    for (uint32_t c = 0; c < 2; c++) {
      counters[c] = read_u32(g_shared + k_clocks[c]);
      read_object(k_clocks[c], &before[c], sizeof before[c]);
    }
    emulator_set_wall_clock(&emu, 1800000000 + i);
    for (uint32_t c = 0; c < 2; c++) {
      CHECK(read_u32(g_shared + k_clocks[c]) == counters[c] + 1);
      read_guest(g_shared + k_clocks[c] + 8 + (counters[c] & 1) * sizeof(Context), &after[c],
                 sizeof after[c]);
      CHECK(memcmp(&before[c], &after[c], sizeof(Context)) == 0);
    }
    check_clocks(1800000000 + i);
  }
  emulator_set_wall_clock(&emu, 1000000000); /* backwards */
  check_clocks(1000000000);

  /* The command's context is the memory's. */
  Context from_command, from_memory;
  const Message m = {.command = 2};
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_user, &m, &from_command, sizeof(Context) / 4, &view) == 0);
  read_object(0x38, &from_memory, sizeof from_memory);
  CHECK(memcmp(&from_command, &from_memory, sizeof(Context)) == 0 && from_command.seconds == 9);

  /* The next program starts at the default again; none, no effect. */
  restart();
  set_vt(0);
  map_shared();
  check_clocks(EPOCH);
  emulator_unload_program(&emu);
  emulator_set_wall_clock(&emu, 5);
  emulator_set_wall_clock(NULL, 5);
  restart();
  set_vt(0);
  check_clocks(EPOCH);
}

static void test_other_commands(void) {
  restart();
  const Message ask[2] = {{.command = 100}, {.command = 200}};
  Fixture_Libnx_Response view;
  for (uint32_t i = 0; i < 2; i++) {
    uint32_t out = 0;
    CHECK(vi_command(g_time, &ask[i], &out, 1, &view) == 0 && (out & 0xFF) == 1);
  }
  const int64_t now = 1;
  CHECK(vi_simple(g_user, 1, &now, 8) == NO_CAPABILITY);
  CHECK(vi_simple(g_zone, 1, "Europe/Rome", 12) == NO_CAPABILITY);
  check_clocks(command_time(g_user));
  uint32_t offset[2] = {1, 1};
  const Message internal = {.command = 200};
  CHECK(vi_command(g_steady, &internal, offset, 2, &view) == 0 && offset[0] == 0 && offset[1] == 0);
  CHECK(vi_simple(g_zone, 4, NULL, 0) == NOT_IMPLEMENTED);   /* LoadTimeZoneRule */
  CHECK(vi_simple(g_zone, 100, NULL, 0) == NOT_IMPLEMENTED); /* ToCalendarTime */
  CHECK(vi_simple(g_zone, 201, NULL, 0) == NOT_IMPLEMENTED); /* ToPosixTime */
  uint32_t none = 0;
  CHECK(find_service("time:s", &none) != 0 && find_service("time:a", &none) != 0);
}

static void test_zone(void) {
  restart();
  Fixture_Libnx_Response view;
  char name[0x24];
  const Message get_name = {.command = 0};
  CHECK(vi_command(g_zone, &get_name, name, 9, &view) == 0 && strcmp(name, "UTC") == 0);
  for (uint32_t i = 3; i < 0x24; i++) CHECK(name[i] == 0);
  uint32_t count = 0;
  const Message total = {.command = 2};
  CHECK(vi_command(g_zone, &total, &count, 1, &view) == 0 && count == 1);
  static const struct {
    int32_t first;
    uint32_t size, count;
  } k_lists[] = {{0, 0x48, 1}, {0, 0x24, 1}, {0, 0x23, 0}, {1, 0x48, 0}, {-1, 0x48, 0}};
  for (uint32_t i = 0; i < 5; i++) {
    static const char k_junk[0x24] = "junk";
    write_guest(WINDOW_GVA, k_junk, sizeof k_junk);
    const Message list = {.command = 3, .data = &k_lists[i].first, .data_size = 4, .out_count = 1,
                          .out = {{WINDOW_GVA, k_lists[i].size}}};
    CHECK(vi_command(g_zone, &list, &count, 1, &view) == 0 && count == k_lists[i].count);
    read_guest(WINDOW_GVA, name, sizeof name);
    CHECK(strcmp(name, count ? "UTC" : "junk") == 0);
  }

  /* 2024-02-29 12:34:56, a Thursday, day 59. */
  const int64_t moment = 1709210096ll;
  const Message to_calendar = {.command = 101, .data = &moment, .data_size = 8};
  uint8_t calendar[0x20];
  CHECK(vi_command(g_zone, &to_calendar, calendar, 8, &view) == 0);
  static const uint8_t k_calendar[0x20] = {0xE8, 0x07, 2, 29, 12, 34, 56, 0, 4, 0, 0, 0,
                                           59,   0,    0, 0,  'U', 'T', 'C'};
  CHECK(memcmp(calendar, k_calendar, sizeof calendar) == 0);
  const Message to_posix = {.command = 202, .data = calendar, .data_size = 8, .out_count = 1,
                            .out = {{WINDOW_GVA, 16}}, .as_pointers = true};
  CHECK(vi_command(g_zone, &to_posix, &count, 1, &view) == 0 && count == 1);
  int64_t back = 0;
  read_guest(WINDOW_GVA, &back, 8);
  CHECK(back == moment);

  const int64_t far = INT64_MAX;
  const Message too_far = {.command = 101, .data = &far, .data_size = 8};
  CHECK(vi_command(g_zone, &too_far, NULL, 0, &view) == OUT_OF_RANGE);
  calendar[2] = 13;
  CHECK(vi_command(g_zone, &to_posix, NULL, 0, &view) == OUT_OF_RANGE);
  const Message empty = {.command = 101, .no_slack = true};
  CHECK(vi_command(g_zone, &empty, NULL, 0, &view) == CMIF_INVALID_REQUEST);
}

/* Expected values from Python's datetime. The ll matters: MSVC types a plain
 * 2203977600 as unsigned long, and its negative wraps. */
static void test_calendar_table(void) {
  static const struct {
    int64_t seconds;
    Time_Calendar at;
    uint32_t weekday, yearday;
  } k_rows[] = {
      {0, {1970, 1, 1, 0, 0, 0, 0}, 4, 0},
      {-1, {1969, 12, 31, 23, 59, 59, 0}, 3, 364},
      {-86400, {1969, 12, 31, 0, 0, 0, 0}, 3, 364},
      {951782400, {2000, 2, 29, 0, 0, 0, 0}, 2, 59},
      {978307199, {2000, 12, 31, 23, 59, 59, 0}, 0, 365},
      {-2203977600ll, {1900, 2, 28, 0, 0, 0, 0}, 3, 58},
      {-2203891200ll, {1900, 3, 1, 0, 0, 0, 0}, 4, 59},
      {4107542399ll, {2100, 2, 28, 23, 59, 59, 0}, 0, 58},
      {4107542400ll, {2100, 3, 1, 0, 0, 0, 0}, 1, 59},
      {1735689599ll, {2024, 12, 31, 23, 59, 59, 0}, 2, 365},
      {1735689600ll, {2025, 1, 1, 0, 0, 0, 0}, 3, 0},
      {13574563200ll, {2400, 2, 29, 0, 0, 0, 0}, 2, 59},
      {-14826672000ll, {1500, 3, 1, 0, 0, 0, 0}, 4, 59},
      {-62135596800ll, {1, 1, 1, 0, 0, 0, 0}, 1, 0},
      {253402300799ll, {9999, 12, 31, 23, 59, 59, 0}, 5, 364},
  };
  for (uint32_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
    Time_Calendar at;
    Time_Calendar_Info info;
    int64_t back = 0;
    CHECK(time_to_calendar(k_rows[i].seconds, &at, &info));
    CHECK(memcmp(&at, &k_rows[i].at, sizeof at) == 0);
    CHECK(info.weekday == k_rows[i].weekday && info.yearday == k_rows[i].yearday);
    CHECK(strcmp(info.zone_name, "UTC") == 0 && info.is_dst == 0 && info.utc_offset == 0);
    CHECK(time_to_posix(&at, &back) && back == k_rows[i].seconds);
  }
  Time_Calendar at;
  Time_Calendar_Info info;
  static const int64_t k_outside[] = {-62135596801ll, 253402300800ll, INT64_MIN, INT64_MAX};
  for (uint32_t i = 0; i < 4; i++) CHECK(!time_to_calendar(k_outside[i], &at, &info));

  static const Time_Calendar k_bad[] = {
      {0, 1, 1, 0, 0, 0, 0},      {10000, 1, 1, 0, 0, 0, 0},  {2024, 0, 1, 0, 0, 0, 0},
      {2024, 13, 1, 0, 0, 0, 0},  {2024, 1, 0, 0, 0, 0, 0},   {2024, 1, 32, 0, 0, 0, 0},
      {2023, 2, 29, 0, 0, 0, 0},  {1900, 2, 29, 0, 0, 0, 0},  {2024, 2, 30, 0, 0, 0, 0},
      {2024, 4, 31, 0, 0, 0, 0},  {1500, 2, 29, 0, 0, 0, 0},   {2024, 1, 1, 24, 0, 0, 0},  {2024, 1, 1, 0, 60, 0, 0},
      {2024, 1, 1, 0, 0, 60, 0},
  };
  for (uint32_t i = 0; i < sizeof k_bad / sizeof k_bad[0]; i++) {
    int64_t untouched = 42;
    CHECK(!time_to_posix(&k_bad[i], &untouched) && untouched == 42);
  }
}

/* Every day from 1900 to 2100, against a calendar counted by hand. */
static void test_every_day(void) {
  int64_t seconds = -2208988800ll; /* 1900-01-01, a Monday */
  uint32_t weekday = 1;
  for (uint32_t year = 1900; year <= 2100; year++) {
    const bool leap = (year % 4 == 0 && year != 1900 && year != 2100);
    uint32_t yearday = 0;
    for (uint32_t month = 1; month <= 12; month++) {
      const uint32_t days = month == 2 ? (leap ? 29 : 28)
                            : (month == 4 || month == 6 || month == 9 || month == 11) ? 30 : 31;
      for (uint32_t day = 1; day <= days; day++) {
        Time_Calendar at;
        Time_Calendar_Info info;
        int64_t back = 0;
        CHECK(time_to_calendar(seconds, &at, &info));
        CHECK(at.year == year && at.month == month && at.day == day);
        CHECK(info.weekday == weekday && info.yearday == yearday);
        CHECK(time_to_posix(&at, &back) && back == seconds);
        seconds += 86400;
        weekday = (weekday + 1) % 7;
        yearday++;
      }
    }
  }
}

int main(void) {
  test_calendar_table();
  test_every_day();
  CHECK_OK(emulator_create(&emu));
  test_clocks();
  test_wall_clock();
  test_other_commands();
  test_zone();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
