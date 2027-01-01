/**
 * Tegra X1 GPU: the register numbers Voland acts on. See docs/DESIGN.md
 * section 13.
 *
 * Numbers are word indexes (NVIDIA's byte offsets / 4), as pushbuffer
 * headers carry them. From NVIDIA's published class headers (open-gpu-doc,
 * MIT: clb197.h, clb1c0.h, clb0b5.h, clb06f.h), except where a comment names
 * another source. Fields are given as shift and mask.
 *
 * Only what the decoder uses is here; drawing adds to it.
 */
#ifndef SWITCH_GPU_MAXWELL_H
#define SWITCH_GPU_MAXWELL_H

/* What SET_OBJECT binds to a subchannel. */
#define MAXWELL_CLASS_2D 0x902Du
#define MAXWELL_CLASS_3D 0xB197u
#define MAXWELL_CLASS_COMPUTE 0xB1C0u
#define MAXWELL_CLASS_INLINE 0xA140u
#define MAXWELL_CLASS_COPY 0xB0B5u
#define MAXWELL_CLASS_CHANNEL 0xB06Fu

/* Channel methods: below 0x40 on every subchannel, whatever is bound. */
#define MAXWELL_CHANNEL_METHOD_LIMIT 0x40u
#define MAXWELL_SET_OBJECT 0x00u
#define MAXWELL_SET_OBJECT_CLASS_MASK 0xFFFFu
#define MAXWELL_CHANNEL_SEMAPHORE_ADDRESS_HIGH 0x04u
#define MAXWELL_CHANNEL_SEMAPHORE_ADDRESS_LOW 0x05u
#define MAXWELL_CHANNEL_SEMAPHORE_PAYLOAD 0x06u
#define MAXWELL_CHANNEL_SEMAPHORE_EXECUTE 0x07u
#define MAXWELL_CHANNEL_SEMAPHORE_OPERATION_MASK 0x1Fu
#define MAXWELL_CHANNEL_SEMAPHORE_ACQUIRE 0x01u /* until equal */
#define MAXWELL_CHANNEL_SEMAPHORE_RELEASE 0x02u
#define MAXWELL_CHANNEL_SEMAPHORE_ACQUIRE_GEQUAL 0x04u /* until memory - payload >= 0, signed */
#define MAXWELL_CHANNEL_SEMAPHORE_ACQUIRE_AND 0x08u    /* until memory & payload is not 0 */
#define MAXWELL_CHANNEL_SEMAPHORE_REDUCTION 0x10u
#define MAXWELL_CHANNEL_SEMAPHORE_RELEASE_4_BYTES (1u << 24)
/* deko3d (engine_gpfifo.def); NVIDIA's public header for this class leaves
 * the two out. */
#define MAXWELL_CHANNEL_SYNCPOINT_PAYLOAD 0x1Cu
#define MAXWELL_CHANNEL_SYNCPOINT 0x1Du
#define MAXWELL_CHANNEL_SYNCPOINT_INCREMENT (1u << 0) /* clear: wait */
#define MAXWELL_CHANNEL_SYNCPOINT_ID_SHIFT 8u
#define MAXWELL_CHANNEL_SYNCPOINT_ID_MASK 0xFFu

/* Registers per engine, and the macro calls above them (macro.h). */
#define MAXWELL_ENGINE_REGISTER_COUNT 0xE00u
#define MAXWELL_3D_MACRO_CALL 0xE00u

/* Inline uploads: the same registers in the 3D, compute and inline classes. */
#define MAXWELL_INLINE_LINE_LENGTH 0x60u
#define MAXWELL_INLINE_LINE_COUNT 0x61u
#define MAXWELL_INLINE_ADDRESS_HIGH 0x62u
#define MAXWELL_INLINE_ADDRESS_LOW 0x63u
#define MAXWELL_INLINE_PITCH 0x64u
#define MAXWELL_INLINE_BLOCK_SIZE 0x65u
#define MAXWELL_INLINE_WIDTH 0x66u
#define MAXWELL_INLINE_HEIGHT 0x67u
#define MAXWELL_INLINE_DEPTH 0x68u
#define MAXWELL_INLINE_LAYER 0x69u
#define MAXWELL_INLINE_ORIGIN_X 0x6Au
#define MAXWELL_INLINE_ORIGIN_Y 0x6Bu
#define MAXWELL_INLINE_LAUNCH 0x6Cu
#define MAXWELL_INLINE_LAUNCH_PITCH (1u << 0)
#define MAXWELL_INLINE_LAUNCH_SEMAPHORE (2u << 4)
#define MAXWELL_INLINE_DATA 0x6Du

