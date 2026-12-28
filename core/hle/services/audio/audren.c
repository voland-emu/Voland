#include "hle/services/audio/audren.h"

#include <math.h>
#include <string.h>

#include "common/assert.h"
#include "common/log.h"
#include "hle/services/audio/audio_result.h"
#include "hle/services/service_handles.h"

#define STATE_STARTED 0u
#define STATE_STOPPED 1u
#define STEREO 2u
#define MAX_PERCENT 100u
#define PAGE_BYTES ((uint64_t)0x1000)

static const char k_device_names[AUDREN_DEVICE_COUNT][AUDREN_WIRE_DEVICE_NAME_BYTES] = {
    [AUDREN_DEVICE_HEADPHONES] = "AudioStereoJackOutput",
    [AUDREN_DEVICE_SPEAKER] = "AudioBuiltInSpeakerOutput",
    [AUDREN_DEVICE_TV] = "AudioTvOutput",
};
#define ACTIVE_DEVICE AUDREN_DEVICE_SPEAKER

/* ------------------------------------------------------------------ */
/* The context, as a source of the output (audio_output.h).            */
/* ------------------------------------------------------------------ */

static bool session_plays(const Audren_Session *session) {
  return session->references > 0 && session->started;
}

static bool is_playing(const void *instance) {
  const Audren_Context *audren = instance;
  for (uint32_t i = 0; i < AUDREN_MAX_RENDERERS; i++) {
    if (session_plays(&audren->sessions[i])) return true;
  }
  return false;
}

static void render(void *instance, int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES]) {
  Audren_Context *audren = instance;
  const int32_t gain = audio_gain_from_float(audren->volumes[ACTIVE_DEVICE]);
  for (uint32_t i = 0; i < AUDREN_MAX_RENDERERS; i++) {
    Audren_Session *session = &audren->sessions[i];
    if (!session_plays(session)) continue;
    audio_renderer_render(&session->renderer, audren->hle->vmm, gain, mix);
    service_event_signal(audren->hle, session->event);
  }
}

void audren_init(Audren_Context *audren, HLE_Context *hle) {
  memset(audren, 0, sizeof(*audren));
  audren->hle = hle;
  for (uint32_t i = 0; i < AUDREN_DEVICE_COUNT; i++) audren->volumes[i] = 1.0f;
  for (uint32_t i = 0; i < AUDREN_DEVICE_EVENT_COUNT; i++) {
    audren->device_events[i] = EVENT_NO_SLOT;
  }
}

void audren_reset(Audren_Context *audren) { audren_init(audren, audren->hle); }

Error audren_register(Audren_Context *audren, SM_Context *sm, Audio_Output *output) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = {'a', 'u', 'd', 'r', 'e', 'n', ':', 'u'};
  const Error err = audio_output_add_source(
      output, (Audio_Source){.is_playing = is_playing, .render = render, .instance = audren});
  if (!error_is_ok(err)) return err;
  return sm_register_service(sm, k_name, &audren_manager_interface, audren);
}

/* ------------------------------------------------------------------ */
/* Sessions.                                                           */
/* ------------------------------------------------------------------ */

static Audren_Session *session_create(Audren_Context *audren, const Audren_Parameter *config) {
  for (uint32_t i = 0; i < AUDREN_MAX_RENDERERS; i++) {
    Audren_Session *session = &audren->sessions[i];
    if (session->references > 0) continue;
    session->owner = audren;
    session->references = 1;
    session->started = false;
    session->event = EVENT_NO_SLOT;
    session->time_limit_percent = AUDREN_DEFAULT_TIME_LIMIT_PERCENT;
    session->voice_drop_parameter = 1.0f;
    audio_renderer_init(&session->renderer, config);
    return session;
  }
  log_warn("[audren] all %u renderers are open", AUDREN_MAX_RENDERERS);
  return NULL;
}

static void session_retain(void *instance) {
  Audren_Session *session = instance;
  session->references++;
}

static void session_release(void *instance) {
  Audren_Session *session = instance;
  /* 0 after audren_reset, which forgets the objects the guest still held. */
  if (session->references == 0 || --session->references > 0) return;
  if (session->event != EVENT_NO_SLOT) service_event_destroy(session->owner->hle, session->event);
  session->event = EVENT_NO_SLOT;
  session->started = false;
}

