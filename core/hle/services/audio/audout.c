#include "hle/services/audio/audout.h"

#include <math.h>
#include <string.h>

#include "common/assert.h"
#include "common/log.h"
#include "hle/services/audio/audio_result.h"
#include "hle/services/service_handles.h"

#define PCM_FORMAT_INT16 2u
#define SAMPLE_BYTES ((uint32_t)sizeof(int16_t))
#define STEREO 2u
#define SLOT_MASK (AUDOUT_MAX_BUFFERS - 1u)
_Static_assert((AUDOUT_MAX_BUFFERS & SLOT_MASK) == 0u, "slots wrap by a mask");

/* ------------------------------------------------------------------ */
/* Buffers.                                                            */
/* ------------------------------------------------------------------ */

static Audout_Buffer *buffer_at(Audout_Session *session, uint32_t index) {
  return &session->buffers[(session->first + index) & SLOT_MASK];
}

static Audout_Buffer *playing_buffer(Audout_Session *session) {
  return buffer_at(session, session->released_count);
}

/* The first queued buffer becomes the last released one. */
static void release_first(Audout_Session *session) {
  session->released_count++;
  session->queued_count--;
  session->position = 0;
}

static bool release_all(Audout_Session *session) {
  if (session->queued_count == 0) return false;
  while (session->queued_count > 0) release_first(session);
  service_event_signal(session->owner->hle, session->buffer_event);
  return true;
}

/* `frames` frames of the playing buffer from its position on, added to
 * `stereo`. */
static void add_samples(Audout_Session *session, int32_t *stereo, uint32_t frames) {
  int16_t samples[AUDIO_TICK_FRAMES * AUDIO_SURROUND_CHANNELS];
  int32_t wide[AUDIO_TICK_FRAMES * AUDIO_SURROUND_CHANNELS];
  const uint32_t count = frames * session->channels;
  const uint64_t gva = playing_buffer(session)->samples +
                       session->position * session->channels * SAMPLE_BYTES;
  const Error err = vmm_read_block(session->owner->hle->vmm, gva, samples,
                                   (uint64_t)count * SAMPLE_BYTES);
  if (!error_is_ok(err)) {
    if (!session->read_fault_logged) {
      log_warn("[audout] samples at 0x%llx cannot be read: silence", (unsigned long long)gva);
      session->read_fault_logged = true;
    }
    return;
  }
  for (uint32_t i = 0; i < count; i++) wide[i] = samples[i];
  audio_add_as_stereo(stereo, wide, session->channels, frames);
}

static void render_session(Audout_Session *session, int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES]) {
  int32_t stereo[AUDIO_OUTPUT_MIX_SAMPLES] = {0};
  uint32_t done = 0;
  bool released = false;
  while (session->queued_count > 0) {
    const uint64_t left = playing_buffer(session)->frames - session->position;
    const uint32_t room = AUDIO_TICK_FRAMES - done;
    const uint32_t frames = left < room ? (uint32_t)left : room;
    if (frames > 0) add_samples(session, stereo + (size_t)done * STEREO, frames);
    done += frames;
    session->position += frames;
    session->played_frames += frames;
    if (frames < left) break;
    release_first(session);
    released = true;
  }
  audio_mix_ramp(mix, stereo, AUDIO_OUTPUT_MIX_SAMPLES, session->last_gain, session->gain);
  session->last_gain = session->gain;
  if (released) service_event_signal(session->owner->hle, session->buffer_event);
}

/* ------------------------------------------------------------------ */
/* The context, as a source of the output (audio_output.h).            */
/* ------------------------------------------------------------------ */

static bool session_plays(const Audout_Session *session) {
  return session->references > 0 && session->state == AUDOUT_STARTED;
}

static bool is_playing(const void *instance) {
  const Audout_Context *audout = instance;
  for (uint32_t i = 0; i < AUDOUT_MAX_SESSIONS; i++) {
    if (session_plays(&audout->sessions[i])) return true;
  }
  return false;
}

static void render(void *instance, int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES]) {
  Audout_Context *audout = instance;
  for (uint32_t i = 0; i < AUDOUT_MAX_SESSIONS; i++) {
    if (session_plays(&audout->sessions[i])) render_session(&audout->sessions[i], mix);
  }
}

void audout_init(Audout_Context *audout, HLE_Context *hle) {
  memset(audout, 0, sizeof(*audout));
  audout->hle = hle;
}

void audout_reset(Audout_Context *audout) { audout_init(audout, audout->hle); }

