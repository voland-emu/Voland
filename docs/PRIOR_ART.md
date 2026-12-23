# Prior art — what other browser emulators measured

Findings from projects that already run translated guest code in a browser, and what each one means for Voland. Companion to [DESIGN.md](DESIGN.md) and [WASM_JIT.md](WASM_JIT.md), which stay authoritative: this document records evidence, not decisions. What Voland decided from it is in WASM_JIT.md J17 and J18 and DESIGN.md §7 (v3.51).

**How to read the numbers.** They are the other projects' own claims, read from their documentation and source in December 2026. Voland has reproduced none of them. They come from different machines, games, page-table designs and interpreters, so they show which way a choice pushes and what to measure first. They are not targets.

**Rule 2 applies.** These are ideas and measurements only. No code from any project below may be copied or ported.

## Sources

| Project | What it is | Read at | License | Limits on use |
|---|---|---|---|---|
| [helloimthesigma-blip/Voland](https://github.com/helloimthesigma-blip/Voland) ("the fork") | Voland-derived; its own ARM64→WASM JIT, not the WASM_JIT.md design; still memory64 | `c834968` | GPL-2.0 | shares no git history with this repository |
| [Switch-Wasm](https://github.com/CuteTenshii/Switch-Wasm) | Switch emulator in Rust, wasm32 | `f639177` | AGPL-3.0-or-later | license incompatible with Voland's; parts adapted from Eden/yuzu; decrypts content (hard rule 1) |
| [eden_emscripten](https://github.com/Shubin123/eden_emscripten) | Eden built with Emscripten, with a WASM backend for dynarmic's IR | `d358e85` | JIT files GPL-3.0-or-later | license; hard rule 2 |
| [flycast-wasm](https://github.com/nasomers/flycast-wasm) | Dreamcast emulator with an SH4→WASM JIT | `16e9c7b` | GPL-2.0 | different guest CPU |
| [elfconv](https://github.com/yomaytk/elfconv) | ahead-of-time ARM64 Linux ELF→WASM translator, through LLVM | `8bfe808` | Apache-2.0 | no softmmu, budget or preemption |

## JIT

### Compile far less than intuition suggests

| Project | Block entries before compiling | Evidence |
|---|---|---|
| Switch-Wasm | 32,768 | Against 512: Just Dance 2023 reached 1,000 frames in 67 s instead of 177 s, Minecraft its title screen in 135 s instead of 175 s, with steady menus no slower |
| the fork | 8,192 | Hollow Knight walking: 47 fps at 8,192, 44–45 at 1,024, 37–40 at 256. 16,384 was no better than 4,096 in Tears of the Kingdom |
| eden_emscripten | 64 | a default, with no measurement given; its cold path interprets dynarmic's IR |

Two separate costs explain it. Compiling takes time on the CPU thread (next finding). Lukewarm compiled code also costs more to run than it saves: the fork measured compile and install at only about 2.6% of core time in a scene where 4,096 still lost to 8,192.

The right value depends on the interpreter's speed, which is probably why Eden's is so different. **For Voland:** WASM_JIT.md J4.7 starts at 4,096 (it was 8), and Phase 5 sweeps from there (J17 question 4).

### Compiling in a worker may not move the work off the CPU thread

Switch-Wasm reports that V8 compiles a region lazily, on its first call, on the calling thread: a median of 3.7 ms for a 24 KB module, then about 66 ms of TurboFan in the background. It concludes that asynchronous compilation doesn't help. The fork measured asynchronous compilation as slower (14.9 against 18.0 fps at a title screen), because hot code stayed interpreted for longer.

flycast-wasm points the other way: asynchronous, batched compilation worked, cutting per-module overhead from about 1 ms per block to about 20 µs. **For Voland:** batching (J6.6) is supported. The Compiler Worker's benefit (J8.4) has to be measured, first call included (J17 question 12).

### A call on the memory path costs even when it is rarely taken

- The fork tried a shared page-walk function in place of an inline walk. It made regions 22% smaller and load times slightly better, but gameplay slower: about 49–51 against 53 fps in Hollow Knight, and slower in all six pairs of a later test on two other games. Unity code missed its translation cache about once every 10 instructions, so the walk was not a cold path.
- Switch-Wasm keeps calls out of its load and store fast path altogether. V8 spills values that live across a call where they are defined, whether or not the call happens.

**For Voland:** J7.3 builds the walk both ways and measures them (J17 question 13).

### Stack and heap accesses evict each other

A one-entry translation cache per direction thrashes when a function alternates between its stack frame and heap data. The fork gives SP-based accesses their own entry; loading Celeste, 3.0 G SP-based accesses then missed 0.2 M times. It also carries entries from region to region, guarded by a generation counter that unmapping bumps. Two more slots, for a region's busiest base registers, gained 1–2% in one scene and nothing elsewhere.

**For Voland:** tier 1 has an SP entry (J7.3). Carrying entries between regions is part of the software-TLB work in DESIGN.md §5 and WASM_JIT.md J13.

### Region transitions dominate; loop bodies don't

- The fork puts a transition at 8–11 ns, or 30–40 straight-line instructions. Hollow Knight's main thread entered a region about every 27 instructions, and half its exits were returns.
- Joining callees and their return sites to the caller's region took a BL/RET loop from 3.3 to 0.87 ns per instruction (the fork), and a loop making one virtual call per byte from 0.48 to 1.85 G instructions/s (Switch-Wasm).
- Only **small** callees pay. In the fork, spanning every callee doubled module bytes and slowed loading (836 s of CPU, against 594 s with no spanning and 492 s with small callees only). Its best limits were 4 instructions for a leaf and 12 for a function that calls only leaves.
- Direct chaining with `return_call_indirect` pays, provided lookups hit. In Switch-Wasm, a 4,096-slot direct-mapped table chained only 32% of entries and gained nothing in steady play; 65,536 slots chained 90% and cut CPU emulation from 60–70 to 44 ms a frame.
- **Tried and reverted by the fork:** calls that return into their caller's region (6–8% slower), and predicting virtual-call targets at compile time (no measurable gain).

**For Voland:** small-callee spanning is the first tier-2 item (J13).

### Fewer registers in locals

Every local that lives across a region's dispatch loop competes for host registers, and is loaded and stored at each transition. The fork's Hollow Knight scenes gained 2–4 fps going from all 32 registers in locals to 8, and the result was flat below that. Switch-Wasm measured the opposite extreme on a microbenchmark: writing registers through to memory and reloading them in each block made tight loops twice as slow. Both found that engines zero every declared local on every call, so only the locals a region uses should be declared.

**For Voland:** J7.1 caps cached registers at 8 to start, with the rest accessed in memory (J17 question 14).

### One missing instruction can decide a frame

In Switch-Wasm, the 8% of instructions its emitter refused, nearly all SIMD and scalar floating point, took more than half the time. Emitting them raised throughput from 142 to 313 M instructions/s. In one homebrew program, a single scalar `FCVTZU` form kept 48% of the frame interpreted. **For Voland:** this is what J4.6's per-form fallback counters are for. Weight them by execution count, and check them before tuning anything else.

### Remember what was hot between sessions

Compiled modules can't be stored, but the list of hot entry points can. The fork saves entry offsets per title and compiles those regions on first use instead of waiting for the threshold: about 57 against 54.7 fps in the first Super Mario Odyssey throws after loading. Re-arming the whole list after loading a save state was no faster, because code that is hot in menus is lukewarm in play. **For Voland:** J17 question 15.

### Code cache capacity

- The fork compiled 111,896 regions with a direct-mapped cache of 2^17 entries, and 54,782 with a 4-way cache of the same size. The excess was conflict eviction, not lack of space. Voland's open-addressing table (J8.2) avoids this.
- Both numbers are near or above J8.3's 65,536 slots, where tier 1 flushes everything. A low threshold makes that flush routine.
- eden_emscripten also caps live module bytes (384 MB by default), because running out of the engine's code space aborts the process.

### An upper bound

elfconv translates ahead of time through LLVM, with no softmmu, budget or preemption, and reaches 78–96% of the speed of the same C program compiled straight to WASM with Emscripten (56–96% under WASI). A Switch JIT can't expect to match that.

## Guest cores on several workers

Both Switch projects moved from one CPU worker to several, and both kept HLE serialized, as DESIGN.md §7's hybrid proposes.

| | Switch-Wasm | the fork |
|---|---|---|
| Shape | core 0 runs the kernel and guest threads; two workers borrow threads until an SVC, a fault, the end of a quantum or a recall | a driver plus N cores; every SVC runs under one kernel lock |
| Gain | 1.25× to 3.5× the frame rate in four games, none in Minecraft's boot; measured natively without drawing | not isolated here; removing its per-slice barrier gave 10–20% in Silksong |

What broke, in one or both, and would need a test in Voland:

- **Lost wakeups.** Kernel updates of guest mutex, condition-variable and arbiter words must be compare-and-swap, because guest code on another core changes the same words. `WaitProcessWideKeyAtomic` must mark the key before it releases the mutex.
- **Stale registers.** Garbage collectors pause a thread and then read its registers. The pause must not return until that thread has left its core.
- **Time running backwards.** With per-core clocks, one core could read a time earlier than another core had already read: 9% of reads in one Tears of the Kingdom scene. The fork now returns the latest time any core has read.
- **Shared scratch state.** The fork's single static IPC buffer was overwritten in mid-call by another core.
- **Memory changes.** Mapping changes need every other core stopped first, as §7's quiesce protocol says.
- **Barriers cost more than locks.** The fork spent about 18% of host time parked at slice boundaries before it removed them.

Neither is deterministic with more than one core. **For Voland:** DESIGN.md §7 plans the hybrid for after `wasm_jit` tier 1, and keeps the serial scheduler as the reference for C8 and the differential tests.

## Time and pacing

When the host is too slow, both Switch projects jump virtual time forward to the wall clock, at most 100 ms at once, so the game drops frames instead of slowing down. DESIGN.md §7 chooses the opposite: a slower console with no skipped time. flycast-wasm also accepts brief slow motion, and limits how much guest time one host tick may repay; that cut its worst spike from 219 to 87 ms.

Slow motion keeps the guest's view consistent and keeps runs reproducible. A jump keeps audio and speed right for games that scale by elapsed time. If players find slow motion the worse experience, a capped jump as an opt-in outside deterministic mode is the tested alternative. DESIGN.md §7 keeps slow motion as the default.

flycast-wasm also records a trap for §14's rate controller: it applied the same trimmed rate to both sides of its accounting, so the correction cancelled itself out and the queue never refilled. Only one side may be trimmed.

## 32-bit games

Both Switch projects run Mario Kart 8 Deluxe through a separate AArch32 decoder, interpreter and JIT front end that share the A64 runtime. Voland returns `NOT_IMPLEMENTED` for 32-bit titles, and no phase in DESIGN.md §25 covers them. Phase 5 reserves room for them (J17 question 16).

## Testing and measuring

The most transferable lessons, several of them learned independently by two projects:

- **Prove the JIT ran.** Switch-Wasm's register comparison passed on a build that compiled nothing: the linker had fixed the function table's maximum size, so every installation failed silently. flycast-wasm spent two rounds evaluating a feature that had never switched on. Assert that regions were compiled *and entered*.
- **Prove the two builds differ.** A Switch-Wasm benchmark loaded the same build for both sides of every comparison, which voided a round of results.
- **Test the production code path.** flycast-wasm's differential forced writes through a slow path, so it certified inline stores that it never executed.
- **Count what was skipped.** A clean differential run means little without the number and kind of cases it left out.
- **Measure gameplay, in alternating pairs, in a browser.** Menus and Node misled more than one project. Switch-Wasm saw ±20% between runs on a loaded machine.
- **Date dead ends.** flycast-wasm ruled out memory-access call overhead in February, correctly. By summer it was the largest cost left: 450–500 K calls a frame, later cut to about 9 K.
