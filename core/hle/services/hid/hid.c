#include "hle/services/hid/hid.h"

#include <string.h>

#include "common/assert.h"
#include "hle/kernel/scheduler.h"
#include "hle/services/service_handles.h"

/* GetVibrationDeviceInfo's answers. */
#define VIBRATION_DEVICE_LINEAR_RESONANT ((uint32_t)1)
#define VIBRATION_POSITION_LEFT ((uint32_t)1)
/* A vibration device handle's bytes: style index, npad id, motor. */
#define VIBRATION_HANDLE_ID_SHIFT 8u
#define VIBRATION_HANDLE_MOTOR_SHIFT 16u
#define VIBRATION_HANDLE_BYTE_MASK 0xFFu
/* What a motor at rest reports. */
#define VIBRATION_REST_FREQUENCY_LOW 160.0f
#define VIBRATION_REST_FREQUENCY_HIGH 320.0f

#define JOY_ASSIGNMENT_DUAL ((uint32_t)0)
#define JOY_ASSIGNMENT_SINGLE ((uint32_t)1)

static const Hid_Vibration k_rest = {.frequency_low = VIBRATION_REST_FREQUENCY_LOW,
                                     .frequency_high = VIBRATION_REST_FREQUENCY_HIGH};

/* ------------------------------------------------------------------ */
/* State.                                                              */
/* ------------------------------------------------------------------ */

static void silence(Hid_Npad_Slot *npad) {
  for (uint32_t motor = 0; motor < HID_MOTORS; motor++) npad->vibration[motor] = k_rest;
}

void hid_init(Hid_Context *hid, HLE_Context *hle) {
  memset(hid, 0, sizeof *hid);
  hid->hle = hle;
  hid->shared_memory = SHARED_MEMORY_NO_SLOT;
  hid->vibration_permitted = true;
  for (uint32_t i = 0; i < NPAD_COUNT; i++) {
    hid->npads[i].style_event = EVENT_NO_SLOT;
    silence(&hid->npads[i]);
  }
}

Error hid_register(Hid_Context *hid, SM_Context *sm) {
  static const uint8_t k_name[SM_SERVICE_NAME_BYTES] = "hid";
  return sm_register_service(sm, k_name, &hid_interface, hid);
}

/* NULL until the program has asked for it. */
static uint8_t *shared_block(const Hid_Context *hid) {
  return service_shared_memory_bytes(hid->hle, hid->shared_memory);
}

/* The npad that shows `slot`'s controller, or NPAD_COUNT. */
static uint32_t shown_npad(const Hid_Context *hid, uint32_t slot) {
  if (slot == 0 && hid->npads[NPAD_INDEX_HANDHELD].style != 0) return NPAD_INDEX_HANDHELD;
  return hid->npads[slot].style != 0 ? slot : NPAD_COUNT;
}

/* The input slot that npad `index` shows. */
static uint32_t slot_of(uint32_t index) { return index == NPAD_INDEX_HANDHELD ? 0 : index; }

/* ------------------------------------------------------------------ */
/* Output region.                                                      */
/* ------------------------------------------------------------------ */

/* The program's number, made safe for the host: 0 to 1, NaN is 0. */
static float clamp_amplitude(float amplitude) {
  if (!(amplitude > 0.0f)) return 0.0f;
  return amplitude < 1.0f ? amplitude : 1.0f;
}

static Output_Band stronger(float amplitude_a, float frequency_a, float amplitude_b,
                            float frequency_b) {
  const float a = clamp_amplitude(amplitude_a);
  const float b = clamp_amplitude(amplitude_b);
  return b > a ? (Output_Band){.amplitude = b, .frequency_hz = frequency_b}
               : (Output_Band){.amplitude = a, .frequency_hz = frequency_a};
}

static void write_output(const Hid_Context *hid, uint32_t slot) {
  Output_Pad out;
  memset(&out, 0, sizeof out);
  const uint32_t index = shown_npad(hid, slot);
  if (index != NPAD_COUNT) {
    out.leds = npad_led_pattern(slot);
    if (hid->vibration_permitted) {
      const Hid_Vibration *left = &hid->npads[index].vibration[0];
      const Hid_Vibration *right = &hid->npads[index].vibration[1];
      out.low = stronger(left->amplitude_low, left->frequency_low, right->amplitude_low,
                         right->frequency_low);
      out.high = stronger(left->amplitude_high, left->frequency_high, right->amplitude_high,
                          right->frequency_high);
    }
  }
  const Error err = output_write_pad(slot, &out);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "hid: the output region is gone");
}