/* Block sizes, in every engine: log2 of GOBs. */
#define MAXWELL_BLOCK_WIDTH_SHIFT 0u
#define MAXWELL_BLOCK_HEIGHT_SHIFT 4u
#define MAXWELL_BLOCK_DEPTH_SHIFT 8u
#define MAXWELL_BLOCK_FIELD_MASK 0xFu

/* 3D and compute: write or wait for a semaphore, or report a counter. */
#define MAXWELL_REPORT_ADDRESS_HIGH 0x6C0u
#define MAXWELL_REPORT_ADDRESS_LOW 0x6C1u
#define MAXWELL_REPORT_PAYLOAD 0x6C2u
#define MAXWELL_REPORT_EXECUTE 0x6C3u
#define MAXWELL_REPORT_OPERATION_MASK 0x3u
#define MAXWELL_REPORT_RELEASE 0x0u
#define MAXWELL_REPORT_ACQUIRE 0x1u
#define MAXWELL_REPORT_COUNTER 0x2u
#define MAXWELL_REPORT_TRAP 0x3u
#define MAXWELL_REPORT_ACQUIRE_GEQUAL (1u << 16)
#define MAXWELL_REPORT_REDUCTION (1u << 3)
#define MAXWELL_REPORT_4_BYTES (1u << 28)

/* What starts drawing or computing. Computing is only named so that it can
 * be logged, like the 2D engine and the draws that need no BEGIN. */
#define MAXWELL_3D_BEGIN 0x586u /* fields below */
#define MAXWELL_3D_DRAW_VERTEX_ARRAY 0x35Eu
#define MAXWELL_3D_DRAW_INDEX_BUFFER 0x5F8u
#define MAXWELL_3D_COMPACT_VERTEX_DRAW 0x485u /* 2: first instance, next */
#define MAXWELL_3D_COMPACT_VERTEX_DRAW_COUNT 2u
#define MAXWELL_3D_COMPACT_INDEX_DRAW 0x5F9u /* 6: the same for 32, 16 and 8 bits */
#define MAXWELL_3D_COMPACT_INDEX_DRAW_COUNT 6u
#define MAXWELL_COMPUTE_DISPATCH 0xAFu /* envytools: LAUNCH */
#define MAXWELL_2D_BLIT 0x237u         /* PIXELS_FROM_MEMORY_SRC_Y0_INT */

/* 3D: macros. */
#define MAXWELL_3D_MACRO_CODE_POINTER 0x45u
#define MAXWELL_3D_MACRO_CODE 0x46u
#define MAXWELL_3D_MACRO_START_POINTER 0x47u
#define MAXWELL_3D_MACRO_START 0x48u
#define MAXWELL_3D_SHADOW_CONTROL 0x49u
#define MAXWELL_3D_SHADOW_TRACK 0u
#define MAXWELL_3D_SHADOW_TRACK_WITH_FILTER 1u
#define MAXWELL_3D_SHADOW_PASSTHROUGH 2u
#define MAXWELL_3D_SHADOW_REPLAY 3u

#define MAXWELL_3D_SYNCPOINT 0xB2u /* every write increments, whatever its other bits */
#define MAXWELL_3D_SYNCPOINT_ID_MASK 0xFFFu

/* Calls into the GPU's own firmware (NVIDIA: SET_FALCON00 to 31). deko3d's
 * set-up macros write a register of the chip with call 4, arguments in the
 * scratch registers, then loop until the first scratch register reads 1. */
#define MAXWELL_3D_FIRMWARE_CALL 0x8C0u
#define MAXWELL_3D_FIRMWARE_CALL_COUNT 32u
#define MAXWELL_3D_FIRMWARE_CALL_WRITE_REGISTER 4u
#define MAXWELL_3D_SCRATCH 0xD00u
#define MAXWELL_3D_FIRMWARE_DONE 1u

/* 3D: constant buffer updates. */
#define MAXWELL_3D_CONSTANT_SIZE 0x8E0u
#define MAXWELL_3D_CONSTANT_ADDRESS_HIGH 0x8E1u
#define MAXWELL_3D_CONSTANT_ADDRESS_LOW 0x8E2u
#define MAXWELL_3D_CONSTANT_OFFSET 0x8E3u /* moves on by 4 with each word written */
#define MAXWELL_3D_CONSTANT_DATA 0x8E4u
#define MAXWELL_3D_CONSTANT_DATA_COUNT 16u /* registers, all the same */

