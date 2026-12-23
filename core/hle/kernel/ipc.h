/**
 * HIPC transport + CMIF service protocol, and the service-object dispatch
 * pattern every interface is built from. See docs/DESIGN.md §12 ("The call
 * surface: SVC -> HIPC -> CMIF") and §25 Phase 1 ("Minimal IPC + sm: stub").
 *
 * Layering, deliberately split from svc_ipc.h the same way vmm.h is split
 * from svc_memory.h: this file is the reusable protocol + dispatch
 * mechanism (parse a request, route it, write a response) with no SVC or
 * TLS knowledge; svc_ipc.h is the thin SVC-shaped layer that owns the TLS
 * command buffer and the session table and calls through to this one.
 * That split is a deviation from §2's repo-structure tree (which lists a
 * single `ipc.{h,c}`) in the same spirit as the already-shipped
 * memory.{h,c} -> svc_memory.{h,c} split (§25 Phase 1 checkbox 5); §2
 * should be updated to match in the same PR that implements this header,
 * per CLAUDE.md "deviations update the doc".
 *
 * Wire format. Verified against libnx's sf/hipc.h, sf/cmif.h, sf/tipc.h
 * and sf/service.h (switchbrew/libnx b156b47, October 2026) - the client
 * every homebrew title links - rather than against switchbrew prose
 * alone. Every field position and mask is a named constant below, and the
 * tests build their fixtures from the same constants (or as literal libnx
 * bytes), so the layout lives in exactly one place:
 *   - HIPC header (8 bytes), then the special header (4 bytes) iff
 *     word1's has_special_header bit, then the pid (8 bytes) iff the
 *     special header's send_pid bit, then copy handles, move handles, the
 *     X/A/B/W descriptors, and finally the raw data words.
 *   - The raw data section starts IMMEDIATELY after the last descriptor -
 *     not aligned - and num_data_words counts every word of it, including
 *     the alignment padding in front of the CMIF header. The CMIF header
 *     sits at the first 16-byte boundary (measured from the start of the
 *     command buffer) at or after the section start. libnx reserves a
 *     full IPC_CMIF_PADDING_BYTES for that padding in every request it
 *     sizes; responses written here do the same.
 *   - CMIF in header: magic "SFCI", version, command_id, token (4 x u32).
 *     CMIF out header: magic "SFCO", version, result, token.
 *
 * Scope (v3.54, "Basic IPC routing"):
 *   - Types: Request and Control, with or without context (the context
 *     token is ignored), and Close, which libnx's serviceClose sends before
 *     every svcCloseHandle on a session it owns. The legacy types are
 *     rejected with RESULT_NOT_IMPLEMENTED.
 *   - Domains: once a session is converted, its Requests carry a domain
 *     header in front of the CMIF header, naming the object they are for.
 *     Control messages never do.
 *   - Descriptors: X (in pointers), A (in buffers), B (out buffers) and an
 *     indexed C receive list (out pointers), read through the
 *     ipc_request_* accessors. W (exchange) buffers and the two
 *     non-indexed receive-list modes are RESULT_NOT_IMPLEMENTED: libnx's
 *     request builder never produces those modes, and no known service
 *     command takes a W buffer.
 *   - Handles: a request may carry copy handles; a move handle in a request
 *     is malformed, as on Horizon. A response may carry both.
 *   - TIPC (type IPC_MESSAGE_TYPE_TIPC_CLOSE, or IPC_MESSAGE_TYPE_TIPC_
 *     REQUEST_BASE + command id; no SFCI header) is recognised and
 *     rejected with RESULT_NOT_IMPLEMENTED - DEFERRED, not omitted. libnx
 *     talks to sm: over CMIF for RegisterClient and GetServiceHandle on
 *     every firmware (sm.c says so explicitly) and uses TIPC only for
 *     RegisterService, which Voland does not implement (sm.h). Nintendo's
 *     own SDK reaches sm: over TIPC on firmware 12+, so retail titles
 *     need TIPC before Phase 4's first boot; see DESIGN.md §12.
 *
 * Sessions and handles (v3.49): IPC_Session_Table below is only the
 * storage pool for sessions and domains. Session handles come from the
 * process's generic handle table (handle_table.h) as KERNEL_OBJECT_SESSION
 * entries naming a slot here; svc_ipc.c pairs the two.
 *
 * OPEN DESIGN QUESTION for maintainer review: Service_Command_Fn's return
 * type. §12's sketch names it `HLE_ServiceResult` without defining it.
 * This header defines it as a raw Horizon Result (the same uint32_t
 * space as hle.h's HLE_RESULT_ constants and HLE_MAKE_RESULT, NOT
 * common/result.h's host-side Error) - a command handler's return value
 * becomes the response's SFCO Result verbatim, the same "write a raw code the guest
 * reads" shape every SVC handler already uses at the hle_on_svc layer.
 */
