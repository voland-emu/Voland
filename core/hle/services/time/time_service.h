/**
 * time:u: clocks and calendar (DESIGN.md §12, item 11). All of it runs on
 * virtual time (§7), so a program's clocks agree with its tick counter and
 * deterministic runs repeat exactly.
 *
 * Interfaces: IStaticService (time:u), ISystemClock, ISteadyClock and
 * ITimeZoneService. time:a, time:s, time:r and time:su are for system
 * programs and are not registered.
 *
 * Clocks. The steady clock counts virtual seconds from program load. The
 * user, network and local clocks are that plus one offset, set from the
 * host's wall clock: the core never reads a clock itself (§3). Without a
 * wall clock they start at TIME_DEFAULT_EPOCH, so tests and the CLI are
 * repeatable. time_service_set_wall_clock may come again, and does after a
 * host pause, which virtual time does not count: the clocks jump ahead, as
 * after a console's sleep. The network clock counts as synchronized.
 *
 * Shared memory. From 6.0 on libnx reads the clocks from it and calls no
 * command. Each object is a counter and two copies: a write fills the copy
 * the counter does not select, then advances the counter.
 *
 * Time zone. "UTC" only. The commands that load or take a zone rule are
 * NotImplemented until tzdb data is shipped and parsed; the "my rule" forms
 * use UTC. Unknown commands are NotImplemented and logged (§12).
 */
#ifndef SWITCH_HLE_SERVICES_TIME_TIME_SERVICE_H
#define SWITCH_HLE_SERVICES_TIME_TIME_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/result.h"
#include "hle/hle.h"
#include "hle/services/sm/sm.h"

/* time:u */
#define TIME_CMD_GET_STANDARD_USER_SYSTEM_CLOCK ((uint32_t)0)
#define TIME_CMD_GET_STANDARD_NETWORK_SYSTEM_CLOCK ((uint32_t)1)
#define TIME_CMD_GET_STANDARD_STEADY_CLOCK ((uint32_t)2)
#define TIME_CMD_GET_TIME_ZONE_SERVICE ((uint32_t)3)
#define TIME_CMD_GET_STANDARD_LOCAL_SYSTEM_CLOCK ((uint32_t)4)
#define TIME_CMD_GET_SHARED_MEMORY_NATIVE_HANDLE ((uint32_t)20)
#define TIME_CMD_IS_USER_CLOCK_AUTOMATIC_CORRECTION_ENABLED ((uint32_t)100) /* true */
#define TIME_CMD_IS_NETWORK_CLOCK_ACCURACY_SUFFICIENT ((uint32_t)200)       /* true */

/* ISystemClock */
#define TIME_CMD_GET_CURRENT_TIME ((uint32_t)0)
#define TIME_CMD_SET_CURRENT_TIME ((uint32_t)1) /* TIME_RESULT_NO_CAPABILITY */
#define TIME_CMD_GET_SYSTEM_CLOCK_CONTEXT ((uint32_t)2)

/* ISteadyClock */
#define TIME_CMD_GET_CURRENT_TIME_POINT ((uint32_t)0)
#define TIME_CMD_GET_INTERNAL_OFFSET ((uint32_t)200) /* 0 */

/* ITimeZoneService */
#define TIME_CMD_GET_DEVICE_LOCATION_NAME ((uint32_t)0)
#define TIME_CMD_SET_DEVICE_LOCATION_NAME ((uint32_t)1) /* TIME_RESULT_NO_CAPABILITY */
#define TIME_CMD_GET_TOTAL_LOCATION_NAME_COUNT ((uint32_t)2)
#define TIME_CMD_LOAD_LOCATION_NAME_LIST ((uint32_t)3)
#define TIME_CMD_TO_CALENDAR_TIME_WITH_MY_RULE ((uint32_t)101)
#define TIME_CMD_TO_POSIX_TIME_WITH_MY_RULE ((uint32_t)202)

/* Module 116. NO_CAPABILITY for a program that may not set clocks is what
 * its name says; that time:u gives it is not confirmed on hardware. */
#define TIME_RESULT_NO_CAPABILITY HLE_MAKE_RESULT(116, 1)   /* 0x274 */
#define TIME_RESULT_OUT_OF_RANGE HLE_MAKE_RESULT(116, 902)  /* 0x70C74 */

