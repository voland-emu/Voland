#include "hle/services/time/time_service.h"

#include <stdatomic.h>
#include <string.h>

#include "common/assert.h"
#include "common/virtual_time.h"
#include "hle/kernel/scheduler.h"
#include "hle/services/service_handles.h"

#define SECONDS_PER_MINUTE 60
#define SECONDS_PER_HOUR 3600
#define SECONDS_PER_DAY 86400
#define DAYS_PER_YEAR 365
#define DAYS_PER_4_YEARS 1461
#define DAYS_PER_100_YEARS 36524
#define DAYS_PER_400_YEARS 146097
#define DAYS_PER_WEEK 7
/* From 0001-01-01, a Monday, to 1970-01-01 and to 10000-01-01. */
#define DAYS_TO_1970 719162
#define DAYS_TO_10000 3652059
#define MAX_YEAR 9999

/* Any fixed value will do. */
static const Time_Uuid k_source_id = {
    {0x56, 0x6F, 0x6C, 0x61, 0x6E, 0x64, 0x40, 0x01, 0x80, 0x01, 0, 0, 0, 0, 0, 1}};

/* ------------------------------------------------------------------ */
/* Clocks.                                                             */
/* ------------------------------------------------------------------ */

/* From the tick counter, not from cycles: a program works the same seconds
 * out from its own counter and the shared memory. */
static int64_t steady_seconds(uint64_t now) {
  return (int64_t)(vt_cycles_to_counter(now) / VT_COUNTER_HZ);
}

static int64_t steady_now(const Time_Context *time) {
  return steady_seconds(scheduler_now(time->hle->scheduler));
}

static Time_Clock_Context clock_set_to(int64_t posix_seconds, int64_t steady) {
  return (Time_Clock_Context){.offset = posix_seconds - steady,
                              .timestamp = {.seconds = steady, .source_id = k_source_id}};
}

void time_service_init(Time_Context *time, HLE_Context *hle) {
  time->hle = hle;
  time->shared_memory = SHARED_MEMORY_NO_SLOT;
  time->clock = clock_set_to(TIME_DEFAULT_EPOCH, 0);
}

void time_service_reset(Time_Context *time) { time_service_init(time, time->hle); }

Error time_service_register(Time_Context *time, SM_Context *sm) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = "time:u";
  return sm_register_service(sm, k_name, &time_static_interface, time);
}

/* ------------------------------------------------------------------ */
/* Shared memory.                                                      */
/* ------------------------------------------------------------------ */

/* Fills the copy no reader is using, then turns readers to it. */
static void publish(uint32_t *counter, void *copies, const void *value, size_t size) {
  const uint32_t next = *counter + 1u;
  memcpy((uint8_t *)copies + (next & 1u) * size, value, size);
  atomic_store_explicit((_Atomic uint32_t *)counter, next, memory_order_release);
}

static void publish_clock(const Time_Context *time) {
  Time_Shared_Memory *shared =
      (Time_Shared_Memory *)(void *)service_shared_memory_bytes(time->hle, time->shared_memory);
  if (!shared) return;
  publish(&shared->local_context.counter, shared->local_context.copies, &time->clock,
          sizeof time->clock);
  publish(&shared->network_context.counter, shared->network_context.copies, &time->clock,
          sizeof time->clock);
}

static Error create_shared_memory(Time_Context *time) {
  const Error err = service_shared_memory_create(time->hle, TIME_SHARED_MEMORY_BYTES, VMM_PERM_R,
                                                 &time->shared_memory);
  if (!error_is_ok(err)) return err;
  Time_Shared_Memory *shared =
      (Time_Shared_Memory *)(void *)service_shared_memory_bytes(time->hle, time->shared_memory);
  for (uint32_t i = 0; i < 2; i++) shared->steady.copies[i].source_id = k_source_id;
  const uint8_t enabled = 1;
  publish(&shared->automatic_correction.counter, shared->automatic_correction.copies, &enabled,
          sizeof enabled);
  publish_clock(time);
  return OK;
}

void time_service_set_wall_clock(Time_Context *time, int64_t posix_seconds, uint64_t now) {
  time->clock = clock_set_to(posix_seconds, steady_seconds(now));
  publish_clock(time);
}

/* ------------------------------------------------------------------ */
/* Calendar.                                                           */
/* ------------------------------------------------------------------ */

