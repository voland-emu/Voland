/* core/gpu/renderer/renderer.h on a real WebGPU adapter: which frame it
 * takes, when it frees the slots, and what it refuses. What the drawn pixels
 * are is offscreen_test's, which draws through this renderer. Only built with
 * GPU_BACKEND=webgpu; exits with SKIP_EXIT_CODE without an adapter. */
#define CHECK_NAME "renderer_test"
#include "check.h"

#include "common/layout.h"
#include "gpu/command_stream.h"
#include "gpu/completion.h"
#include "gpu/framebuffer.h"
#include "gpu/renderer/renderer.h"

#include <string.h>

#define SKIP_EXIT_CODE 77
#define TARGET_SIZE 64u
#define FORMAT WGPUTextureFormat_RGBA8Unorm

typedef struct Gpu {
  WGPUInstance instance;
  WGPUAdapter adapter;
  WGPUDevice device;
  bool done;
  uint32_t errors;
} Gpu;

static void on_adapter(WGPURequestAdapterStatus status, WGPUAdapter adapter, WGPUStringView message,
                       void *userdata, void *unused) {
  (void)status;
  (void)message;
  (void)unused;
  Gpu *gpu = userdata;
  gpu->adapter = adapter;
  gpu->done = true;
}

static void on_device(WGPURequestDeviceStatus status, WGPUDevice device, WGPUStringView message,
                      void *userdata, void *unused) {
  (void)status;
  (void)message;
  (void)unused;
  Gpu *gpu = userdata;
  gpu->device = device;
  gpu->done = true;
}

static void on_error(WGPUDevice const *device, WGPUErrorType type, WGPUStringView message,
                     void *userdata, void *unused) {
  (void)device;
  (void)type;
  (void)unused;
  fprintf(stderr, "[" CHECK_NAME "] WebGPU: %.*s\n", (int)message.length, message.data);
  ((Gpu *)userdata)->errors++;
}

static void on_work_done(WGPUQueueWorkDoneStatus status, WGPUStringView message, void *userdata,
                         void *unused) {
  (void)message;
  (void)unused;
  CHECK(status == WGPUQueueWorkDoneStatus_Success);
  ((Gpu *)userdata)->done = true;
}

static void wait_done(Gpu *gpu) {
  while (!gpu->done) wgpuInstanceProcessEvents(gpu->instance);
  gpu->done = false;
}

static bool open_gpu(Gpu *gpu) {
  memset(gpu, 0, sizeof *gpu);
  gpu->instance = wgpuCreateInstance(NULL);
  CHECK(gpu->instance != NULL);
  const WGPURequestAdapterCallbackInfo adapter = {
      .mode = WGPUCallbackMode_AllowProcessEvents, .callback = on_adapter, .userdata1 = gpu};
  (void)wgpuInstanceRequestAdapter(gpu->instance, NULL, adapter);
  wait_done(gpu);
  if (!gpu->adapter) return false;
  WGPUDeviceDescriptor descriptor = WGPU_DEVICE_DESCRIPTOR_INIT;
  descriptor.uncapturedErrorCallbackInfo.callback = on_error;
  descriptor.uncapturedErrorCallbackInfo.userdata1 = gpu;
  const WGPURequestDeviceCallbackInfo device = {
      .mode = WGPUCallbackMode_AllowProcessEvents, .callback = on_device, .userdata1 = gpu};
  (void)wgpuAdapterRequestDevice(gpu->adapter, &descriptor, device);
  wait_done(gpu);
  CHECK(gpu->device != NULL);
  return true;
}

/* Everything submitted so far has run, and none of it was invalid. */
static void expect_clean(Gpu *gpu) {
  WGPUQueue queue = wgpuDeviceGetQueue(gpu->device);
  const WGPUQueueWorkDoneCallbackInfo callback = {
      .mode = WGPUCallbackMode_AllowProcessEvents, .callback = on_work_done, .userdata1 = gpu};
  (void)wgpuQueueOnSubmittedWorkDone(queue, callback);
  wait_done(gpu);
  wgpuQueueRelease(queue);
  CHECK(gpu->errors == 0);
}

static WGPUTextureView create_target(const Gpu *gpu) {
  WGPUTextureDescriptor descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
  descriptor.usage = WGPUTextureUsage_RenderAttachment;
  descriptor.size = (WGPUExtent3D){.width = TARGET_SIZE, .height = TARGET_SIZE, .depthOrArrayLayers = 1};
  descriptor.format = FORMAT;
  WGPUTexture texture = wgpuDeviceCreateTexture(gpu->device, &descriptor);
  WGPUTextureView view = wgpuTextureCreateView(texture, NULL);
  wgpuTextureRelease(texture); /* the view keeps it */
  CHECK(view != NULL);
  return view;
}