/* ------------------------------------------------------------------ */
/* Helpers.                                                            */
/* ------------------------------------------------------------------ */

static HLE_Service_Result respond(IPC_Response *res, const void *data, uint32_t size) {
  const bool set = ipc_response_set_data(res, data, size);
  SWITCH_ASSERT_ALWAYS(set, "audren: a response payload did not fit");
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result respond_u32(IPC_Response *res, uint32_t value) {
  return respond(res, &value, sizeof value);
}

static HLE_Service_Result respond_object(IPC_Response *res, Service_Object object) {
  const bool added = ipc_response_add_object(res, object);
  SWITCH_ASSERT_ALWAYS(added, "audren: one object did not fit a response");
  return HLE_RESULT_SUCCESS;
}

static bool take(const IPC_Request *req, void *out, uint32_t size) {
  if (req->data_size < size) return false;
  memcpy(out, req->data, size);
  return true;
}

/* A command's first buffer: a pair of descriptors in the Auto forms, a mapped
 * buffer alone in the older ones. */
static bool in_buffer(const IPC_Request *req, IPC_Buffer *out) {
  return ipc_request_in_auto(req, 0, 0, out) || ipc_request_in_buffer(req, 0, out);
}

static HLE_Service_Result write_out(const IPC_Request *req, IPC_Response *res, const void *data,
                                    uint32_t size) {
  IPC_Buffer pointer;
  if (ipc_request_out_pointer(req, 0, &pointer)) {
    return ipc_response_write_auto(req, res, 0, 0, data, size);
  }
  IPC_Buffer mapped;
  if (!ipc_request_out_buffer(req, 0, &mapped)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  return ipc_buffer_write(req, &mapped, 0, data, size);
}

/* ------------------------------------------------------------------ */
/* IAudioRendererManager.                                              */
/* ------------------------------------------------------------------ */

static uint64_t work_buffer_size(const Audren_Parameter *config) {
  const uint64_t size =
      AUDREN_WORK_BUFFER_BASE_BYTES + config->voice_count * AUDREN_WORK_BUFFER_VOICE_BYTES;
  return (size + PAGE_BYTES - 1u) / PAGE_BYTES * PAGE_BYTES;
}

static HLE_Service_Result cmd_get_work_buffer_size(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)self;
  Audren_Parameter config;
  if (!take(req, &config, sizeof config)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  const HLE_Service_Result result = audio_renderer_check(&config);
  if (result != HLE_RESULT_SUCCESS) return result;
  const uint64_t size = work_buffer_size(&config);
  return respond(res, &size, sizeof size);
}

typedef struct Open_In {
  Audren_Parameter config;
  uint32_t padding;
  uint64_t work_buffer_size;
  uint64_t applet_resource_user_id;
} Open_In;

static HLE_Service_Result cmd_open_audio_renderer(Service_Object *self, const IPC_Request *req,
                                                  IPC_Response *res) {
  Open_In in;
  if (!take(req, &in, sizeof in)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  const HLE_Service_Result result = audio_renderer_check(&in.config);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (in.work_buffer_size < work_buffer_size(&in.config)) return AUDIO_RESULT_INSUFFICIENT_BUFFER;
  Audren_Session *session = session_create(self->instance, &in.config);
  if (!session) return AUDIO_RESULT_OUT_OF_RESOURCE;
  return respond_object(res, (Service_Object){&audren_renderer_interface, session});
}

static HLE_Service_Result cmd_get_audio_device_service(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)req;
  return respond_object(res, (Service_Object){&audren_device_interface, self->instance});
}

/* ------------------------------------------------------------------ */
/* IAudioRenderer.                                                     */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_get_sample_rate(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  (void)req;
  const Audren_Session *session = self->instance;
  return respond_u32(res, session->renderer.config.sample_rate);
}

static HLE_Service_Result cmd_get_sample_count(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)req;
  const Audren_Session *session = self->instance;
  return respond_u32(res, session->renderer.config.sample_count);
}

static HLE_Service_Result cmd_get_mix_buffer_count(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)req;
  const Audren_Session *session = self->instance;
  return respond_u32(res, session->renderer.config.mix_buffer_count);
}