void hid_reset(Hid_Context *hid) {
  hid_init(hid, hid->hle);
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) write_output(hid, slot);
}

/* ------------------------------------------------------------------ */
/* Controllers.                                                        */
/* ------------------------------------------------------------------ */

/* The style `slot`'s controller shows now; 0 for none. */
static uint32_t current_style(const Hid_Context *hid, uint32_t slot) {
  const uint32_t flags = hid->pads[slot].flags;
  if (!hid->npad_active || !(flags & INPUT_FLAG_CONNECTED)) return 0;
  /* A style only counts if the npad that would show it does. */
  uint32_t styles = hid->supported_styles;
  if (!(hid->supported_npads >> NPAD_INDEX_HANDHELD & 1u)) styles &= ~NPAD_STYLE_HANDHELD;
  if (!(hid->supported_npads >> slot & 1u)) styles &= NPAD_STYLE_HANDHELD;
  return npad_choose_style(slot, (Input_Style)((flags & INPUT_FLAG_STYLE_MASK) >>
                                               INPUT_FLAG_STYLE_SHIFT), styles);
}

static void set_style(Hid_Context *hid, uint32_t index, uint32_t style) {
  Hid_Npad_Slot *npad = &hid->npads[index];
  if (npad->style == style) return;
  npad->style = style;
  silence(npad);
  uint8_t *block = shared_block(hid);
  if (block) hid_shared_memory_set_npad(block, index, style);
  service_event_signal(hid->hle, npad->style_event);
}

/* Reads the controllers and brings every npad in line with what is
 * connected and what the program supports. */
static void refresh(Hid_Context *hid) {
  uint32_t styles[NPAD_COUNT] = {0};
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) {
    bool consistent = false; /* a torn read leaves the last state */
    const Error err = input_read_pad(slot, &hid->pads[slot], &consistent);
    SWITCH_ASSERT_ALWAYS(error_is_ok(err), "hid: the input region is gone");
    const uint32_t style = current_style(hid, slot);
    if (style) styles[npad_index_for(slot, style)] = style;
  }
  for (uint32_t i = 0; i < NPAD_COUNT; i++) set_style(hid, i, styles[i]);
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) write_output(hid, slot);
}

/* ------------------------------------------------------------------ */
/* Sampling.                                                           */
/* ------------------------------------------------------------------ */

static void push_npads(const Hid_Context *hid, uint8_t *block, uint64_t first, uint64_t last) {
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) {
    const uint32_t index = shown_npad(hid, slot);
    if (index == NPAD_COUNT) continue;
    const uint32_t style = hid->npads[index].style;
    const Npad_State state = npad_compose(&hid->pads[slot], style, hid->hold_type);
    for (uint64_t number = first; number <= last; number++) {
      hid_shared_memory_push_npad(block, index, style, number, &state);
    }
  }
}

static void push_touches(Hid_Context *hid, uint8_t *block, uint64_t first, uint64_t last) {
  Input_Touch touch = hid->touch;
  bool consistent = false;
  const Error err = input_read_touch(&touch, &consistent);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "hid: the input region is gone");
  for (uint64_t number = first; number <= last; number++) {
    hid_shared_memory_push_touch(block, number, &touch, &hid->touch);
    hid->touch = touch; /* so it begins, or ends, in one sample only */
  }
}

void hid_update(Hid_Context *hid, uint64_t now) {
  const uint64_t last = now / HID_SAMPLE_CYCLES;
  if (last <= hid->sample_count) return;
  const uint64_t due = last - hid->sample_count;
  const uint64_t first = last + 1u - (due < HID_LIFO_ENTRIES ? due : HID_LIFO_ENTRIES);
  hid->sample_count = last;
  refresh(hid);
  uint8_t *block = shared_block(hid);
  if (!block) return;
  push_npads(hid, block, first, last);
  if (hid->touch_active) push_touches(hid, block, first, last);
}