/* 3D: color targets, 8 of them, 16 registers apart. */
#define MAXWELL_3D_TARGET_COUNT 8u
#define MAXWELL_3D_TARGET_STRIDE 0x10u
#define MAXWELL_3D_TARGET_ADDRESS_HIGH 0x200u
#define MAXWELL_3D_TARGET_ADDRESS_LOW 0x201u
#define MAXWELL_3D_TARGET_WIDTH 0x202u /* pixels; bytes for a pitch target (deko3d) */
#define MAXWELL_3D_TARGET_HEIGHT 0x203u
#define MAXWELL_3D_TARGET_FORMAT 0x204u /* MAXWELL_COLOR_* */
#define MAXWELL_3D_TARGET_MEMORY 0x205u /* block size, then: */
#define MAXWELL_3D_TARGET_MEMORY_PITCH (1u << 12)
#define MAXWELL_3D_TARGET_MEMORY_3D (1u << 16)
#define MAXWELL_3D_TARGET_LAYERS 0x206u
#define MAXWELL_3D_TARGET_LAYER_STRIDE 0x207u /* bytes / 4 */
#define MAXWELL_3D_TARGET_BASE_LAYER 0x208u

/* 3D: the depth target. Never pitch-linear in deko3d. */
#define MAXWELL_3D_DEPTH_ADDRESS_HIGH 0x3F8u
#define MAXWELL_3D_DEPTH_ADDRESS_LOW 0x3F9u
#define MAXWELL_3D_DEPTH_FORMAT 0x3FAu /* MAXWELL_DEPTH_* */
#define MAXWELL_3D_DEPTH_MEMORY 0x3FBu /* block size, as a color target's */
#define MAXWELL_3D_DEPTH_LAYER_STRIDE 0x3FCu /* bytes / 4 */
#define MAXWELL_3D_DEPTH_WIDTH 0x48Au /* pixels */
#define MAXWELL_3D_DEPTH_HEIGHT 0x48Bu
#define MAXWELL_3D_DEPTH_LAYERS 0x48Cu /* count [0:16), then: */
#define MAXWELL_3D_DEPTH_LAYERS_3D (1u << 16)
#define MAXWELL_3D_DEPTH_TARGET_SELECT 0x54Eu /* 1: there is one */

/* Depth formats. Only D32_FLOAT is implemented. */
#define MAXWELL_DEPTH_D32_FLOAT 0x0Au
#define MAXWELL_DEPTH_D16_UNORM 0x13u
#define MAXWELL_DEPTH_S8_D24_UNORM 0x14u
#define MAXWELL_DEPTH_D24_X8_UNORM 0x15u
#define MAXWELL_DEPTH_D24_S8_UNORM 0x16u
#define MAXWELL_DEPTH_D32_FLOAT_S8 0x19u

/* 3D: clears. A clear is limited to the surface clip, and to scissor 0 and
 * the clear rectangle if CLEAR_CONTROL says so. */
