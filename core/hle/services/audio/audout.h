/**
 * audout:u: plain playback (DESIGN.md §12, item 10; §14). A program appends
 * buffers of 48 kHz 16-bit samples to an IAudioOut, which plays them in order
 * and hands each back once its last sample is out.
 *
 * Interfaces: IAudioOutManager (audout:u) and IAudioOut.
 *
 * Buffers. The guest's 40-byte AudioOutBuffer says where the samples are; the
 * tag it is known by is the value passed next to it. Samples are read through
 * vmm when the tick that plays them comes, a tick at a time, so the program
 * must leave a queued buffer alone, as on the console. After the tick that
 * plays a buffer's last sample the buffer is released: its tag is kept for
 * GetReleasedAudioOutBuffers and the buffer event is signaled. A tick goes on
 * into the next buffer without a gap. Running out is silence, in time with
 * everything else, for as long as the output is started.
 *
 * Deviations:
 *   - Samples that cannot be read play as silence, and are logged once.
 *   - Which device is meant only has to be "" or "DeviceOut".
 *   - The process handle, pid and applet resource user id are not checked:
 *     there is one process.
 *   - Stop releases every buffer still queued. The console's own behavior is
 *     not confirmed; this one never leaves a program waiting for a buffer.
 * audout:a and audout:d went away with 11.0.0 and are not registered.
 * Unknown commands are NotImplemented and logged (§12).
 */
#ifndef SWITCH_HLE_SERVICES_AUDIO_AUDOUT_H
#define SWITCH_HLE_SERVICES_AUDIO_AUDOUT_H

#include <stdbool.h>
#include <stdint.h>

#include "audio/audio_output.h"
#include "common/result.h"
#include "hle/hle.h"
#include "hle/kernel/ipc.h"
#include "hle/services/sm/sm.h"

/* IAudioOutManager. The Auto forms (3.0.0+) differ in how the client passes
 * its buffers only. */
#define AUDOUT_CMD_LIST_AUDIO_OUTS ((uint32_t)0)
#define AUDOUT_CMD_OPEN_AUDIO_OUT ((uint32_t)1)
#define AUDOUT_CMD_LIST_AUDIO_OUTS_AUTO ((uint32_t)2)
#define AUDOUT_CMD_OPEN_AUDIO_OUT_AUTO ((uint32_t)3)

/* IAudioOut */
#define AUDOUT_CMD_GET_STATE ((uint32_t)0)
#define AUDOUT_CMD_START ((uint32_t)1)
#define AUDOUT_CMD_STOP ((uint32_t)2)
#define AUDOUT_CMD_APPEND_BUFFER ((uint32_t)3)
#define AUDOUT_CMD_REGISTER_BUFFER_EVENT ((uint32_t)4)
#define AUDOUT_CMD_GET_RELEASED_BUFFERS ((uint32_t)5)
#define AUDOUT_CMD_CONTAINS_BUFFER ((uint32_t)6)
#define AUDOUT_CMD_APPEND_BUFFER_AUTO ((uint32_t)7)
#define AUDOUT_CMD_GET_RELEASED_BUFFERS_AUTO ((uint32_t)8)
#define AUDOUT_CMD_GET_BUFFER_COUNT ((uint32_t)9)
#define AUDOUT_CMD_GET_PLAYED_SAMPLE_COUNT ((uint32_t)10)
#define AUDOUT_CMD_FLUSH_BUFFERS ((uint32_t)11)
#define AUDOUT_CMD_SET_VOLUME ((uint32_t)12)
#define AUDOUT_CMD_GET_VOLUME ((uint32_t)13)

#define AUDOUT_DEVICE_NAME "DeviceOut"
#define AUDOUT_DEVICE_NAME_BYTES 0x100u
#define AUDOUT_SAMPLE_RATE_HZ 48000u /* the only one; 0 asks for it */
#define AUDOUT_DEFAULT_CHANNELS 2u   /* for 0; also 1 and 6. Only the low half
                                      * of the word: libnx fills the rest */
#define AUDOUT_MAX_SESSIONS 4u       /* Voland's own; the next is OUT_OF_RESOURCE */
#define AUDOUT_MAX_BUFFERS 32u       /* queued and released together */
#define AUDOUT_POINTER_BUFFER_BYTES ((uint16_t)0x1000)

typedef enum Audout_State { AUDOUT_STARTED = 0, AUDOUT_STOPPED = 1 } Audout_State;

/* What AppendAudioOutBuffer passes. */
typedef struct Audout_Buffer_Wire {
  uint64_t next; /* unused */
  uint64_t samples;
  uint64_t capacity;
  uint64_t size; /* bytes to play */
  uint64_t offset;
} Audout_Buffer_Wire;
_Static_assert(sizeof(Audout_Buffer_Wire) == 0x28, "audio out buffers are wire format");

typedef struct Audout_Buffer {
  uint64_t tag;
  uint64_t samples; /* guest address of the first one, the offset added */
  uint64_t frames;
} Audout_Buffer;

typedef struct Audout_Context Audout_Context;

typedef struct Audout_Session {
  Audout_Context *owner;
  uint32_t references; /* 0: free */
  Audout_State state;
  uint32_t channels;
  float volume;             /* as set, to be read back */
  int32_t gain, last_gain;  /* Q15 now, and at the last tick's end */
  uint32_t buffer_event;    /* Event_Pool slot; EVENT_NO_SLOT until asked for */
  /* A ring: `released_count` tags to hand back, then `queued_count` buffers
   * to play. */
  Audout_Buffer buffers[AUDOUT_MAX_BUFFERS];
  uint32_t first, released_count, queued_count;
  uint64_t position;      /* frames of the first queued buffer already out */
  uint64_t played_frames; /* since Open */
  bool read_fault_logged;
} Audout_Session;

struct Audout_Context {
  HLE_Context *hle;
  Audout_Session sessions[AUDOUT_MAX_SESSIONS];
};

/* `hle` must outlive the context. */
void audout_init(Audout_Context *audout, HLE_Context *hle);
/* Back to its state after audout_init. On program unload, before
 * hle_reset_process_state. */
void audout_reset(Audout_Context *audout);
/* Registers audout:u, and the context as a source of `output`. Errors of
 * sm_register_service and audio_output_add_source. */
Error audout_register(Audout_Context *audout, SM_Context *sm, Audio_Output *output);

extern const Service_Interface audout_manager_interface;
extern const Service_Interface audout_interface;

#endif /* SWITCH_HLE_SERVICES_AUDIO_AUDOUT_H */