#ifndef SWITCH_HLE_KERNEL_IPC_H
#define SWITCH_HLE_KERNEL_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/result.h"
#include "hle/kernel/tls.h" /* TLS_IPC_COMMAND_BUFFER_BYTES: the single source
                             * for the command-buffer size every function
                             * below bounds-checks against (no magic numbers,
                             * CLAUDE.md rule 4) */

/* ------------------------------------------------------------------ */
/* Service-object dispatch pattern (§12 "The C service-object pattern"). */
/* ------------------------------------------------------------------ */

typedef struct Service_Interface Service_Interface; /* fwd; defined below */
/* fwd; defined below. Forward-declared here at FILE scope on purpose -
 * declaring `struct IPC_Request`/`struct IPC_Response` only inside
 * Service_Command_Fn's own parameter list would give each a scope
 * limited to that prototype (a standard, easy-to-miss C rule), making it
 * a DIFFERENT, incompatible tag from the real file-scope struct these
 * typedefs name further down - every .c file that defines a
 * Service_Command_Fn would then fail to match against ipc_dispatch's own
 * IPC_Request / IPC_Response parameters. */
typedef struct IPC_Request IPC_Request;
typedef struct IPC_Response IPC_Response;

/* One instantiated interface: a vtable pointer plus opaque per-instance
 * state. sm: has exactly one Service_Object for its own lifetime (bound
 * to the session ConnectToNamedPort opens); any OTHER service a Phase 2+
 * module registers with sm (sm.h) gets its own, created by that module,
 * not by this file. */
typedef struct Service_Object {
  const Service_Interface *interface;
  void *instance; /* e.g. SM_Context* for sm:'s own object; opaque here */
} Service_Object;

/* One more, or one fewer, reference to `object` (Service_Interface::retain
 * and ::release). No-ops for an interface without them. */
void ipc_object_retain(Service_Object object);
void ipc_object_release(Service_Object object);

/* Raw Horizon Result (see "OPEN DESIGN QUESTION" above) - becomes the
 * response's SFCO Result verbatim. Not common/result.h's Error. */
typedef uint32_t HLE_Service_Result;

typedef HLE_Service_Result (*Service_Command_Fn)(
    Service_Object *self, const IPC_Request *req, IPC_Response *res);

typedef struct Service_Command {
  uint32_t command_id;
  Service_Command_Fn handler;
  const char *name; /* trace/coverage output (§12) */
} Service_Command;

struct Service_Interface {
  const char *name;                /* e.g. "sm:", for trace/coverage */
  const Service_Command *commands; /* sorted by command_id ascending; bsearch'd */
  size_t command_count;
  /* What QueryPointerBufferSize answers: clients send an auto-selected
   * buffer up to this size as a pointer (X/C) and a larger one as a mapped
   * buffer (A/B). Every interface of one service declares that service's
   * value. */
  uint16_t pointer_buffer_size;
  /* Reference counting for interfaces whose instances are created per
   * object (a file, say). Sessions and domains can share one object, so it
   * must outlive them all. NULL when the instance lives as long as the
   * emulator. */
  void (*retain)(void *instance);
  void (*release)(void *instance);
};