#define TIME_LOCATION_NAME_BYTES 0x24u
#define TIME_LOCATION_NAME "UTC"
#define TIME_DEFAULT_EPOCH ((int64_t)1577836800) /* 2020-01-01 00:00:00 UTC */
#define TIME_POINTER_BUFFER_BYTES ((uint16_t)0)
#define TIME_SHARED_MEMORY_BYTES ((uint64_t)0x1000)

typedef struct Time_Uuid {
  uint8_t bytes[16];
} Time_Uuid;

typedef struct Time_Steady_Point {
  int64_t seconds;
  Time_Uuid source_id; /* a fixed nonzero id: one clock, never replaced */
} Time_Steady_Point;

typedef struct Time_Clock_Context {
  int64_t offset; /* POSIX seconds = offset + steady seconds */
  Time_Steady_Point timestamp;
} Time_Clock_Context;

typedef struct Time_Calendar {
  uint16_t year;
  uint8_t month; /* 1 to 12 */
  uint8_t day;   /* 1 to 31 */
  uint8_t hour, minute, second;
  uint8_t padding;
} Time_Calendar;

typedef struct Time_Calendar_Info {
  uint32_t weekday; /* 0 is Sunday */
  uint32_t yearday; /* from 0 */
  char zone_name[8];
  uint32_t is_dst;
  int32_t utc_offset; /* seconds */
} Time_Calendar_Info;

/* The shared memory. The reader uses copies[counter & 1]. */
typedef struct Time_Shared_Steady {
  uint32_t counter;
  uint32_t padding;
  struct {
    int64_t base_nanoseconds; /* steady time = this + the tick counter */
    Time_Uuid source_id;
  } copies[2];
} Time_Shared_Steady;

typedef struct Time_Shared_Context {
  uint32_t counter;
  uint32_t padding;
  Time_Clock_Context copies[2];
} Time_Shared_Context;

typedef struct Time_Shared_Flag {
  uint32_t counter;
  uint32_t padding;
  uint8_t copies[2];
} Time_Shared_Flag;

typedef struct Time_Shared_Memory {
  Time_Shared_Steady steady;
  Time_Shared_Context local_context; /* also the user clock's */
  Time_Shared_Context network_context;
  Time_Shared_Flag automatic_correction;
} Time_Shared_Memory;

_Static_assert(sizeof(Time_Steady_Point) == 0x18, "steady points are wire format");
_Static_assert(sizeof(Time_Clock_Context) == 0x20, "clock contexts are wire format");
_Static_assert(sizeof(Time_Calendar) == 8, "calendar times are wire format");
_Static_assert(sizeof(Time_Calendar_Info) == 0x18, "calendar infos are wire format");
_Static_assert(offsetof(Time_Shared_Memory, local_context) == 0x38, "wire format");
_Static_assert(offsetof(Time_Shared_Memory, network_context) == 0x80, "wire format");
_Static_assert(offsetof(Time_Shared_Memory, automatic_correction) == 0xC8, "wire format");

typedef struct Time_Context {
  HLE_Context *hle;         /* its scheduler is the clock */
  uint32_t shared_memory;   /* Shared_Memory_Pool slot; SHARED_MEMORY_NO_SLOT
                             * until the guest asks for it */
  Time_Clock_Context clock; /* all three system clocks; its timestamp is when
                             * the wall clock was last set */
} Time_Context;

/* `hle` must outlive the context. */
void time_service_init(Time_Context *time, HLE_Context *hle);
/* Back to its state after init, TIME_DEFAULT_EPOCH included. On program
 * unload, before hle_reset_process_state. */
void time_service_reset(Time_Context *time);
/* Registers time:u. sm_register_service's errors. */
Error time_service_register(Time_Context *time, SM_Context *sm);

/* It is `posix_seconds` now, at virtual time `now`. Updates the shared
 * memory too. */
void time_service_set_wall_clock(Time_Context *time, int64_t posix_seconds, uint64_t now);

/* UTC calendar conversions, proleptic Gregorian. to_calendar: false outside
 * years 1 to 9999. to_posix: false unless every field is in range (a second
 * of 60 is not). */
bool time_to_calendar(int64_t posix_seconds, Time_Calendar *out, Time_Calendar_Info *out_info);
bool time_to_posix(const Time_Calendar *calendar, int64_t *out_seconds);

extern const Service_Interface time_static_interface;
/* Also the network and local clocks: one offset, so one clock. */
extern const Service_Interface time_system_clock_interface;
extern const Service_Interface time_steady_clock_interface;
extern const Service_Interface time_zone_interface;

#endif /* SWITCH_HLE_SERVICES_TIME_TIME_SERVICE_H */
