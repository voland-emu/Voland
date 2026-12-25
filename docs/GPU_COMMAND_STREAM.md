# GPU command stream

**Version 1.** The records the CPU worker sends the GPU side ([DESIGN.md §13](DESIGN.md)). The definitions are in `core/gpu/command_stream.h`; any change there bumps `GPU_COMMAND_STREAM_VERSION` and this document in the same PR.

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
- Guest memory is named by guest physical ranges (`guest_pa`, `size`, both u64). The consumer checks each against guest RAM.
- The consumer of this ring is the only producer of the completion ring. On web it is the renderer in the GPU worker, elsewhere the core (DESIGN.md §13). It changes only with the ring empty and no program loaded.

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

A surface is rows of bytes, in pitch or block-linear layout, over the concatenation of its ranges. A record has at most 4096 ranges per surface and 4096 bytes of data; a longer upload is split.
