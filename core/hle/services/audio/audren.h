/**
 * audren:u: the audio renderer service (DESIGN.md §12, item 10; §14). Most
 * programs, libnx's audrv driver among them, play through it: they describe
 * voices and mixes in an update, and the service renders a tick of sound
 * every 5 ms (audio_renderer.h).
 *
 * Interfaces: IAudioRendererManager (audren:u), IAudioRenderer and
 * IAudioDevice.
 *
 * The renderer's event is signaled at every tick while it is started; that is
 * what paces a program's audio thread. An update takes effect at the next
 * tick, and its reply says how far the voices had come at the last one.
 *
 * GetWorkBufferSize. On the console the renderer's state lives in memory the
 * program lends as transfer memory. Voland's does not: it checks that the
 * size passed to Open is at least what it asked for, and touches nothing.
 *
 * Deviations, besides audio_renderer.h's:
 *   - Manual execution (OpenAudioRendererForManualExecution) is
 *     NotImplemented.
 *   - The rendering time limit and voice drop parameter are kept and read
 *     back.
 *   - The devices are a fixed list with one volume each, and the active one
 *     is always the speaker, matching the handheld mode applet reports. The
 *     device events exist and are never signaled.
 *   - The work buffer and process handles, pid and applet resource user id
 *     are not checked: there is one process.
 * Unknown commands are NotImplemented and logged (§12).
 */
#ifndef SWITCH_HLE_SERVICES_AUDIO_AUDREN_H
#define SWITCH_HLE_SERVICES_AUDIO_AUDREN_H

#include <stdbool.h>
#include <stdint.h>

#include "audio/audio_output.h"
#include "common/result.h"
#include "hle/hle.h"
#include "hle/kernel/ipc.h"
#include "hle/services/audio/audio_renderer.h"
#include "hle/services/sm/sm.h"

/* IAudioRendererManager */
#define AUDREN_CMD_OPEN_AUDIO_RENDERER ((uint32_t)0)
#define AUDREN_CMD_GET_WORK_BUFFER_SIZE ((uint32_t)1)
#define AUDREN_CMD_GET_AUDIO_DEVICE_SERVICE ((uint32_t)2)
#define AUDREN_CMD_GET_AUDIO_DEVICE_SERVICE_WITH_REVISION ((uint32_t)4)

/* IAudioRenderer */
#define AUDREN_CMD_GET_SAMPLE_RATE ((uint32_t)0)
#define AUDREN_CMD_GET_SAMPLE_COUNT ((uint32_t)1)
#define AUDREN_CMD_GET_MIX_BUFFER_COUNT ((uint32_t)2)
#define AUDREN_CMD_GET_STATE ((uint32_t)3)
#define AUDREN_CMD_REQUEST_UPDATE ((uint32_t)4)
#define AUDREN_CMD_START ((uint32_t)5)
#define AUDREN_CMD_STOP ((uint32_t)6)
#define AUDREN_CMD_QUERY_SYSTEM_EVENT ((uint32_t)7)
#define AUDREN_CMD_SET_RENDERING_TIME_LIMIT ((uint32_t)8)
#define AUDREN_CMD_GET_RENDERING_TIME_LIMIT ((uint32_t)9)
#define AUDREN_CMD_REQUEST_UPDATE_AUTO ((uint32_t)10)
#define AUDREN_CMD_SET_VOICE_DROP_PARAMETER ((uint32_t)12)
#define AUDREN_CMD_GET_VOICE_DROP_PARAMETER ((uint32_t)13)

/* IAudioDevice */
#define AUDREN_DEVICE_CMD_LIST_NAMES ((uint32_t)0)
#define AUDREN_DEVICE_CMD_SET_VOLUME ((uint32_t)1)
#define AUDREN_DEVICE_CMD_GET_VOLUME ((uint32_t)2)
#define AUDREN_DEVICE_CMD_GET_ACTIVE_NAME ((uint32_t)3)
#define AUDREN_DEVICE_CMD_QUERY_SYSTEM_EVENT ((uint32_t)4)
#define AUDREN_DEVICE_CMD_GET_ACTIVE_CHANNEL_COUNT ((uint32_t)5) /* 2 */
#define AUDREN_DEVICE_CMD_LIST_NAMES_AUTO ((uint32_t)6)
#define AUDREN_DEVICE_CMD_SET_VOLUME_AUTO ((uint32_t)7)
#define AUDREN_DEVICE_CMD_GET_VOLUME_AUTO ((uint32_t)8)
#define AUDREN_DEVICE_CMD_GET_ACTIVE_NAME_AUTO ((uint32_t)10)
#define AUDREN_DEVICE_CMD_QUERY_INPUT_EVENT ((uint32_t)11)
#define AUDREN_DEVICE_CMD_QUERY_OUTPUT_EVENT ((uint32_t)12)

#define AUDREN_MAX_RENDERERS 2u
#define AUDREN_POINTER_BUFFER_BYTES ((uint16_t)0x1000)
#define AUDREN_DEFAULT_TIME_LIMIT_PERCENT 100u
/* What GetWorkBufferSize answers: a base and a share per voice, in whole
 * pages. A plausible amount for a program to set aside, and no more. */
#define AUDREN_WORK_BUFFER_BASE_BYTES ((uint64_t)0x40000)
#define AUDREN_WORK_BUFFER_VOICE_BYTES ((uint64_t)0x800)

/* libnx passes names through and says none of them, and none has been checked
 * on a console: these are the names other documentation gives. */
typedef enum Audren_Device {
  AUDREN_DEVICE_HEADPHONES = 0, /* "AudioStereoJackOutput" */
  AUDREN_DEVICE_SPEAKER,        /* "AudioBuiltInSpeakerOutput" */
  AUDREN_DEVICE_TV,             /* "AudioTvOutput" */
  AUDREN_DEVICE_COUNT,
} Audren_Device;

typedef enum Audren_Device_Event {
  AUDREN_DEVICE_EVENT_SYSTEM = 0,
  AUDREN_DEVICE_EVENT_INPUT,
  AUDREN_DEVICE_EVENT_OUTPUT,
  AUDREN_DEVICE_EVENT_COUNT,
} Audren_Device_Event;

typedef struct Audren_Context Audren_Context;

typedef struct Audren_Session {
  Audren_Context *owner;
  uint32_t references; /* 0: free */
  bool started;
  uint32_t event; /* Event_Pool slot; EVENT_NO_SLOT until asked for */
  uint32_t time_limit_percent;
  float voice_drop_parameter;
  Audio_Renderer renderer;
} Audren_Session;

/* About 1.4 MiB, in the emulator's service arena. */
struct Audren_Context {
  HLE_Context *hle;
  Audren_Session sessions[AUDREN_MAX_RENDERERS];
  float volumes[AUDREN_DEVICE_COUNT];
  uint32_t device_events[AUDREN_DEVICE_EVENT_COUNT];
};

/* As audout_init, audout_reset and audout_register (audout.h). */
void audren_init(Audren_Context *audren, HLE_Context *hle);
void audren_reset(Audren_Context *audren);
Error audren_register(Audren_Context *audren, SM_Context *sm, Audio_Output *output);

extern const Service_Interface audren_manager_interface;
extern const Service_Interface audren_renderer_interface;
extern const Service_Interface audren_device_interface;

#endif /* SWITCH_HLE_SERVICES_AUDIO_AUDREN_H */