Error audout_register(Audout_Context *audout, SM_Context *sm, Audio_Output *output) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = {'a', 'u', 'd', 'o', 'u', 't', ':', 'u'};
  const Error err = audio_output_add_source(
      output, (Audio_Source){.is_playing = is_playing, .render = render, .instance = audout});
  if (!error_is_ok(err)) return err;
  return sm_register_service(sm, k_name, &audout_manager_interface, audout);
}

/* ------------------------------------------------------------------ */
/* Sessions.                                                           */
/* ------------------------------------------------------------------ */

static Audout_Session *session_create(Audout_Context *audout, uint32_t channels) {
  for (uint32_t i = 0; i < AUDOUT_MAX_SESSIONS; i++) {
    Audout_Session *session = &audout->sessions[i];
    if (session->references > 0) continue;
    *session = (Audout_Session){
        .owner = audout,
        .references = 1,
        .state = AUDOUT_STOPPED,
        .channels = channels,
        .volume = 1.0f,
        .gain = AUDIO_GAIN_ONE,
        .last_gain = AUDIO_GAIN_ONE,
        .buffer_event = EVENT_NO_SLOT,
    };
    return session;
  }
  log_warn("[audout] all %u outputs are open", AUDOUT_MAX_SESSIONS);
  return NULL;
}

static void session_retain(void *instance) {
  Audout_Session *session = instance;
  session->references++;
}

static void session_release(void *instance) {
  Audout_Session *session = instance;
  /* 0 after audout_reset, which forgets the objects the guest still held. */
  if (session->references == 0 || --session->references > 0) return;
  if (session->buffer_event != EVENT_NO_SLOT) {
    service_event_destroy(session->owner->hle, session->buffer_event);
  }
  memset(session, 0, sizeof(*session));
}

/* ------------------------------------------------------------------ */
/* Helpers.                                                            */
/* ------------------------------------------------------------------ */