#define MAXWELL_3D_VIEWPORT_CLIP_HORIZONTAL 0x300u /* first [0:16), size [16:32) */
#define MAXWELL_3D_VIEWPORT_CLIP_VERTICAL 0x301u
#define MAXWELL_3D_VIEWPORT_DEPTH_NEAR 0x302u /* floats: depth is clamped to these */
#define MAXWELL_3D_VIEWPORT_DEPTH_FAR 0x303u
#define MAXWELL_3D_CLEAR_RECT_HORIZONTAL 0x35Bu /* min [0:16), max [16:32) */
#define MAXWELL_3D_CLEAR_RECT_VERTICAL 0x35Cu
#define MAXWELL_3D_CLEAR_COLOR 0x360u /* 4: red to alpha */
#define MAXWELL_3D_CLEAR_DEPTH_VALUE 0x364u /* float */
#define MAXWELL_3D_SCISSOR_ENABLE 0x380u
#define MAXWELL_3D_SCISSOR_HORIZONTAL 0x381u /* min, max */
#define MAXWELL_3D_SCISSOR_VERTICAL 0x382u
#define MAXWELL_3D_SURFACE_CLIP_HORIZONTAL 0x3FDu /* first, size */
#define MAXWELL_3D_SURFACE_CLIP_VERTICAL 0x3FEu
#define MAXWELL_3D_CLEAR_CONTROL 0x43Eu
#define MAXWELL_3D_CLEAR_CONTROL_RECT (1u << 4)
#define MAXWELL_3D_CLEAR_CONTROL_SCISSOR (1u << 8)
#define MAXWELL_3D_CLEAR_CONTROL_VIEWPORT (1u << 12)
#define MAXWELL_3D_CLEAR 0x674u /* carries out the clear */
#define MAXWELL_3D_CLEAR_DEPTH (1u << 0)
#define MAXWELL_3D_CLEAR_STENCIL (1u << 1)
#define MAXWELL_3D_CLEAR_CHANNELS_SHIFT 2u /* red, green, blue, alpha */
#define MAXWELL_3D_CLEAR_CHANNELS_MASK 0xFu
#define MAXWELL_3D_CLEAR_TARGET_SHIFT 6u
#define MAXWELL_3D_CLEAR_TARGET_MASK 0xFu
#define MAXWELL_3D_CLEAR_LAYER_SHIFT 10u
#define MAXWELL_3D_CLEAR_LAYER_MASK 0xFFFFu

/* Color target formats that can be cleared so far; all but R5G6B5 can be
 * drawn to. NVIDIA names channels from the highest bits down; L marks sRGB. */
#define MAXWELL_COLOR_DISABLED 0x00u
#define MAXWELL_COLOR_A8R8G8B8 0xCFu
#define MAXWELL_COLOR_A8RL8GL8BL8 0xD0u
#define MAXWELL_COLOR_A8B8G8R8 0xD5u
#define MAXWELL_COLOR_A8BL8GL8RL8 0xD6u
#define MAXWELL_COLOR_X8R8G8B8 0xE6u
#define MAXWELL_COLOR_X8RL8GL8BL8 0xE7u
#define MAXWELL_COLOR_R5G6B5 0xE8u
#define MAXWELL_COLOR_X8B8G8R8 0xF9u
#define MAXWELL_COLOR_X8BL8GL8RL8 0xFAu

/* 3D: draws. BEGIN names the topology, one of the DRAW methods carries out
 * the draw, END closes it. */
#define MAXWELL_3D_BEGIN_TOPOLOGY_MASK 0xFFFFu
#define MAXWELL_3D_BEGIN_INSTANCE_SHIFT 26u /* 0 first, 1 next, 2 the same */
#define MAXWELL_3D_BEGIN_INSTANCE_MASK 0x3u
#define MAXWELL_3D_BEGIN_INSTANCE_FIRST 0u
#define MAXWELL_3D_BEGIN_INSTANCE_NEXT 1u
#define MAXWELL_TOPOLOGY_POINTS 0u
#define MAXWELL_TOPOLOGY_LINES 1u
#define MAXWELL_TOPOLOGY_LINE_STRIP 3u
#define MAXWELL_TOPOLOGY_TRIANGLES 4u
#define MAXWELL_TOPOLOGY_TRIANGLE_STRIP 5u
#define MAXWELL_TOPOLOGY_TRIANGLE_FAN 6u
#define MAXWELL_3D_VERTEX_FIRST 0x35Du
#define MAXWELL_3D_VERTEX_OFFSET 0x50Du /* signed; added to every index */
#define MAXWELL_3D_VERTEX_NUMBER_OFFSET 0x446u /* added to what the shader reads */
#define MAXWELL_3D_VERTEX_NUMBER 0x593u
#define MAXWELL_3D_VERTEX_NUMBER_HAS_FIRST (1u << 12) /* it includes VERTEX_FIRST */
#define MAXWELL_3D_PRIMITIVE_RESTART 0x591u

/* 3D: index buffer. */
#define MAXWELL_3D_INDEX_ADDRESS_HIGH 0x5F2u
#define MAXWELL_3D_INDEX_ADDRESS_LOW 0x5F3u
#define MAXWELL_3D_INDEX_LIMIT_HIGH 0x5F4u /* the last byte */
#define MAXWELL_3D_INDEX_LIMIT_LOW 0x5F5u
#define MAXWELL_3D_INDEX_SIZE 0x5F6u /* log2 of bytes */
#define MAXWELL_3D_INDEX_SIZE_MAX 2u
#define MAXWELL_3D_INDEX_FIRST 0x5F7u

