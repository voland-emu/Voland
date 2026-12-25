#include "hle/services/vi/buffer_queue.h"

#include <string.h>

#define API_FIRST 1 /* EGL, CPU, media, camera */
#define API_LAST 4
#define MIN_UNDEQUEUED_BUFFERS 1u

void buffer_queue_init(Buffer_Queue *queue, uint32_t default_width, uint32_t default_height) {
  memset(queue, 0, sizeof(*queue));
  queue->default_width = default_width;
  queue->default_height = default_height;
  queue->next_use = 1;
}

static Buffer_Queue_Output output_of(const Buffer_Queue *queue) {
  return (Buffer_Queue_Output){.width = queue->default_width,
                               .height = queue->default_height,
                               .pending_count = queue->fifo_count};
}

Binder_Status buffer_queue_connect(Buffer_Queue *queue, int32_t api, Buffer_Queue_Output *out) {
  *out = output_of(queue);
  if (queue->connected || api < API_FIRST || api > API_LAST) return BINDER_BAD_VALUE;
  queue->connected = true;
  queue->api = api;
  return BINDER_OK;
}

Binder_Status buffer_queue_disconnect(Buffer_Queue *queue, int32_t api) {
  if (!queue->connected || queue->api != api) return BINDER_BAD_VALUE;
  queue->connected = false;
  return BINDER_OK;
}

Binder_Status buffer_queue_set_buffer(Buffer_Queue *queue, uint32_t slot, const uint8_t *object,
                                      uint32_t object_size) {
  if (slot >= BUFFER_QUEUE_SLOTS || object_size < sizeof(Graphic_Buffer_Header)) {
    return BINDER_BAD_VALUE;
  }
  Buffer_Slot *entry = &queue->slots[slot];
  if (entry->state != BUFFER_SLOT_EMPTY && entry->state != BUFFER_SLOT_FREE) {
    return BINDER_BAD_VALUE;
  }
  Graphic_Buffer_Header header;
  memcpy(&header, object, sizeof header);
  if (header.magic != GRAPHIC_BUFFER_MAGIC || header.fd_count != 0 ||
      header.int_count > GRAPHIC_BUFFER_MAX_INTS ||
      header.int_count * sizeof(uint32_t) < sizeof(Graphic_Buffer_Native) ||
      object_size != sizeof header + header.int_count * sizeof(uint32_t)) {
    return BINDER_BAD_VALUE;
  }
  Graphic_Buffer_Native native;
  memcpy(&native, object + sizeof header, sizeof native);
  if (native.magic != GRAPHIC_BUFFER_NATIVE_MAGIC || native.plane_count != 1) {
    return BINDER_BAD_VALUE;
  }
  memset(entry, 0, sizeof(*entry));
  entry->state = BUFFER_SLOT_FREE;
  memcpy(entry->object, object, object_size);
  entry->object_size = object_size;
  entry->header = header;
  entry->native = native;
  return BINDER_OK;
}

static void fifo_remove(Buffer_Queue *queue, uint32_t index) {
  queue->fifo_count--;
  memmove(&queue->fifo[index], &queue->fifo[index + 1u],
          (queue->fifo_count - index) * sizeof(queue->fifo[0]));
}

bool buffer_queue_clear_slot(Buffer_Queue *queue, uint32_t slot, uint32_t *out_nvmap_id) {
  if (slot >= BUFFER_QUEUE_SLOTS || queue->slots[slot].state == BUFFER_SLOT_EMPTY) return false;
  for (uint32_t i = 0; i < queue->fifo_count; i++) {
    if (queue->fifo[i] == slot) {
      fifo_remove(queue, i);
      break;
    }
  }
  *out_nvmap_id = queue->slots[slot].native.nvmap_id;
  memset(&queue->slots[slot], 0, sizeof(queue->slots[slot]));
  return true;
}

Binder_Status buffer_queue_dequeue(Buffer_Queue *queue, uint32_t *out_slot) {
  if (!queue->connected) return BINDER_NO_INIT;
  Buffer_Slot *oldest = NULL;
  for (uint32_t i = 0; i < BUFFER_QUEUE_SLOTS; i++) {
    Buffer_Slot *slot = &queue->slots[i];
    if (slot->state != BUFFER_SLOT_FREE) continue;
    if (!oldest || slot->last_used < oldest->last_used) oldest = slot;
  }
  if (!oldest) return BINDER_WOULD_BLOCK;
  oldest->state = BUFFER_SLOT_DEQUEUED;
  *out_slot = (uint32_t)(oldest - queue->slots);
  return BINDER_OK;
}

