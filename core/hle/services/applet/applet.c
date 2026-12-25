#include "hle/services/applet/applet.h"

#include <string.h>

#include "common/assert.h"
#include "common/log.h"
#include "hle/kernel/svc_thread.h"
#include "hle/services/service_handles.h"

/* ------------------------------------------------------------------ */
/* Messages.                                                           */
/* ------------------------------------------------------------------ */

static void push_message(Applet_Context *applet, Applet_Message message) {
  for (uint32_t i = 0; i < applet->message_count; i++) {
    if (applet->messages[i] == message) return;
  }
  SWITCH_ASSERT_ALWAYS(applet->message_count < APPLET_MESSAGE_KINDS,
                       "applet: more kinds of message than the queue has room for");
  applet->messages[applet->message_count++] = message;
  service_event_signal(applet->hle, applet->message_event);
}

static bool pop_message(Applet_Context *applet, uint32_t *out) {
  if (applet->message_count == 0) return false;
  *out = (uint32_t)applet->messages[0];
  applet->message_count--;
  memmove(applet->messages, applet->messages + 1,
          applet->message_count * sizeof(applet->messages[0]));
  if (applet->message_count == 0) service_event_clear(applet->hle, applet->message_event);
  return true;
}

void applet_init(Applet_Context *applet, HLE_Context *hle, VI_Context *vi) {
  memset(applet, 0, sizeof(*applet));
  applet->hle = hle;
  applet->vi = vi;
  applet->message_event = EVENT_NO_SLOT;
  applet->resolution_event = EVENT_NO_SLOT;
  applet->suspended_tick_event = EVENT_NO_SLOT;
  push_message(applet, APPLET_MESSAGE_FOCUS_STATE_CHANGED);
}

void applet_reset(Applet_Context *applet) { applet_init(applet, applet->hle, applet->vi); }

Error applet_register(Applet_Context *applet, SM_Context *sm) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = {'a', 'p', 'p', 'l', 'e', 't', 'O', 'E'};
  return sm_register_service(sm, k_name, &applet_oe_interface, applet);
}

void applet_request_exit(Applet_Context *applet) {
  push_message(applet, APPLET_MESSAGE_EXIT_REQUEST);
}

/* ------------------------------------------------------------------ */
/* Helpers.                                                            */
/* ------------------------------------------------------------------ */