/* 3D: vertex attributes, and the streams they come from. */
#define MAXWELL_3D_ATTRIBUTE_COUNT 32u
#define MAXWELL_3D_ATTRIBUTE 0x458u
#define MAXWELL_ATTRIBUTE_STREAM_MASK 0x1Fu
#define MAXWELL_ATTRIBUTE_INACTIVE (1u << 6)
#define MAXWELL_ATTRIBUTE_OFFSET_SHIFT 7u
#define MAXWELL_ATTRIBUTE_OFFSET_MASK 0x3FFFu
#define MAXWELL_ATTRIBUTE_SIZE_SHIFT 21u
#define MAXWELL_ATTRIBUTE_SIZE_MASK 0x3Fu
#define MAXWELL_ATTRIBUTE_TYPE_SHIFT 27u
#define MAXWELL_ATTRIBUTE_TYPE_MASK 0x7u
#define MAXWELL_ATTRIBUTE_SWAP_RED_BLUE (1u << 31)
#define MAXWELL_ATTRIBUTE_SIZE_32_32_32_32 0x01u
#define MAXWELL_ATTRIBUTE_SIZE_32_32_32 0x02u
#define MAXWELL_ATTRIBUTE_SIZE_16_16_16_16 0x03u
#define MAXWELL_ATTRIBUTE_SIZE_32_32 0x04u
#define MAXWELL_ATTRIBUTE_SIZE_8_8_8_8 0x0Au
#define MAXWELL_ATTRIBUTE_SIZE_16_16 0x0Fu
#define MAXWELL_ATTRIBUTE_SIZE_32 0x12u
#define MAXWELL_ATTRIBUTE_TYPE_SNORM 1u
#define MAXWELL_ATTRIBUTE_TYPE_UNORM 2u
#define MAXWELL_ATTRIBUTE_TYPE_SINT 3u
#define MAXWELL_ATTRIBUTE_TYPE_UINT 4u
#define MAXWELL_ATTRIBUTE_TYPE_FLOAT 7u
#define MAXWELL_3D_STREAM_COUNT 32u
#define MAXWELL_3D_STREAM_PER_INSTANCE 0x620u /* one register each */
#define MAXWELL_3D_STREAM 0x700u
#define MAXWELL_3D_STREAM_REGISTERS 4u /* control, address high and low, divisor */
#define MAXWELL_3D_STREAM_ADDRESS 1u
#define MAXWELL_3D_STREAM_STRIDE_MASK 0xFFFu
#define MAXWELL_3D_STREAM_ENABLE (1u << 12)
#define MAXWELL_3D_STREAM_LIMIT 0x7C0u /* the last byte: high, low */
#define MAXWELL_3D_STREAM_LIMIT_REGISTERS 2u

/* 3D: programs, at an offset in one region. Stage 0 is a second vertex
 * program that hardly anyone uses. */
#define MAXWELL_3D_PROGRAM_REGION_HIGH 0x582u
#define MAXWELL_3D_PROGRAM_REGION_LOW 0x583u
#define MAXWELL_3D_PROGRAM_COUNT 6u
#define MAXWELL_3D_PROGRAM 0x800u
#define MAXWELL_3D_PROGRAM_REGISTERS 0x10u
#define MAXWELL_3D_PROGRAM_CONTROL 0u
#define MAXWELL_3D_PROGRAM_ENABLE (1u << 0)
#define MAXWELL_3D_PROGRAM_OFFSET 1u
#define MAXWELL_3D_PROGRAM_VERTEX 1u
#define MAXWELL_3D_PROGRAM_FRAGMENT 5u

/* 3D: binds the window at CONSTANT_ADDRESS to a slot of a stage. Group n
 * is program n + 1. */
#define MAXWELL_3D_BIND 0x904u
#define MAXWELL_3D_BIND_REGISTERS 8u
#define MAXWELL_3D_BIND_GROUP_COUNT 5u
#define MAXWELL_3D_BIND_SLOT_COUNT 18u
#define MAXWELL_3D_BIND_VALID (1u << 0)
#define MAXWELL_3D_BIND_SLOT_SHIFT 4u
#define MAXWELL_3D_BIND_SLOT_MASK 0x1Fu

/* 3D: textures. A handle in a constant buffer picks a header and a sampler
 * out of two pools; texture/decode.h knows what is in them. */