/* ------------------------------------------------------------------ */
/* Parsed request / response views (§12 "HIPC"/"CMIF").                */
/* ------------------------------------------------------------------ */

/* HIPC message types (libnx CmifCommandType / TipcCommandType); see the
 * header comment for the ones rejected. */
typedef enum IPC_Message_Type {
  IPC_MESSAGE_TYPE_INVALID = 0,
  IPC_MESSAGE_TYPE_LEGACY_REQUEST = 1,
  IPC_MESSAGE_TYPE_CLOSE = 2,
  IPC_MESSAGE_TYPE_LEGACY_CONTROL = 3,
  IPC_MESSAGE_TYPE_REQUEST = 4,
  IPC_MESSAGE_TYPE_CONTROL = 5,
  IPC_MESSAGE_TYPE_REQUEST_WITH_CONTEXT = 6,
  IPC_MESSAGE_TYPE_CONTROL_WITH_CONTEXT = 7,
  IPC_MESSAGE_TYPE_TIPC_CLOSE = 15,
  /* TIPC requests carry their command id in the type: base + id. */
  IPC_MESSAGE_TYPE_TIPC_REQUEST_BASE = 16,
} IPC_Message_Type;

/* ------------------------------------------------------------------ */
/* Wire layout (see header comment). Shared with the tests.           */
/* ------------------------------------------------------------------ */

#define IPC_HIPC_HEADER_BYTES 8u
#define IPC_HIPC_SPECIAL_HEADER_BYTES 4u
#define IPC_HIPC_PID_BYTES 8u
#define IPC_HIPC_HANDLE_BYTES 4u
#define IPC_HIPC_DATA_WORD_BYTES 4u

/* Header word 0. */
#define IPC_HIPC_TYPE_MASK 0xFFFFu
#define IPC_HIPC_NUM_X_SHIFT 16u /* send statics */
#define IPC_HIPC_NUM_A_SHIFT 20u /* send buffers */
#define IPC_HIPC_NUM_B_SHIFT 24u /* recv buffers */
#define IPC_HIPC_NUM_W_SHIFT 28u /* exchange buffers */
#define IPC_HIPC_DESCRIPTOR_COUNT_MASK 0xFu

/* Header word 1. */
#define IPC_HIPC_NUM_DATA_WORDS_MASK 0x3FFu
#define IPC_HIPC_RECV_STATIC_MODE_SHIFT 10u
#define IPC_HIPC_RECV_STATIC_MODE_MASK 0xFu
/* Mode 0: no receive list. Above this value: mode - 2 indexed entries. */
#define IPC_HIPC_RECV_STATIC_MODE_INDEXED_BASE 2u
#define IPC_HIPC_RECV_LIST_OFFSET_SHIFT 20u /* in words; 0: right after the raw data */
#define IPC_HIPC_RECV_LIST_OFFSET_MASK 0x7FFu
#define IPC_HIPC_HAS_SPECIAL_HEADER_BIT (1u << 31)

/* Special header. */
#define IPC_HIPC_SEND_PID_BIT 1u
#define IPC_HIPC_NUM_COPY_HANDLES_SHIFT 1u
#define IPC_HIPC_NUM_MOVE_HANDLES_SHIFT 5u
#define IPC_HIPC_HANDLE_COUNT_MASK 0xFu

/* X descriptor. word 0: index [0:6), address [36:42) at bit 6, address
 * [32:36) at bit 12, size [16:32). word 1: address [0:32). */
#define IPC_HIPC_X_DESCRIPTOR_BYTES 8u
#define IPC_HIPC_X_INDEX_MASK 0x3Fu
#define IPC_HIPC_X_ADDRESS_HIGH_SHIFT 6u
#define IPC_HIPC_X_ADDRESS_HIGH_MASK 0x3Fu
#define IPC_HIPC_X_ADDRESS_MID_SHIFT 12u
#define IPC_HIPC_X_SIZE_SHIFT 16u
/* A/B descriptor. word 0: size [0:32). word 1: address [0:32). word 2:
 * mode [0:2), address [36:58) at bit 2, size [32:36) at bit 24, address
 * [32:36) at bit 28. */
