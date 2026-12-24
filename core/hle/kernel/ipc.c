/**
 * HIPC + CMIF framing, service-object dispatch, and the storage of
 * sessions and domains. See ipc.h for scope and the wire layout (verified against libnx's sf/hipc.h and sf/cmif.h).
 */
#include "hle/kernel/ipc.h"

#include "common/assert.h"
#include "hle/hle.h" /* HLE_RESULT_* / HLE_MAKE_RESULT (hle.h is not
                      * ipc.h's dependency - only ipc.c's, for these
                      * value-level constants; see ipc.h's header comment) */

#include <string.h>

static uint32_t read_u32(const uint8_t *p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static uint64_t read_u64(const uint8_t *p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static void write_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }

static uint32_t align_up(uint32_t value, uint32_t align) {
  return (value + align - 1u) & ~(align - 1u);
}

/* ------------------------------------------------------------------ */
/* Objects, sessions and domains.                                       */
/* ------------------------------------------------------------------ */

void ipc_object_retain(Service_Object object) {
  if (object.interface && object.interface->retain) object.interface->retain(object.instance);
}

void ipc_object_release(Service_Object object) {
  if (object.interface && object.interface->release) object.interface->release(object.instance);
}

void ipc_session_table_init(IPC_Session_Table *table) {
  if (!table) return;
  memset(table, 0, sizeof(*table));
  /* Every entry free, linked in id order: ids start at 1. */
  for (uint32_t i = 0; i + 1u < IPC_DOMAIN_ENTRY_CAPACITY; i++) {
    table->entries[i].next_free = i + 2u;
  }
  table->first_free_entry = 1;
}

void ipc_session_table_reset(IPC_Session_Table *table) {
  if (!table) return;
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) ipc_session_free(table, i);
  ipc_session_table_init(table);
}

static uint32_t take_free_slot(IPC_Session_Table *table) {
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS; i++) {
    if (table->in_use[i]) continue;
    table->in_use[i] = true;
    memset(&table->sessions[i], 0, sizeof(table->sessions[i]));
    return i;
  }
  return IPC_NO_SESSION;
}

uint32_t ipc_session_alloc(IPC_Session_Table *table, Service_Object object) {
  if (!table) return IPC_NO_SESSION;
  const uint32_t slot = take_free_slot(table);
  if (slot == IPC_NO_SESSION) return IPC_NO_SESSION;
  IPC_Session *session = &table->sessions[slot];
  session->object = object;
  session->name = object.interface ? object.interface->name : "<unbound>";
  session->pointer_buffer_size = object.interface ? object.interface->pointer_buffer_size : 0;
  return slot;
}

uint32_t ipc_session_clone(IPC_Session_Table *table, const IPC_Session *session) {
  if (!table || !session || session->server_closed) return IPC_NO_SESSION;
  const uint32_t slot = take_free_slot(table);
  if (slot == IPC_NO_SESSION) return IPC_NO_SESSION;
  table->sessions[slot] = *session;
  if (session->domain) {
    session->domain->session_count++;
  } else {
    ipc_object_retain(session->object);
  }
  return slot;
}

Error ipc_session_convert_to_domain(IPC_Session_Table *table, IPC_Session *session,
                                    uint32_t *out_id) {
  /* A domain's session has no object of its own. */
  if (!table || !session || !out_id || !session->object.interface) {
    return ERR(RESULT_INVALID_ARGUMENT,
               "ipc_session_convert_to_domain: NULL, already a domain, or unbound");
  }
  IPC_Domain *domain = NULL;
  for (uint32_t i = 0; i < IPC_MAX_SESSIONS && !domain; i++) {
    if (table->domains[i].session_count == 0) domain = &table->domains[i];
  }
  /* Every domain in use has a session, and this session has none. */
  SWITCH_ASSERT_ALWAYS(domain != NULL, "ipc: more domains in use than sessions");

  const uint32_t id = ipc_domain_add(table, domain, session->object);
  if (id == IPC_NO_DOMAIN_OBJECT) {
    return ERR(RESULT_OUT_OF_MEMORY, "ipc_session_convert_to_domain: no free domain entry");
  }
  domain->session_count = 1;
  session->domain = domain;
  session->object = (Service_Object){.interface = NULL, .instance = NULL};
  *out_id = id;
  return OK;
}