#define MAXWELL_3D_SAMPLER_POOL_ADDRESS_HIGH 0x557u
#define MAXWELL_3D_SAMPLER_POOL_ADDRESS_LOW 0x558u
#define MAXWELL_3D_SAMPLER_POOL_LAST 0x559u /* the highest index */
#define MAXWELL_3D_HEADER_POOL_ADDRESS_HIGH 0x55Du
#define MAXWELL_3D_HEADER_POOL_ADDRESS_LOW 0x55Eu
#define MAXWELL_3D_HEADER_POOL_LAST 0x55Fu
#define MAXWELL_3D_SAMPLER_BINDING 0x48Du
#define MAXWELL_3D_SAMPLER_BINDING_BY_HEADER (1u << 0) /* the header's index picks both */
#define MAXWELL_3D_TEXTURE_CONSTANTS 0x982u /* the slot that holds the handles */
#define MAXWELL_3D_TEXTURE_CONSTANTS_MASK 0x1Fu

/* 3D: from clip space to pixels, viewport 0; six floats. */
#define MAXWELL_3D_VIEWPORT_SCALE 0x280u
#define MAXWELL_3D_VIEWPORT_OFFSET 0x283u
#define MAXWELL_3D_WINDOW_ORIGIN 0x4EBu
#define MAXWELL_3D_WINDOW_ORIGIN_LOWER_LEFT (1u << 0)
/* Winding is judged as the picture looks with row 0 at the top. This bit
 * turns it round, for programs that store their pictures upside down. */
#define MAXWELL_3D_WINDOW_ORIGIN_FLIP (1u << 4)
#define MAXWELL_3D_CLIP_CONTROL 0x64Fu
#define MAXWELL_3D_CLIP_CLAMP_Z (3u << 3) /* below, above: clamp pixels, do not drop them */
#define MAXWELL_3D_CLIP_GEOMETRY_SHIFT 11u
#define MAXWELL_3D_CLIP_GEOMETRY_MASK 0x7u
#define MAXWELL_3D_CLIP_GEOMETRY_XYZ 3u
#define MAXWELL_3D_CLIP_GEOMETRY_Z 5u
#define MAXWELL_3D_CLIP_Z_RANGE 0x35Fu
#define MAXWELL_3D_CLIP_Z_ZERO_TO_ONE (1u << 0)

/* 3D: rasterizing and output. */
#define MAXWELL_3D_RASTER_ENABLE 0xDFu
#define MAXWELL_3D_PROVOKING_VERTEX_LAST 0x5A1u /* 0 first, 1 last */
#define MAXWELL_3D_CULL_ENABLE 0x646u
#define MAXWELL_3D_FRONT_FACE 0x647u /* GL's numbers */
#define MAXWELL_3D_FRONT_FACE_CLOCKWISE 0x900u
#define MAXWELL_3D_CULL_FACE 0x648u
#define MAXWELL_3D_CULL_FACE_FRONT 0x404u
#define MAXWELL_3D_CULL_FACE_BACK 0x405u
#define MAXWELL_3D_CULL_FACE_BOTH 0x408u
#define MAXWELL_3D_TARGET_SELECT 0x487u /* count [0:4), then 3 bits each */
#define MAXWELL_3D_TARGET_SELECT_COUNT_MASK 0xFu
#define MAXWELL_3D_TARGET_SELECT_SHIFT 4u
#define MAXWELL_3D_TARGET_SELECT_BITS 3u
#define MAXWELL_3D_TARGET_SELECT_MASK 0x7u
#define MAXWELL_3D_COLOR_WRITE 0x680u /* output 0's: red to alpha */
#define MAXWELL_3D_COLOR_WRITE_SHIFT 4u /* from one to the next */
#define MAXWELL_3D_COLOR_WRITE_CHANNELS 4u

/* 3D: blending, by color output. Either all outputs share one set of
 * functions, or each has its own; nothing else differs. */