#define IPC_HIPC_AB_DESCRIPTOR_BYTES 12u
#define IPC_HIPC_AB_MODE_MASK 0x3u
#define IPC_HIPC_AB_MODE_INVALID 2u
#define IPC_HIPC_AB_ADDRESS_HIGH_SHIFT 2u
#define IPC_HIPC_AB_ADDRESS_HIGH_MASK 0x3FFFFFu
#define IPC_HIPC_AB_SIZE_HIGH_SHIFT 24u
#define IPC_HIPC_AB_ADDRESS_MID_SHIFT 28u
/* C (receive list) entry. word 0: address [0:32). word 1: address [32:48),
 * size [16:32). */
#define IPC_HIPC_C_ENTRY_BYTES 8u
#define IPC_HIPC_C_ADDRESS_HIGH_MASK 0xFFFFu
#define IPC_HIPC_C_SIZE_SHIFT 16u
/* Shared by the X and A/B layouts above. */
#define IPC_HIPC_ADDRESS_MID_MASK 0xFu
#define IPC_HIPC_ADDRESS_LOW_BITS 32u
#define IPC_HIPC_ADDRESS_MID_BITS 4u

/* Domain header, in front of the CMIF header in a domain's messages.
 * Request: u8 type, u8 in-object count, u16 data size (CMIF header and
 * payload; the in-object ids follow it), u32 object id, 8 bytes unused.
 * Response: u32 out-object count, 12 bytes unused; the out-object ids
 * follow the payload. */
#define IPC_DOMAIN_HEADER_BYTES 16u
#define IPC_DOMAIN_OBJECT_COUNT_SHIFT 8u
#define IPC_DOMAIN_OBJECT_COUNT_MASK 0xFFu
#define IPC_DOMAIN_TYPE_MASK 0xFFu
#define IPC_DOMAIN_DATA_SIZE_SHIFT 16u
#define IPC_DOMAIN_OBJECT_ID_OFFSET 4u
#define IPC_DOMAIN_OBJECT_ID_BYTES 4u

/* CMIF header, at the first IPC_CMIF_ALIGN boundary of the raw data. */
#define IPC_CMIF_ALIGN 16u
#define IPC_CMIF_PADDING_BYTES 16u /* alignment reserve counted in num_data_words */
#define IPC_CMIF_HEADER_BYTES 16u
#define IPC_CMIF_MAGIC_OFFSET 0u
#define IPC_CMIF_VERSION_OFFSET 4u
#define IPC_CMIF_COMMAND_ID_OFFSET 8u /* request */
#define IPC_CMIF_RESULT_OFFSET 8u     /* response */
#define IPC_CMIF_TOKEN_OFFSET 12u
#define IPC_CMIF_MAGIC_SFCI 0x49434653u /* "SFCI" read little-endian */
#define IPC_CMIF_MAGIC_SFCO 0x4F434653u /* "SFCO" read little-endian */

/* Results the server side of IPC answers with: (description << 9) | module,
 * module 10 = the service framework, 11 = its HIPC layer. */
#define IPC_RESULT_NOT_SUPPORTED 0x0000020Au         /* 10, 1 */
#define IPC_RESULT_PRECONDITION_VIOLATION 0x0000060Au /* 10, 3 */
#define IPC_RESULT_INVALID_IN_HEADER 0x0001A60Au     /* 10, 211 */
#define IPC_RESULT_TARGET_NOT_FOUND 0x00020A0Au      /* 10, 261 */
#define IPC_RESULT_OUT_OF_DOMAIN_ENTRIES 0x00025A0Au /* 10, 301 */
#define IPC_RESULT_POINTER_BUFFER_TOO_SMALL 0x00011A0Bu /* 11, 141 */
#define IPC_RESULT_INVALID_CMIF_REQUEST 0x0003480Bu  /* 11, 420 */
#define IPC_RESULT_TARGET_NOT_DOMAIN 0x0003D60Bu     /* 11, 491 */
#define IPC_RESULT_DOMAIN_OBJECT_NOT_FOUND 0x0003D80Bu /* 11, 492 */