void ipc_session_close_server(IPC_Session_Table *table, IPC_Session *session) {
  if (!table || !session) return;
  session->server_closed = true; /* closing again finds nothing to drop */
  IPC_Domain *domain = session->domain;
  if (!domain) {
    ipc_object_release(session->object);
    session->object = (Service_Object){.interface = NULL, .instance = NULL};
    return;
  }
  session->domain = NULL;
  if (--domain->session_count > 0) return;
  for (uint32_t id = 1; id <= IPC_DOMAIN_ENTRY_CAPACITY; id++) {
    ipc_domain_remove(table, domain, id); /* false for ids of other domains */
  }
}

IPC_Session *ipc_session_at(IPC_Session_Table *table, uint32_t slot) {
  if (!table || slot >= IPC_MAX_SESSIONS || !table->in_use[slot]) return NULL;
  return &table->sessions[slot];
}

bool ipc_session_free(IPC_Session_Table *table, uint32_t slot) {
  if (!table || slot >= IPC_MAX_SESSIONS || !table->in_use[slot]) return false;
  ipc_session_close_server(table, &table->sessions[slot]);
  table->in_use[slot] = false;
  memset(&table->sessions[slot], 0, sizeof(table->sessions[slot]));
  return true;
}

uint32_t ipc_domain_add(IPC_Session_Table *table, const IPC_Domain *domain,
                        Service_Object object) {
  if (!table || !domain || table->first_free_entry == IPC_NO_DOMAIN_OBJECT) {
    return IPC_NO_DOMAIN_OBJECT;
  }
  const uint32_t id = table->first_free_entry;
  IPC_Domain_Entry *entry = &table->entries[id - 1u];
  table->first_free_entry = entry->next_free;
  entry->object = object;
  entry->owner = domain;
  return id;
}

Service_Object *ipc_domain_get(IPC_Session_Table *table, const IPC_Domain *domain, uint32_t id) {
  if (!table || !domain || id == IPC_NO_DOMAIN_OBJECT || id > IPC_DOMAIN_ENTRY_CAPACITY) {
    return NULL;
  }
  IPC_Domain_Entry *entry = &table->entries[id - 1u];
  return entry->owner == domain ? &entry->object : NULL;
}

bool ipc_domain_remove(IPC_Session_Table *table, const IPC_Domain *domain, uint32_t id) {
  const Service_Object *found = ipc_domain_get(table, domain, id);
  if (!found) return false;
  const Service_Object object = *found;
  table->entries[id - 1u] = (IPC_Domain_Entry){.next_free = table->first_free_entry};
  table->first_free_entry = id;
  ipc_object_release(object);
  return true;
}

/* ------------------------------------------------------------------ */
/* Parse.                                                               */
/* ------------------------------------------------------------------ */

/* The CMIF header at `offset` and the payload up to `end`. */
static Error parse_cmif(const uint8_t *buffer, uint32_t offset, uint32_t end, IPC_Request *out) {
  if (offset + IPC_CMIF_HEADER_BYTES > end) {
    return ERR(RESULT_MEMORY_FAULT, "ipc_request_parse: raw data too short for the CMIF header");
  }
  if (read_u32(buffer + offset + IPC_CMIF_MAGIC_OFFSET) != IPC_CMIF_MAGIC_SFCI) {
    return ERR(RESULT_NOT_IMPLEMENTED, "ipc_request_parse: raw data is not an SFCI (CMIF) request");
  }
  /* Version (1 with a context, else 0) and token (the context) are
   * ignored: nothing here reads a context. */
  out->command_id = read_u32(buffer + offset + IPC_CMIF_COMMAND_ID_OFFSET);
  out->data = buffer + offset + IPC_CMIF_HEADER_BYTES;
  out->data_size = end - (offset + IPC_CMIF_HEADER_BYTES);
  return OK;
}