static void publish(uint32_t width, uint32_t height) {
  uint8_t *pixels = framebuffer_begin();
  CHECK(pixels != NULL);
  memset(pixels, 0x5A, (size_t)width * height * LAYOUT_FRAMEBUFFER_BYTES_PER_PIXEL);
  const Framebuffer_Info info = {.width = width, .height = height, .format = FRAMEBUFFER_FORMAT_RGBA8};
  CHECK_OK(framebuffer_publish(&info));
}

static void test_create(const Gpu *gpu) {
  const Renderer_Config config = {.device = gpu->device, .target_format = FORMAT};
  Renderer *renderer = (Renderer *)&config;
  CHECK_CODE(renderer_create(&config, &renderer), RESULT_INVALID_ARGUMENT); /* no layout */
  CHECK(renderer == NULL);
  CHECK_OK(layout_create());
  CHECK_CODE(renderer_create(&config, NULL), RESULT_INVALID_ARGUMENT);
  renderer = (Renderer *)&config;
  CHECK_CODE(renderer_create(NULL, &renderer), RESULT_INVALID_ARGUMENT);
  CHECK(renderer == NULL);
  const Renderer_Config no_device = {.target_format = FORMAT};
  CHECK_CODE(renderer_create(&no_device, &renderer), RESULT_INVALID_ARGUMENT);
  CHECK(renderer == NULL);
  renderer_destroy(NULL);
}

static void test_frames(Gpu *gpu, Renderer *renderer, WGPUTextureView target) {
  Renderer_Frame frame = {0};
  CHECK(!renderer_next_frame(renderer, &frame)); /* none yet */
  CHECK(!renderer_next_frame(NULL, &frame));
  CHECK(!renderer_next_frame(renderer, NULL));

  /* Two are out: the newest is taken, and drawing it frees both slots. */
  publish(8, 4);
  publish(16, 9);
  CHECK(framebuffer_begin() == NULL);
  CHECK(renderer_next_frame(renderer, &frame));
  CHECK(frame.width == 16 && frame.height == 9);
  CHECK(framebuffer_begin() == NULL); /* asking frees nothing */
  CHECK_OK(renderer_draw_frame(renderer, &frame, target));
  CHECK(!renderer_next_frame(renderer, &frame));
  publish(16, 9);
  publish(16, 9);

  /* Asking twice gives the same frame, and it can be drawn once. */
  Renderer_Frame again = {0};
  CHECK(renderer_next_frame(renderer, &frame) && renderer_next_frame(renderer, &again));
  CHECK(again.ticket == frame.ticket);
  CHECK_OK(renderer_draw_frame(renderer, &again, target));
  CHECK_CODE(renderer_draw_frame(renderer, &again, target), RESULT_INVALID_ARGUMENT);
  expect_clean(gpu);
}

