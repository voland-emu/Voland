/**
 * The CPU side of the GPU: channels, their queues, and the engines' register
 * state, turning pushbuffers into command records. See docs/DESIGN.md
 * section 13 ("CPU<->GPU split").
 *
 *   nvhost-gpu   queues a submission on a channel and returns at once
 *   decoder      gpu_decoder_update(), from the scheduler's round handler:
 *                reads the segments (gmmu.h), parses them (push_buffer.h),
 *                runs macros (macro.h), keeps registers, and writes records
 *                to the command ring (command_stream.h)
 *   executor     carries the records out (executor.h)
 *
 * Nothing here blocks. A channel stops at a method it cannot carry out yet
 * and takes it up again at a later update:
 *   - a semaphore or syncpoint it has to wait for;
 *   - a command ring with no room.
 * Others go on meanwhile, so one channel can wait for another.
 *
 * What is carried out:
 *   channel   SET_OBJECT, semaphores, syncpoint increment and wait
 *   3D        macros, inline uploads, constant buffer updates and bindings,
 *             color and depth clears, draws, semaphores, syncpoint increment
 *   compute   inline uploads, semaphores
 *   inline    inline uploads
 *   copy      pitch and block-linear copies, semaphores
 * Everything else only sets registers. What a program would miss is logged,
 * once per kind and channel: dispatches, 2D blits, stencil clears, depth
 * clears of a format other than D32_FLOAT, counter reports, semaphore
 * arithmetic, copies that rearrange components, block depths above one GOB,
 * other clear formats. Counter reports write 0 with a timestamp, so no one
 * waits for them forever.
 *
 * Draws. A draw becomes one record with all its state, so the consumer keeps
 * none. Taken so far: triangles, strips, lines, line strips and points, with
 * or without indices, a vertex and a fragment program, one color target, and
 * with it a D32_FLOAT depth target of at least that size. Colors can be
 * blended. A draw that needs more is skipped as a whole, and logged with what
 * it was: blending with a second source color or an "advanced" equation, a depth
 * test on any other depth target or with depth bias, depth bounds or depth
 * clamping, stencil tests with a depth target, writing depth without a color
 * target, alpha test, logic operations, several targets or samples, other
 * shader stages, streams that advance per instance, primitive restart, the
 * topologies WebGPU lacks, wide lines and points, stippling, and rarer state
 * named in maxwell.h.
 *
 * Textures. The decoder does not look at programs, handles or headers: a
 * record that is still in the ring may be about to write them. A draw says
 * where the pools are, and the consumer does the rest. Before a draw, every
 * change of the GPU's address spaces since the last one goes out as MAP
 * records; if the ring has no room for them the channel waits, as for any
 * record. A guest page that is not mapped or not readable at that moment is
 * left out, so a texture there is not found.
 *
 * Fences. An increment in the commands becomes a SYNCPOINT record behind the
 * work before it. When a submission ends, the syncpoint is also brought up
 * to the fence the guest was given. Normally it is there already; if a
 * segment could not be read, this keeps the program going instead of
 * hanging, and it is logged.
 *
 * Bad input never stops a channel: a segment that is not mapped, an unknown
 * header or a surface outside its mapping is logged and skipped. Hardware
 * would shut the channel down and signal its error notifier.
 */
#ifndef SWITCH_GPU_DECODER_H
#define SWITCH_GPU_DECODER_H

#include <stdbool.h>
#include <stdint.h>

#include "common/vmm.h"
#include "gpu/command_stream.h"
#include "gpu/macro.h"
#include "gpu/maxwell.h"
#include "gpu/memory/gmmu.h"
#include "gpu/push_buffer.h"
#include "hle/services/nvdrv/syncpoint.h" /* a plain table; pulls in nothing else */

#define GPU_CHANNEL_COUNT 32u
/* Segments, waits and ends of submissions a channel can hold. libnx submits
 * at most 2048 segments at once. */
#define GPU_CHANNEL_QUEUE_CAPACITY 4096u
/* Work per update, over all channels: pushbuffer words plus macro
 * instructions. What is left waits for the next round (1 ms of virtual
 * time). */
#define GPU_DECODER_STEPS_PER_UPDATE (1u << 18)
#define GPU_SEGMENT_CHUNK_WORDS 256u
/* A copy's two surfaces. A draw's target, buffers and programs share it. */
#define GPU_DECODER_RECORD_RANGES (2u * GPU_COMMAND_MAX_RANGES)

typedef enum Gpu_Work_Kind {
  GPU_WORK_SEGMENT = 0, /* value: the GPFIFO entry */
  GPU_WORK_WAIT,        /* until syncpoint_id has reached value */
  /* syncpoint_id is at least the low half of value from here on. The high
   * half is how many of those increments the driver promised by itself, so
   * that only a larger shortfall is logged as missing commands. */
  GPU_WORK_FINISH,
} Gpu_Work_Kind;

typedef struct Gpu_Work {
  uint64_t value;
  uint32_t kind; /* Gpu_Work_Kind */
  uint32_t syncpoint_id;
} Gpu_Work;

/* The engines a subchannel can be bound to. Registers belong to the engine,
 * so two subchannels bound to one share them. */
typedef enum Gpu_Engine {
  GPU_ENGINE_NONE = 0,
  GPU_ENGINE_3D,
  GPU_ENGINE_COMPUTE,
  GPU_ENGINE_2D,
  GPU_ENGINE_INLINE,
  GPU_ENGINE_COPY,
  GPU_ENGINE_COUNT,
} Gpu_Engine;

