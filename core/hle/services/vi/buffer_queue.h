/**
 * A layer's buffer queue: the Android IGraphicBufferProducer the guest
 * presents frames through. See docs/DESIGN.md section 12, item 7, and
 * section 13 ("The present path is vi:").
 *
 * The guest gives each slot a buffer of its own once
 * (SET_PREALLOCATED_BUFFER), then repeats: dequeue a free slot, draw,
 * queue it. The display takes queued buffers in order, one per vsync at
 * most.
 *
 *   EMPTY -> FREE -> (dequeue) DEQUEUED -> (queue) QUEUED -> (shown) FREE
 *                              DEQUEUED -> (cancel) FREE
 *
 * Android's ACQUIRED state does not exist: showing a frame copies it, so
 * its slot is free again at once. On hardware it stays taken until the next
 * frame replaces it.
 *
 * Bookkeeping only: no guest memory, no events, no nvmap. The functions
 * that drop buffers say which, and vi.c releases their nvmap references.
 *
 * Statuses are Android's, negative errno values. They travel inside the
 * reply parcel; the command itself succeeds.
 */
#ifndef SWITCH_HLE_SERVICES_VI_BUFFER_QUEUE_H
#define SWITCH_HLE_SERVICES_VI_BUFFER_QUEUE_H

#include <stdbool.h>
#include <stdint.h>

typedef int32_t Binder_Status;
#define BINDER_OK 0
#define BINDER_PERMISSION_DENIED (-1) /* wrong interface token */
#define BINDER_WOULD_BLOCK (-11)
#define BINDER_NO_INIT (-19)          /* not connected */
#define BINDER_BAD_VALUE (-22)
#define BINDER_UNKNOWN_TRANSACTION (-74)

/* Transaction codes. */
typedef enum Buffer_Queue_Code {
  BUFFER_QUEUE_REQUEST_BUFFER = 1,
  BUFFER_QUEUE_SET_BUFFER_COUNT = 2, /* not implemented, like every code not listed here */
  BUFFER_QUEUE_DEQUEUE_BUFFER = 3,
  BUFFER_QUEUE_QUEUE_BUFFER = 7,
  BUFFER_QUEUE_CANCEL_BUFFER = 8,
  BUFFER_QUEUE_QUERY = 9,
  BUFFER_QUEUE_CONNECT = 10,
  BUFFER_QUEUE_DISCONNECT = 11,
  BUFFER_QUEUE_SET_PREALLOCATED_BUFFER = 14, /* the Switch's own */
} Buffer_Queue_Code;

#define BUFFER_QUEUE_INTERFACE "android.gui.IGraphicBufferProducer"
#define BUFFER_QUEUE_SLOTS 64u

/* Wire structs. */

#define BUFFER_QUEUE_MAX_FENCES 4u
#define BUFFER_QUEUE_NO_FENCE 0xFFFFFFFFu /* as a syncpoint id */

typedef struct Buffer_Queue_Fence {
  uint32_t count;
  struct {
    uint32_t syncpoint_id;
    uint32_t threshold;
  } points[BUFFER_QUEUE_MAX_FENCES];
} Buffer_Queue_Fence;

typedef struct Buffer_Queue_Rect {
  int32_t left, top, right, bottom;
} Buffer_Queue_Rect;

/* QUEUE_BUFFER's object. The 64-bit timestamp is split so that nothing is
 * padded. */
typedef struct Buffer_Queue_Input {
  uint32_t timestamp[2]; /* ignored */
  int32_t is_auto_timestamp;
  Buffer_Queue_Rect crop; /* all zero: the whole buffer */
  int32_t scaling_mode;   /* ignored: the frontend scales every frame to fit */
  uint32_t transform;     /* BUFFER_TRANSFORM_* */
  uint32_t sticky_transform;
  uint32_t reserved;
  uint32_t swap_interval; /* vsyncs a frame stays up for */
  Buffer_Queue_Fence fence;
} Buffer_Queue_Input;

/* What QUEUE_BUFFER and CONNECT answer. */
typedef struct Buffer_Queue_Output {
  uint32_t width; /* the size a client should draw at */
  uint32_t height;
  uint32_t transform_hint; /* 0 */
  uint32_t pending_count;
} Buffer_Queue_Output;

