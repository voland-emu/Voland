#include "hle/services/apm/apm.h"

#include <string.h>

#include "common/assert.h"

void apm_init(APM_Context *apm) {
  for (uint32_t mode = 0; mode < APM_PERFORMANCE_MODE_COUNT; mode++) {
    apm->configuration[mode] = APM_CONFIGURATION_DEFAULT;
  }
}

void apm_reset(APM_Context *apm) { apm_init(apm); }

Error apm_register(APM_Context *apm, SM_Context *sm) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = "apm";
  return sm_register_service(sm, k_name, &apm_interface, apm);
}

static HLE_Service_Result respond_u32(IPC_Response *res, uint32_t value) {
  const bool set = ipc_response_set_data(res, &value, sizeof value);
  SWITCH_ASSERT_ALWAYS(set, "apm: a response payload did not fit");
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_open_session(Service_Object *self, const IPC_Request *req,
                                           IPC_Response *res) {
  (void)req;
  const bool added =
      ipc_response_add_object(res, (Service_Object){&apm_session_interface, self->instance});
  SWITCH_ASSERT_ALWAYS(added, "apm: one object did not fit a response");
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_performance_mode(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u32(res, APM_PERFORMANCE_MODE_NORMAL);
}

/* The mode, the first word of both session commands. */
static HLE_Service_Result read_mode(const IPC_Request *req, uint32_t *out_mode) {
  if (req->data_size < sizeof(*out_mode)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(out_mode, req->data, sizeof(*out_mode));
  return *out_mode < APM_PERFORMANCE_MODE_COUNT ? HLE_RESULT_SUCCESS
                                                : HLE_RESULT_INVALID_ENUM_VALUE;
}

static HLE_Service_Result cmd_set_configuration(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  (void)res;
  APM_Context *apm = self->instance;
  uint32_t mode = 0;
  const HLE_Service_Result result = read_mode(req, &mode);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (req->data_size < 2 * sizeof(uint32_t)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&apm->configuration[mode], req->data + sizeof(uint32_t), sizeof(uint32_t));
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_configuration(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  const APM_Context *apm = self->instance;
  uint32_t mode = 0;
  const HLE_Service_Result result = read_mode(req, &mode);
  if (result != HLE_RESULT_SUCCESS) return result;
  return respond_u32(res, apm->configuration[mode]);
}

static const Service_Command k_commands[] = {
    {APM_CMD_OPEN_SESSION, cmd_open_session, "OpenSession"},
    {APM_CMD_GET_PERFORMANCE_MODE, cmd_get_performance_mode, "GetPerformanceMode"},
};

static const Service_Command k_session_commands[] = {
    {APM_CMD_SET_PERFORMANCE_CONFIGURATION, cmd_set_configuration, "SetPerformanceConfiguration"},
    {APM_CMD_GET_PERFORMANCE_CONFIGURATION, cmd_get_configuration, "GetPerformanceConfiguration"},
};

const Service_Interface apm_interface = {
    .name = "apm",
    .commands = k_commands,
    .command_count = sizeof(k_commands) / sizeof(k_commands[0]),
};

const Service_Interface apm_session_interface = {
    .name = "apm ISession",
    .commands = k_session_commands,
    .command_count = sizeof(k_session_commands) / sizeof(k_session_commands[0]),
};
