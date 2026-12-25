/**
 * vi: the display service, with the buffer queue's binder driver. See
 * docs/DESIGN.md section 12, item 7, and section 13 ("The present path is
 * vi:"). It gives a program its first way to put a picture on the screen.
 *
 * Three interfaces over one state:
 *   vi:u                         IApplicationRootService
 *   IApplicationDisplayService   displays, layers, the vsync event
 *   IHOSBinderDriver             transactions on a layer's buffer_queue.h
 *
 * vi:s and vi:m are not registered: they are for system programs. libnx asks
 * for vi:m, then vi:s, then vi:u, and works with any of them.
 *
 * One display, "Default", 1280x720. A program draws to a layer: a "stray"
 * one it creates here, or a managed one that the applet service creates for
 * it with vi_create_managed_layer and it then opens. The applet resource
 * user id in OpenLayer is not checked: there is one process.
 *
 * Vsync is every VI_VSYNC_CYCLES of virtual time, on a fixed grid from 0.
 * At each one, in this order:
 *   1. the vsync event is signaled, if the guest has asked for it;
 *   2. each layer whose last frame has been up for its swap interval, and
 *      whose oldest queued frame has its fences reached, takes that frame.
 *      While the frame behind it is ready and has swap interval 0, the older
 *      one is dropped unseen;
 *   3. the visible layer's frame is copied to the framebuffer (present.h).
 *      With both framebuffer slots taken it stays queued (section 6).
 * The visible layer is the newest one that has queued a frame. The others
 * take their frames on time without showing them.
 *
 * Blocking. A layer's event (GetNativeHandle) is signaled exactly while a
 * DEQUEUE_BUFFER would succeed, and libnx waits on it first, so the thread
 * sleeps in the scheduler. Deviation: DEQUEUE_BUFFER with no free slot
 * answers WOULD_BLOCK at once even when asked to wait, since IPC has no
 * deferred replies. Logged once per layer.
 *
 * Unknown commands are NotImplemented, unknown transactions
 * BINDER_UNKNOWN_TRANSACTION, both logged (section 12).
 *
 * Other deviations:
 *   - Slots free up when their frame is copied, one frame earlier than on
 *     hardware (buffer_queue.h).
 *   - DEQUEUE_BUFFER ignores the size, format and usage asked for: the
 *     buffers are the guest's own.
 *   - AdjustRefcount and SetLayerScalingMode have no effect.
 */
#ifndef SWITCH_HLE_SERVICES_VI_VI_H
#define SWITCH_HLE_SERVICES_VI_VI_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "common/virtual_time.h"
#include "hle/hle.h"
#include "hle/services/nvdrv/nvdrv.h"
#include "hle/services/sm/sm.h"
#include "hle/services/vi/buffer_queue.h"

/* vi:u */
#define VI_CMD_GET_DISPLAY_SERVICE ((uint32_t)0)

/* IApplicationDisplayService. The other three session getters answer
 * VI_RESULT_NOT_AVAILABLE, as they do to vi:u on Horizon. */
#define VI_CMD_GET_RELAY_SERVICE ((uint32_t)100)
#define VI_CMD_GET_SYSTEM_DISPLAY_SERVICE ((uint32_t)101)
#define VI_CMD_GET_MANAGER_DISPLAY_SERVICE ((uint32_t)102)
#define VI_CMD_GET_INDIRECT_DISPLAY_SERVICE ((uint32_t)103)
#define VI_CMD_OPEN_DISPLAY ((uint32_t)1010)
#define VI_CMD_OPEN_DEFAULT_DISPLAY ((uint32_t)1011)
#define VI_CMD_CLOSE_DISPLAY ((uint32_t)1020)
#define VI_CMD_GET_DISPLAY_RESOLUTION ((uint32_t)1102)
#define VI_CMD_OPEN_LAYER ((uint32_t)2020)
#define VI_CMD_CLOSE_LAYER ((uint32_t)2021)
#define VI_CMD_CREATE_STRAY_LAYER ((uint32_t)2030)
#define VI_CMD_DESTROY_STRAY_LAYER ((uint32_t)2031)
#define VI_CMD_SET_LAYER_SCALING_MODE ((uint32_t)2101)
#define VI_CMD_GET_DISPLAY_VSYNC_EVENT ((uint32_t)5202)