#define BUFFER_TRANSFORM_FLIP_H 1u
#define BUFFER_TRANSFORM_FLIP_V 2u
#define BUFFER_TRANSFORM_ROTATE_90 4u

/* SET_PREALLOCATED_BUFFER's object: this header, then int_count words, which
 * hold a Graphic_Buffer_Native. */
#define GRAPHIC_BUFFER_MAGIC 0x47424652u        /* "GBFR" */
#define GRAPHIC_BUFFER_NATIVE_MAGIC 0xDAFFCAFFu
#define GRAPHIC_BUFFER_MAX_INTS 0x80u

typedef struct Graphic_Buffer_Header {
  uint32_t magic;
  uint32_t width, height;
  uint32_t stride; /* pixels */
  uint32_t format; /* Pixel_Format */
  uint32_t usage;
  uint32_t pid, reference_count;
  uint32_t fd_count; /* 0 */
  uint32_t int_count;
} Graphic_Buffer_Header;

typedef struct Graphic_Buffer_Plane {
  uint32_t width, height;
  uint32_t color_format[2]; /* 64-bit; the Pixel_Format is what is used */
  uint32_t layout;          /* Surface_Layout */
  uint32_t pitch;           /* bytes */
  uint32_t reserved;
  uint32_t offset; /* bytes into the nvmap object */
  uint32_t kind;
  uint32_t block_height_log2;
  uint32_t scan_format;
  uint32_t second_field_offset;
  uint32_t flags[2];
  uint32_t size[2];
  uint32_t compression[6];
} Graphic_Buffer_Plane;

typedef struct Graphic_Buffer_Native {
  int32_t reserved0;
  uint32_t nvmap_id;
  uint32_t reserved1;
  uint32_t magic;
  uint32_t pid, type, usage;
  uint32_t format, ext_format;
  uint32_t stride;
  uint32_t total_size;
  uint32_t plane_count;
  uint32_t reserved2;
  Graphic_Buffer_Plane planes[3];
} Graphic_Buffer_Native; /* clients send one more 64-bit word, unused */

_Static_assert(sizeof(Buffer_Queue_Fence) == 36 && sizeof(Buffer_Queue_Input) == 84 &&
                   sizeof(Buffer_Queue_Output) == 16 && sizeof(Graphic_Buffer_Header) == 40 &&
                   sizeof(Graphic_Buffer_Plane) == 88 && sizeof(Graphic_Buffer_Native) == 316,
               "buffer queue structs are wire format");

typedef enum Pixel_Format {
  PIXEL_FORMAT_RGBA8888 = 1,
  PIXEL_FORMAT_RGBX8888 = 2,
  PIXEL_FORMAT_RGB565 = 4,
  PIXEL_FORMAT_BGRA8888 = 5,
  PIXEL_FORMAT_RGBA4444 = 7,
} Pixel_Format;

typedef enum Surface_Layout {
  SURFACE_LAYOUT_PITCH = 1,
  SURFACE_LAYOUT_BLOCK_LINEAR = 3,
} Surface_Layout;

/* QUERY's names (Android's window.h). Any other is BAD_VALUE. */
typedef enum Buffer_Queue_Query {
  BUFFER_QUEUE_QUERY_WIDTH = 0,
  BUFFER_QUEUE_QUERY_HEIGHT = 1,
  BUFFER_QUEUE_QUERY_FORMAT = 2,
  BUFFER_QUEUE_QUERY_MIN_UNDEQUEUED = 3,
  BUFFER_QUEUE_QUERY_RUNNING_BEHIND = 9, /* more than one frame waiting */
  BUFFER_QUEUE_QUERY_USAGE = 10,
  BUFFER_QUEUE_QUERY_STICKY_TRANSFORM = 11,
} Buffer_Queue_Query;

/* State. */

typedef enum Buffer_Slot_State {
  BUFFER_SLOT_EMPTY = 0, /* no buffer: never dequeued */
  BUFFER_SLOT_FREE,
  BUFFER_SLOT_DEQUEUED,
  BUFFER_SLOT_QUEUED,
} Buffer_Slot_State;