uint64_t hid_next_deadline(const Hid_Context *hid, uint64_t now) {
  for (uint32_t i = 0; i < NPAD_COUNT; i++) {
    if (service_event_is_held(hid->hle, hid->npads[i].style_event)) {
      return (now / HID_SAMPLE_CYCLES + 1u) * HID_SAMPLE_CYCLES;
    }
  }
  return SCHEDULER_NO_DEADLINE;
}

/* ------------------------------------------------------------------ */
/* Commands: helpers.                                                  */
/* ------------------------------------------------------------------ */

static HLE_Service_Result respond(IPC_Response *res, const void *data, uint32_t size) {
  const bool set = ipc_response_set_data(res, data, size);
  SWITCH_ASSERT_ALWAYS(set, "hid: a response payload did not fit");
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result respond_object(IPC_Response *res, const Service_Interface *interface,
                                         Hid_Context *hid) {
  const bool added = ipc_response_add_object(res, (Service_Object){interface, hid});
  SWITCH_ASSERT_ALWAYS(added, "hid: one object did not fit a response");
  return HLE_RESULT_SUCCESS;
}

/* `size` bytes at `offset` of the request's payload, which may be longer. */
static bool read_at(const IPC_Request *req, uint32_t offset, void *out, uint32_t size) {
  if (req->data_size < offset || req->data_size - offset < size) return false;
  memcpy(out, req->data + offset, size);
  return true;
}

/* The npad id most npad commands start with, as an index. */
static HLE_Service_Result read_npad(const IPC_Request *req, uint32_t *out_index) {
  uint32_t id = 0;
  if (!read_at(req, 0, &id, sizeof id)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  *out_index = npad_index_from_id(id);
  return *out_index < NPAD_COUNT ? HLE_RESULT_SUCCESS : HID_RESULT_NPAD_ID_OUT_OF_RANGE;
}

static HLE_Service_Result cmd_accept(Service_Object *self, const IPC_Request *req,
                                     IPC_Response *res) {
  (void)self;
  (void)req;
  (void)res;
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Commands: npads and touch.                                          */
/* ------------------------------------------------------------------ */

static HLE_Service_Result cmd_create_applet_resource(Service_Object *self, const IPC_Request *req,
                                                     IPC_Response *res) {
  (void)req;
  return respond_object(res, &hid_applet_resource_interface, self->instance);
}

/* A new block, brought up to date with what the program set up before it
 * asked for it. */
static Error create_shared_memory(Hid_Context *hid) {
  const Error err = service_shared_memory_create(hid->hle, HID_SHARED_MEMORY_BYTES, VMM_PERM_R,
                                                 &hid->shared_memory);
  if (!error_is_ok(err)) return err;
  uint8_t *block = shared_block(hid);
  hid_shared_memory_init(block);
  for (uint32_t i = 0; i < NPAD_COUNT; i++) {
    if (hid->npads[i].style) hid_shared_memory_set_npad(block, i, hid->npads[i].style);
    hid_shared_memory_set_joy_assignment(block, i, hid->npads[i].joy_assignment_mode);
  }
  return OK;
}

static HLE_Service_Result cmd_get_shared_memory_handle(Service_Object *self,
                                                       const IPC_Request *req, IPC_Response *res) {
  (void)req;
  Hid_Context *hid = self->instance;
  if (hid->shared_memory == SHARED_MEMORY_NO_SLOT && !error_is_ok(create_shared_memory(hid))) {
    return HLE_RESULT_OUT_OF_MEMORY;
  }
  return service_shared_memory_respond(hid->hle, hid->shared_memory, res);
}

static HLE_Service_Result cmd_activate_touch_screen(Service_Object *self, const IPC_Request *req,
                                                    IPC_Response *res) {
  (void)req;
  (void)res;
  ((Hid_Context *)self->instance)->touch_active = true;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_set_supported_styles(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)res;
  Hid_Context *hid = self->instance;
  if (!read_at(req, 0, &hid->supported_styles, sizeof hid->supported_styles)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  refresh(hid);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_supported_styles(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)req;
  const Hid_Context *hid = self->instance;
  return respond(res, &hid->supported_styles, sizeof hid->supported_styles);
}

/* The list replaces the one before it; a bad id in it changes nothing. */
static HLE_Service_Result cmd_set_supported_ids(Service_Object *self, const IPC_Request *req,
                                                IPC_Response *res) {
  (void)res;
  Hid_Context *hid = self->instance;
  IPC_Buffer ids;
  if (!ipc_request_in_pointer(req, 0, &ids)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  uint32_t supported = 0;
  uint32_t id = 0;
  for (uint64_t offset = 0; ids.size - offset >= sizeof id; offset += sizeof id) {
    const HLE_Service_Result result = ipc_buffer_read(req, &ids, offset, &id, sizeof id);
    if (result != HLE_RESULT_SUCCESS) return result;
    const uint32_t index = npad_index_from_id(id);
    if (index == NPAD_COUNT) return HID_RESULT_NPAD_ID_OUT_OF_RANGE;
    supported |= (uint32_t)1 << index;
  }
  hid->supported_npads = supported;
  refresh(hid);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result set_npads_active(Hid_Context *hid, bool active) {
  hid->npad_active = active;
  refresh(hid);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_activate_npad(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)req;
  (void)res;
  return set_npads_active(self->instance, true);
}

static HLE_Service_Result cmd_deactivate_npad(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  (void)req;
  (void)res;
  return set_npads_active(self->instance, false);
}

static HLE_Service_Result cmd_acquire_style_event(Service_Object *self, const IPC_Request *req,
                                                  IPC_Response *res) {
  Hid_Context *hid = self->instance;
  uint32_t index = 0;
  const HLE_Service_Result result = read_npad(req, &index);
  if (result != HLE_RESULT_SUCCESS) return result;
  uint32_t *event = &hid->npads[index].style_event;
  const HLE_Service_Result responded = service_event_respond(hid->hle, event, res);
  if (responded == HLE_RESULT_SUCCESS) service_event_signal(hid->hle, *event);
  return responded;
}

static HLE_Service_Result cmd_get_led_pattern(Service_Object *self, const IPC_Request *req,
                                              IPC_Response *res) {
  (void)self;
  uint32_t index = 0;
  const HLE_Service_Result result = read_npad(req, &index);
  if (result != HLE_RESULT_SUCCESS) return result;
  const uint64_t pattern = npad_led_pattern(index);
  return respond(res, &pattern, sizeof pattern);
}

/* Commands 120 and 128 put the applet resource user id first. */
#define SETTING_OFFSET ((uint32_t)sizeof(uint64_t))

static HLE_Service_Result cmd_set_hold_type(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)res;
  uint64_t hold = 0;
  if (!read_at(req, SETTING_OFFSET, &hold, sizeof hold)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  if (hold != NPAD_JOY_HOLD_VERTICAL && hold != NPAD_JOY_HOLD_HORIZONTAL) {
    return HLE_RESULT_INVALID_ENUM_VALUE;
  }
  ((Hid_Context *)self->instance)->hold_type = (Npad_Joy_Hold_Type)hold;
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_hold_type(Service_Object *self, const IPC_Request *req,
                                            IPC_Response *res) {
  (void)req;
  const uint64_t hold = ((const Hid_Context *)self->instance)->hold_type;
  return respond(res, &hold, sizeof hold);
}

static HLE_Service_Result set_joy_assignment(Hid_Context *hid, const IPC_Request *req,
                                             uint32_t mode) {
  uint32_t index = 0;
  const HLE_Service_Result result = read_npad(req, &index);
  if (result != HLE_RESULT_SUCCESS) return result;
  hid->npads[index].joy_assignment_mode = mode;
  uint8_t *block = shared_block(hid);
  if (block) hid_shared_memory_set_joy_assignment(block, index, mode);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_set_joy_single(Service_Object *self, const IPC_Request *req,
                                             IPC_Response *res) {
  (void)res;
  return set_joy_assignment(self->instance, req, JOY_ASSIGNMENT_SINGLE);
}

static HLE_Service_Result cmd_set_joy_dual(Service_Object *self, const IPC_Request *req,
                                           IPC_Response *res) {
  (void)res;
  return set_joy_assignment(self->instance, req, JOY_ASSIGNMENT_DUAL);
}

static HLE_Service_Result cmd_set_handheld_activation(Service_Object *self, const IPC_Request *req,
                                                      IPC_Response *res) {
  (void)res;
  Hid_Context *hid = self->instance;
  return read_at(req, SETTING_OFFSET, &hid->handheld_activation_mode,
                 sizeof hid->handheld_activation_mode)
             ? HLE_RESULT_SUCCESS
             : IPC_RESULT_INVALID_CMIF_REQUEST;
}

static HLE_Service_Result cmd_get_handheld_activation(Service_Object *self, const IPC_Request *req,
                                                      IPC_Response *res) {
  (void)req;
  const Hid_Context *hid = self->instance;
  return respond(res, &hid->handheld_activation_mode, sizeof hid->handheld_activation_mode);
}

/* ------------------------------------------------------------------ */
/* Commands: vibration.                                                */
/* ------------------------------------------------------------------ */

typedef struct Motor {
  uint32_t npad;
  uint32_t side; /* 0 left, 1 right */
} Motor;

static HLE_Service_Result find_motor(uint32_t handle, Motor *out) {
  out->npad = npad_index_from_id(handle >> VIBRATION_HANDLE_ID_SHIFT & VIBRATION_HANDLE_BYTE_MASK);
  out->side = handle >> VIBRATION_HANDLE_MOTOR_SHIFT & VIBRATION_HANDLE_BYTE_MASK;
  return out->npad < NPAD_COUNT && out->side < HID_MOTORS ? HLE_RESULT_SUCCESS
                                                          : HID_RESULT_NPAD_ID_OUT_OF_RANGE;
}

/* The device handle every vibration command but the list starts with. */
static HLE_Service_Result read_motor(const IPC_Request *req, Motor *out) {
  uint32_t handle = 0;
  if (!read_at(req, 0, &handle, sizeof handle)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  return find_motor(handle, out);
}

static void set_vibration(Hid_Context *hid, Motor motor, const Hid_Vibration *value) {
  hid->npads[motor.npad].vibration[motor.side] = *value;
  if (motor.npad != NPAD_INDEX_OTHER) write_output(hid, slot_of(motor.npad));
}

static HLE_Service_Result cmd_get_vibration_device_info(Service_Object *self,
                                                        const IPC_Request *req,
                                                        IPC_Response *res) {
  (void)self;
  Motor motor;
  const HLE_Service_Result result = read_motor(req, &motor);
  if (result != HLE_RESULT_SUCCESS) return result;
  const uint32_t info[2] = {VIBRATION_DEVICE_LINEAR_RESONANT, VIBRATION_POSITION_LEFT + motor.side};
  return respond(res, info, sizeof info);
}

static HLE_Service_Result cmd_send_vibration_value(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  (void)res;
  Motor motor;
  Hid_Vibration value;
  const HLE_Service_Result result = read_motor(req, &motor);
  if (result != HLE_RESULT_SUCCESS) return result;
  if (!read_at(req, sizeof(uint32_t), &value, sizeof value)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  set_vibration(self->instance, motor, &value);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_get_actual_vibration(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  const Hid_Context *hid = self->instance;
  Motor motor;
  const HLE_Service_Result result = read_motor(req, &motor);
  if (result != HLE_RESULT_SUCCESS) return result;
  return respond(res, &hid->npads[motor.npad].vibration[motor.side], sizeof(Hid_Vibration));
}

static HLE_Service_Result cmd_create_vibration_device_list(Service_Object *self,
                                                           const IPC_Request *req,
                                                           IPC_Response *res) {
  (void)req;
  return respond_object(res, &hid_vibration_device_list_interface, self->instance);
}

static HLE_Service_Result cmd_permit_vibration(Service_Object *self, const IPC_Request *req,
                                               IPC_Response *res) {
  (void)res;
  Hid_Context *hid = self->instance;
  uint8_t permitted = 0;
  if (!read_at(req, 0, &permitted, sizeof permitted)) return IPC_RESULT_INVALID_CMIF_REQUEST;
  hid->vibration_permitted = (permitted & 1u) != 0;
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) write_output(hid, slot);
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_is_vibration_permitted(Service_Object *self, const IPC_Request *req,
                                                     IPC_Response *res) {
  (void)req;
  const uint8_t permitted = ((const Hid_Context *)self->instance)->vibration_permitted ? 1 : 0;
  return respond(res, &permitted, sizeof permitted);
}

/* Handles and values, one for one. Those before a bad handle are sent. */
static HLE_Service_Result cmd_send_vibration_values(Service_Object *self, const IPC_Request *req,
                                                    IPC_Response *res) {
  (void)res;
  IPC_Buffer handles;
  IPC_Buffer values;
  if (!ipc_request_in_pointer(req, 0, &handles) || !ipc_request_in_pointer(req, 1, &values)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  const uint64_t count = handles.size / sizeof(uint32_t);
  if (values.size / sizeof(Hid_Vibration) != count) return IPC_RESULT_INVALID_CMIF_REQUEST;
  for (uint64_t i = 0; i < count; i++) {
    uint32_t handle = 0;
    Hid_Vibration value;
    Motor motor;
    HLE_Service_Result result =
        ipc_buffer_read(req, &handles, i * sizeof handle, &handle, sizeof handle);
    if (result == HLE_RESULT_SUCCESS) result = find_motor(handle, &motor);
    if (result == HLE_RESULT_SUCCESS) {
      result = ipc_buffer_read(req, &values, i * sizeof value, &value, sizeof value);
    }
    if (result != HLE_RESULT_SUCCESS) return result;
    set_vibration(self->instance, motor, &value);
  }
  return HLE_RESULT_SUCCESS;
}

static HLE_Service_Result cmd_is_vibration_mounted(Service_Object *self, const IPC_Request *req,
                                                   IPC_Response *res) {
  const Hid_Context *hid = self->instance;
  Motor motor;
  const HLE_Service_Result result = read_motor(req, &motor);
  if (result != HLE_RESULT_SUCCESS) return result;
  const uint8_t mounted = hid->npads[motor.npad].style != 0 ? 1 : 0;
  return respond(res, &mounted, sizeof mounted);
}

static HLE_Service_Result cmd_activate_vibration_device(Service_Object *self,
                                                        const IPC_Request *req,
                                                        IPC_Response *res) {
  (void)self;
  (void)res;
  Motor motor;
  return read_motor(req, &motor);
}

/* ------------------------------------------------------------------ */
/* Command tables.                                                     */
/* ------------------------------------------------------------------ */

static const Service_Command k_commands[] = {
    {HID_CMD_CREATE_APPLET_RESOURCE, cmd_create_applet_resource, "CreateAppletResource"},
    {HID_CMD_ACTIVATE_DEBUG_PAD, cmd_accept, "ActivateDebugPad"},
    {HID_CMD_ACTIVATE_TOUCH_SCREEN, cmd_activate_touch_screen, "ActivateTouchScreen"},
    {HID_CMD_ACTIVATE_MOUSE, cmd_accept, "ActivateMouse"},
    {HID_CMD_ACTIVATE_KEYBOARD, cmd_accept, "ActivateKeyboard"},
    {HID_CMD_START_SIX_AXIS_SENSOR, cmd_accept, "StartSixAxisSensor"},
    {HID_CMD_STOP_SIX_AXIS_SENSOR, cmd_accept, "StopSixAxisSensor"},
    {HID_CMD_ACTIVATE_GESTURE, cmd_accept, "ActivateGesture"},
    {HID_CMD_SET_SUPPORTED_NPAD_STYLE_SET, cmd_set_supported_styles, "SetSupportedNpadStyleSet"},
    {HID_CMD_GET_SUPPORTED_NPAD_STYLE_SET, cmd_get_supported_styles, "GetSupportedNpadStyleSet"},
    {HID_CMD_SET_SUPPORTED_NPAD_ID_TYPE, cmd_set_supported_ids, "SetSupportedNpadIdType"},
    {HID_CMD_ACTIVATE_NPAD, cmd_activate_npad, "ActivateNpad"},
    {HID_CMD_DEACTIVATE_NPAD, cmd_deactivate_npad, "DeactivateNpad"},
    {HID_CMD_ACQUIRE_NPAD_STYLE_SET_UPDATE_EVENT_HANDLE, cmd_acquire_style_event,
     "AcquireNpadStyleSetUpdateEventHandle"},
    {HID_CMD_DISCONNECT_NPAD, cmd_accept, "DisconnectNpad"},
    {HID_CMD_GET_PLAYER_LED_PATTERN, cmd_get_led_pattern, "GetPlayerLedPattern"},
    {HID_CMD_ACTIVATE_NPAD_WITH_REVISION, cmd_activate_npad, "ActivateNpadWithRevision"},
    {HID_CMD_SET_NPAD_JOY_HOLD_TYPE, cmd_set_hold_type, "SetNpadJoyHoldType"},
    {HID_CMD_GET_NPAD_JOY_HOLD_TYPE, cmd_get_hold_type, "GetNpadJoyHoldType"},
    {HID_CMD_SET_NPAD_JOY_ASSIGNMENT_MODE_SINGLE_BY_DEFAULT, cmd_set_joy_single,
     "SetNpadJoyAssignmentModeSingleByDefault"},
    {HID_CMD_SET_NPAD_JOY_ASSIGNMENT_MODE_SINGLE, cmd_set_joy_single,
     "SetNpadJoyAssignmentModeSingle"},
    {HID_CMD_SET_NPAD_JOY_ASSIGNMENT_MODE_DUAL, cmd_set_joy_dual, "SetNpadJoyAssignmentModeDual"},
    {HID_CMD_MERGE_SINGLE_JOY_AS_DUAL_JOY, cmd_accept, "MergeSingleJoyAsDualJoy"},
    {HID_CMD_SET_NPAD_HANDHELD_ACTIVATION_MODE, cmd_set_handheld_activation,
     "SetNpadHandheldActivationMode"},
    {HID_CMD_GET_NPAD_HANDHELD_ACTIVATION_MODE, cmd_get_handheld_activation,
     "GetNpadHandheldActivationMode"},
    {HID_CMD_GET_VIBRATION_DEVICE_INFO, cmd_get_vibration_device_info, "GetVibrationDeviceInfo"},
    {HID_CMD_SEND_VIBRATION_VALUE, cmd_send_vibration_value, "SendVibrationValue"},
    {HID_CMD_GET_ACTUAL_VIBRATION_VALUE, cmd_get_actual_vibration, "GetActualVibrationValue"},
    {HID_CMD_CREATE_ACTIVE_VIBRATION_DEVICE_LIST, cmd_create_vibration_device_list,
     "CreateActiveVibrationDeviceList"},
    {HID_CMD_PERMIT_VIBRATION, cmd_permit_vibration, "PermitVibration"},
    {HID_CMD_IS_VIBRATION_PERMITTED, cmd_is_vibration_permitted, "IsVibrationPermitted"},
    {HID_CMD_SEND_VIBRATION_VALUES, cmd_send_vibration_values, "SendVibrationValues"},
    {HID_CMD_IS_VIBRATION_DEVICE_MOUNTED, cmd_is_vibration_mounted, "IsVibrationDeviceMounted"},
};

static const Service_Command k_applet_resource_commands[] = {
    {HID_CMD_GET_SHARED_MEMORY_HANDLE, cmd_get_shared_memory_handle, "GetSharedMemoryHandle"},
};

static const Service_Command k_vibration_device_list_commands[] = {
    {HID_CMD_ACTIVATE_VIBRATION_DEVICE, cmd_activate_vibration_device, "ActivateVibrationDevice"},
};

const Service_Interface hid_interface = {
    .name = "hid",
    .commands = k_commands,
    .command_count = sizeof(k_commands) / sizeof(k_commands[0]),
    .pointer_buffer_size = HID_POINTER_BUFFER_BYTES,
};

const Service_Interface hid_applet_resource_interface = {
    .name = "IAppletResource",
    .commands = k_applet_resource_commands,
    .command_count = sizeof(k_applet_resource_commands) / sizeof(k_applet_resource_commands[0]),
    .pointer_buffer_size = HID_POINTER_BUFFER_BYTES,
};

const Service_Interface hid_vibration_device_list_interface = {
    .name = "IActiveVibrationDeviceList",
    .commands = k_vibration_device_list_commands,
    .command_count =
        sizeof(k_vibration_device_list_commands) / sizeof(k_vibration_device_list_commands[0]),
    .pointer_buffer_size = HID_POINTER_BUFFER_BYTES,
};
