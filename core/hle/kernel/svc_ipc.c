/**
 * IPC SVCs. See svc_ipc.h for the register ABI (verified against libnx's
 * svc.s), scope, and the session-rollback rules.
 */
#include "hle/kernel/svc_ipc.h"

#include "common/assert.h"
#include "common/log.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/svc_thread.h"

#include <string.h>

/* Named-port name limit: up to 11 characters + NUL. Voland recognises
 * exactly "sm:" (svc_ipc.h) - everything else is kernel/sysmodule-internal
 * on real Horizon. */
#define SVC_IPC_PORT_NAME_MAX_BYTES 12u
#define SVC_IPC_SM_PORT_NAME "sm:"

/* A handle for the session in `slot`. On failure the session is freed. */
static uint32_t add_session_handle(HLE_Context *context, uint32_t slot, uint32_t *out_handle) {
  if (slot == IPC_NO_SESSION) return HLE_RESULT_OUT_OF_SESSIONS;
  const Error err =
      handle_table_add(&context->handles, KERNEL_OBJECT_SESSION, slot, out_handle);
  if (!error_is_ok(err)) {
    const bool freed = ipc_session_free(&context->sessions, slot);
    SWITCH_ASSERT_ALWAYS(freed, "svc_ipc: freeing a session slot that was just allocated");
    return HLE_RESULT_OUT_OF_HANDLES;
  }
  return HLE_RESULT_SUCCESS;
}

/* Opens a session bound to `object` and a handle naming it. Returns the
 * guest-visible Result; on success *out_handle is the handle. Takes over
 * the caller's reference either way: on failure nothing stays allocated. */
static uint32_t open_session(HLE_Context *context, Service_Object object, uint32_t *out_handle) {
  const uint32_t slot = ipc_session_alloc(&context->sessions, object);
  if (slot == IPC_NO_SESSION) ipc_object_release(object);
  return add_session_handle(context, slot, out_handle);
}

/* Closes handles that never reach the guest. */
static void close_handles(HLE_Context *context, const uint32_t *handles, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    const bool closed = svc_close_handle(context, handles[i]);
    SWITCH_ASSERT_ALWAYS(closed, "svc_ipc: rolling back a handle that was never opened");
  }
}

/* Drops everything `response` would have handed over, except the out
 * objects before `first_object`, which the caller has already dealt with. */
static void discard_response(HLE_Context *context, const IPC_Response *response,
                             uint32_t first_object) {
  for (uint32_t i = first_object; i < response->out_object_count; i++) {
    ipc_object_release(response->out_objects[i]);
  }
  close_handles(context, response->copy_handles, response->copy_handle_count);
  close_handles(context, response->move_handles, response->move_handle_count);
}

/* Closes the `count` out objects already opened as `values`. */
static void close_out_objects(HLE_Context *context, const IPC_Domain *domain,
                              const uint32_t *values, uint32_t count) {
  if (!domain) {
    close_handles(context, values, count);
    return;
  }
  for (uint32_t i = 0; i < count; i++) {
    const bool removed = ipc_domain_remove(&context->sessions, domain, values[i]);
    SWITCH_ASSERT_ALWAYS(removed, "svc_ipc: rolling back a domain object that was never added");
  }
}

/* The calling thread's TLS block: the command buffer's home (svc_ipc.h). */
static uint64_t caller_tls(const HLE_Context *context) {
  const Guest_Thread *self =
      context->scheduler ? scheduler_current_thread(context->scheduler) : NULL;
  return self ? self->tls_gva : context->process->main_thread_tls_gva;
}

/* The kernel copies each handle into the server's table before the server
 * sees the request: a stale one fails the SVC. 0 passes through. */
static bool copy_handles_valid(const HLE_Context *context, const IPC_Request *request) {
  for (uint32_t i = 0; i < request->copy_handle_count; i++) {
    const uint32_t handle = request->copy_handles[i];
    if (handle == HANDLE_INVALID || handle == HANDLE_PSEUDO_CURRENT_THREAD ||
        handle == HANDLE_PSEUDO_CURRENT_PROCESS) {
      continue;
    }
    if (!handle_table_get(&context->handles, handle, KERNEL_OBJECT_NONE, NULL, NULL)) return false;
  }
  return true;
}