/* Control command ids (libnx sf/cmif.h). */
typedef enum IPC_Control_Command {
  IPC_CONTROL_CONVERT_TO_DOMAIN = 0,
  IPC_CONTROL_COPY_FROM_DOMAIN = 1,
  IPC_CONTROL_CLONE_OBJECT = 2,
  IPC_CONTROL_QUERY_POINTER_BUFFER_SIZE = 3,
  IPC_CONTROL_CLONE_OBJECT_EX = 4,
} IPC_Control_Command;

typedef enum IPC_Domain_Message {
  IPC_DOMAIN_MESSAGE_NONE = 0, /* not a domain request */
  IPC_DOMAIN_MESSAGE_SEND = 1,
  IPC_DOMAIN_MESSAGE_CLOSE = 2, /* drops object_id from the domain */
} IPC_Domain_Message;

/* The most objects (libnx's SfDispatchParams arrays; the reference server's
 * limit too) and handles of each kind (the wire field's) one message
 * carries. */
#define IPC_MAX_MESSAGE_OBJECTS 8u
#define IPC_MAX_MESSAGE_HANDLES IPC_HIPC_HANDLE_COUNT_MASK

/* A guest buffer a request named. Untrusted: only ipc_buffer_read and
 * ipc_buffer_write touch it. */
typedef struct IPC_Buffer {
  uint64_t gva;
  uint64_t size;
} IPC_Buffer;

struct HLE_Context; /* hle.h, which includes this header */

/* Views into the caller's own copy of the command buffer (svc_ipc.c):
 * valid only for one parse/dispatch/write chain, never retained. */
typedef struct IPC_Request {
  /* REQUEST, CONTROL or CLOSE; the WithContext forms parse to the plain
   * ones. */
  IPC_Message_Type type;
  uint32_t command_id; /* CMIF command id; 0 for CLOSE */
  bool has_pid;        /* HIPC special header's send_pid bit */
  /* Valid iff has_pid. ipc_request_parse leaves the guest's own 8 bytes
   * here, which mean nothing (libnx never writes them); svc_ipc.c stamps
   * the caller's process id over them, as the kernel does. */
  uint64_t pid;
  const uint8_t *data; /* payload after the CMIF header; NULL for CLOSE
                        * and for a domain's CLOSE */
  uint32_t data_size;  /* outside a domain, up to the end of the declared
                        * raw data section: it may exceed the command's own
                        * payload by libnx's rounding and by the table of
                        * out-pointer sizes behind it. In a domain, exact. */

  IPC_Domain_Message domain_message;
  uint32_t object_id; /* the domain object the request is for */
  uint32_t in_object_count;
  uint32_t in_object_ids[IPC_MAX_MESSAGE_OBJECTS];
  /* What in_object_ids name, filled by svc_ipc.c. interface is NULL for
   * an id that names nothing: the handler must check. Borrowed; retain to
   * keep. */
  Service_Object in_objects[IPC_MAX_MESSAGE_OBJECTS];

  /* Handles in the caller's own table, open (or a pseudo-handle, or 0)
   * when a handler runs. The kernel gives the server its own copy; a
   * handler that keeps the object must take its own reference. */
  uint32_t copy_handle_count;
  uint32_t copy_handles[IPC_MAX_MESSAGE_HANDLES];

  /* Descriptor counts and positions; use the accessors below. */
  const uint8_t *message;
  uint32_t in_pointer_count, in_pointer_offset;   /* X */
  uint32_t in_buffer_count, in_buffer_offset;     /* A */
  uint32_t out_buffer_count, out_buffer_offset;   /* B */
  uint32_t out_pointer_count, out_pointer_offset; /* C */

  /* The machine the request came from, for a handler that touches guest
   * buffers or handles. Set by svc_ipc.c; NULL for a bare parse. */
  struct HLE_Context *context;
} IPC_Request;