/* IHOSBinderDriver. The Auto form differs only in its buffers. */
#define VI_CMD_TRANSACT_PARCEL ((uint32_t)0)
#define VI_CMD_ADJUST_REFCOUNT ((uint32_t)1)
#define VI_CMD_GET_NATIVE_HANDLE ((uint32_t)2)
#define VI_CMD_TRANSACT_PARCEL_AUTO ((uint32_t)3)

/* Module 114. 0x272 is what switchbrew records for a bad OpenLayer, used
 * here for every unknown display, layer or binder id, and when out of
 * layers. */
#define VI_RESULT_OPERATION_FAILED HLE_MAKE_RESULT(114, 1) /* 0x272 */
#define VI_RESULT_NOT_AVAILABLE HLE_MAKE_RESULT(114, 5)    /* 0xA72 */

#define VI_DISPLAY_NAME "Default"
#define VI_DISPLAY_NAME_BYTES 0x40u
#define VI_DISPLAY_ID ((uint64_t)1)
#define VI_DISPLAY_WIDTH 1280u
#define VI_DISPLAY_HEIGHT 720u
#define VI_VSYNC_HZ 60u
#define VI_VSYNC_CYCLES (VT_CPU_HZ / VI_VSYNC_HZ)
#define VI_MAX_LAYERS 4u
#define VI_POINTER_BUFFER_BYTES ((uint16_t)0) /* clients send every buffer mapped */

typedef enum VI_Layer_Kind {
  VI_LAYER_NONE = 0, /* free */
  VI_LAYER_STRAY,
  VI_LAYER_MANAGED,
} VI_Layer_Kind;

typedef struct VI_Layer {
  VI_Layer_Kind kind;
  bool open;        /* always, for a stray one */
  uint64_t id;      /* never reused until reset */
  int32_t binder_id; /* likewise; 1 upwards */
  uint32_t event;   /* Event_Pool slot; vi holds its writable half */
  bool warned_blocking;
  uint64_t next_frame_vsync; /* the first vsync that may take a frame */
  uint64_t frames_queued;    /* 0: cannot be the visible layer */
  Buffer_Queue queue;
} VI_Layer;

typedef struct VI_Context {
  HLE_Context *hle;
  Nvdrv_Context *nvdrv; /* nvmap objects and syncpoints */
  VI_Layer layers[VI_MAX_LAYERS];
  uint64_t next_layer_id;
  int32_t next_binder_id;
  uint32_t vsync_event; /* Event_Pool slot; EVENT_NO_SLOT until first asked for */
  uint64_t vsync_count; /* vsyncs on the grid so far */
} VI_Context;

/* Both pointers must outlive the context. */
void vi_init(VI_Context *vi, HLE_Context *hle, Nvdrv_Context *nvdrv);
/* Back to its state after vi_init. Called on program unload, BEFORE
 * nvdrv_reset and hle_reset_process_state. */
void vi_reset(VI_Context *vi);
/* Registers vi:u. sm_register_service's errors. */
Error vi_register(VI_Context *vi, SM_Context *sm);

/* Runs the vsync that is due at virtual time `now`, if there is one. From
 * the scheduler's round handler, after nvdrv_drain_completions. If several
 * have passed, it runs once and the count catches up. */
void vi_update(VI_Context *vi, uint64_t now);
/* When the next vsync that matters is due: SCHEDULER_NO_DEADLINE unless a
 * layer has a frame queued or the guest holds the vsync event. So an idle
 * program without a display still counts as waiting for the host. */
uint64_t vi_next_deadline(const VI_Context *vi, uint64_t now);

/* For the applet service: a layer the guest opens with OpenLayer. False if
 * VI_MAX_LAYERS exist. */
bool vi_create_managed_layer(VI_Context *vi, uint64_t *out_layer_id);
/* Closes it too. False if it is not a managed layer. */
bool vi_destroy_managed_layer(VI_Context *vi, uint64_t layer_id);

extern const Service_Interface vi_root_interface;
extern const Service_Interface vi_display_interface;
extern const Service_Interface vi_binder_interface;

#endif /* SWITCH_HLE_SERVICES_VI_VI_H */