/* The domain header at `offset`, then what it wraps, up to `end`. */
static Error parse_domain(const uint8_t *buffer, uint32_t offset, uint32_t end, IPC_Request *out) {
  if (offset + IPC_DOMAIN_HEADER_BYTES > end) {
    return ERR(RESULT_MEMORY_FAULT, "ipc_request_parse: raw data too short for the domain header");
  }
  const uint32_t word0 = read_u32(buffer + offset);
  out->domain_message = (IPC_Domain_Message)(word0 & IPC_DOMAIN_TYPE_MASK);
  out->object_id = read_u32(buffer + offset + IPC_DOMAIN_OBJECT_ID_OFFSET);
  if (out->domain_message != IPC_DOMAIN_MESSAGE_SEND) return OK; /* nothing else to read */

  const uint32_t cmif_offset = offset + IPC_DOMAIN_HEADER_BYTES;
  const uint32_t ids_offset = cmif_offset + (word0 >> IPC_DOMAIN_DATA_SIZE_SHIFT);
  const uint32_t count = (word0 >> IPC_DOMAIN_OBJECT_COUNT_SHIFT) & IPC_DOMAIN_OBJECT_COUNT_MASK;
  if (count > IPC_MAX_MESSAGE_OBJECTS) {
    return ERR(RESULT_INVALID_ARGUMENT, "ipc_request_parse: too many in objects");
  }
  if (ids_offset + count * IPC_DOMAIN_OBJECT_ID_BYTES > end) {
    return ERR(RESULT_MEMORY_FAULT, "ipc_request_parse: domain message runs past the raw data");
  }
  out->in_object_count = count;
  for (uint32_t i = 0; i < count; i++) {
    out->in_object_ids[i] = read_u32(buffer + ids_offset + i * IPC_DOMAIN_OBJECT_ID_BYTES);
  }
  return parse_cmif(buffer, cmif_offset, ids_offset, out);
}

static bool buffer_modes_valid(const uint8_t *descriptors, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t word2 = read_u32(descriptors + i * IPC_HIPC_AB_DESCRIPTOR_BYTES + 8u);
    if ((word2 & IPC_HIPC_AB_MODE_MASK) == IPC_HIPC_AB_MODE_INVALID) return false;
  }
  return true;
}