/* An inline upload under way: LAUNCH came, its data is coming. */
typedef struct Gpu_Inline_Upload {
  bool active;
  uint32_t engine;      /* whose registers describe it */
  uint32_t bytes_taken; /* of LINE_LENGTH * LINE_COUNT, already in records */
  uint32_t staged_bytes;
  uint8_t staged[GPU_COMMAND_MAX_INLINE_BYTES + sizeof(uint32_t)]; /* a word may reach over */
} Gpu_Inline_Upload;

/* A constant buffer bound to a shader stage: the window the constant buffer
 * registers described when BIND was written. */
typedef struct Gpu_Constant_Binding {
  uint64_t gpu_va;
  uint32_t size; /* bytes; 0: nothing bound */
} Gpu_Constant_Binding;

typedef struct Gpu_Channel {
  bool in_use;
  bool waiting;   /* stopped at a semaphore or syncpoint */
  uint32_t space; /* gmmu address space */
  /* A ring: [read, committed) is queued, [committed, write) being added. */
  Gpu_Work queue[GPU_CHANNEL_QUEUE_CAPACITY];
  uint32_t read, committed, write;
  uint32_t segment_word; /* next word of the segment at `read` */
  /* Words of that segment, from the guest; [chunk_first, + chunk_count). */
  uint32_t chunk[GPU_SEGMENT_CHUNK_WORDS];
  uint32_t chunk_first, chunk_count;
  Push_Buffer_Parser parser;
  Gpu_Engine bound[PUSH_BUFFER_SUBCHANNELS];
  uint32_t channel_registers[MAXWELL_CHANNEL_METHOD_LIMIT];
  uint32_t registers[GPU_ENGINE_COUNT][MAXWELL_ENGINE_REGISTER_COUNT];
  /* What macros read back: the 3D registers as last written while
   * SHADOW_CONTROL tracked them. */
  uint32_t shadow[MAXWELL_ENGINE_REGISTER_COUNT];
  Macro_Memory macro_memory;
  Macro_Processor macro;
  Gpu_Inline_Upload upload;
  Gpu_Constant_Binding constants[MAXWELL_3D_BIND_GROUP_COUNT][MAXWELL_3D_BIND_SLOT_COUNT];
  uint32_t instance; /* counted by BEGIN, for the draws after it */
  uint64_t logged; /* what has been logged once: bits private to decoder.c */
} Gpu_Channel;

typedef struct Gpu_Decoder {
  VMM_Context *vmm;
  const Syncpoint_Table *syncpoints;
  Gmmu gmmu;
  Gpu_Channel channels[GPU_CHANNEL_COUNT];
  /* Per syncpoint: its value once every record so far is carried out. */
  uint32_t issued[SYNCPOINT_COUNT];
  /* Fences of closed channels the ring had no room for. */
  uint32_t owed[SYNCPOINT_COUNT];
  bool owes[SYNCPOINT_COUNT];
  uint32_t next_channel; /* where the next update starts */
  uint64_t gpu_time;     /* of the update under way */
  bool unsettled;        /* a draw was recorded, and no record behind it that
                          * brings its pixels to guest memory */
  Gpu_Range ranges[GPU_DECODER_RECORD_RANGES]; /* of the record being made */
} Gpu_Decoder;

/* Both pointers must outlive the decoder. */
void gpu_decoder_init(Gpu_Decoder *decoder, VMM_Context *vmm, const Syncpoint_Table *syncpoints);

/* A channel in its power-on state on `space`. */
void gpu_channel_open(Gpu_Decoder *decoder, uint32_t channel, uint32_t space);
/* Drops what is queued, but still brings the syncpoints of its submissions up
 * to their fences: others may be waiting. */
void gpu_channel_close(Gpu_Decoder *decoder, uint32_t channel);

/* One submission is appended item by item, then committed or discarded as a
 * whole, so a guest buffer that cannot be read leaves nothing behind. */
uint32_t gpu_channel_room(const Gpu_Decoder *decoder, uint32_t channel); /* items */
void gpu_channel_append(Gpu_Decoder *decoder, uint32_t channel, Gpu_Work work); /* needs room */
void gpu_channel_commit(Gpu_Decoder *decoder, uint32_t channel);
void gpu_channel_discard(Gpu_Decoder *decoder, uint32_t channel);

/* Decodes until every channel is empty or waiting, or *steps is used up;
 * takes off what it used. `gpu_time` goes into semaphores (GET_GPU_TIME's
 * unit). True if anything was done. */
bool gpu_decoder_update(Gpu_Decoder *decoder, uint64_t gpu_time, uint32_t *steps);
/* For whoever completes work without a channel (the video stubs): a SYNCPOINT
 * record for `value`. False, and nothing done, if the ring is full. */
bool gpu_decoder_signal(Gpu_Decoder *decoder, uint32_t syncpoint_id, uint32_t value);
/* Makes sure that an empty ring means the GPU is done: records a BARRIER if
 * something was drawn since the last fence. False if the ring is full. */
bool gpu_decoder_settle(Gpu_Decoder *decoder);
/* Whether a channel has work and is not waiting: the scheduler must not skip
 * far ahead then. */
bool gpu_decoder_has_work(const Gpu_Decoder *decoder);

#endif /* SWITCH_GPU_DECODER_H */