static bool is_leap_year(int32_t year) {
  return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static int32_t days_in_month(int32_t year, int32_t month) {
  static const uint8_t k_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  return k_days[month - 1] + (month == 2 && is_leap_year(year) ? 1 : 0);
}

/* Days from 0001-01-01 to the first of `year`. */
static int64_t days_before_year(int32_t year) {
  const int64_t past = year - 1;
  return past * DAYS_PER_YEAR + past / 4 - past / 100 + past / 400;
}

/* The year that day (from 0001-01-01) lies in. */
static int32_t year_of_day(int64_t day) {
  const int64_t in_400 = day % DAYS_PER_400_YEARS;
  /* The last day of a 400 or 4 year span would count as a year of its own. */
  const int64_t centuries = in_400 / DAYS_PER_100_YEARS < 4 ? in_400 / DAYS_PER_100_YEARS : 3;
  const int64_t in_100 = in_400 - centuries * DAYS_PER_100_YEARS;
  const int64_t in_4 = in_100 % DAYS_PER_4_YEARS;
  const int64_t years = in_4 / DAYS_PER_YEAR < 4 ? in_4 / DAYS_PER_YEAR : 3;
  return (int32_t)(day / DAYS_PER_400_YEARS * 400 + centuries * 100 +
                   in_100 / DAYS_PER_4_YEARS * 4 + years + 1);
}

bool time_to_calendar(int64_t posix_seconds, Time_Calendar *out, Time_Calendar_Info *out_info) {
  int64_t day = posix_seconds / SECONDS_PER_DAY;
  int64_t second = posix_seconds % SECONDS_PER_DAY;
  if (second < 0) {
    second += SECONDS_PER_DAY;
    day--;
  }
  if (day < -DAYS_TO_1970 || day >= DAYS_TO_10000 - DAYS_TO_1970) return false;
  day += DAYS_TO_1970;
  const int32_t year = year_of_day(day);
  const int32_t yearday = (int32_t)(day - days_before_year(year));
  int32_t month = 1;
  int32_t month_day = yearday;
  while (month_day >= days_in_month(year, month)) month_day -= days_in_month(year, month++);

  *out = (Time_Calendar){
      .year = (uint16_t)year,
      .month = (uint8_t)month,
      .day = (uint8_t)(month_day + 1),
      .hour = (uint8_t)(second / SECONDS_PER_HOUR),
      .minute = (uint8_t)(second % SECONDS_PER_HOUR / SECONDS_PER_MINUTE),
      .second = (uint8_t)(second % SECONDS_PER_MINUTE),
  };
  *out_info = (Time_Calendar_Info){
      .weekday = (uint32_t)((day + 1) % DAYS_PER_WEEK),
      .yearday = (uint32_t)yearday,
      .zone_name = TIME_LOCATION_NAME,
  };
  return true;
}

bool time_to_posix(const Time_Calendar *calendar, int64_t *out_seconds) {
  if (calendar->year < 1 || calendar->year > MAX_YEAR || calendar->month < 1 ||
      calendar->month > 12 || calendar->day < 1 ||
      calendar->day > days_in_month(calendar->year, calendar->month) || calendar->hour > 23 ||
      calendar->minute > 59 || calendar->second > 59) {
    return false;
  }
  int64_t day = days_before_year(calendar->year) - DAYS_TO_1970 + calendar->day - 1;
  for (int32_t month = 1; month < calendar->month; month++) {
    day += days_in_month(calendar->year, month);
  }
  *out_seconds = day * SECONDS_PER_DAY + calendar->hour * SECONDS_PER_HOUR +
                 calendar->minute * SECONDS_PER_MINUTE + calendar->second;
  return true;
}

/* ------------------------------------------------------------------ */
/* Commands.                                                           */
/* ------------------------------------------------------------------ */

static HLE_Service_Result respond(IPC_Response *res, const void *data, uint32_t size) {
  const bool set = ipc_response_set_data(res, data, size);
  SWITCH_ASSERT_ALWAYS(set, "time: a response payload did not fit");
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result respond_object(IPC_Response *res, const Service_Interface *interface,
                                         const Service_Object *self) {
  const bool added = ipc_response_add_object(res, (Service_Object){interface, self->instance});
  SWITCH_ASSERT_ALWAYS(added, "time: one object did not fit a response");
  return HLE_RESULT_SUCCESS;
}

/* The request's payload, which may be longer. */
static bool read_arguments(const IPC_Request *req, void *out, uint32_t size) {
  if (req->data_size < size) return false;
  memcpy(out, req->data, size);
  return true;
}

static HLE_Service_Result cmd_get_system_clock(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)req;
  return respond_object(res, &time_system_clock_interface, self);
}

static HLE_Service_Result cmd_get_steady_clock(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)req;
  return respond_object(res, &time_steady_clock_interface, self);
}

