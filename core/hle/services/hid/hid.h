/**
 * hid: controllers and touch (DESIGN.md §12, item 5; §18). A program sets up
 * what it supports through commands, then reads states from shared memory
 * (hid_shared_memory.h) without any call.
 *
 * Interfaces: hid, IAppletResource (the shared memory handle) and
 * IActiveVibrationDeviceList.
 *
 * Sampling. Every HID_SAMPLE_CYCLES of virtual time, on a fixed grid from 0,
 * the newest input region state is pushed as one sample. hid_update does it
 * from the scheduler's round handler. When several samples are due, as after
 * an idle spell, all are pushed with the same state, up to a full lifo: a
 * program that reads "the last n" finds n. Sampling alone never sets a
 * scheduler deadline: a program sees new samples when it next runs, and one
 * that is asleep with nothing else to come still counts as waiting for the
 * host.
 *
 * Controllers. Slot n of the input region is player n + 1, always. Players 1
 * to 8 are independent (§20). A controller shows up once
 *   - the program has activated npads,
 *   - its slot is connected, and
 *   - npad_choose_style finds a style in the supported set whose npad id is
 *     in the supported ids.
 * This is worked out again at every sample and after every command that
 * changes one of them. When an npad's style changes, its style set event is
 * signaled and its motors stop. The event is signaled once more whenever it
 * is acquired, so that a program that only reads styles after a wait sees
 * the controllers that were there before.
 *
 * Output. Vibration values and player lights go to the output region. That
 * has one motor pair per slot where a controller has two (left and right),
 * so each band carries the stronger of the two.
 *
 * Deviations:
 *   - No motion states; starting and stopping the sensors is accepted.
 *   - Debug pad, mouse, keyboard and gesture can be activated, and stay empty.
 *   - Joy-Con assignment, handheld activation and hold type are kept and read
 *     back. Only the hold type changes states; two single Joy-Cons are never
 *     merged into a pair.
 *   - The pid and applet resource user id are not checked: there is one
 *     process.
 * Unknown commands are NotImplemented and logged (§12).
 */
#ifndef SWITCH_HLE_SERVICES_HID_HID_H
#define SWITCH_HLE_SERVICES_HID_HID_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "common/virtual_time.h"
#include "hle/hle.h"
#include "hle/services/hid/hid_shared_memory.h"
#include "hle/services/hid/input_region.h"
#include "hle/services/hid/npad.h"
#include "hle/services/sm/sm.h"

/* hid. Those marked * are accepted without effect. */
#define HID_CMD_CREATE_APPLET_RESOURCE ((uint32_t)0)
#define HID_CMD_ACTIVATE_DEBUG_PAD ((uint32_t)1)       /* * */
#define HID_CMD_ACTIVATE_TOUCH_SCREEN ((uint32_t)11)
#define HID_CMD_ACTIVATE_MOUSE ((uint32_t)21)          /* * */
#define HID_CMD_ACTIVATE_KEYBOARD ((uint32_t)31)       /* * */
#define HID_CMD_START_SIX_AXIS_SENSOR ((uint32_t)66)   /* * */
#define HID_CMD_STOP_SIX_AXIS_SENSOR ((uint32_t)67)    /* * */
#define HID_CMD_ACTIVATE_GESTURE ((uint32_t)91)        /* * */
#define HID_CMD_SET_SUPPORTED_NPAD_STYLE_SET ((uint32_t)100)
#define HID_CMD_GET_SUPPORTED_NPAD_STYLE_SET ((uint32_t)101)
#define HID_CMD_SET_SUPPORTED_NPAD_ID_TYPE ((uint32_t)102)
#define HID_CMD_ACTIVATE_NPAD ((uint32_t)103)
#define HID_CMD_DEACTIVATE_NPAD ((uint32_t)104)
#define HID_CMD_ACQUIRE_NPAD_STYLE_SET_UPDATE_EVENT_HANDLE ((uint32_t)106)
#define HID_CMD_DISCONNECT_NPAD ((uint32_t)107)        /* * the host owns connections */
#define HID_CMD_GET_PLAYER_LED_PATTERN ((uint32_t)108)
#define HID_CMD_ACTIVATE_NPAD_WITH_REVISION ((uint32_t)109)
#define HID_CMD_SET_NPAD_JOY_HOLD_TYPE ((uint32_t)120)
#define HID_CMD_GET_NPAD_JOY_HOLD_TYPE ((uint32_t)121)
#define HID_CMD_SET_NPAD_JOY_ASSIGNMENT_MODE_SINGLE_BY_DEFAULT ((uint32_t)122)
#define HID_CMD_SET_NPAD_JOY_ASSIGNMENT_MODE_SINGLE ((uint32_t)123)
#define HID_CMD_SET_NPAD_JOY_ASSIGNMENT_MODE_DUAL ((uint32_t)124)
#define HID_CMD_MERGE_SINGLE_JOY_AS_DUAL_JOY ((uint32_t)125) /* * */
#define HID_CMD_SET_NPAD_HANDHELD_ACTIVATION_MODE ((uint32_t)128)
#define HID_CMD_GET_NPAD_HANDHELD_ACTIVATION_MODE ((uint32_t)129)
#define HID_CMD_GET_VIBRATION_DEVICE_INFO ((uint32_t)200)
#define HID_CMD_SEND_VIBRATION_VALUE ((uint32_t)201)
#define HID_CMD_GET_ACTUAL_VIBRATION_VALUE ((uint32_t)202)
#define HID_CMD_CREATE_ACTIVE_VIBRATION_DEVICE_LIST ((uint32_t)203)
#define HID_CMD_PERMIT_VIBRATION ((uint32_t)204)
#define HID_CMD_IS_VIBRATION_PERMITTED ((uint32_t)205)
#define HID_CMD_SEND_VIBRATION_VALUES ((uint32_t)206)
#define HID_CMD_IS_VIBRATION_DEVICE_MOUNTED ((uint32_t)211)