#define MAXWELL_3D_BLEND 0x4D8u /* on or off, one register per output */
#define MAXWELL_3D_BLEND_PER_TARGET 0x4B9u /* which set counts */
#define MAXWELL_3D_BLEND_SEPARATE_ALPHA 0x4CFu /* 0: alpha is blended as color is */
#define MAXWELL_3D_BLEND_COLOR_OPERATION 0x4D0u
#define MAXWELL_3D_BLEND_COLOR_SOURCE 0x4D1u
#define MAXWELL_3D_BLEND_COLOR_DESTINATION 0x4D2u
#define MAXWELL_3D_BLEND_ALPHA_OPERATION 0x4D3u
#define MAXWELL_3D_BLEND_ALPHA_SOURCE 0x4D4u
#define MAXWELL_3D_BLEND_ALPHA_DESTINATION 0x4D6u /* not 0x4D5 */
#define MAXWELL_3D_BLEND_TARGET 0x780u /* 8 registers per output, in this order: */
#define MAXWELL_3D_BLEND_TARGET_REGISTERS 8u
/* deko3d sets the alpha functions but never this one, so it has to be 1 when
 * a channel is opened. The only register that does not start as 0 here. */
#define MAXWELL_3D_BLEND_TARGET_SEPARATE_ALPHA 0u
#define MAXWELL_3D_BLEND_TARGET_COLOR_OPERATION 1u
#define MAXWELL_3D_BLEND_TARGET_COLOR_SOURCE 2u
#define MAXWELL_3D_BLEND_TARGET_COLOR_DESTINATION 3u
#define MAXWELL_3D_BLEND_TARGET_ALPHA_OPERATION 4u
#define MAXWELL_3D_BLEND_TARGET_ALPHA_SOURCE 5u
#define MAXWELL_3D_BLEND_TARGET_ALPHA_DESTINATION 6u
#define MAXWELL_3D_BLEND_CONSTANT 0x4C7u /* 4 floats: red to alpha */

/* The registers take Direct3D's numbers and OpenGL's. Operations: 1 add, 2
 * subtract, 3 reverse subtract, 4 minimum, 5 maximum; or: */
#define MAXWELL_BLEND_GL_ADD 0x8006u
#define MAXWELL_BLEND_GL_MINIMUM 0x8007u
#define MAXWELL_BLEND_GL_MAXIMUM 0x8008u
#define MAXWELL_BLEND_GL_SUBTRACT 0x800Au
#define MAXWELL_BLEND_GL_REVERSE_SUBTRACT 0x800Bu
/* Factors: 1 to 11 are Gpu_Draw_Blend_Factor's (command_stream.h), then: */
#define MAXWELL_BLEND_CONSTANT_COLOR 0x0Eu
#define MAXWELL_BLEND_INVERSE_CONSTANT_COLOR 0x0Fu
/* OpenGL's, with a bit added: 0x4000 zero, 0x4001 one, from 0x4300 on the
 * source color to source alpha saturated; and the constants. */
#define MAXWELL_BLEND_GL_ZERO 0x4000u
#define MAXWELL_BLEND_GL_ONE 0x4001u
#define MAXWELL_BLEND_GL_SOURCE_COLOR 0x4300u
#define MAXWELL_BLEND_GL_SATURATE 0x4308u
#define MAXWELL_BLEND_GL_CONSTANT_COLOR 0xC001u
#define MAXWELL_BLEND_GL_INVERSE_CONSTANT_COLOR 0xC002u
#define MAXWELL_BLEND_GL_CONSTANT_ALPHA 0xC003u
#define MAXWELL_BLEND_GL_INVERSE_CONSTANT_ALPHA 0xC004u

/* 3D: the depth test. Off, nothing is written either. */
#define MAXWELL_3D_DEPTH_TEST 0x4B3u
#define MAXWELL_3D_DEPTH_WRITE 0x4BAu
/* 1 never, 2 less, 3 equal, 4 less or equal, 5 greater, 6 not equal, 7
 * greater or equal, 8 always; or GL's numbers, in the same order. */
#define MAXWELL_3D_DEPTH_COMPARE 0x4C3u
#define MAXWELL_3D_DEPTH_COMPARE_GL 0x200u /* never */

/* 3D: what a draw that tests depth is skipped for while it is on. */
#define MAXWELL_3D_DEPTH_BOUNDS 0x66Fu
#define MAXWELL_3D_DEPTH_BIAS_POINTS 0x370u
#define MAXWELL_3D_DEPTH_BIAS_LINES 0x371u
#define MAXWELL_3D_DEPTH_BIAS_TRIANGLES 0x372u