static HLE_Service_Result respond(IPC_Response *res, const void *data, uint32_t size) {
  const bool set = ipc_response_set_data(res, data, size);
  SWITCH_ASSERT_ALWAYS(set, "applet: a response payload did not fit");
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result respond_u8(IPC_Response *res, uint8_t value) {
  return respond(res, &value, sizeof value);
}

static HLE_Service_Result respond_u32(IPC_Response *res, uint32_t value) {
  return respond(res, &value, sizeof value);
}

static HLE_Service_Result respond_u64(IPC_Response *res, uint64_t value) {
  return respond(res, &value, sizeof value);
}

static HLE_Service_Result respond_object(IPC_Response *res, const Service_Interface *interface,
                                         const Service_Object *self) {
  const bool added = ipc_response_add_object(res, (Service_Object){interface, self->instance});
  SWITCH_ASSERT_ALWAYS(added, "applet: one object did not fit a response");
  return HLE_RESULT_SUCCESS;
}

/* A setting with no effect (applet.h). */
static HLE_Service_Result cmd_accept_stub(Service_Object *self, const IPC_Request *req,
                                          IPC_Response *res) {
  (void)res;
  log_debug("[applet] %s command %u has no effect", self->interface->name, req->command_id);
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* appletOE and IApplicationProxy.                                     */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_open_application_proxy(Service_Object *self, const IPC_Request *req,
                                                     IPC_Response *res) {
  (void)req; /* whose proxy it is: there is one process */
  return respond_object(res, &applet_application_proxy_interface, self);
}

static HLE_Service_Result cmd_get_interface(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  const Service_Interface *interface = NULL;
  switch (req->command_id) {
    case APPLET_CMD_GET_COMMON_STATE_GETTER:
      interface = &applet_common_state_getter_interface;
      break;
    case APPLET_CMD_GET_SELF_CONTROLLER: interface = &applet_self_controller_interface; break;
    case APPLET_CMD_GET_WINDOW_CONTROLLER: interface = &applet_window_controller_interface; break;
    case APPLET_CMD_GET_AUDIO_CONTROLLER: interface = &applet_audio_controller_interface; break;
    case APPLET_CMD_GET_DISPLAY_CONTROLLER: interface = &applet_display_controller_interface; break;
    case APPLET_CMD_GET_LIBRARY_APPLET_CREATOR:
      interface = &applet_library_applet_creator_interface;
      break;
    case APPLET_CMD_GET_APPLICATION_FUNCTIONS:
      interface = &applet_application_functions_interface;
      break;
    case APPLET_CMD_GET_DEBUG_FUNCTIONS: interface = &applet_debug_functions_interface; break;
    default: SWITCH_ASSERT_ALWAYS(false, "applet: the proxy's table and this switch differ");
  }
  return respond_object(res, interface, self);
}

/* ------------------------------------------------------------------ */
/* ICommonStateGetter.                                                 */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_get_event_handle(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)req;
  Applet_Context *applet = self->instance;
  const HLE_Service_Result result = service_event_respond(applet->hle, &applet->message_event, res);
  /* The queue may have filled before the event existed. */
  if (result == HLE_RESULT_SUCCESS && applet->message_count > 0) {
    service_event_signal(applet->hle, applet->message_event);
  }
  return result;
}

static HLE_Service_Result cmd_receive_message(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  (void)req;
  uint32_t message = 0;
  if (!pop_message(self->instance, &message)) return APPLET_RESULT_NO_MESSAGES;
  return respond_u32(res, message);
}

static HLE_Service_Result cmd_get_operation_mode(Service_Object *self, const IPC_Request *req,
                                                 IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u8(res, APPLET_OPERATION_MODE_HANDHELD);
}

static HLE_Service_Result cmd_get_performance_mode(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u32(res, 0); /* Normal, as apm says */
}

static HLE_Service_Result cmd_get_boot_mode(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u8(res, 0); /* not maintenance */
}

static HLE_Service_Result cmd_get_current_focus_state(Service_Object *self, const IPC_Request *req,
                                                      IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u8(res, APPLET_FOCUS_IN_FOCUS);
}

static HLE_Service_Result cmd_get_default_display_resolution(Service_Object *self,
                                                             const IPC_Request *req,
                                                             IPC_Response *res) {
  (void)self;
  (void)req;
  const int32_t size[2] = {VI_DISPLAY_WIDTH, VI_DISPLAY_HEIGHT};
  return respond(res, size, sizeof size);
}

static HLE_Service_Result cmd_get_resolution_event(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)req;
  Applet_Context *applet = self->instance;
  return service_event_respond(applet->hle, &applet->resolution_event, res);
}