/* IAppletResource */
#define HID_CMD_GET_SHARED_MEMORY_HANDLE ((uint32_t)0)
/* IActiveVibrationDeviceList */
#define HID_CMD_ACTIVATE_VIBRATION_DEVICE ((uint32_t)0) /* * */

/* Module 202. Also the answer for a vibration device handle naming a player
 * or motor that does not exist: Horizon's value for that is not known. */
#define HID_RESULT_NPAD_ID_OUT_OF_RANGE HLE_MAKE_RESULT(202, 709) /* 0x58ACA */

#define HID_SAMPLE_HZ 200u /* 5 ms */
#define HID_SAMPLE_CYCLES (VT_CPU_HZ / HID_SAMPLE_HZ)
#define HID_MOTORS 2u /* left, right */
/* SetSupportedNpadIdType's list and both SendVibrationValues lists fit. */
#define HID_POINTER_BUFFER_BYTES ((uint16_t)0x1000)

typedef struct Hid_Vibration {
  float amplitude_low; /* 0 to 1 */
  float frequency_low; /* Hz */
  float amplitude_high;
  float frequency_high;
} Hid_Vibration;
_Static_assert(sizeof(Hid_Vibration) == 0x10, "vibration values are wire format");

/* One of the ten npads. */
typedef struct Hid_Npad_Slot {
  uint32_t style; /* the style bit it shows; 0: not connected */
  uint32_t joy_assignment_mode;
  uint32_t style_event; /* Event_Pool slot; EVENT_NO_SLOT until asked for */
  Hid_Vibration vibration[HID_MOTORS]; /* as last sent, to be read back */
} Hid_Npad_Slot;

typedef struct Hid_Context {
  HLE_Context *hle;
  uint32_t shared_memory; /* Shared_Memory_Pool slot; SHARED_MEMORY_NO_SLOT
                           * until GetSharedMemoryHandle */
  bool npad_active;
  bool touch_active;
  bool vibration_permitted; /* true from the start */
  uint32_t supported_styles;
  uint32_t supported_npads; /* bit = npad index */
  Npad_Joy_Hold_Type hold_type;
  uint64_t handheld_activation_mode;
  Hid_Npad_Slot npads[NPAD_COUNT];
  /* The last consistent reads: a torn read keeps them (input_region.h). */
  Input_Pad pads[INPUT_SLOT_COUNT];
  Input_Touch touch;
  uint64_t sample_count; /* samples on the grid so far; also their number */
} Hid_Context;

/* `hle` must outlive the context. */
void hid_init(Hid_Context *hid, HLE_Context *hle);
/* Back to its state after hid_init, and the output region silent and dark.
 * On program unload, before hle_reset_process_state. */
void hid_reset(Hid_Context *hid);
/* Registers hid. sm_register_service's errors. */
Error hid_register(Hid_Context *hid, SM_Context *sm);

/* Pushes the samples due at virtual time `now`. From the scheduler's round
 * handler. */
void hid_update(Hid_Context *hid, uint64_t now);
/* The next sample's time while the guest holds a style set event, so that a
 * thread asleep on one wakes when a controller connects; else
 * SCHEDULER_NO_DEADLINE. */
uint64_t hid_next_deadline(const Hid_Context *hid, uint64_t now);

extern const Service_Interface hid_interface;
extern const Service_Interface hid_applet_resource_interface;
extern const Service_Interface hid_vibration_device_list_interface;

#endif /* SWITCH_HLE_SERVICES_HID_HID_H */