static HLE_Service_Result cmd_get_state(Service_Object *self, const IPC_Request *req,
                                        IPC_Response *res) {
  (void)req;
  const Audren_Session *session = self->instance;
  return respond_u32(res, session->started ? STATE_STARTED : STATE_STOPPED);
}

/* Out: the reply, performance data (always none). In: the update. */
static HLE_Service_Result cmd_request_update(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  (void)res;
  Audren_Session *session = self->instance;
  IPC_Buffer in, out;
  if (!ipc_request_in_buffer(req, 0, &in) || !ipc_request_out_buffer(req, 0, &out)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  return audio_renderer_request_update(&session->renderer, req, &in, &out);
}

static HLE_Service_Result cmd_request_update_auto(Service_Object *self, const IPC_Request *req,
                                                  IPC_Response *res) {
  Audren_Session *session = self->instance;
  IPC_Buffer in, out;
  if (!ipc_request_in_auto(req, 0, 0, &in) || !ipc_request_out_auto(req, 0, 0, &out)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  const HLE_Service_Result result =
      audio_renderer_request_update(&session->renderer, req, &in, &out);
  if (result != HLE_RESULT_SUCCESS) return result;
  /* A client that passed a pointer is told how much was written through it. */
  Audren_Update_Header header;
  const HLE_Service_Result read = ipc_buffer_read(req, &out, 0, &header, sizeof header);
  if (read != HLE_RESULT_SUCCESS) return read;
  const HLE_Service_Result sent =
      ipc_response_write_auto(req, res, 0, 0, &header, sizeof header);
  if (sent == HLE_RESULT_SUCCESS && res->out_pointers[0].gva != 0) {
    res->out_pointers[0].size = header.total_size;
  }
  return sent;
}

static HLE_Service_Result cmd_start(Service_Object *self, const IPC_Request *req,
                                    IPC_Response *res) {
  (void)req;
  (void)res;
  Audren_Session *session = self->instance;
  session->started = true;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_stop(Service_Object *self, const IPC_Request *req,
                                   IPC_Response *res) {
  (void)req;
  (void)res;
  Audren_Session *session = self->instance;
  session->started = false;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_query_system_event(Service_Object *self, const IPC_Request *req,
                                                 IPC_Response *res) {
  (void)req;
  Audren_Session *session = self->instance;
  return service_event_respond(session->owner->hle, &session->event, res);
}

static HLE_Service_Result cmd_set_rendering_time_limit(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)res;
  Audren_Session *session = self->instance;
  uint32_t percent = 0;
  if (!take(req, &percent, sizeof percent)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  if (percent > MAX_PERCENT) return AUDIO_RESULT_OPERATION_FAILED;
  session->time_limit_percent = percent;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_rendering_time_limit(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)req;
  const Audren_Session *session = self->instance;
  return respond_u32(res, session->time_limit_percent);
}

static HLE_Service_Result cmd_set_voice_drop_parameter(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)res;
  Audren_Session *session = self->instance;
  return take(req, &session->voice_drop_parameter, sizeof session->voice_drop_parameter)
             ? HLE_RESULT_SUCCESS
             : IPC_RESULT_INVALID_CMIF_REQUEST;
}

static HLE_Service_Result cmd_get_voice_drop_parameter(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)req;
  const Audren_Session *session = self->instance;
  return respond(res, &session->voice_drop_parameter, sizeof session->voice_drop_parameter);
}

/* ------------------------------------------------------------------ */
/* IAudioDevice.                                                       */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_list_names(Service_Object *self, const IPC_Request *req,
                                         IPC_Response *res) {
  (void)self;
  IPC_Buffer names;
  if (!ipc_request_out_auto(req, 0, 0, &names) && !ipc_request_out_buffer(req, 0, &names)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  const uint64_t room = names.size / sizeof k_device_names[0];
  const uint32_t count = room < AUDREN_DEVICE_COUNT ? (uint32_t)room : AUDREN_DEVICE_COUNT;
  if (count == 0) return respond_u32(res, 0);
  const HLE_Service_Result result =
      write_out(req, res, k_device_names, count * (uint32_t)sizeof k_device_names[0]);
  return result == HLE_RESULT_SUCCESS ? respond_u32(res, count) : result;
}

/* The device the request's in buffer names. */
static HLE_Service_Result find_device(const IPC_Request *req, uint32_t *out) {
  IPC_Buffer buffer;
  if (!in_buffer(req, &buffer)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  char name[AUDREN_WIRE_DEVICE_NAME_BYTES + 1u] = {0};
  const uint64_t size = buffer.size < AUDREN_WIRE_DEVICE_NAME_BYTES
                            ? buffer.size
                            : AUDREN_WIRE_DEVICE_NAME_BYTES;
  const HLE_Service_Result result = ipc_buffer_read(req, &buffer, 0, name, size);
  if (result != HLE_RESULT_SUCCESS) return result;
  for (uint32_t i = 0; i < AUDREN_DEVICE_COUNT; i++) {
    if (strcmp(name, k_device_names[i]) != 0) continue;
    *out = i;
    return HLE_RESULT_SUCCESS;
  }
  return AUDIO_RESULT_NOT_FOUND;
}

static HLE_Service_Result cmd_set_volume(Service_Object *self, const IPC_Request *req,
                                         IPC_Response *res) {
  (void)res;
  Audren_Context *audren = self->instance;
  float volume = 0.0f;
  if (!take(req, &volume, sizeof volume)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  uint32_t device = 0;
  const HLE_Service_Result result = find_device(req, &device);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (!isfinite(volume)) return AUDIO_RESULT_OPERATION_FAILED;
  audren->volumes[device] = volume;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_volume(Service_Object *self, const IPC_Request *req,
                                         IPC_Response *res) {
  const Audren_Context *audren = self->instance;
  uint32_t device = 0;
  const HLE_Service_Result result = find_device(req, &device);
  if (result != HLE_RESULT_SUCCESS) return result;
  return respond(res, &audren->volumes[device], sizeof audren->volumes[device]);
}

static HLE_Service_Result cmd_get_active_name(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  (void)self;
  return write_out(req, res, k_device_names[ACTIVE_DEVICE], sizeof k_device_names[ACTIVE_DEVICE]);
}

static HLE_Service_Result cmd_get_active_channel_count(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)self;
  (void)req;
  return respond_u32(res, STEREO);
}

static HLE_Service_Result respond_device_event(Service_Object *self, Audren_Device_Event event,
                                               IPC_Response *res) {
  Audren_Context *audren = self->instance;
  return service_event_respond(audren->hle, &audren->device_events[event], res);
}

static HLE_Service_Result cmd_query_device_system_event(Service_Object *self,
                                                        const IPC_Request *req,
                                                        IPC_Response *res) {
  (void)req;
  return respond_device_event(self, AUDREN_DEVICE_EVENT_SYSTEM, res);
}

static HLE_Service_Result cmd_query_input_event(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  (void)req;
  return respond_device_event(self, AUDREN_DEVICE_EVENT_INPUT, res);
}

static HLE_Service_Result cmd_query_output_event(Service_Object *self, const IPC_Request *req,
                                                 IPC_Response *res) {
  (void)req;
  return respond_device_event(self, AUDREN_DEVICE_EVENT_OUTPUT, res);
}

/* ------------------------------------------------------------------ */
/* Command tables.                                                     */
/* ------------------------------------------------------------------ */

static const Service_Command k_manager_commands[] = {
    {AUDREN_CMD_OPEN_AUDIO_RENDERER, cmd_open_audio_renderer, "OpenAudioRenderer"},
    {AUDREN_CMD_GET_WORK_BUFFER_SIZE, cmd_get_work_buffer_size, "GetWorkBufferSize"},
    {AUDREN_CMD_GET_AUDIO_DEVICE_SERVICE, cmd_get_audio_device_service, "GetAudioDeviceService"},
    {AUDREN_CMD_GET_AUDIO_DEVICE_SERVICE_WITH_REVISION, cmd_get_audio_device_service,
     "GetAudioDeviceServiceWithRevisionInfo"},
};

static const Service_Command k_renderer_commands[] = {
    {AUDREN_CMD_GET_SAMPLE_RATE, cmd_get_sample_rate, "GetSampleRate"},
    {AUDREN_CMD_GET_SAMPLE_COUNT, cmd_get_sample_count, "GetSampleCount"},
    {AUDREN_CMD_GET_MIX_BUFFER_COUNT, cmd_get_mix_buffer_count, "GetMixBufferCount"},
    {AUDREN_CMD_GET_STATE, cmd_get_state, "GetState"},
    {AUDREN_CMD_REQUEST_UPDATE, cmd_request_update, "RequestUpdate"},
    {AUDREN_CMD_START, cmd_start, "Start"},
    {AUDREN_CMD_STOP, cmd_stop, "Stop"},
    {AUDREN_CMD_QUERY_SYSTEM_EVENT, cmd_query_system_event, "QuerySystemEvent"},
    {AUDREN_CMD_SET_RENDERING_TIME_LIMIT, cmd_set_rendering_time_limit, "SetRenderingTimeLimit"},
    {AUDREN_CMD_GET_RENDERING_TIME_LIMIT, cmd_get_rendering_time_limit, "GetRenderingTimeLimit"},
    {AUDREN_CMD_REQUEST_UPDATE_AUTO, cmd_request_update_auto, "RequestUpdateAuto"},
    {AUDREN_CMD_SET_VOICE_DROP_PARAMETER, cmd_set_voice_drop_parameter, "SetVoiceDropParameter"},
    {AUDREN_CMD_GET_VOICE_DROP_PARAMETER, cmd_get_voice_drop_parameter, "GetVoiceDropParameter"},
};

static const Service_Command k_device_commands[] = {
    {AUDREN_DEVICE_CMD_LIST_NAMES, cmd_list_names, "ListAudioDeviceName"},
    {AUDREN_DEVICE_CMD_SET_VOLUME, cmd_set_volume, "SetAudioDeviceOutputVolume"},
    {AUDREN_DEVICE_CMD_GET_VOLUME, cmd_get_volume, "GetAudioDeviceOutputVolume"},
    {AUDREN_DEVICE_CMD_GET_ACTIVE_NAME, cmd_get_active_name, "GetActiveAudioDeviceName"},
    {AUDREN_DEVICE_CMD_QUERY_SYSTEM_EVENT, cmd_query_device_system_event,
     "QueryAudioDeviceSystemEvent"},
    {AUDREN_DEVICE_CMD_GET_ACTIVE_CHANNEL_COUNT, cmd_get_active_channel_count,
     "GetActiveChannelCount"},
    {AUDREN_DEVICE_CMD_LIST_NAMES_AUTO, cmd_list_names, "ListAudioDeviceNameAuto"},
    {AUDREN_DEVICE_CMD_SET_VOLUME_AUTO, cmd_set_volume, "SetAudioDeviceOutputVolumeAuto"},
    {AUDREN_DEVICE_CMD_GET_VOLUME_AUTO, cmd_get_volume, "GetAudioDeviceOutputVolumeAuto"},
    {AUDREN_DEVICE_CMD_GET_ACTIVE_NAME_AUTO, cmd_get_active_name, "GetActiveAudioDeviceNameAuto"},
    {AUDREN_DEVICE_CMD_QUERY_INPUT_EVENT, cmd_query_input_event, "QueryAudioDeviceInputEvent"},
    {AUDREN_DEVICE_CMD_QUERY_OUTPUT_EVENT, cmd_query_output_event, "QueryAudioDeviceOutputEvent"},
};

const Service_Interface audren_manager_interface = {
    .name = "audren:u",
    .commands = k_manager_commands,
    .command_count = sizeof(k_manager_commands) / sizeof(k_manager_commands[0]),
    .pointer_buffer_size = AUDREN_POINTER_BUFFER_BYTES,
};

const Service_Interface audren_renderer_interface = {
    .name = "IAudioRenderer",
    .commands = k_renderer_commands,
    .command_count = sizeof(k_renderer_commands) / sizeof(k_renderer_commands[0]),
    .pointer_buffer_size = AUDREN_POINTER_BUFFER_BYTES,
    .retain = session_retain,
    .release = session_release,
};

const Service_Interface audren_device_interface = {
    .name = "IAudioDevice",
    .commands = k_device_commands,
    .command_count = sizeof(k_device_commands) / sizeof(k_device_commands[0]),
    .pointer_buffer_size = AUDREN_POINTER_BUFFER_BYTES,
};