Error ipc_request_parse(const uint8_t *buffer, uint32_t buffer_size, bool is_domain,
                        IPC_Request *out) {
  if (!buffer || !out || buffer_size != TLS_IPC_COMMAND_BUFFER_BYTES) {
    return ERR(RESULT_INVALID_ARGUMENT, "ipc_request_parse: NULL argument or bad buffer_size");
  }
  memset(out, 0, sizeof(*out));

  const uint32_t word0 = read_u32(buffer + 0);
  const uint32_t word1 = read_u32(buffer + 4);

  const uint32_t type = word0 & IPC_HIPC_TYPE_MASK;
  const uint32_t num_x = (word0 >> IPC_HIPC_NUM_X_SHIFT) & IPC_HIPC_DESCRIPTOR_COUNT_MASK;
  const uint32_t num_a = (word0 >> IPC_HIPC_NUM_A_SHIFT) & IPC_HIPC_DESCRIPTOR_COUNT_MASK;
  const uint32_t num_b = (word0 >> IPC_HIPC_NUM_B_SHIFT) & IPC_HIPC_DESCRIPTOR_COUNT_MASK;
  const uint32_t num_w = (word0 >> IPC_HIPC_NUM_W_SHIFT) & IPC_HIPC_DESCRIPTOR_COUNT_MASK;
  const uint32_t num_data_words = word1 & IPC_HIPC_NUM_DATA_WORDS_MASK;
  const uint32_t recv_static_mode =
      (word1 >> IPC_HIPC_RECV_STATIC_MODE_SHIFT) & IPC_HIPC_RECV_STATIC_MODE_MASK;
  const uint32_t recv_list_offset =
      ((word1 >> IPC_HIPC_RECV_LIST_OFFSET_SHIFT) & IPC_HIPC_RECV_LIST_OFFSET_MASK) *
      IPC_HIPC_DATA_WORD_BYTES;
  const bool has_special_header = (word1 & IPC_HIPC_HAS_SPECIAL_HEADER_BIT) != 0;

  if (type == (uint32_t)IPC_MESSAGE_TYPE_TIPC_CLOSE ||
      type >= (uint32_t)IPC_MESSAGE_TYPE_TIPC_REQUEST_BASE) {
    return ERR(RESULT_NOT_IMPLEMENTED, "ipc_request_parse: TIPC messages are deferred (ipc.h)");
  }
  switch (type) {
  case IPC_MESSAGE_TYPE_CLOSE:
    /* Ends the whole session; carries nothing. */
    out->type = IPC_MESSAGE_TYPE_CLOSE;
    return OK;
  case IPC_MESSAGE_TYPE_REQUEST:
  case IPC_MESSAGE_TYPE_REQUEST_WITH_CONTEXT:
    out->type = IPC_MESSAGE_TYPE_REQUEST;
    break;
  case IPC_MESSAGE_TYPE_CONTROL:
  case IPC_MESSAGE_TYPE_CONTROL_WITH_CONTEXT:
    out->type = IPC_MESSAGE_TYPE_CONTROL;
    break;
  default:
    return ERR(RESULT_NOT_IMPLEMENTED, "ipc_request_parse: unsupported message type");
  }
  if (num_w != 0) {
    return ERR(RESULT_NOT_IMPLEMENTED, "ipc_request_parse: exchange buffers are not supported");
  }
  if (recv_static_mode != 0 && recv_static_mode <= IPC_HIPC_RECV_STATIC_MODE_INDEXED_BASE) {
    return ERR(RESULT_NOT_IMPLEMENTED, "ipc_request_parse: unsupported receive-list mode");
  }

  /* Where every part goes. The counts are 4 bits wide, so nothing here
   * overflows; nothing past the pid is read before the bounds check. */
  uint32_t offset = IPC_HIPC_HEADER_BYTES;
  uint32_t copy_handles_offset = 0;
  if (has_special_header) {
    const uint32_t special = read_u32(buffer + offset);
    offset += IPC_HIPC_SPECIAL_HEADER_BYTES;
    if ((special & IPC_HIPC_SEND_PID_BIT) != 0) {
      out->has_pid = true;
      out->pid = read_u64(buffer + offset);
      offset += IPC_HIPC_PID_BYTES;
    }
    if (((special >> IPC_HIPC_NUM_MOVE_HANDLES_SHIFT) & IPC_HIPC_HANDLE_COUNT_MASK) != 0) {
      return ERR(RESULT_INVALID_ARGUMENT, "ipc_request_parse: a request cannot move handles");
    }
    out->copy_handle_count =
        (special >> IPC_HIPC_NUM_COPY_HANDLES_SHIFT) & IPC_HIPC_HANDLE_COUNT_MASK;
    copy_handles_offset = offset;
    offset += out->copy_handle_count * IPC_HIPC_HANDLE_BYTES;
  }
  out->message = buffer;
  out->in_pointer_count = num_x;
  out->in_pointer_offset = offset;
  offset += num_x * IPC_HIPC_X_DESCRIPTOR_BYTES;
  out->in_buffer_count = num_a;
  out->in_buffer_offset = offset;
  offset += num_a * IPC_HIPC_AB_DESCRIPTOR_BYTES;
  out->out_buffer_count = num_b;
  out->out_buffer_offset = offset;
  offset += num_b * IPC_HIPC_AB_DESCRIPTOR_BYTES;

  /* The raw data section starts right after the last descriptor and
   * num_data_words covers all of it, alignment padding included (ipc.h). */
  const uint32_t data_start = offset;
  const uint32_t data_end = data_start + num_data_words * IPC_HIPC_DATA_WORD_BYTES;
  if (recv_static_mode != 0) {
    out->out_pointer_count = recv_static_mode - IPC_HIPC_RECV_STATIC_MODE_INDEXED_BASE;
  }
  out->out_pointer_offset = recv_list_offset != 0 ? recv_list_offset : data_end;
  const uint32_t message_end =
      out->out_pointer_offset + out->out_pointer_count * IPC_HIPC_C_ENTRY_BYTES;
  if (message_end > buffer_size) {
    return ERR(RESULT_MEMORY_FAULT, "ipc_request_parse: message runs past the command buffer");
  }
  if (out->out_pointer_offset < data_end) { /* so data_end is in bounds too */
    return ERR(RESULT_INVALID_ARGUMENT, "ipc_request_parse: receive list inside the raw data");
  }

  for (uint32_t i = 0; i < out->copy_handle_count; i++) {
    out->copy_handles[i] = read_u32(buffer + copy_handles_offset + i * IPC_HIPC_HANDLE_BYTES);
  }
  if (!buffer_modes_valid(buffer + out->in_buffer_offset, num_a) ||
      !buffer_modes_valid(buffer + out->out_buffer_offset, num_b)) {
    return ERR(RESULT_INVALID_ARGUMENT, "ipc_request_parse: invalid buffer mode");
  }

  const uint32_t header_offset = align_up(data_start, IPC_CMIF_ALIGN);
  return is_domain && out->type == IPC_MESSAGE_TYPE_REQUEST
             ? parse_domain(buffer, header_offset, data_end, out)
             : parse_cmif(buffer, header_offset, data_end, out);
}