static HLE_Service_Result cmd_get_time_zone_service(Service_Object *self, const IPC_Request *req,
                                                    IPC_Response *res) {
  (void)req;
  return respond_object(res, &time_zone_interface, self);
}

static HLE_Service_Result cmd_get_shared_memory(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  (void)req;
  Time_Context *time = self->instance;
  if (time->shared_memory == SHARED_MEMORY_NO_SLOT && !error_is_ok(create_shared_memory(time))) {
    return HLE_RESULT_OUT_OF_MEMORY;
  }
  return service_shared_memory_respond(time->hle, time->shared_memory, res);
}

static HLE_Service_Result cmd_answer_true(Service_Object *self, const IPC_Request *req,
                                          IPC_Response *res) {
  (void)self;
  (void)req;
  const uint8_t value = 1;
  return respond(res, &value, sizeof value);
}

static HLE_Service_Result cmd_no_capability(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  return TIME_RESULT_NO_CAPABILITY;
}

static HLE_Service_Result cmd_get_current_time(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)req;
  const Time_Context *time = self->instance;
  const int64_t posix_seconds = time->clock.offset + steady_now(time);
  return respond(res, &posix_seconds, sizeof posix_seconds);
}

static HLE_Service_Result cmd_get_clock_context(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  (void)req;
  const Time_Context *time = self->instance;
  return respond(res, &time->clock, sizeof time->clock);
}

static HLE_Service_Result cmd_get_time_point(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  (void)req;
  const Time_Steady_Point point = {.seconds = steady_now(self->instance),
                                   .source_id = k_source_id};
  return respond(res, &point, sizeof point);
}

static HLE_Service_Result cmd_get_internal_offset(Service_Object *self, const IPC_Request *req,
                                                  IPC_Response *res) {
  (void)self;
  (void)req;
  const int64_t offset = 0;
  return respond(res, &offset, sizeof offset);
}

static const char k_location_name[TIME_LOCATION_NAME_BYTES] = TIME_LOCATION_NAME;

static HLE_Service_Result cmd_get_location_name(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  (void)self;
  (void)req;
  return respond(res, k_location_name, sizeof k_location_name);
}

static HLE_Service_Result cmd_get_location_count(Service_Object *self, const IPC_Request *req,
                                                 IPC_Response *res) {
  (void)self;
  (void)req;
  const int32_t count = 1;
  return respond(res, &count, sizeof count);
}

