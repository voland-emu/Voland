/**
 * /dev/nvhost-ctrl: syncpoint reads and waits. See docs/DESIGN.md section
 * 13 ("The reverse path").
 *
 * A guest thread waits for a fence in two steps. It asks this device to
 * wait on (syncpoint, threshold) through one of 64 event slots; if the
 * fence is not reached yet the ioctl returns NV_ERROR_TIMEOUT AT ONCE and
 * arms the slot. The thread then waits on that slot's kernel event with
 * WaitSynchronization. So no ioctl blocks (CLAUDE.md rule 3), and the
 * thread sleeps in the scheduler like any other.
 *
 * Slot life: FREE -> (ALLOC_EVENT, or WAIT_EVENT picking one) IDLE ->
 * (a wait that is not reached yet) ARMED -> IDLE, by the syncpoint reaching
 * the threshold, which signals the event, or by CLEAR_EVENT_WAIT, which
 * does not. Arming a slot and clearing it both clear its kernel event, so
 * a signal left over from an abandoned wait cannot end the next one early.
 *
 * Slots are shared by every open nvhost-ctrl file and go with the last.
 *
 * Event ids (QueryEvent, and the `value` a timed-out wait returns):
 *   new  slot | (syncpoint & 0xFFF) << 16 | 1 << 28   from WAIT_EVENT
 *   old  slot | syncpoint << 4                        from WAIT_EVENT_EX
 * Bit 28 tells them apart. An old id cannot be decoded when its slot is
 * above 15, so only slots 0 to 15 are found by one; libnx builds new ids
 * itself after WAIT_EVENT_EX and ignores the returned value.
 * CLEAR_EVENT_WAIT is documented as taking a slot, but libnx passes it a
 * new id. Both work: only the slot bits are read.
 *
 * Deviation: SYNCPT_WAIT and SYNCPT_WAITEX block inside the driver on
 * hardware. A handler cannot, and IPC has no deferred replies yet, so an
 * unreached fence is NV_ERROR_TIMEOUT immediately, whatever the timeout,
 * with a log line. libnx's fences never use them.
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_NVHOST_CTRL_H
#define SWITCH_HLE_SERVICES_NVDRV_NVHOST_CTRL_H

#include "hle/services/nvdrv/nv_device.h"

#define NVHOST_CTRL_PATH "/dev/nvhost-ctrl"

#define NVHOST_CTRL_IOCTL_SYNCPT_READ NV_IOCTL_ID(0x00, 0x14)
#define NVHOST_CTRL_IOCTL_SYNCPT_INCR NV_IOCTL_ID(0x00, 0x15)
#define NVHOST_CTRL_IOCTL_SYNCPT_WAIT NV_IOCTL_ID(0x00, 0x16)
#define NVHOST_CTRL_IOCTL_SYNCPT_WAITEX NV_IOCTL_ID(0x00, 0x19)
#define NVHOST_CTRL_IOCTL_SYNCPT_READ_MAX NV_IOCTL_ID(0x00, 0x1A)
/* Settings exist only on development consoles: always NOT_SUPPORTED. */
#define NVHOST_CTRL_IOCTL_GET_CONFIG NV_IOCTL_ID(0x00, 0x1B)
#define NVHOST_CTRL_IOCTL_CLEAR_EVENT_WAIT NV_IOCTL_ID(0x00, 0x1C)
#define NVHOST_CTRL_IOCTL_WAIT_EVENT NV_IOCTL_ID(0x00, 0x1D)
#define NVHOST_CTRL_IOCTL_WAIT_EVENT_EX NV_IOCTL_ID(0x00, 0x1E)
#define NVHOST_CTRL_IOCTL_ALLOC_EVENT NV_IOCTL_ID(0x00, 0x1F)
#define NVHOST_CTRL_IOCTL_FREE_EVENT NV_IOCTL_ID(0x00, 0x20)
#define NVHOST_CTRL_IOCTL_FREE_EVENT_BATCH NV_IOCTL_ID(0x00, 0x21)