/* The u32 a control command takes. False if the request is too short. */
static bool control_argument(const IPC_Request *request, uint32_t *out) {
  if (request->data_size < sizeof(*out)) return false;
  memcpy(out, request->data, sizeof(*out));
  return true;
}

/* A second session onto what `session` serves, as the response's handle. */
static HLE_Service_Result clone_session(HLE_Context *context, const IPC_Session *session,
                                        IPC_Response *response) {
  uint32_t handle = HANDLE_INVALID;
  const uint32_t result =
      add_session_handle(context, ipc_session_clone(&context->sessions, session), &handle);
  if (result == HLE_RESULT_SUCCESS) ipc_response_add_move_handle(response, handle);
  return result;
}

/* Control messages act on the session itself, whatever it serves. */
static void dispatch_control(HLE_Context *context, IPC_Session *session,
                             const IPC_Request *request, IPC_Response *response) {
  uint32_t argument = 0;
  switch (request->command_id) {
  case IPC_CONTROL_CONVERT_TO_DOMAIN: {
    uint32_t id = IPC_NO_DOMAIN_OBJECT;
    const Error err = ipc_session_convert_to_domain(&context->sessions, session, &id);
    if (!error_is_ok(err)) {
      response->result = err.code == RESULT_OUT_OF_MEMORY ? IPC_RESULT_OUT_OF_DOMAIN_ENTRIES
                                                          : IPC_RESULT_NOT_SUPPORTED;
      return;
    }
    ipc_response_set_data(response, &id, sizeof(id));
    return;
  }
  case IPC_CONTROL_COPY_FROM_DOMAIN: {
    if (!control_argument(request, &argument)) {
      response->result = IPC_RESULT_INVALID_CMIF_REQUEST;
      return;
    }
    if (!session->domain) {
      response->result = IPC_RESULT_TARGET_NOT_DOMAIN;
      return;
    }
    const Service_Object *object = ipc_domain_get(&context->sessions, session->domain, argument);
    if (!object) {
      response->result = IPC_RESULT_DOMAIN_OBJECT_NOT_FOUND;
      return;
    }
    ipc_object_retain(*object);
    ipc_response_add_object(response, *object);
    return;
  }
  case IPC_CONTROL_CLONE_OBJECT_EX:
    /* The tag picks which of the server's threads serves the clone;
     * Voland has one. */
    if (!control_argument(request, &argument)) {
      response->result = IPC_RESULT_INVALID_CMIF_REQUEST;
      return;
    }
    response->result = clone_session(context, session, response);
    return;
  case IPC_CONTROL_CLONE_OBJECT:
    response->result = clone_session(context, session, response);
    return;
  case IPC_CONTROL_QUERY_POINTER_BUFFER_SIZE:
    ipc_response_set_data(response, &session->pointer_buffer_size,
                          sizeof(session->pointer_buffer_size));
    return;
  default:
    log_warn("[hle] SendSyncRequest: unimplemented control command %u on \"%s\"",
             request->command_id, session->name);
    response->result = HLE_RESULT_NOT_IMPLEMENTED;
    return;
  }
}

/* Runs a Request's handler on the session's object, or on the domain
 * object it names. */
static void dispatch_request(HLE_Context *context, IPC_Session *session, IPC_Request *request,
                             IPC_Response *response) {
  Service_Object target = session->object;
  if (session->domain) {
    if (request->domain_message != IPC_DOMAIN_MESSAGE_SEND) {
      response->result = IPC_RESULT_INVALID_IN_HEADER;
      return;
    }
    const Service_Object *object =
        ipc_domain_get(&context->sessions, session->domain, request->object_id);
    if (!object) {
      response->result = IPC_RESULT_TARGET_NOT_FOUND;
      return;
    }
    target = *object;
    for (uint32_t i = 0; i < request->in_object_count; i++) {
      const Service_Object *in =
          ipc_domain_get(&context->sessions, session->domain, request->in_object_ids[i]);
      if (in) request->in_objects[i] = *in;
    }
  }
  ipc_dispatch(&target, request, response);
  if (response->result == HLE_RESULT_NOT_IMPLEMENTED) {
    log_warn("[hle] SendSyncRequest: unimplemented command %u on \"%s\"", request->command_id,
             target.interface ? target.interface->name : session->name);
  }
}

