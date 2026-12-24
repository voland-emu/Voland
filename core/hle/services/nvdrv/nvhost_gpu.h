/**
 * /dev/nvhost-gpu: GPU channels. See docs/DESIGN.md sections 12 (item 6)
 * and 13. Each open file is one channel.
 *
 * THIS IS A STUB: nothing is drawn. A submission takes its fence from the
 * channel's syncpoint and completes at once, through the completion ring,
 * so the guest sees it at the next scheduler round. The pushbuffers the
 * entries point at are not read. Until Phase 4 decodes them:
 *   - semaphores and timestamps the commands would write stay unwritten,
 *     so a program that polls one waits forever;
 *   - only this channel's own syncpoint advances;
 *   - an input fence (FENCE_WAIT) is checked but not waited for.
 *
 * Fences. SUBMIT_GPFIFO (entries follow the argument) and KICKOFF_PB
 * (Ioctl2: entries in the second buffer) do the same thing. With INCREMENT,
 * fence.value on input says how many times the commands themselves
 * increment the syncpoint; libnx always counts its own that way. With
 * FENCE_GET the driver adds one increment of its own. The fence returned is
 * (syncpoint, max after both).
 *
 * Ioctls: SET_NVMAP_FD, SET_TIMEOUT, SUBMIT_GPFIFO, ALLOC_OBJ_CTX,
 * ZCULL_BIND, SET_ERROR_NOTIFIER, SET_PRIORITY, GET_ERROR_INFO,
 * GET_ERROR_NOTIFICATION, ALLOC_GPFIFO_EX, ALLOC_GPFIFO_EX2, KICKOFF_PB,
 * SET_TIMESLICE, SET_USER_DATA, GET_USER_DATA. The settings among them are
 * stored and change nothing.
 *
 * Events: id 3, the error notifier, which is never signaled because nothing
 * can fail yet. Ids 1 and 2 (shader breakpoints) are not provided.
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_NVHOST_GPU_H
#define SWITCH_HLE_SERVICES_NVDRV_NVHOST_GPU_H

#include "hle/services/nvdrv/nv_device.h"

#define NVHOST_GPU_PATH "/dev/nvhost-gpu"

#define NVHOST_GPU_IOCTL_SET_USER_DATA NV_IOCTL_ID(0x47, 0x14)
#define NVHOST_GPU_IOCTL_GET_USER_DATA NV_IOCTL_ID(0x47, 0x15)
#define NVHOST_GPU_IOCTL_SET_NVMAP_FD NV_IOCTL_ID(0x48, 0x01)
#define NVHOST_GPU_IOCTL_SET_TIMEOUT NV_IOCTL_ID(0x48, 0x03)
#define NVHOST_GPU_IOCTL_SUBMIT_GPFIFO NV_IOCTL_ID(0x48, 0x08)
#define NVHOST_GPU_IOCTL_ALLOC_OBJ_CTX NV_IOCTL_ID(0x48, 0x09)
#define NVHOST_GPU_IOCTL_ZCULL_BIND NV_IOCTL_ID(0x48, 0x0B)
#define NVHOST_GPU_IOCTL_SET_ERROR_NOTIFIER NV_IOCTL_ID(0x48, 0x0C)
#define NVHOST_GPU_IOCTL_SET_PRIORITY NV_IOCTL_ID(0x48, 0x0D)
#define NVHOST_GPU_IOCTL_GET_ERROR_INFO NV_IOCTL_ID(0x48, 0x16)
#define NVHOST_GPU_IOCTL_GET_ERROR_NOTIFICATION NV_IOCTL_ID(0x48, 0x17)
#define NVHOST_GPU_IOCTL_ALLOC_GPFIFO_EX NV_IOCTL_ID(0x48, 0x18)
#define NVHOST_GPU_IOCTL_ALLOC_GPFIFO_EX2 NV_IOCTL_ID(0x48, 0x1A)
#define NVHOST_GPU_IOCTL_KICKOFF_PB NV_IOCTL_ID(0x48, 0x1B)
#define NVHOST_GPU_IOCTL_SET_TIMESLICE NV_IOCTL_ID(0x48, 0x1D)

/* Arguments, in guest layout. SET_NVMAP_FD, SET_TIMEOUT, SET_PRIORITY and
 * SET_TIMESLICE take a lone u32, SET_USER_DATA and GET_USER_DATA a u64. */
typedef struct Nv_Fence {
  uint32_t syncpoint_id;
  uint32_t value;
} Nv_Fence;

typedef struct Nvhost_Gpu_Submit_Args {
  uint64_t entries_address; /* ignored */
  uint32_t entry_count;
  uint32_t flags; /* NVHOST_GPU_SUBMIT_*; out: 0 */
  Nv_Fence fence; /* in/out; see the file comment */
  /* SUBMIT_GPFIFO: entry_count entries follow. */
} Nvhost_Gpu_Submit_Args;

/* One pushbuffer segment: GPU address [0:40), flags, size in words
 * [42:63), sync [63]. Phase 4 decodes it. */