static void test_refused(Gpu *gpu, Renderer *renderer, WGPUTextureView target) {
  Renderer_Frame old = {0};
  publish(6, 6); /* the same size as the next one: only the ticket differs */
  CHECK(renderer_next_frame(renderer, &old));
  publish(6, 6);
  Renderer_Frame frame = {0};
  CHECK(renderer_next_frame(renderer, &frame));
  CHECK_CODE(renderer_draw_frame(renderer, &old, target), RESULT_INVALID_ARGUMENT);
  Renderer_Frame wrong = frame;
  wrong.width++;
  CHECK_CODE(renderer_draw_frame(renderer, &wrong, target), RESULT_INVALID_ARGUMENT);
  wrong = frame;
  wrong.height++;
  CHECK_CODE(renderer_draw_frame(renderer, &wrong, target), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(renderer_draw_frame(renderer, &frame, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(renderer_draw_frame(renderer, NULL, target), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(renderer_draw_frame(NULL, &frame, target), RESULT_INVALID_ARGUMENT);
  CHECK(framebuffer_begin() == NULL); /* none of them freed a slot */
  CHECK_OK(renderer_draw_frame(renderer, &frame, target));

  /* Metadata that framebuffer_publish() would refuse: skipped, slot freed. */
  static const Framebuffer_Info bad[] = {
      {.width = 0, .height = 4, .format = FRAMEBUFFER_FORMAT_RGBA8},
      {.width = 4, .height = 0, .format = FRAMEBUFFER_FORMAT_RGBA8},
      {.width = LAYOUT_FRAMEBUFFER_MAX_WIDTH + 1, .height = 4, .format = FRAMEBUFFER_FORMAT_RGBA8},
      {.width = 4, .height = LAYOUT_FRAMEBUFFER_MAX_HEIGHT + 1, .format = FRAMEBUFFER_FORMAT_RGBA8},
      {.width = 4, .height = 4, .format = FRAMEBUFFER_FORMAT_NONE}};
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    /* One that was given and not drawn must be forgotten, too. */
    publish(4, 4);
    CHECK(renderer_next_frame(renderer, &old));
    const uint32_t slot = framebuffer_published_count() % FRAMEBUFFER_SLOT_COUNT;
    publish(4, 4);
    memcpy((uint8_t *)(uintptr_t)layout_get()->framebuffer_slot_base + FRAMEBUFFER_INFO_OFFSET +
               (size_t)slot * FRAMEBUFFER_INFO_BYTES,
           &bad[i], sizeof bad[i]);
    CHECK(!renderer_next_frame(renderer, &frame));
    CHECK_CODE(renderer_draw_frame(renderer, &old, target), RESULT_INVALID_ARGUMENT);
    publish(4, 4);
    publish(4, 4); /* both slots are free again */
    CHECK(renderer_next_frame(renderer, &frame));
    CHECK_OK(renderer_draw_frame(renderer, &frame, target));
  }
  expect_clean(gpu);
}

static void push_semaphores(uint32_t count) {
  for (uint32_t i = 1; i <= count; i++) {
    Gpu_Command_Semaphore *record = gpu_ring_reserve(GPU_COMMAND_SEMAPHORE, sizeof *record);
    CHECK(record != NULL);
    record->payload = i;
    gpu_ring_commit();
  }
}

/* The ring: a limited share per call, and only for its consumer. */
static void test_drain(const Gpu *gpu, Renderer *not_the_consumer) {
  const uint32_t *word = (const uint32_t *)(uintptr_t)layout_get()->guest_ram_base;
  CHECK_OK(layout_guest_ram_commit(0, 0x1000));
  gpu_ring_reset();
  push_semaphores(RENDERER_DRAIN_RECORDS + 1);
  CHECK(renderer_drain(NULL) == RENDERER_DRAIN_EMPTY && renderer_drained_records(NULL) == 0);
  CHECK(renderer_drain(not_the_consumer) == RENDERER_DRAIN_EMPTY && *word == 0);
  const Renderer_Config config = {
      .device = gpu->device, .target_format = FORMAT, .drains_ring = true,
      .callback_mode = WGPUCallbackMode_AllowProcessEvents};
  Renderer *renderer = NULL;
  CHECK_OK(renderer_create(&config, &renderer));
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_MORE && *word == RENDERER_DRAIN_RECORDS);
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_EMPTY && *word == RENDERER_DRAIN_RECORDS + 1);
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_EMPTY && gpu_ring_is_empty());

  /* The completion ring full: some are left, however often it is called. */
  while (completion_push((Completion_Record){.syncpoint_id = 1, .value = 1})) {
  }
  Gpu_Command_Syncpoint *record = gpu_ring_reserve(GPU_COMMAND_SYNCPOINT, sizeof *record);
  record->syncpoint_id = 1;
  record->value = 2;
  gpu_ring_commit();
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_MORE);
  CHECK(renderer_drain(renderer) == RENDERER_DRAIN_MORE);
  CHECK(renderer_drained_records(renderer) == RENDERER_DRAIN_RECORDS + 1);
  Completion_Record done;
  CHECK(completion_pop(&done) && renderer_drain(renderer) == RENDERER_DRAIN_EMPTY);
  renderer_destroy(renderer);
}

int main(void) {
  Gpu gpu;
  if (!open_gpu(&gpu)) {
    printf("[" CHECK_NAME "] skipped, no adapter\n");
    return SKIP_EXIT_CODE;
  }
  test_create(&gpu);
  const Renderer_Config config = {.device = gpu.device, .target_format = FORMAT};
  WGPUTextureView target = create_target(&gpu);
  Renderer *renderer = NULL;
  CHECK_OK(renderer_create(&config, &renderer));
  test_frames(&gpu, renderer, target);
  test_refused(&gpu, renderer, target);
  renderer_destroy(renderer);
  /* It took its own reference: the device still works, for another one. */
  CHECK_OK(renderer_create(&config, &renderer));
  test_frames(&gpu, renderer, target);
  test_drain(&gpu, renderer);
  renderer_destroy(renderer);
  layout_destroy();
  wgpuTextureViewRelease(target);
  wgpuDeviceRelease(gpu.device);
  wgpuAdapterRelease(gpu.adapter);
  wgpuInstanceRelease(gpu.instance);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