/* Hands the response's out objects to the guest: values[i] is its id in
 * `domain`, or, without one, the handle of a new session. On failure the
 * whole response is dropped and the guest-visible Result says why. */
static uint32_t open_out_objects(HLE_Context *context, const IPC_Domain *domain,
                                 const IPC_Response *response, uint32_t *values) {
  for (uint32_t i = 0; i < response->out_object_count; i++) {
    uint32_t result = HLE_RESULT_SUCCESS;
    if (domain) {
      values[i] = ipc_domain_add(&context->sessions, domain, response->out_objects[i]);
      if (values[i] == IPC_NO_DOMAIN_OBJECT) {
        ipc_object_release(response->out_objects[i]);
        result = IPC_RESULT_OUT_OF_DOMAIN_ENTRIES;
      }
    } else {
      result = open_session(context, response->out_objects[i], &values[i]);
    }
    if (result != HLE_RESULT_SUCCESS) {
      close_out_objects(context, domain, values, i);
      discard_response(context, response, i + 1u);
      return result;
    }
  }
  return HLE_RESULT_SUCCESS;
}

void hle_svc_connect_to_named_port(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);

  /* Verified ABI (svc_ipc.h): the name pointer arrives in X1 - the
   * out-handle pointer (X0 in the caller's local frame) is never read by
   * the kernel, same reasoning as SetHeapSize's X0 (svc_memory.h). */
  const uint64_t name_gva = regs->x[1];

  /* Byte by byte up to the NUL, like the kernel's user-string copy: a
   * valid name that ends just before an unmapped page must not fault. */
  char name[SVC_IPC_PORT_NAME_MAX_BYTES];
  uint32_t length = 0;
  for (;;) {
    if (length == SVC_IPC_PORT_NAME_MAX_BYTES) {
      regs->x[0] = HLE_RESULT_OUT_OF_RANGE; /* no NUL within the limit */
      return;
    }
    const Error read_err = vmm_read_block(context->vmm, name_gva + length, &name[length], 1);
    if (!error_is_ok(read_err)) {
      regs->x[0] = HLE_RESULT_INVALID_POINTER;
      return;
    }
    if (name[length] == '\0') break;
    length++;
  }

  if (strcmp(name, SVC_IPC_SM_PORT_NAME) != 0) {
    log_warn("[hle] ConnectToNamedPort: unknown port \"%s\"", name);
    regs->x[0] = HLE_RESULT_NOT_FOUND;
    return;
  }

  uint32_t handle = HANDLE_INVALID;
  ipc_object_retain(context->sm_object);
  const uint32_t result = open_session(context, context->sm_object, &handle);
  regs->x[0] = result;
  if (result == HLE_RESULT_SUCCESS) regs->x[1] = handle;
}