/* ------------------------------------------------------------------ */
/* Guest buffers.                                                       */
/* ------------------------------------------------------------------ */

/* Address bits [32:36), and [36:...) above them, as X and A/B split them. */
static uint64_t join_address(uint32_t low, uint32_t mid, uint32_t high) {
  const uint64_t upper = (uint64_t)high << IPC_HIPC_ADDRESS_MID_BITS | mid;
  return upper << IPC_HIPC_ADDRESS_LOW_BITS | low;
}

bool ipc_request_in_pointer(const IPC_Request *req, uint32_t index, IPC_Buffer *out) {
  if (index >= req->in_pointer_count) return false;
  const uint8_t *p = req->message + req->in_pointer_offset + index * IPC_HIPC_X_DESCRIPTOR_BYTES;
  const uint32_t word0 = read_u32(p);
  *out = (IPC_Buffer){
      .gva = join_address(read_u32(p + 4),
                          (word0 >> IPC_HIPC_X_ADDRESS_MID_SHIFT) & IPC_HIPC_ADDRESS_MID_MASK,
                          (word0 >> IPC_HIPC_X_ADDRESS_HIGH_SHIFT) & IPC_HIPC_X_ADDRESS_HIGH_MASK),
      .size = word0 >> IPC_HIPC_X_SIZE_SHIFT,
  };
  return true;
}

static IPC_Buffer read_mapped_buffer(const uint8_t *p) {
  const uint32_t word2 = read_u32(p + 8);
  const uint64_t size_high = (word2 >> IPC_HIPC_AB_SIZE_HIGH_SHIFT) & IPC_HIPC_ADDRESS_MID_MASK;
  return (IPC_Buffer){
      .gva = join_address(read_u32(p + 4), word2 >> IPC_HIPC_AB_ADDRESS_MID_SHIFT,
                          (word2 >> IPC_HIPC_AB_ADDRESS_HIGH_SHIFT) & IPC_HIPC_AB_ADDRESS_HIGH_MASK),
      .size = size_high << IPC_HIPC_ADDRESS_LOW_BITS | read_u32(p),
  };
}

bool ipc_request_in_buffer(const IPC_Request *req, uint32_t index, IPC_Buffer *out) {
  if (index >= req->in_buffer_count) return false;
  *out = read_mapped_buffer(req->message + req->in_buffer_offset +
                            index * IPC_HIPC_AB_DESCRIPTOR_BYTES);
  return true;
}

bool ipc_request_out_buffer(const IPC_Request *req, uint32_t index, IPC_Buffer *out) {
  if (index >= req->out_buffer_count) return false;
  *out = read_mapped_buffer(req->message + req->out_buffer_offset +
                            index * IPC_HIPC_AB_DESCRIPTOR_BYTES);
  return true;
}

bool ipc_request_out_pointer(const IPC_Request *req, uint32_t index, IPC_Buffer *out) {
  if (index >= req->out_pointer_count) return false;
  const uint8_t *p = req->message + req->out_pointer_offset + index * IPC_HIPC_C_ENTRY_BYTES;
  const uint32_t word1 = read_u32(p + 4);
  *out = (IPC_Buffer){
      .gva = (uint64_t)(word1 & IPC_HIPC_C_ADDRESS_HIGH_MASK) << IPC_HIPC_ADDRESS_LOW_BITS |
             read_u32(p),
      .size = word1 >> IPC_HIPC_C_SIZE_SHIFT,
  };
  return true;
}