/* The request's `index`-th buffer of each kind. False (out untouched) if
 * there is none, which a handler reports as
 * IPC_RESULT_INVALID_CMIF_REQUEST. */
bool ipc_request_in_pointer(const IPC_Request *req, uint32_t index, IPC_Buffer *out);
bool ipc_request_in_buffer(const IPC_Request *req, uint32_t index, IPC_Buffer *out);
bool ipc_request_out_buffer(const IPC_Request *req, uint32_t index, IPC_Buffer *out);
/* The indexed receive-list entry. A client sizes it to the buffer it
 * passed, so the separate size table in the raw data is not read. */
bool ipc_request_out_pointer(const IPC_Request *req, uint32_t index, IPC_Buffer *out);
/* Auto-selected buffers: the client always sends both descriptors, fills
 * one and leaves the other null. */
bool ipc_request_in_auto(const IPC_Request *req, uint32_t buffer_index, uint32_t pointer_index,
                         IPC_Buffer *out);
bool ipc_request_out_auto(const IPC_Request *req, uint32_t buffer_index, uint32_t pointer_index,
                          IPC_Buffer *out);

/* Copies `size` bytes from / to `buffer` at `offset`, through vmm.
 *   IPC_RESULT_PRECONDITION_VIOLATION the range leaves the buffer
 *   HLE_RESULT_INVALID_MEMORY_STATE   the guest memory is not mapped with
 *                                     that access (nothing was copied) */
HLE_Service_Result ipc_buffer_read(const IPC_Request *req, const IPC_Buffer *buffer,
                                   uint64_t offset, void *out, uint64_t size);
HLE_Service_Result ipc_buffer_write(const IPC_Request *req, const IPC_Buffer *buffer,
                                    uint64_t offset, const void *data, uint64_t size);

/* The largest payload that always fits a domain response with no handles
 * or pointers. Those and out objects take their space from the same
 * command buffer. */
#define IPC_MAX_OUT_DATA_BYTES 200u

typedef struct IPC_Response {
  HLE_Service_Result result; /* becomes the response's SFCO Result */
  /* Everything below reaches the guest only if result is success;
   * otherwise svc_ipc.c releases it. */
  uint8_t data[IPC_MAX_OUT_DATA_BYTES];
  uint32_t data_size;
  /* References handed over to the guest: as ids if the request went to a
   * domain, else as new sessions. */
  Service_Object out_objects[IPC_MAX_MESSAGE_OBJECTS];
  uint32_t out_object_count;
  /* Handles already open in the guest's table for this response. */
  uint32_t copy_handles[IPC_MAX_MESSAGE_HANDLES];
  uint32_t copy_handle_count;
  uint32_t move_handles[IPC_MAX_MESSAGE_HANDLES];
  uint32_t move_handle_count;
  /* What was written through each out pointer; gva 0 for none. */
  IPC_Buffer out_pointers[IPC_MAX_MESSAGE_OBJECTS];
  uint32_t out_pointer_count;
} IPC_Response;

/* Each adds to `res`. False (res unchanged) past the limits above, or for
 * an object with no interface: a bug in the handler, not something a guest
 * can cause. set_data replaces the payload. */
bool ipc_response_set_data(IPC_Response *res, const void *data, uint32_t size);
bool ipc_response_add_object(IPC_Response *res, Service_Object object);
bool ipc_response_add_copy_handle(IPC_Response *res, uint32_t handle);
bool ipc_response_add_move_handle(IPC_Response *res, uint32_t handle);

/* Sends `size` bytes back through the `index`-th out pointer.
 *   IPC_RESULT_INVALID_CMIF_REQUEST     the request has no such pointer
 *   IPC_RESULT_POINTER_BUFFER_TOO_SMALL it is smaller than `size`
 *   HLE_RESULT_INVALID_MEMORY_STATE     as ipc_buffer_write */