/* Arguments, in guest layout. SYNCPT_INCR takes a lone u32 syncpoint id,
 * CLEAR_EVENT_WAIT, ALLOC_EVENT and FREE_EVENT a lone u32 slot,
 * FREE_EVENT_BATCH a u64 with one bit per slot. */
typedef struct Nvhost_Ctrl_Read_Args { /* SYNCPT_READ, SYNCPT_READ_MAX */
  uint32_t syncpoint_id;
  uint32_t value; /* out */
} Nvhost_Ctrl_Read_Args;

typedef struct Nvhost_Ctrl_Wait_Args { /* SYNCPT_WAIT has no `value` */
  uint32_t syncpoint_id;
  uint32_t threshold;
  int32_t timeout_us; /* 0: poll, arming nothing; the length is otherwise the guest's
                       * business, in its WaitSynchronization */
  uint32_t value;     /* WAIT_EVENT_EX in: the slot. Out: the event id if a slot was
                       * armed, else the syncpoint's value */
} Nvhost_Ctrl_Wait_Args;

#define NVHOST_CTRL_WAIT_ARGS_BYTES 12u /* SYNCPT_WAIT's */

_Static_assert(sizeof(Nvhost_Ctrl_Read_Args) == 8 && sizeof(Nvhost_Ctrl_Wait_Args) == 16,
               "nvhost-ctrl argument sizes are the ioctl ABI");

#define NVHOST_CTRL_EVENT_COUNT 64u
#define NVHOST_CTRL_EVENT_ID_SLOT_MASK 0xFFFFu /* new ids */
#define NVHOST_CTRL_EVENT_ID_SYNCPOINT_SHIFT 16u
#define NVHOST_CTRL_EVENT_ID_SYNCPOINT_MASK 0xFFFu
#define NVHOST_CTRL_EVENT_ID_NEW_BIT (1u << 28)
#define NVHOST_CTRL_OLD_EVENT_ID_SLOT_MASK 0xFu
#define NVHOST_CTRL_OLD_EVENT_ID_SYNCPOINT_SHIFT 4u

typedef enum Nvhost_Ctrl_Event_State {
  NVHOST_CTRL_EVENT_FREE = 0,
  NVHOST_CTRL_EVENT_IDLE,
  NVHOST_CTRL_EVENT_ARMED,
} Nvhost_Ctrl_Event_State;

typedef struct Nvhost_Ctrl_Event {
  Nvhost_Ctrl_Event_State state;
  uint32_t kernel_event; /* Event_Pool slot; nvdrv holds its writable half */
  uint32_t syncpoint_id; /* while ARMED */
  uint32_t threshold;
} Nvhost_Ctrl_Event;

typedef struct Nvhost_Ctrl {
  Nvhost_Ctrl_Event events[NVHOST_CTRL_EVENT_COUNT];
  uint32_t open_files;
} Nvhost_Ctrl;

extern const Nv_Device nvhost_ctrl_device;

/* Signals and disarms, in slot order, every slot armed on `syncpoint_id`
 * whose threshold it has now reached. Call after any advance. */
void nvhost_ctrl_syncpoint_advanced(Nvdrv_Context *nvdrv, uint32_t syncpoint_id);

/* Ioctl results:
 *   any             BAD_PARAMETER for a syncpoint id or slot out of range
 *   ALLOC_EVENT     BUSY if the slot is not FREE; INSUFFICIENT_MEMORY if
 *                   the process has no kernel event left
 *   FREE_EVENT      BAD_PARAMETER if it is FREE, BUSY if it is ARMED. The
 *                   guest's handle keeps working, but nothing signals it
 *   FREE_EVENT_BATCH frees what it can; the first error, if any
 *   WAIT_EVENT      takes the lowest IDLE slot, else the lowest FREE one.
 *                   INSUFFICIENT_MEMORY if every slot is ARMED
 *   WAIT_EVENT_EX   BAD_PARAMETER if the slot is FREE, BUSY if it is ARMED
 *   both waits      SUCCESS if reached, else TIMEOUT */

#endif /* SWITCH_HLE_SERVICES_NVDRV_NVHOST_CTRL_H */