bool ipc_request_in_auto(const IPC_Request *req, uint32_t buffer_index, uint32_t pointer_index,
                         IPC_Buffer *out) {
  IPC_Buffer mapped;
  IPC_Buffer pointer;
  if (!ipc_request_in_buffer(req, buffer_index, &mapped) ||
      !ipc_request_in_pointer(req, pointer_index, &pointer)) {
    return false;
  }
  *out = mapped.gva != 0 ? mapped : pointer;
  return true;
}

bool ipc_request_out_auto(const IPC_Request *req, uint32_t buffer_index, uint32_t pointer_index,
                          IPC_Buffer *out) {
  IPC_Buffer mapped;
  IPC_Buffer pointer;
  if (!ipc_request_out_buffer(req, buffer_index, &mapped) ||
      !ipc_request_out_pointer(req, pointer_index, &pointer)) {
    return false;
  }
  *out = mapped.gva != 0 ? mapped : pointer;
  return true;
}

static bool range_in_buffer(const IPC_Buffer *buffer, uint64_t offset, uint64_t size) {
  return offset <= buffer->size && size <= buffer->size - offset;
}

HLE_Service_Result ipc_buffer_read(const IPC_Request *req, const IPC_Buffer *buffer,
                                   uint64_t offset, void *out, uint64_t size) {
  SWITCH_ASSERT_ALWAYS(req->context != NULL, "ipc_buffer_read: a request with no context");
  if (!range_in_buffer(buffer, offset, size)) return IPC_RESULT_PRECONDITION_VIOLATION;
  const Error err = vmm_read_block(req->context->vmm, buffer->gva + offset, out, size);
  return error_is_ok(err) ? HLE_RESULT_SUCCESS : HLE_RESULT_INVALID_MEMORY_STATE;
}

HLE_Service_Result ipc_buffer_write(const IPC_Request *req, const IPC_Buffer *buffer,
                                    uint64_t offset, const void *data, uint64_t size) {
  SWITCH_ASSERT_ALWAYS(req->context != NULL, "ipc_buffer_write: a request with no context");
  if (!range_in_buffer(buffer, offset, size)) return IPC_RESULT_PRECONDITION_VIOLATION;
  const Error err = vmm_write_block(req->context->vmm, buffer->gva + offset, data, size);
  return error_is_ok(err) ? HLE_RESULT_SUCCESS : HLE_RESULT_INVALID_MEMORY_STATE;
}

/* ------------------------------------------------------------------ */
/* IPC_Response.                                                        */
/* ------------------------------------------------------------------ */

bool ipc_response_set_data(IPC_Response *res, const void *data, uint32_t size) {
  if (!res || (!data && size > 0) || size > IPC_MAX_OUT_DATA_BYTES) return false;
  if (size > 0) memcpy(res->data, data, size);
  res->data_size = size;
  return true;
}

bool ipc_response_add_object(IPC_Response *res, Service_Object object) {
  if (!res || !object.interface || res->out_object_count >= IPC_MAX_MESSAGE_OBJECTS) return false;
  res->out_objects[res->out_object_count++] = object;
  return true;
}

bool ipc_response_add_copy_handle(IPC_Response *res, uint32_t handle) {
  if (!res || res->copy_handle_count >= IPC_MAX_MESSAGE_HANDLES) return false;
  res->copy_handles[res->copy_handle_count++] = handle;
  return true;
}

bool ipc_response_add_move_handle(IPC_Response *res, uint32_t handle) {
  if (!res || res->move_handle_count >= IPC_MAX_MESSAGE_HANDLES) return false;
  res->move_handles[res->move_handle_count++] = handle;
  return true;
}

/* Reports `sent` as what went back through out pointer `index`; the
 * pointers skipped below it are reported as null. */
static void report_out_pointer(IPC_Response *res, uint32_t index, IPC_Buffer sent) {
  res->out_pointers[index] = sent;
  if (res->out_pointer_count <= index) res->out_pointer_count = index + 1u;
}