/* ------------------------------------------------------------------ */
/* ISelfController.                                                    */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_exit(Service_Object *self, const IPC_Request *req,
                                   IPC_Response *res) {
  (void)req;
  (void)res;
  const Applet_Context *applet = self->instance;
  log_info("[applet] the program exits");
  hle_svc_exit_process(applet->hle, NULL); /* takes no registers */
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_create_managed_display_layer(Service_Object *self,
                                                           const IPC_Request *req,
                                                           IPC_Response *res) {
  (void)req;
  const Applet_Context *applet = self->instance;
  uint64_t layer_id = 0;
  if (!vi_create_managed_layer(applet->vi, &layer_id)) return APPLET_RESULT_OUT_OF_LAYERS;
  return respond_u64(res, layer_id);
}

static HLE_Service_Result cmd_set_idle_time_extension(Service_Object *self, const IPC_Request *req,
                                                      IPC_Response *res) {
  (void)res;
  Applet_Context *applet = self->instance;
  if (req->data_size < sizeof(uint32_t)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&applet->idle_time_extension, req->data, sizeof(uint32_t));
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_idle_time_extension(Service_Object *self, const IPC_Request *req,
                                                      IPC_Response *res) {
  (void)req;
  return respond_u32(res, ((const Applet_Context *)self->instance)->idle_time_extension);
}

static HLE_Service_Result cmd_set_auto_sleep_disabled(Service_Object *self, const IPC_Request *req,
                                                      IPC_Response *res) {
  (void)res;
  if (req->data_size < 1) return IPC_RESULT_INVALID_CMIF_REQUEST;
  ((Applet_Context *)self->instance)->auto_sleep_disabled = (req->data[0] & 1) != 0;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_is_auto_sleep_disabled(Service_Object *self, const IPC_Request *req,
                                                     IPC_Response *res) {
  (void)req;
  return respond_u8(res, ((const Applet_Context *)self->instance)->auto_sleep_disabled);
}

static HLE_Service_Result cmd_get_suspended_tick_value(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u64(res, 0);
}

static HLE_Service_Result cmd_get_suspended_tick_event(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)req;
  Applet_Context *applet = self->instance;
  return service_event_respond(applet->hle, &applet->suspended_tick_event, res);
}

/* ------------------------------------------------------------------ */
/* IWindowController and IApplicationFunctions.                        */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_get_applet_resource_user_id(Service_Object *self,
                                                          const IPC_Request *req,
                                                          IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u64(res, APPLET_RESOURCE_USER_ID);
}

static HLE_Service_Result cmd_notify_running(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u8(res, 1);
}

/* ------------------------------------------------------------------ */
/* Command tables.                                                     */
/* ------------------------------------------------------------------ */

static const Service_Command k_oe_commands[] = {
    {APPLET_CMD_OPEN_APPLICATION_PROXY, cmd_open_application_proxy, "OpenApplicationProxy"},
};

static const Service_Command k_proxy_commands[] = {
    {APPLET_CMD_GET_COMMON_STATE_GETTER, cmd_get_interface, "GetCommonStateGetter"},
    {APPLET_CMD_GET_SELF_CONTROLLER, cmd_get_interface, "GetSelfController"},
    {APPLET_CMD_GET_WINDOW_CONTROLLER, cmd_get_interface, "GetWindowController"},
    {APPLET_CMD_GET_AUDIO_CONTROLLER, cmd_get_interface, "GetAudioController"},
    {APPLET_CMD_GET_DISPLAY_CONTROLLER, cmd_get_interface, "GetDisplayController"},
    {APPLET_CMD_GET_LIBRARY_APPLET_CREATOR, cmd_get_interface, "GetLibraryAppletCreator"},
    {APPLET_CMD_GET_APPLICATION_FUNCTIONS, cmd_get_interface, "GetApplicationFunctions"},
    {APPLET_CMD_GET_DEBUG_FUNCTIONS, cmd_get_interface, "GetDebugFunctions"},
};

static const Service_Command k_common_state_commands[] = {
    {APPLET_CMD_GET_EVENT_HANDLE, cmd_get_event_handle, "GetEventHandle"},
    {APPLET_CMD_RECEIVE_MESSAGE, cmd_receive_message, "ReceiveMessage"},
    {APPLET_CMD_GET_OPERATION_MODE, cmd_get_operation_mode, "GetOperationMode"},
    {APPLET_CMD_GET_PERFORMANCE_MODE, cmd_get_performance_mode, "GetPerformanceMode"},
    {APPLET_CMD_GET_BOOT_MODE, cmd_get_boot_mode, "GetBootMode"},
    {APPLET_CMD_GET_CURRENT_FOCUS_STATE, cmd_get_current_focus_state, "GetCurrentFocusState"},
    {APPLET_CMD_GET_DEFAULT_DISPLAY_RESOLUTION, cmd_get_default_display_resolution,
     "GetDefaultDisplayResolution"},
    {APPLET_CMD_GET_DEFAULT_DISPLAY_RESOLUTION_CHANGE_EVENT, cmd_get_resolution_event,
     "GetDefaultDisplayResolutionChangeEvent"},
    {APPLET_CMD_SET_CPU_BOOST_MODE, cmd_accept_stub, "SetCpuBoostMode"},
};

static const Service_Command k_self_commands[] = {
    {APPLET_CMD_EXIT, cmd_exit, "Exit"},
    {APPLET_CMD_LOCK_EXIT, cmd_accept_stub, "LockExit"},
    {APPLET_CMD_UNLOCK_EXIT, cmd_accept_stub, "UnlockExit"},
    {APPLET_CMD_SET_SCREEN_SHOT_PERMISSION, cmd_accept_stub, "SetScreenShotPermission"},
    {APPLET_CMD_SET_OPERATION_MODE_CHANGED_NOTIFICATION, cmd_accept_stub,
     "SetOperationModeChangedNotification"},
    {APPLET_CMD_SET_PERFORMANCE_MODE_CHANGED_NOTIFICATION, cmd_accept_stub,
     "SetPerformanceModeChangedNotification"},
    {APPLET_CMD_SET_FOCUS_HANDLING_MODE, cmd_accept_stub, "SetFocusHandlingMode"},
    {APPLET_CMD_SET_RESTART_MESSAGE_ENABLED, cmd_accept_stub, "SetRestartMessageEnabled"},
    {APPLET_CMD_SET_OUT_OF_FOCUS_SUSPENDING_ENABLED, cmd_accept_stub,
     "SetOutOfFocusSuspendingEnabled"},
    {APPLET_CMD_CREATE_MANAGED_DISPLAY_LAYER, cmd_create_managed_display_layer,
     "CreateManagedDisplayLayer"},
    {APPLET_CMD_SET_IDLE_TIME_DETECTION_EXTENSION, cmd_set_idle_time_extension,
     "SetIdleTimeDetectionExtension"},
    {APPLET_CMD_GET_IDLE_TIME_DETECTION_EXTENSION, cmd_get_idle_time_extension,
     "GetIdleTimeDetectionExtension"},
    {APPLET_CMD_REPORT_USER_IS_ACTIVE, cmd_accept_stub, "ReportUserIsActive"},
    {APPLET_CMD_SET_AUTO_SLEEP_DISABLED, cmd_set_auto_sleep_disabled, "SetAutoSleepDisabled"},
    {APPLET_CMD_IS_AUTO_SLEEP_DISABLED, cmd_is_auto_sleep_disabled, "IsAutoSleepDisabled"},
    {APPLET_CMD_GET_ACCUMULATED_SUSPENDED_TICK_VALUE, cmd_get_suspended_tick_value,
     "GetAccumulatedSuspendedTickValue"},
    {APPLET_CMD_GET_ACCUMULATED_SUSPENDED_TICK_CHANGED_EVENT, cmd_get_suspended_tick_event,
     "GetAccumulatedSuspendedTickChangedEvent"},
};

static const Service_Command k_window_commands[] = {
    {APPLET_CMD_GET_APPLET_RESOURCE_USER_ID, cmd_get_applet_resource_user_id,
     "GetAppletResourceUserId"},
    {APPLET_CMD_ACQUIRE_FOREGROUND_RIGHTS, cmd_accept_stub, "AcquireForegroundRights"},
};

static const Service_Command k_application_commands[] = {
    {APPLET_CMD_NOTIFY_RUNNING, cmd_notify_running, "NotifyRunning"},
};

#define COMMANDS(table) .commands = table, .command_count = sizeof(table) / sizeof((table)[0])

const Service_Interface applet_oe_interface = {.name = "appletOE", COMMANDS(k_oe_commands)};
const Service_Interface applet_application_proxy_interface = {.name = "IApplicationProxy",
                                                              COMMANDS(k_proxy_commands)};
const Service_Interface applet_common_state_getter_interface = {.name = "ICommonStateGetter",
                                                                COMMANDS(k_common_state_commands)};
const Service_Interface applet_self_controller_interface = {.name = "ISelfController",
                                                            COMMANDS(k_self_commands)};
const Service_Interface applet_window_controller_interface = {.name = "IWindowController",
                                                              COMMANDS(k_window_commands)};
const Service_Interface applet_application_functions_interface = {
    .name = "IApplicationFunctions", COMMANDS(k_application_commands)};
/* No commands yet: all NotImplemented. */
const Service_Interface applet_audio_controller_interface = {.name = "IAudioController"};
const Service_Interface applet_display_controller_interface = {.name = "IDisplayController"};
const Service_Interface applet_library_applet_creator_interface = {.name = "ILibraryAppletCreator"};
const Service_Interface applet_debug_functions_interface = {.name = "IDebugFunctions"};