void hle_svc_send_sync_request(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  const uint32_t handle = (uint32_t)regs->x[0];

  uint32_t slot = 0;
  const bool found =
      handle_table_get(&context->handles, handle, KERNEL_OBJECT_SESSION, NULL, &slot);
  IPC_Session *session = found ? ipc_session_at(&context->sessions, slot) : NULL;
  if (!session) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  if (session->server_closed) {
    regs->x[0] = HLE_RESULT_CONNECTION_CLOSED;
    return;
  }

  /* The whole command buffer round-trips through a local copy (vmm.h:
   * "HLE buffer traffic") rather than a vmm_guest_to_host borrow - this
   * keeps IPC_Request::data valid for the full
   * parse/dispatch/write_response chain below without any borrow-scope
   * bookkeeping, at the cost of one extra 0x100-byte copy each way. */
  uint8_t command_buffer[TLS_IPC_COMMAND_BUFFER_BYTES];
  const uint64_t tls_gva = caller_tls(context);
  const Error read_err =
      vmm_read_block(context->vmm, tls_gva, command_buffer, sizeof(command_buffer));
  if (!error_is_ok(read_err)) {
    regs->x[0] = HLE_RESULT_INVALID_POINTER;
    return;
  }

  IPC_Request request;
  const Error parse_err = ipc_request_parse(command_buffer, sizeof(command_buffer),
                                            session->domain != NULL, &request);
  if (!error_is_ok(parse_err)) {
    log_warn("[hle] SendSyncRequest: malformed or unsupported request on \"%s\" (%s)",
             session->name, parse_err.message);
    regs->x[0] = parse_err.code == RESULT_NOT_IMPLEMENTED ? HLE_RESULT_NOT_IMPLEMENTED
                                                           : HLE_RESULT_INVALID_COMBINATION;
    return;
  }

  if (request.type == IPC_MESSAGE_TYPE_CLOSE) {
    /* libnx's serviceClose: Close, then svcCloseHandle. The server end
     * goes away and nothing is written back; libnx discards this SVC's
     * Result, so success is reported rather than modelling the exact
     * kernel Result for a request the server answers by closing. */
    ipc_session_close_server(&context->sessions, session);
    regs->x[0] = HLE_RESULT_SUCCESS;
    return;
  }
  if (request.domain_message == IPC_DOMAIN_MESSAGE_CLOSE) {
    /* Like Close: no response, and libnx ignores the Result. An unknown id
     * is not an error on Horizon either. */
    ipc_domain_remove(&context->sessions, session->domain, request.object_id);
    regs->x[0] = HLE_RESULT_SUCCESS;
    return;
  }
  if (!copy_handles_valid(context, &request)) {
    regs->x[0] = HLE_RESULT_INVALID_HANDLE;
    return;
  }
  if (request.has_pid) request.pid = PROCESS_GUEST_PROCESS_ID;
  request.context = context;

  /* A Control response is never in domain form, even from a domain. */
  const IPC_Domain *domain =
      request.type == IPC_MESSAGE_TYPE_REQUEST ? session->domain : NULL;
  IPC_Response response;
  memset(&response, 0, sizeof(response));
  if (request.type == IPC_MESSAGE_TYPE_CONTROL) {
    dispatch_control(context, session, &request, &response);
  } else {
    dispatch_request(context, session, &request, &response);
  }

  /* From here on, a handle or object the guest never receives must not
   * stay open. ipc_response_write only serialises (ipc.h). */
  if (response.result != HLE_RESULT_SUCCESS) {
    discard_response(context, &response, 0);
    response = (IPC_Response){.result = response.result};
  }
  uint32_t values[IPC_MAX_MESSAGE_OBJECTS] = {0};
  const uint32_t open_result = open_out_objects(context, domain, &response, values);
  if (open_result != HLE_RESULT_SUCCESS) {
    if (!domain) {
      regs->x[0] = open_result; /* the kernel's own limits: it fails the SVC */
      return;
    }
    response = (IPC_Response){.result = open_result};
  }

  const Error write_err = ipc_response_write(command_buffer, sizeof(command_buffer), &response,
                                             domain != NULL, values);
  SWITCH_ASSERT_ALWAYS(error_is_ok(write_err),
                       "hle_svc_send_sync_request: a handler's response does not fit the command "
                       "buffer");

  const Error write_back_err =
      vmm_write_block(context->vmm, tls_gva, command_buffer, sizeof(command_buffer));
  if (!error_is_ok(write_back_err)) {
    close_out_objects(context, domain, values, response.out_object_count);
    discard_response(context, &response, response.out_object_count);
    regs->x[0] = HLE_RESULT_INVALID_POINTER;
    return;
  }

  regs->x[0] = HLE_RESULT_SUCCESS;
}