static Buffer_Slot *dequeued_slot(Buffer_Queue *queue, uint32_t slot) {
  if (slot >= BUFFER_QUEUE_SLOTS || queue->slots[slot].state != BUFFER_SLOT_DEQUEUED) return NULL;
  return &queue->slots[slot];
}

Binder_Status buffer_queue_request(Buffer_Queue *queue, uint32_t slot) {
  Buffer_Slot *entry = dequeued_slot(queue, slot);
  if (!entry) return BINDER_BAD_VALUE;
  entry->requested = true;
  return BINDER_OK;
}

static bool crop_valid(const Buffer_Queue_Rect *crop, const Graphic_Buffer_Header *buffer) {
  if (crop->left == 0 && crop->top == 0 && crop->right == 0 && crop->bottom == 0) return true;
  return crop->left >= 0 && crop->top >= 0 && crop->right > crop->left &&
         crop->bottom > crop->top && (uint32_t)crop->right <= buffer->width &&
         (uint32_t)crop->bottom <= buffer->height;
}

Binder_Status buffer_queue_queue(Buffer_Queue *queue, uint32_t slot,
                                 const Buffer_Queue_Input *input, Buffer_Queue_Output *out) {
  *out = output_of(queue);
  Buffer_Slot *entry = dequeued_slot(queue, slot);
  if (!entry || !entry->requested || input->fence.count > BUFFER_QUEUE_MAX_FENCES ||
      !crop_valid(&input->crop, &entry->header)) {
    return BINDER_BAD_VALUE;
  }
  entry->state = BUFFER_SLOT_QUEUED;
  entry->input = *input;
  entry->last_used = queue->next_use++;
  queue->fifo[queue->fifo_count++] = slot;
  queue->sticky_transform = input->sticky_transform;
  *out = output_of(queue);
  return BINDER_OK;
}

void buffer_queue_cancel(Buffer_Queue *queue, uint32_t slot) {
  Buffer_Slot *entry = dequeued_slot(queue, slot);
  if (!entry) return;
  entry->state = BUFFER_SLOT_FREE;
  entry->last_used = 0;
}

Binder_Status buffer_queue_query(const Buffer_Queue *queue, uint32_t what, uint32_t *out_value) {
  *out_value = 0;
  switch ((Buffer_Queue_Query)what) {
    case BUFFER_QUEUE_QUERY_WIDTH: *out_value = queue->default_width; return BINDER_OK;
    case BUFFER_QUEUE_QUERY_HEIGHT: *out_value = queue->default_height; return BINDER_OK;
    case BUFFER_QUEUE_QUERY_FORMAT: *out_value = PIXEL_FORMAT_RGBA8888; return BINDER_OK;
    case BUFFER_QUEUE_QUERY_MIN_UNDEQUEUED: *out_value = MIN_UNDEQUEUED_BUFFERS; return BINDER_OK;
    case BUFFER_QUEUE_QUERY_RUNNING_BEHIND: *out_value = queue->fifo_count > 1u; return BINDER_OK;
    case BUFFER_QUEUE_QUERY_USAGE: return BINDER_OK; /* the display asks for none */
    case BUFFER_QUEUE_QUERY_STICKY_TRANSFORM:
      *out_value = queue->sticky_transform;
      return BINDER_OK;
  }
  return BINDER_BAD_VALUE;
}

bool buffer_queue_can_dequeue(const Buffer_Queue *queue) {
  if (!queue->connected) return false;
  for (uint32_t i = 0; i < BUFFER_QUEUE_SLOTS; i++) {
    if (queue->slots[i].state == BUFFER_SLOT_FREE) return true;
  }
  return false;
}

const Buffer_Slot *buffer_queue_front(const Buffer_Queue *queue) {
  return queue->fifo_count > 0 ? &queue->slots[queue->fifo[0]] : NULL;
}

void buffer_queue_pop(Buffer_Queue *queue) {
  if (queue->fifo_count == 0) return;
  queue->slots[queue->fifo[0]].state = BUFFER_SLOT_FREE;
  fifo_remove(queue, 0);
}