static HLE_Service_Result respond(IPC_Response *res, const void *data, uint32_t size) {
  const bool set = ipc_response_set_data(res, data, size);
  SWITCH_ASSERT_ALWAYS(set, "audout: a response payload did not fit");
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result respond_u32(IPC_Response *res, uint32_t value) {
  return respond(res, &value, sizeof value);
}

static HLE_Service_Result respond_flag(IPC_Response *res, bool value) {
  const uint8_t byte = value ? 1u : 0u;
  return respond(res, &byte, sizeof byte);
}

/* The command's one buffer: a pair of descriptors in the Auto forms, a mapped
 * buffer alone in the older ones. */
static bool in_buffer(const IPC_Request *req, IPC_Buffer *out) {
  return ipc_request_in_auto(req, 0, 0, out) || ipc_request_in_buffer(req, 0, out);
}

static bool out_buffer(const IPC_Request *req, IPC_Buffer *out) {
  return ipc_request_out_auto(req, 0, 0, out) || ipc_request_out_buffer(req, 0, out);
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
/* IAudioOutManager.                                                   */
/* ------------------------------------------------------------------ */

static const char k_device_name[AUDOUT_DEVICE_NAME_BYTES] = AUDOUT_DEVICE_NAME;

static HLE_Service_Result cmd_list_audio_outs(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  (void)self;
  IPC_Buffer names;
  if (!out_buffer(req, &names)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  if (names.size < sizeof k_device_name) return respond_u32(res, 0);
  const HLE_Service_Result result = write_out(req, res, k_device_name, sizeof k_device_name);
  return result == HLE_RESULT_SUCCESS ? respond_u32(res, 1) : result;
}

static HLE_Service_Result check_device_name(const IPC_Request *req) {
  IPC_Buffer buffer;
  if (!in_buffer(req, &buffer)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  char name[AUDOUT_DEVICE_NAME_BYTES + 1u] = {0};
  const uint64_t size = buffer.size < AUDOUT_DEVICE_NAME_BYTES ? buffer.size
                                                               : AUDOUT_DEVICE_NAME_BYTES;
  const HLE_Service_Result result = ipc_buffer_read(req, &buffer, 0, name, size);
  if (result != HLE_RESULT_SUCCESS) return result;
  const bool known = name[0] == '\0' || strcmp(name, AUDOUT_DEVICE_NAME) == 0;
  return known ? HLE_RESULT_SUCCESS : AUDIO_RESULT_NOT_FOUND;
}

typedef struct Open_In {
  uint32_t sample_rate;
  uint16_t channels;
  uint16_t reserved; /* not 0 from libnx */
  uint64_t applet_resource_user_id;
} Open_In;

typedef struct Open_Out {
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t format;
  uint32_t state;
} Open_Out;

static HLE_Service_Result cmd_open_audio_out(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  Open_In in;
  if (req->data_size < sizeof in) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&in, req->data, sizeof in);
  HLE_Service_Result result = check_device_name(req);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (in.sample_rate != 0 && in.sample_rate != AUDOUT_SAMPLE_RATE_HZ) {
    return AUDIO_RESULT_INVALID_SAMPLE_RATE;
  }
  const uint32_t channels = in.channels ? in.channels : AUDOUT_DEFAULT_CHANNELS;
  if (channels != 1u && channels != STEREO && channels != AUDIO_SURROUND_CHANNELS) {
    return AUDIO_RESULT_INVALID_CHANNEL_COUNT;
  }
  result = write_out(req, res, k_device_name, sizeof k_device_name);
  if (result != HLE_RESULT_SUCCESS) return result;
  Audout_Session *session = session_create(self->instance, channels);
  if (!session) return AUDIO_RESULT_OUT_OF_RESOURCE;
  const bool added = ipc_response_add_object(res, (Service_Object){&audout_interface, session});
  SWITCH_ASSERT_ALWAYS(added, "audout: one object did not fit a response");
  const Open_Out out = {AUDOUT_SAMPLE_RATE_HZ, channels, PCM_FORMAT_INT16, AUDOUT_STOPPED};
  return respond(res, &out, sizeof out);
}

/* ------------------------------------------------------------------ */
/* IAudioOut.                                                          */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_get_state(Service_Object *self, const IPC_Request *req,
                                        IPC_Response *res) {
  (void)req;
  const Audout_Session *session = self->instance;
  return respond_u32(res, (uint32_t)session->state);
}

static HLE_Service_Result cmd_start(Service_Object *self, const IPC_Request *req,
                                    IPC_Response *res) {
  (void)req;
  (void)res;
  Audout_Session *session = self->instance;
  if (session->state == AUDOUT_STARTED) return AUDIO_RESULT_OPERATION_FAILED;
  session->state = AUDOUT_STARTED;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_stop(Service_Object *self, const IPC_Request *req,
                                   IPC_Response *res) {
  (void)req;
  (void)res;
  Audout_Session *session = self->instance;
  session->state = AUDOUT_STOPPED;
  (void)release_all(session);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_append_buffer(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)res;
  Audout_Session *session = self->instance;
  uint64_t tag = 0;
  IPC_Buffer buffer;
  if (req->data_size < sizeof tag || !in_buffer(req, &buffer)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  memcpy(&tag, req->data, sizeof tag);
  Audout_Buffer_Wire wire;
  const HLE_Service_Result result = ipc_buffer_read(req, &buffer, 0, &wire, sizeof wire);
  if (result != HLE_RESULT_SUCCESS) return result;
  const uint32_t held = session->released_count + session->queued_count;
  if (held == AUDOUT_MAX_BUFFERS) return AUDIO_RESULT_TOO_MANY_BUFFERS;
  *buffer_at(session, held) = (Audout_Buffer){
      .tag = tag,
      .samples = wire.samples + wire.offset,
      .frames = wire.size / (session->channels * SAMPLE_BYTES),
  };
  session->queued_count++;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_register_buffer_event(Service_Object *self, const IPC_Request *req,
                                                    IPC_Response *res) {
  (void)req;
  Audout_Session *session = self->instance;
  HLE_Context *hle = session->owner->hle;
  const bool first_time = session->buffer_event == EVENT_NO_SLOT;
  const HLE_Service_Result result = service_event_respond(hle, &session->buffer_event, res);
  /* What was released before there was an event. */
  if (first_time && session->released_count > 0) service_event_signal(hle, session->buffer_event);
  return result;
}

static HLE_Service_Result cmd_get_released_buffers(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  Audout_Session *session = self->instance;
  IPC_Buffer buffer;
  if (!out_buffer(req, &buffer)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  uint64_t tags[AUDOUT_MAX_BUFFERS];
  uint32_t count = 0;
  while (count < session->released_count && (count + 1u) * sizeof tags[0] <= buffer.size) {
    tags[count] = buffer_at(session, count)->tag;
    count++;
  }
  const HLE_Service_Result result =
      write_out(req, res, tags, count * (uint32_t)sizeof tags[0]);
  if (result != HLE_RESULT_SUCCESS) return result;
  session->first = (session->first + count) & SLOT_MASK;
  session->released_count -= count;
  return respond_u32(res, count);
}

/* Held from Append until the program has taken the tag back. */
static HLE_Service_Result cmd_contains_buffer(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  Audout_Session *session = self->instance;
  uint64_t tag = 0;
  if (req->data_size < sizeof tag) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&tag, req->data, sizeof tag);
  bool found = false;
  for (uint32_t i = 0; i < session->released_count + session->queued_count; i++) {
    if (buffer_at(session, i)->tag == tag) found = true;
  }
  return respond_flag(res, found);
}

static HLE_Service_Result cmd_get_buffer_count(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)req;
  const Audout_Session *session = self->instance;
  return respond_u32(res, session->queued_count);
}

static HLE_Service_Result cmd_get_played_sample_count(Service_Object *self, const IPC_Request *req,
                                                      IPC_Response *res) {
  (void)req;
  const Audout_Session *session = self->instance;
  return respond(res, &session->played_frames, sizeof session->played_frames);
}

static HLE_Service_Result cmd_flush_buffers(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)req;
  return respond_flag(res, release_all(self->instance));
}

static HLE_Service_Result cmd_set_volume(Service_Object *self, const IPC_Request *req,
                                         IPC_Response *res) {
  (void)res;
  Audout_Session *session = self->instance;
  float volume = 0.0f;
  if (req->data_size < sizeof volume) return IPC_RESULT_INVALID_CMIF_REQUEST;
  memcpy(&volume, req->data, sizeof volume);
  if (!isfinite(volume)) return AUDIO_RESULT_OPERATION_FAILED;
  session->volume = volume;
  session->gain = audio_gain_from_float(volume);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_volume(Service_Object *self, const IPC_Request *req,
                                         IPC_Response *res) {
  (void)req;
  const Audout_Session *session = self->instance;
  return respond(res, &session->volume, sizeof session->volume);
}

/* ------------------------------------------------------------------ */
/* Command tables.                                                     */
/* ------------------------------------------------------------------ */

static const Service_Command k_manager_commands[] = {
    {AUDOUT_CMD_LIST_AUDIO_OUTS, cmd_list_audio_outs, "ListAudioOuts"},
    {AUDOUT_CMD_OPEN_AUDIO_OUT, cmd_open_audio_out, "OpenAudioOut"},
    {AUDOUT_CMD_LIST_AUDIO_OUTS_AUTO, cmd_list_audio_outs, "ListAudioOutsAuto"},
    {AUDOUT_CMD_OPEN_AUDIO_OUT_AUTO, cmd_open_audio_out, "OpenAudioOutAuto"},
};

static const Service_Command k_commands[] = {
    {AUDOUT_CMD_GET_STATE, cmd_get_state, "GetAudioOutState"},
    {AUDOUT_CMD_START, cmd_start, "Start"},
    {AUDOUT_CMD_STOP, cmd_stop, "Stop"},
    {AUDOUT_CMD_APPEND_BUFFER, cmd_append_buffer, "AppendAudioOutBuffer"},
    {AUDOUT_CMD_REGISTER_BUFFER_EVENT, cmd_register_buffer_event, "RegisterBufferEvent"},
    {AUDOUT_CMD_GET_RELEASED_BUFFERS, cmd_get_released_buffers, "GetReleasedAudioOutBuffers"},
    {AUDOUT_CMD_CONTAINS_BUFFER, cmd_contains_buffer, "ContainsAudioOutBuffer"},
    {AUDOUT_CMD_APPEND_BUFFER_AUTO, cmd_append_buffer, "AppendAudioOutBufferAuto"},
    {AUDOUT_CMD_GET_RELEASED_BUFFERS_AUTO, cmd_get_released_buffers,
     "GetReleasedAudioOutBuffersAuto"},
    {AUDOUT_CMD_GET_BUFFER_COUNT, cmd_get_buffer_count, "GetAudioOutBufferCount"},
    {AUDOUT_CMD_GET_PLAYED_SAMPLE_COUNT, cmd_get_played_sample_count,
     "GetAudioOutPlayedSampleCount"},
    {AUDOUT_CMD_FLUSH_BUFFERS, cmd_flush_buffers, "FlushAudioOutBuffers"},
    {AUDOUT_CMD_SET_VOLUME, cmd_set_volume, "SetAudioOutVolume"},
    {AUDOUT_CMD_GET_VOLUME, cmd_get_volume, "GetAudioOutVolume"},
};

const Service_Interface audout_manager_interface = {
    .name = "audout:u",
    .commands = k_manager_commands,
    .command_count = sizeof(k_manager_commands) / sizeof(k_manager_commands[0]),
    .pointer_buffer_size = AUDOUT_POINTER_BUFFER_BYTES,
};

const Service_Interface audout_interface = {
    .name = "IAudioOut",
    .commands = k_commands,
    .command_count = sizeof(k_commands) / sizeof(k_commands[0]),
    .pointer_buffer_size = AUDOUT_POINTER_BUFFER_BYTES,
    .retain = session_retain,
    .release = session_release,
};