HLE_Service_Result ipc_response_write_pointer(const IPC_Request *req, IPC_Response *res,
                                              uint32_t index, const void *data, uint32_t size) {
  IPC_Buffer pointer;
  if (index >= IPC_MAX_MESSAGE_OBJECTS || !ipc_request_out_pointer(req, index, &pointer)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  if (size > pointer.size) return IPC_RESULT_POINTER_BUFFER_TOO_SMALL;
  const HLE_Service_Result result = ipc_buffer_write(req, &pointer, 0, data, size);
  if (result != HLE_RESULT_SUCCESS) return result;
  report_out_pointer(res, index, (IPC_Buffer){.gva = pointer.gva, .size = size});
  return HLE_RESULT_SUCCESS;
}

HLE_Service_Result ipc_response_write_auto(const IPC_Request *req, IPC_Response *res,
                                           uint32_t buffer_index, uint32_t pointer_index,
                                           const void *data, uint32_t size) {
  IPC_Buffer mapped;
  IPC_Buffer pointer;
  if (pointer_index >= IPC_MAX_MESSAGE_OBJECTS ||
      !ipc_request_out_buffer(req, buffer_index, &mapped) ||
      !ipc_request_out_pointer(req, pointer_index, &pointer)) {
    return IPC_RESULT_INVALID_CMIF_REQUEST;
  }
  if (mapped.gva == 0) return ipc_response_write_pointer(req, res, pointer_index, data, size);
  const HLE_Service_Result result = ipc_buffer_write(req, &mapped, 0, data, size);
  if (result != HLE_RESULT_SUCCESS) return result;
  report_out_pointer(res, pointer_index, (IPC_Buffer){0});
  return HLE_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Dispatch.                                                            */
/* ------------------------------------------------------------------ */

void ipc_dispatch(Service_Object *object, const IPC_Request *req, IPC_Response *res) {
  memset(res, 0, sizeof(*res));
  if (!object || !object->interface || !req) {
    res->result = HLE_RESULT_NOT_IMPLEMENTED;
    return;
  }

  const Service_Interface *iface = object->interface;
  size_t lo = 0;
  size_t hi = iface->command_count;
  const Service_Command *found = NULL;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    const Service_Command *candidate = &iface->commands[mid];
    if (candidate->command_id == req->command_id) {
      found = candidate;
      break;
    }
    if (candidate->command_id < req->command_id) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }

  if (!found) {
    /* §12 unimplemented-surface policy: unknown command id is logged and
     * fed to the trace buffer by the caller (svc_ipc.c), which has the
     * log/trace access and the interface name; this function stays
     * pure. */
    res->result = HLE_RESULT_NOT_IMPLEMENTED;
    return;
  }

  res->result = found->handler(object, req, res);
}

/* ------------------------------------------------------------------ */
/* Write.                                                               */
/* ------------------------------------------------------------------ */

static void write_x_descriptor(uint8_t *p, uint32_t index, const IPC_Buffer *sent) {
  const uint32_t mid = (uint32_t)(sent->gva >> IPC_HIPC_ADDRESS_LOW_BITS) & IPC_HIPC_ADDRESS_MID_MASK;
  const uint32_t high =
      (uint32_t)(sent->gva >> (IPC_HIPC_ADDRESS_LOW_BITS + IPC_HIPC_ADDRESS_MID_BITS)) &
      IPC_HIPC_X_ADDRESS_HIGH_MASK;
  write_u32(p, index | high << IPC_HIPC_X_ADDRESS_HIGH_SHIFT | mid << IPC_HIPC_X_ADDRESS_MID_SHIFT |
                   (uint32_t)sent->size << IPC_HIPC_X_SIZE_SHIFT);
  write_u32(p + 4, (uint32_t)sent->gva);
}

static uint32_t write_handles(uint8_t *buffer, uint32_t offset, const uint32_t *handles,
                              uint32_t count) {
  if (count > 0) memcpy(buffer + offset, handles, count * IPC_HIPC_HANDLE_BYTES);
  return offset + count * IPC_HIPC_HANDLE_BYTES;
}

Error ipc_response_write(uint8_t *buffer, uint32_t buffer_size, const IPC_Response *res,
                         bool is_domain, const uint32_t *out_object_values) {
  if (!buffer || !res || buffer_size != TLS_IPC_COMMAND_BUFFER_BYTES) {
    return ERR(RESULT_INVALID_ARGUMENT, "ipc_response_write: NULL argument or bad buffer_size");
  }
  const bool success = res->result == HLE_RESULT_SUCCESS;
  const uint32_t object_count = success ? res->out_object_count : 0;
  const uint32_t object_ids = is_domain ? object_count : 0;
  const uint32_t object_handles = is_domain ? 0 : object_count;
  const uint32_t copy_count = success ? res->copy_handle_count : 0;
  const uint32_t own_move_count = success ? res->move_handle_count : 0;
  const uint32_t move_count = object_handles + own_move_count;
  const uint32_t pointer_count = success ? res->out_pointer_count : 0;
  /* The ids follow the payload rounded up to a word. */
  const uint32_t payload_bytes =
      success ? align_up(res->data_size, IPC_HIPC_DATA_WORD_BYTES) : 0;
  if ((object_count > 0 && !out_object_values) || move_count > IPC_HIPC_HANDLE_COUNT_MASK) {
    return ERR(RESULT_INVALID_ARGUMENT,
               "ipc_response_write: no values for the out objects, or too many move handles");
  }

  /* Raw data: starts right after the pointer descriptors; the headers sit
   * at the first aligned boundary inside it. Sized the way libnx sizes
   * requests - a full padding reserve plus the contents - so the declared
   * section always covers them wherever the start lands. */
  const bool has_special_header = copy_count + move_count > 0;
  const uint32_t data_start =
      IPC_HIPC_HEADER_BYTES + (has_special_header ? IPC_HIPC_SPECIAL_HEADER_BYTES : 0u) +
      (copy_count + move_count) * IPC_HIPC_HANDLE_BYTES +
      pointer_count * IPC_HIPC_X_DESCRIPTOR_BYTES;
  const uint32_t data_bytes = IPC_CMIF_PADDING_BYTES + (is_domain ? IPC_DOMAIN_HEADER_BYTES : 0u) +
                              IPC_CMIF_HEADER_BYTES + payload_bytes +
                              object_ids * IPC_DOMAIN_OBJECT_ID_BYTES;
  if (data_start + data_bytes > buffer_size) {
    return ERR(RESULT_INVALID_ARGUMENT, "ipc_response_write: response does not fit the command buffer");
  }

  memset(buffer, 0, buffer_size);
  /* Type 0 in word 0: libnx's response parsing never reads it (ipc.h). */
  write_u32(buffer + 0,
            (uint32_t)IPC_MESSAGE_TYPE_INVALID | pointer_count << IPC_HIPC_NUM_X_SHIFT);
  write_u32(buffer + 4, data_bytes / IPC_HIPC_DATA_WORD_BYTES |
                            (has_special_header ? IPC_HIPC_HAS_SPECIAL_HEADER_BIT : 0u));
  uint32_t offset = IPC_HIPC_HEADER_BYTES;
  if (has_special_header) {
    write_u32(buffer + offset, copy_count << IPC_HIPC_NUM_COPY_HANDLES_SHIFT |
                                   move_count << IPC_HIPC_NUM_MOVE_HANDLES_SHIFT);
    offset += IPC_HIPC_SPECIAL_HEADER_BYTES;
    offset = write_handles(buffer, offset, res->copy_handles, copy_count);
    offset = write_handles(buffer, offset, out_object_values, object_handles);
    offset = write_handles(buffer, offset, res->move_handles, own_move_count);
  }
  for (uint32_t i = 0; i < pointer_count; i++) {
    write_x_descriptor(buffer + offset, i, &res->out_pointers[i]);
    offset += IPC_HIPC_X_DESCRIPTOR_BYTES;
  }

  offset = align_up(offset, IPC_CMIF_ALIGN);
  if (is_domain) {
    write_u32(buffer + offset, object_ids);
    offset += IPC_DOMAIN_HEADER_BYTES;
  }
  write_u32(buffer + offset + IPC_CMIF_MAGIC_OFFSET, IPC_CMIF_MAGIC_SFCO);
  write_u32(buffer + offset + IPC_CMIF_VERSION_OFFSET, 0);
  write_u32(buffer + offset + IPC_CMIF_RESULT_OFFSET, res->result);
  write_u32(buffer + offset + IPC_CMIF_TOKEN_OFFSET, 0);
  offset += IPC_CMIF_HEADER_BYTES;
  if (payload_bytes > 0) memcpy(buffer + offset, res->data, res->data_size);
  offset += payload_bytes;
  if (object_ids > 0) {
    memcpy(buffer + offset, out_object_values, object_ids * IPC_DOMAIN_OBJECT_ID_BYTES);
  }
  return OK;
}