typedef uint64_t Nvhost_Gpu_Gpfifo_Entry;

typedef struct Nvhost_Gpu_Alloc_Obj_Ctx_Args {
  uint32_t class_number; /* one of the *_class values in Nvhost_Gpu_Characteristics */
  uint32_t flags;
  uint64_t object_id; /* out: 0 */
} Nvhost_Gpu_Alloc_Obj_Ctx_Args;

typedef struct Nvhost_Gpu_Zcull_Bind_Args {
  uint64_t gpu_va;
  uint32_t mode;
  uint32_t reserved;
} Nvhost_Gpu_Zcull_Bind_Args;

typedef struct Nvhost_Gpu_Error_Notifier_Args {
  uint64_t offset; /* ignored */
  uint64_t size;   /* ignored */
  uint32_t enable;
  uint32_t reserved;
} Nvhost_Gpu_Error_Notifier_Args;

#define NVHOST_GPU_ERROR_INFO_WORDS 32u /* GET_ERROR_INFO: type (0, no error), then details */

typedef struct Nvhost_Gpu_Error_Notification {
  uint64_t timestamp;
  uint32_t info32;
  uint16_t info16;
  uint16_t status;
} Nvhost_Gpu_Error_Notification; /* all zero: there is none */

typedef struct Nvhost_Gpu_Alloc_Gpfifo_Args {
  uint32_t entry_count;
  uint32_t job_count;
  uint32_t flags;
  Nv_Fence fence; /* out: the channel's syncpoint and its current max */
  uint32_t reserved[3];
} Nvhost_Gpu_Alloc_Gpfifo_Args;

_Static_assert(sizeof(Nvhost_Gpu_Submit_Args) == 24 &&
                   sizeof(Nvhost_Gpu_Alloc_Obj_Ctx_Args) == 16 &&
                   sizeof(Nvhost_Gpu_Zcull_Bind_Args) == 16 &&
                   sizeof(Nvhost_Gpu_Error_Notifier_Args) == 24 &&
                   sizeof(Nvhost_Gpu_Error_Notification) == 16 &&
                   sizeof(Nvhost_Gpu_Alloc_Gpfifo_Args) == 32,
               "nvhost-gpu argument sizes are the ioctl ABI");

#define NVHOST_GPU_SUBMIT_FENCE_WAIT (1u << 0) /* fence is one to wait for */
#define NVHOST_GPU_SUBMIT_FENCE_GET (1u << 1)
#define NVHOST_GPU_SUBMIT_INCREMENT (1u << 8) /* fence.value is an increment count */

#define NVHOST_GPU_EVENT_ERROR_NOTIFIER 3u

#define NVHOST_GPU_CHANNEL_CAPACITY 32u

typedef struct Nvhost_Channel {
  bool in_use;
  uint32_t address_space; /* NVHOST_AS_NONE until bound */
  uint32_t syncpoint_id;  /* SYNCPOINT_NONE until ALLOC_GPFIFO_EX* */
  uint32_t gpfifo_entry_count;
  uint32_t object_class; /* 0 until ALLOC_OBJ_CTX */
  uint32_t error_event;  /* Event_Pool slot; EVENT_NO_SLOT until queried */
  /* Settings: stored only. */
  uint32_t nvmap_file;
  uint32_t timeout;
  uint32_t priority;
  uint32_t timeslice;
  bool error_notifier_enabled;
  uint64_t user_data;
} Nvhost_Channel;

typedef struct Nvhost_Channel_Table {
  Nvhost_Channel channels[NVHOST_GPU_CHANNEL_CAPACITY];
} Nvhost_Channel_Table;

extern const Nv_Device nvhost_gpu_device;

/* BIND_CHANNEL's other half: gives the channel a reference to the address
 * space. INVALID_STATE if it already has one; hardware cannot rebind. */
Nv_Error nvhost_gpu_bind_address_space(Nvdrv_Context *nvdrv, uint32_t channel,
                                       uint32_t address_space);

/* Ioctl results:
 *   ALLOC_GPFIFO_EX*  INVALID_STATE before an address space is bound;
 *                     ALREADY_ALLOCATED the second time; BAD_PARAMETER for
 *                     no entries; INSUFFICIENT_MEMORY with no syncpoint left
 *   ALLOC_OBJ_CTX     INVALID_STATE before an address space is bound;
 *                     BAD_PARAMETER for a class this GPU does not have
 *   submit            INVALID_STATE before ALLOC_GPFIFO_EX*; INVALID_SIZE
 *                     for more entries than that allocated or than were
 *                     passed; BAD_PARAMETER for a fence to wait for that
 *                     names no syncpoint, FENCE_WAIT with INCREMENT, or
 *                     2^31 increments or more.
 *                     BUSY if the completion ring is full: nothing was
 *                     submitted, and libnx sleeps and tries again */

#endif /* SWITCH_HLE_SERVICES_NVDRV_NVHOST_GPU_H */