HLE_Service_Result ipc_response_write_pointer(const IPC_Request *req, IPC_Response *res,
                                              uint32_t index, const void *data, uint32_t size);
/* The same for an auto-selected out buffer (see ipc_request_out_auto),
 * whichever of the pair the client filled. */
HLE_Service_Result ipc_response_write_auto(const IPC_Request *req, IPC_Response *res,
                                           uint32_t buffer_index, uint32_t pointer_index,
                                           const void *data, uint32_t size);

/* ------------------------------------------------------------------ */
/* Sessions and domains.                                               */
/* ------------------------------------------------------------------ */

#define IPC_MAX_SESSIONS ((uint32_t)32)
/* Objects in all domains together. fsp-srv keeps one per open file and
 * directory, in one domain; Horizon's own fs allows 0x4000 system-wide. */
#define IPC_DOMAIN_ENTRY_CAPACITY ((uint32_t)4096)

/* ipc_session_alloc's "every slot is in use". */
#define IPC_NO_SESSION ((uint32_t)0xFFFFFFFF)
/* Never names a domain object. */
#define IPC_NO_DOMAIN_OBJECT ((uint32_t)0)

/* Objects addressed by id over a session. Shared: cloning a domain's
 * session gives a second session onto the SAME domain, and libnx's fs uses
 * ids it got on one session on that session's clones. */
typedef struct IPC_Domain {
  uint32_t session_count; /* 0: free */
} IPC_Domain;

/* One domain object; its id is its index + 1. */
typedef struct IPC_Domain_Entry {
  Service_Object object;
  const IPC_Domain *owner; /* NULL: free */
  uint32_t next_free;      /* id of the next free entry, while free */
} IPC_Domain_Entry;

typedef struct IPC_Session {
  Service_Object object; /* unbound once the session is a domain */
  IPC_Domain *domain;    /* NULL until ConvertCurrentObjectToDomain */
  const char *name;      /* the interface the session was opened on, for logs */
  uint16_t pointer_buffer_size;
  /* Set by a CLOSE message: the server end is gone, so every later request
   * fails with the kernel's ConnectionClosed. The handle itself stays
   * open until CloseHandle, as on real Horizon. */
  bool server_closed;
} IPC_Session;

/* Not copyable: sessions and entries point into it. */
typedef struct IPC_Session_Table {
  IPC_Session sessions[IPC_MAX_SESSIONS];
  bool in_use[IPC_MAX_SESSIONS];
  IPC_Domain domains[IPC_MAX_SESSIONS]; /* one per session: never runs out */
  IPC_Domain_Entry entries[IPC_DOMAIN_ENTRY_CAPACITY];
  uint32_t first_free_entry; /* an id; IPC_NO_DOMAIN_OBJECT when full */
} IPC_Session_Table;

/* init is for storage that holds nothing yet; reset releases every object
 * the table holds and empties it. */
void ipc_session_table_init(IPC_Session_Table *table);
void ipc_session_table_reset(IPC_Session_Table *table);

/* A fresh session bound to `object`, lowest free slot first: its slot
 * index, or IPC_NO_SESSION if every slot is in use (svc_ipc.c reports
 * that to the guest as HLE_RESULT_OUT_OF_SESSIONS). Takes over the
 * caller's reference on success only. */
uint32_t ipc_session_alloc(IPC_Session_Table *table, Service_Object object);

/* A new session onto what `session` serves: the same object, or the same
 * domain. IPC_NO_SESSION as above. */
uint32_t ipc_session_clone(IPC_Session_Table *table, const IPC_Session *session);

/* Makes `session` a domain holding its object. *out_id is that object's
 * id. Session unchanged on failure:
 *   RESULT_INVALID_ARGUMENT  NULL, already a domain, or bound to nothing
 *   RESULT_OUT_OF_MEMORY     every domain entry is in use */
Error ipc_session_convert_to_domain(IPC_Session_Table *table, IPC_Session *session,
                                    uint32_t *out_id);