#define BUFFER_QUEUE_MAX_OBJECT_BYTES \
  (sizeof(Graphic_Buffer_Header) + GRAPHIC_BUFFER_MAX_INTS * sizeof(uint32_t))

typedef struct Buffer_Slot {
  Buffer_Slot_State state;
  bool requested;      /* REQUEST_BUFFER came since it got its buffer */
  uint64_t last_used;  /* order of its last QUEUE_BUFFER; 0: never, or cancelled */
  Buffer_Queue_Input input; /* while QUEUED */
  /* The buffer, as sent: REQUEST_BUFFER sends it back. */
  uint8_t object[BUFFER_QUEUE_MAX_OBJECT_BYTES];
  uint32_t object_size;
  Graphic_Buffer_Header header; /* parsed out of it */
  Graphic_Buffer_Native native;
} Buffer_Slot;

typedef struct Buffer_Queue {
  bool connected;
  int32_t api;
  uint32_t default_width, default_height;
  uint32_t sticky_transform;
  uint64_t next_use; /* 1 upwards */
  Buffer_Slot slots[BUFFER_QUEUE_SLOTS];
  uint32_t fifo[BUFFER_QUEUE_SLOTS]; /* slots, oldest first */
  uint32_t fifo_count;
} Buffer_Queue;

void buffer_queue_init(Buffer_Queue *queue, uint32_t default_width, uint32_t default_height);

/* BAD_VALUE if already connected, or for an api outside Android's 1 to 4. */
Binder_Status buffer_queue_connect(Buffer_Queue *queue, int32_t api, Buffer_Queue_Output *out);
/* BAD_VALUE if `api` is not the connected one. On success the caller then
 * empties every slot with buffer_queue_clear_slot, as Android does. */
Binder_Status buffer_queue_disconnect(Buffer_Queue *queue, int32_t api);

/* Gives `slot` the buffer in `object`, checked: magics, no descriptors,
 * one plane. BAD_VALUE, nothing changed, if it is not one, or if the slot is
 * DEQUEUED or QUEUED. A FREE slot's buffer is replaced, so the caller notes
 * the nvmap id it held first. */
Binder_Status buffer_queue_set_buffer(Buffer_Queue *queue, uint32_t slot, const uint8_t *object,
                                      uint32_t object_size);
/* Empties `slot`, whatever its state, and takes it out of the fifo. True,
 * with the nvmap id its buffer held, if it had one. */
bool buffer_queue_clear_slot(Buffer_Queue *queue, uint32_t slot, uint32_t *out_nvmap_id);

/* Takes the FREE slot used longest ago, lowest index first among equals.
 * NO_INIT if not connected; WOULD_BLOCK if none is FREE. */
Binder_Status buffer_queue_dequeue(Buffer_Queue *queue, uint32_t *out_slot);
/* BAD_VALUE unless DEQUEUED. */
Binder_Status buffer_queue_request(Buffer_Queue *queue, uint32_t slot);
/* BAD_VALUE unless DEQUEUED and requested, and for a crop outside the
 * buffer or more fences than fit. */
Binder_Status buffer_queue_queue(Buffer_Queue *queue, uint32_t slot,
                                 const Buffer_Queue_Input *input, Buffer_Queue_Output *out);
/* No-op unless DEQUEUED. The slot is the next one dequeued. */
void buffer_queue_cancel(Buffer_Queue *queue, uint32_t slot);
Binder_Status buffer_queue_query(const Buffer_Queue *queue, uint32_t what, uint32_t *out_value);

/* True if a dequeue would succeed: what the layer's event shows. */
bool buffer_queue_can_dequeue(const Buffer_Queue *queue);

/* The display's side: the oldest queued slot, NULL if none; and that slot
 * shown or dropped, so FREE again. */
const Buffer_Slot *buffer_queue_front(const Buffer_Queue *queue);
void buffer_queue_pop(Buffer_Queue *queue);

#endif /* SWITCH_HLE_SERVICES_VI_BUFFER_QUEUE_H */