static HLE_Service_Result cmd_load_location_list(Service_Object *self, const IPC_Request *req,
                                                 IPC_Response *res) {
  (void)self;
  int32_t first = 0;
  IPC_Buffer names;
  if (!read_arguments(req, &first, sizeof first) || !ipc_request_out_buffer(req, 0, &names)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  const int32_t count = first == 0 && names.size >= sizeof k_location_name ? 1 : 0;
  if (count > 0) {
    const HLE_Service_Result result =
        ipc_buffer_write(req, &names, 0, k_location_name, sizeof k_location_name);
    if (result != HLE_RESULT_SUCCESS) return result;
  }
  return respond(res, &count, sizeof count);
}

static HLE_Service_Result cmd_to_calendar_time(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)self;
  int64_t posix_seconds = 0;
  if (!read_arguments(req, &posix_seconds, sizeof posix_seconds)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  struct {
    Time_Calendar calendar;
    Time_Calendar_Info info;
  } out;
  if (!time_to_calendar(posix_seconds, &out.calendar, &out.info)) return TIME_RESULT_OUT_OF_RANGE;
  return respond(res, &out, sizeof out);
}

/* The buffer is an array because a local time can name two moments, at the
 * end of summer time. In UTC it never does. */
static HLE_Service_Result cmd_to_posix_time(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)self;
  Time_Calendar calendar;
  if (!read_arguments(req, &calendar, sizeof calendar)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  int64_t posix_seconds = 0;
  if (!time_to_posix(&calendar, &posix_seconds)) return TIME_RESULT_OUT_OF_RANGE;
  const HLE_Service_Result result =
      ipc_response_write_pointer(req, res, 0, &posix_seconds, sizeof posix_seconds);
  if (result != HLE_RESULT_SUCCESS) return result;
  const int32_t count = 1;
  return respond(res, &count, sizeof count);
}

/* ------------------------------------------------------------------ */
/* Command tables.                                                     */
/* ------------------------------------------------------------------ */

static const Service_Command k_static_commands[] = {
    {TIME_CMD_GET_STANDARD_USER_SYSTEM_CLOCK, cmd_get_system_clock, "GetStandardUserSystemClock"},
    {TIME_CMD_GET_STANDARD_NETWORK_SYSTEM_CLOCK, cmd_get_system_clock,
     "GetStandardNetworkSystemClock"},
    {TIME_CMD_GET_STANDARD_STEADY_CLOCK, cmd_get_steady_clock, "GetStandardSteadyClock"},
    {TIME_CMD_GET_TIME_ZONE_SERVICE, cmd_get_time_zone_service, "GetTimeZoneService"},
    {TIME_CMD_GET_STANDARD_LOCAL_SYSTEM_CLOCK, cmd_get_system_clock,
     "GetStandardLocalSystemClock"},
    {TIME_CMD_GET_SHARED_MEMORY_NATIVE_HANDLE, cmd_get_shared_memory,
     "GetSharedMemoryNativeHandle"},
    {TIME_CMD_IS_USER_CLOCK_AUTOMATIC_CORRECTION_ENABLED, cmd_answer_true,
     "IsStandardUserSystemClockAutomaticCorrectionEnabled"},
    {TIME_CMD_IS_NETWORK_CLOCK_ACCURACY_SUFFICIENT, cmd_answer_true,
     "IsStandardNetworkSystemClockAccuracySufficient"},
};

static const Service_Command k_system_clock_commands[] = {
    {TIME_CMD_GET_CURRENT_TIME, cmd_get_current_time, "GetCurrentTime"},
    {TIME_CMD_SET_CURRENT_TIME, cmd_no_capability, "SetCurrentTime"},
    {TIME_CMD_GET_SYSTEM_CLOCK_CONTEXT, cmd_get_clock_context, "GetSystemClockContext"},
};

static const Service_Command k_steady_clock_commands[] = {
    {TIME_CMD_GET_CURRENT_TIME_POINT, cmd_get_time_point, "GetCurrentTimePoint"},
    {TIME_CMD_GET_INTERNAL_OFFSET, cmd_get_internal_offset, "GetInternalOffset"},
};

static const Service_Command k_zone_commands[] = {
    {TIME_CMD_GET_DEVICE_LOCATION_NAME, cmd_get_location_name, "GetDeviceLocationName"},
    {TIME_CMD_SET_DEVICE_LOCATION_NAME, cmd_no_capability, "SetDeviceLocationName"},
    {TIME_CMD_GET_TOTAL_LOCATION_NAME_COUNT, cmd_get_location_count, "GetTotalLocationNameCount"},
    {TIME_CMD_LOAD_LOCATION_NAME_LIST, cmd_load_location_list, "LoadLocationNameList"},
    {TIME_CMD_TO_CALENDAR_TIME_WITH_MY_RULE, cmd_to_calendar_time, "ToCalendarTimeWithMyRule"},
    {TIME_CMD_TO_POSIX_TIME_WITH_MY_RULE, cmd_to_posix_time, "ToPosixTimeWithMyRule"},
};

#define INTERFACE(title, table)                                      \
  {.name = title,                                                    \
   .commands = table,                                                \
   .command_count = sizeof(table) / sizeof((table)[0]),              \
   .pointer_buffer_size = TIME_POINTER_BUFFER_BYTES}

const Service_Interface time_static_interface = INTERFACE("time:u", k_static_commands);
const Service_Interface time_system_clock_interface =
    INTERFACE("ISystemClock", k_system_clock_commands);
const Service_Interface time_steady_clock_interface =
    INTERFACE("ISteadyClock", k_steady_clock_commands);
const Service_Interface time_zone_interface = INTERFACE("ITimeZoneService", k_zone_commands);