/* The server end goes away: drops the session's object, or its share of
 * the domain, whose objects go with its last session. */
void ipc_session_close_server(IPC_Session_Table *table, IPC_Session *session);

/* The session in `slot`; NULL if the slot is out of range or free. */
IPC_Session *ipc_session_at(IPC_Session_Table *table, uint32_t slot);

/* Closes the server end if it is still open, then frees `slot`. False
 * (table unchanged) if it was not in use. */
bool ipc_session_free(IPC_Session_Table *table, uint32_t slot);

/* The new object's id (the last one freed first, as on Horizon), or
 * IPC_NO_DOMAIN_OBJECT if every entry is in use. Takes over the caller's
 * reference on success only. */
uint32_t ipc_domain_add(IPC_Session_Table *table, const IPC_Domain *domain,
                        Service_Object object);
/* The object `id` names in `domain`; NULL if none. */
Service_Object *ipc_domain_get(IPC_Session_Table *table, const IPC_Domain *domain, uint32_t id);
/* Releases the object `id` names in `domain`. False if none. */
bool ipc_domain_remove(IPC_Session_Table *table, const IPC_Domain *domain, uint32_t id);

/* ------------------------------------------------------------------ */
/* Protocol functions. No vmm, no TLS, no session table. Operate         */
/* on a caller-owned command-buffer-sized copy (svc_ipc.c owns the real   */
/* vmm_read_block/vmm_write_block trip) - directly unit-testable per      */
/* CLAUDE.md's SVC-path-test mandate without a CPU backend at all.        */
/* ------------------------------------------------------------------ */

/* Parses a request out of `buffer` (TLS_IPC_COMMAND_BUFFER_BYTES bytes);
 * `is_domain` says whether the session it came over is one. See the header
 * comment for what is supported.
 *   RESULT_INVALID_ARGUMENT  NULL buffer/out, or a bad buffer_size; a move
 *                            handle, an A/B descriptor of invalid mode, a
 *                            receive list inside the raw data, or over
 *                            IPC_MAX_MESSAGE_OBJECTS in objects
 *   RESULT_NOT_IMPLEMENTED   an unsupported type (TIPC included), W
 *                            descriptor or receive-list mode, or raw data
 *                            that is not SFCI
 *   RESULT_MEMORY_FAULT      a declared part runs past `buffer_size`, or
 *                            the raw data is too short for its headers or,
 *                            in a domain, for what they declare (a malformed
 *                            guest message, not a vmm fault - name kept for
 *                            the same "out of bounds" meaning)
 * An unknown domain message type parses; svc_ipc.c answers it. */
Error ipc_request_parse(const uint8_t *buffer, uint32_t buffer_size, bool is_domain,
                        IPC_Request *out);

/* Dispatches `req` to `object->interface`'s command table (bsearch on
 * command_id). Unknown command id: `res->result` set to
 * HLE_RESULT_NOT_IMPLEMENTED, nothing else set - the caller (svc_ipc.c)
 * is the one with trace-buffer/log access, per §12's unimplemented-
 * surface policy, so logging happens there, not here. */
void ipc_dispatch(Service_Object *object, const IPC_Request *req, IPC_Response *res);

/* Writes `res` as a CMIF response into `buffer`
 * (TLS_IPC_COMMAND_BUFFER_BYTES bytes). The HIPC type field is written as
 * 0: libnx's hipcParseResponse/cmifParseResponse never read it.
 * `out_object_values[i]` stands for `res->out_objects[i]`: its id with
 * `is_domain`, else the handle svc_ipc.c opened for it, which goes in front
 * of the other move handles. A failed response carries its Result alone.
 * This function only serialises.
 *   RESULT_INVALID_ARGUMENT  NULL buffer/res, a bad buffer_size, or a
 *                            response that does not fit */
Error ipc_response_write(uint8_t *buffer, uint32_t buffer_size, const IPC_Response *res,
                         bool is_domain, const uint32_t *out_object_values);

#endif /* SWITCH_HLE_KERNEL_IPC_H */
