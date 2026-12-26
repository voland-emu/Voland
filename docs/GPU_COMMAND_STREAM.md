# GPU command stream

**Version 5.** The records the CPU worker sends the GPU side ([DESIGN.md §13](DESIGN.md)). The definitions are in `core/gpu/command_stream.h`; any change there bumps `GPU_COMMAND_STREAM_VERSION` and this document in the same PR.

## Ring

`Memory_Layout.gpu_ring_base`: a 64-byte header, then 4 MiB of records.

| Offset | Field | Writer |
|---|---|---|
| 0 | write index, u32, bytes | producer |
| 4 | read index, u32, bytes | consumer |
| 8 | version, u32 | `gpu_ring_reset`, before the consumer starts |

Indices wrap at 2^32. A record starts at `index mod 4 MiB`, is 8-byte aligned and never wraps; a PAD record fills the end of the ring instead. The producer fills a record in, then stores the write index with release order. The consumer loads it with acquire order and stores the read index with release order when it is done with a record.

A consumer that finds another version, or a record size that is 0, unaligned, above 256 KiB or past the write index, stops for good.

## Rules

- Records are carried out in order. What one wrote to guest memory is visible before the next one's effects.
- DRAW is the exception: its pixels and depths are in guest memory once a later SYNCPOINT, SEMAPHORE or BARRIER is carried out, or a record that touches the same color or depth target.
- Guest memory is named by guest physical ranges (`guest_pa`, `size`, both u64). The consumer checks each against guest RAM. Only textures are named by GPU address; MAP records say what is there.
- The consumer of this ring is the only producer of the completion ring. It is the renderer (in the GPU worker on web, in `voland-cli --renderer webgpu` on native), or the core where none runs (DESIGN.md §13). It changes only with the ring empty and no program loaded.

## Records

Each starts with `type` and `size` (u32 each; `size` includes the header and is a multiple of 8).

| Type | Record | Bytes | Then |
|---|---|---|---|
| 0 | PAD | any | |
| 1 | SYNCPOINT | 16 | |
| 2 | SEMAPHORE | 32 | |
| 3 | WRITE | 56 | ranges, then the data, rows packed |
| 4 | COPY | 96 | the source's ranges, then the destination's |
| 5 | CLEAR_COLOR | 80 | ranges |
| 6 | DRAW | 320 | ranges, constant buffers (20 bytes each), vertex streams (20), attributes (8) |
| 7 | BARRIER | 8 | |
| 8 | CLEAR_DEPTH | 64 | ranges |
| 9 | MAP | 32 | ranges |

A surface is rows of bytes, in pitch or block-linear layout, over the concatenation of its ranges. A record has at most 4096 ranges per surface and 4096 bytes of data; a longer upload is split. A DRAW has at most 8192 ranges for everything it names.

## CLEAR_DEPTH

One layer of the depth target, inside a rectangle. `format` is the 3D engine's depth format number; only D32_FLOAT is recorded. `value` is what the register holds: the consumer clamps it to [0, 1] and takes a NaN as 0.

## MAP

From now on, `size` bytes from `gpu_va` in address space `space` are the memory of the ranges, one after the other, or nothing if there are none. What was there before is replaced. The ranges add up to `size`. Changes are recorded before the next draw, not when they are made, and a long one is split. Only a consumer that draws needs them.

## DRAW

One instance, one color target, at most one depth target, and all the state it needs: nothing carries over from an earlier record. The CPU side records a draw only if the record can say all that matters; anything else is skipped there and logged.

- **Memory** is `first_range`, `range_count`, `size`. With no ranges it reads as 0.
- **Numbers from the hardware:** `format`, `topology` and each attribute's `value` are the 3D engine's register values.
- **Scissor:** already cut to the target, the surface clip and the viewport clip. Never empty.
- **Depth:** `format` 0 means no depth target. Otherwise it is at least as wide and high as the color target. `compare` 0 means no test, and `write` is then 0. A target that the draw does not test is named too, so that it can share a pass with draws that do; a consumer that cannot use such a target draws without it.
- **Depth range:** a tested draw clips in depth, and its viewport keeps depths in [0, 1], apart from rounding. The range may be reversed.
- **Blending:** all fields are 0 if the draw does not blend; otherwise color and alpha both have an operation and two factors, numbered as in the header file. For minimum and maximum the factors do not count. `constant` is 0 if no factor takes it, and can be any float: the consumer cuts it to what the target holds. A target without alpha reads as alpha 1.
- **Textures:** `textures` says where the pools of headers and samplers are, their highest indices, the address space that counts, and which constant buffer slot of each stage holds the handles. The CPU side does not check any of it, or whether the programs have textures. The consumer reads handles, headers, samplers and pixels when it carries out the draw, so records before it may write them.
- **`color_mask`** is 0 only if the draw writes depth.
- **Indices:** only those drawn. `first` is then 0.
- **Vertex streams** start at vertex 0. Without indices they end with the last vertex drawn, with indices where the program's buffer ends.
- **Programs** are windows of up to 64 KiB that start with the shader's header. The consumer reads them and knows them again by their bytes.
- **`front_is_clockwise`** is as seen on the screen, with row 0 at the top.
- **`vertex_number_offset`** is not 0 only if the shader is meant to read another vertex number than the one it is given. A consumer that cannot do that skips the draw if the shader reads the number.

## Versions

- **5** (v3.80): MAP, and where the textures are in DRAW.
- **4** (v3.78): blending in DRAW.
- **3** (v3.77): CLEAR_DEPTH, and the depth target and test in DRAW.
- **2** (v3.74): DRAW and BARRIER.
- **1** (v3.69): the first.
