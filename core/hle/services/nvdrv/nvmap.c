#include <string.h>

#include "common/log.h"
#include "hle/services/nvdrv/nvdrv.h"

static Nvmap_Object *object_of(Nvmap_Table *table, uint32_t handle) {
  if (handle == 0 || handle > NVMAP_CAPACITY) return NULL;
  Nvmap_Object *object = &table->objects[handle - 1u];
  return object->references > 0 ? object : NULL;
}

void nvmap_table_init(Nvmap_Table *table) { memset(table, 0, sizeof(*table)); }

const Nvmap_Object *nvmap_find(const Nvmap_Table *table, uint32_t handle) {
  if (handle == 0 || handle > NVMAP_CAPACITY) return NULL;
  const Nvmap_Object *object = &table->objects[handle - 1u];
  return object->references > 0 ? object : NULL;
}

bool nvmap_retain(Nvmap_Table *table, uint32_t handle) {
  Nvmap_Object *object = object_of(table, handle);
  if (!object) return false;
  object->references++;
  return true;
}

void nvmap_release(Nvmap_Table *table, uint32_t handle) {
  Nvmap_Object *object = object_of(table, handle);
  if (object && --object->references == 0) memset(object, 0, sizeof(*object));
}

static Nv_Error ioctl_create(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvmap_Create_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (args.size == 0) return NV_ERROR_BAD_PARAMETER;
  for (uint32_t i = 0; i < NVMAP_CAPACITY; i++) {
    Nvmap_Object *object = &nvdrv->nvmap.objects[i];
    if (object->references > 0) continue;
    memset(object, 0, sizeof(*object));
    object->references = 1;
    object->size = args.size;
    args.handle = i + 1u;
    memcpy(ioctl->argument, &args, sizeof args);
    return NV_ERROR_SUCCESS;
  }
  log_warn("[nvmap] no free object");
  return NV_ERROR_INSUFFICIENT_MEMORY;
}

static Nv_Error ioctl_from_id(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvmap_From_Id_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  if (!nvmap_retain(&nvdrv->nvmap, args.id)) return NV_ERROR_BAD_PARAMETER;
  args.handle = args.id;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_alloc(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvmap_Alloc_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  Nvmap_Object *object = object_of(&nvdrv->nvmap, args.handle);
  if (!object || (args.align & (args.align - 1u)) != 0) return NV_ERROR_BAD_PARAMETER;
  if (args.address == 0 || (args.address & (NVMAP_PAGE_BYTES - 1u)) != 0) {
    return NV_ERROR_BAD_PARAMETER;
  }
  if (object->address != 0) return NV_ERROR_ALREADY_ALLOCATED;
  if (args.align < NVMAP_PAGE_BYTES) args.align = NVMAP_PAGE_BYTES;
  object->align = args.align;
  object->flags = args.flags;
  object->kind = args.kind;
  object->address = args.address;
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_free(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvmap_Free_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const Nvmap_Object *object = nvmap_find(&nvdrv->nvmap, args.handle);
  if (!object) return NV_ERROR_BAD_PARAMETER;
  args.address = object->references == 1 ? object->address : 0;
  args.size = object->size;
  args.flags = (object->flags & NVMAP_FLAG_UNCACHED) ? NVMAP_FREE_WAS_UNCACHED : 0;
  nvmap_release(&nvdrv->nvmap, args.handle);
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_param(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvmap_Param_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const Nvmap_Object *object = nvmap_find(&nvdrv->nvmap, args.handle);
  if (!object) return NV_ERROR_BAD_PARAMETER;
  switch (args.param) {
  case NVMAP_PARAM_SIZE: args.result = object->size; break;
  case NVMAP_PARAM_ALIGNMENT: args.result = object->align; break;
  case NVMAP_PARAM_HEAP: args.result = NVMAP_HEAP_CARVEOUT; break;
  case NVMAP_PARAM_KIND: args.result = object->kind; break;
  case NVMAP_PARAM_BASE:
  default: return NV_ERROR_BAD_PARAMETER;
  }
  memcpy(ioctl->argument, &args, sizeof args);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_get_id(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  Nvmap_Get_Id_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  const bool found = nvmap_find(&nvdrv->nvmap, args.handle) != NULL;
  args.id = found ? args.handle : NVMAP_INVALID_ID;
  memcpy(ioctl->argument, &args, sizeof args);
  return found ? NV_ERROR_SUCCESS : NV_ERROR_BAD_PARAMETER;
}

/* What hardware answers too (switchbrew). */
static Nv_Error ioctl_not_supported(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  (void)ioctl;
  return NV_ERROR_NOT_SUPPORTED;
}

static const Nv_Ioctl_Handler k_handlers[] = {
    {NVMAP_IOCTL_CREATE, sizeof(Nvmap_Create_Args), ioctl_create, "CREATE"},
    {NV_IOCTL_ID(0x01, 0x02), 0, ioctl_not_supported, "CLAIM"},
    {NVMAP_IOCTL_FROM_ID, sizeof(Nvmap_From_Id_Args), ioctl_from_id, "FROM_ID"},
    {NVMAP_IOCTL_ALLOC, sizeof(Nvmap_Alloc_Args), ioctl_alloc, "ALLOC"},
    {NVMAP_IOCTL_FREE, sizeof(Nvmap_Free_Args), ioctl_free, "FREE"},
    {NV_IOCTL_ID(0x01, 0x06), 0, ioctl_not_supported, "MMAP"},
    {NV_IOCTL_ID(0x01, 0x07), 0, ioctl_not_supported, "WRITE"},
    {NV_IOCTL_ID(0x01, 0x08), 0, ioctl_not_supported, "READ"},
    {NVMAP_IOCTL_PARAM, sizeof(Nvmap_Param_Args), ioctl_param, "PARAM"},
    {NV_IOCTL_ID(0x01, 0x0A), 0, ioctl_not_supported, "PIN_MULT"},
    {NV_IOCTL_ID(0x01, 0x0B), 0, ioctl_not_supported, "UNPIN_MULT"},
    {NV_IOCTL_ID(0x01, 0x0C), 0, ioctl_not_supported, "CACHE"},
    {NV_IOCTL_ID(0x01, 0x0D), 0, ioctl_not_supported, "GET_IVC_ID"},
    {NVMAP_IOCTL_GET_ID, sizeof(Nvmap_Get_Id_Args), ioctl_get_id, "GET_ID"},
    {NV_IOCTL_ID(0x01, 0x0F), 0, ioctl_not_supported, "FROM_IVC_ID"},
    {NV_IOCTL_ID(0x01, 0x10), 0, ioctl_not_supported, "SET_ALLOCATION_TAG_LABEL"},
    {NV_IOCTL_ID(0x01, 0x11), 0, ioctl_not_supported, "RESERVE"},
};

const Nv_Device nvmap_device = {
    .path = NVMAP_PATH,
    .handlers = k_handlers,
    .handler_count = sizeof(k_handlers) / sizeof(k_handlers[0]),
};