/* 3D: what a draw is skipped for while it is on. */
#define MAXWELL_3D_STENCIL_TEST 0x4E0u
#define MAXWELL_3D_ALPHA_TEST 0x4BBu
#define MAXWELL_3D_ADVANCED_BLEND 0x374u /* only while blending is on */
#define MAXWELL_3D_LOGIC_OPERATION 0x671u
#define MAXWELL_3D_SAMPLES 0x574u
#define MAXWELL_3D_SAMPLES_MASK 0xFu
#define MAXWELL_3D_ALPHA_TO_COVERAGE 0x54Fu
#define MAXWELL_3D_WINDOW_CLIP 0x653u
#define MAXWELL_3D_CONDITION 0x556u /* 0 never, 1 always, above: ask memory */
#define MAXWELL_3D_CONDITION_ASKS 0x6u
#define MAXWELL_3D_SEPARATE_TOPOLOGY 0x652u
#define MAXWELL_3D_VIEWPORT_SWIZZLE 0x286u
#define MAXWELL_3D_VIEWPORT_SWIZZLE_NONE 0x6420u
#define MAXWELL_3D_VIEWPORT_TRANSFORM 0x64Bu /* off: positions are pixels */
#define MAXWELL_3D_POLYGON_MODE_FRONT 0x36Bu /* GL's numbers */
#define MAXWELL_3D_POLYGON_MODE_BACK 0x36Cu
#define MAXWELL_3D_POLYGON_MODE_FILL 0x1B02u
#define MAXWELL_3D_POLYGON_STIPPLE 0x5A3u
#define MAXWELL_3D_FILL_RECTANGLE 0x44Fu
#define MAXWELL_3D_LINE_STIPPLE 0x59Bu
#define MAXWELL_3D_LINE_WIDTH 0x4ECu /* float */
#define MAXWELL_3D_POINT_SIZE 0x546u /* float */

/* DMA copy engine. */
#define MAXWELL_COPY_SEMAPHORE_ADDRESS_HIGH 0x90u
#define MAXWELL_COPY_SEMAPHORE_ADDRESS_LOW 0x91u
#define MAXWELL_COPY_SEMAPHORE_PAYLOAD 0x92u
#define MAXWELL_COPY_LAUNCH 0xC0u
#define MAXWELL_COPY_LAUNCH_TRANSFER_MASK 0x3u /* 0: no copy, only the semaphore */
#define MAXWELL_COPY_LAUNCH_SEMAPHORE_SHIFT 3u /* 0 none, 1 four bytes, 2 sixteen */
#define MAXWELL_COPY_LAUNCH_SEMAPHORE_MASK 0x3u
#define MAXWELL_COPY_LAUNCH_SEMAPHORE_LONG 2u
#define MAXWELL_COPY_LAUNCH_SOURCE_PITCH (1u << 7)
#define MAXWELL_COPY_LAUNCH_DESTINATION_PITCH (1u << 8)
#define MAXWELL_COPY_LAUNCH_MULTI_LINE (1u << 9)
#define MAXWELL_COPY_LAUNCH_REMAP (1u << 10)
#define MAXWELL_COPY_LAUNCH_PHYSICAL (3u << 12) /* source, destination */
#define MAXWELL_COPY_SOURCE_ADDRESS_HIGH 0x100u
#define MAXWELL_COPY_SOURCE_ADDRESS_LOW 0x101u
#define MAXWELL_COPY_DESTINATION_ADDRESS_HIGH 0x102u
#define MAXWELL_COPY_DESTINATION_ADDRESS_LOW 0x103u
#define MAXWELL_COPY_SOURCE_PITCH 0x104u /* signed */
#define MAXWELL_COPY_DESTINATION_PITCH 0x105u
#define MAXWELL_COPY_LINE_LENGTH 0x106u /* bytes; elements with REMAP */
#define MAXWELL_COPY_LINE_COUNT 0x107u
#define MAXWELL_COPY_REMAP_CONSTANT 0x1C0u /* 2 */
#define MAXWELL_COPY_REMAP_COMPONENTS 0x1C2u
/* Two groups: block size, width in bytes, height, depth, layer, origin (x
 * [0:16), y [16:32)). */
#define MAXWELL_COPY_DESTINATION_BLOCK 0x1C3u
#define MAXWELL_COPY_SOURCE_BLOCK 0x1CAu
#define MAXWELL_COPY_BLOCK_WIDTH 1u
#define MAXWELL_COPY_BLOCK_ROWS 2u
#define MAXWELL_COPY_BLOCK_LAYERS 3u
#define MAXWELL_COPY_BLOCK_LAYER 4u
#define MAXWELL_COPY_BLOCK_ORIGIN 5u

#endif /* SWITCH_GPU_MAXWELL_H */
