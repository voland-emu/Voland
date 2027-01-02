# Voland — Design Document

A Nintendo Switch emulator targeting the web as a primary platform, with native apps on iOS, Android, macOS, tvOS, visionOS, Windows, and Linux.

---

## Table of Contents

1. [Project Overview](#1-project-overview)
   - 1.5 [Non-Goals](#15-non-goals)
   - 1.6 [Legal Scope Boundaries](#16-legal-scope-boundaries)
2. [Repository Structure](#2-repository-structure)
3. [Core Principles](#3-core-principles)
4. [Memory Architecture](#4-memory-architecture)
5. [Guest Virtual Memory (Softmmu)](#5-guest-virtual-memory-softmmu)
6. [Threading Model](#6-threading-model)
7. [Guest Thread Scheduling](#7-guest-thread-scheduling)
8. [CPU Backend Interface](#8-cpu-backend-interface)
9. [No-Op Backend](#9-no-op-backend)
10. [JIT Backends](#10-jit-backends)
11. [JIT Compilation Pipeline](#11-jit-compilation-pipeline)
12. [HLE Service Layer](#12-hle-service-layer)
13. [GPU Architecture](#13-gpu-architecture)
14. [Audio Pipeline](#14-audio-pipeline)
15. [Storage Architecture](#15-storage-architecture)
16. [Web Platform Layer](#16-web-platform-layer)
17. [Native Platform Layers](#17-native-platform-layers)
18. [Input Handling](#18-input-handling)
19. [Mod System](#19-mod-system)
20. [Multiplayer & Companion Server](#20-multiplayer--companion-server)
21. [Amiibo](#21-amiibo)
22. [Companion App](#22-companion-app)
23. [Developer Tooling](#23-developer-tooling)
24. [Build System](#24-build-system)
25. [Development Phases](#25-development-phases)
26. [Contributing](#26-contributing)
27. [Reference Material](#27-reference-material)
28. [Risk Register](#28-risk-register)

---

## 1. Project Overview

A Nintendo Switch 1 (and eventually Switch 2) emulator targeting all major platforms from a single C core. The primary innovation is a WASM-first architecture enabling browser-based emulation with zero installation friction. Secondary targets are iOS, Android, desktop, and living room platforms.

### Design goals in priority order

1. **Correct**, games run as they do on hardware
2. **Portable**, one C core, all platforms
3. **Web-first**, browser is a first-class target, not an afterthought
4. **Fast**, playable frame rates on consumer hardware
5. **Open**, no proprietary dependencies in core

### What makes this different from existing emulators

- WASM as a primary JIT emission target, not a port
- WebGPU renderer built from the start, not retrofitted
- CPU backend is an abstract vtable, the recompiler (Voland's own `wasm_jit` on web, optionally Ballistic on desktop) slots in when ready, interpreter used until then
- All platform layers are thin, the C core does the work, platforms provide surfaces
- Web version is not a second-class citizen, it is the primary distribution mechanism

### The three load-bearing architectural decisions

Everything else in this document is downstream of these. They are stated up front because earlier revisions of this document left them implicit and were internally consistent only because they hadn't made them.

1. **One linear memory.** Guest RAM is a region *inside* the core module's shared `WebAssembly.Memory`, not a separate `SharedArrayBuffer`. C code can only dereference its own linear memory; a standalone SAB is unreachable from the core. See §4.
2. **Softmmu from Phase 1.** The Switch has a 36–39-bit guest virtual address space with non-contiguous, runtime-remappable mappings. There is no 1:1 guest-VA→linear-memory identity, and WASM has no page aliasing to fake one. Every guest memory access — interpreter, JIT-emitted, and HLE — goes through page-table translation owned by `core/common/vmm`. See §5.
3. **Bounded execution with a guest scheduler.** The Switch has 3 application cores and games depend on preemption and cross-thread visibility. The CPU backend interface is `run(state, cycle_budget) → exit_reason`, driven by a green-threading scheduler in the kernel HLE layer. `run(entry_point)`-until-done does not exist. See §7.

### Recompiler dependency

The primary recompiler target is **`wasm_jit`**, Voland's own ARM64→WASM translator (§10, [`docs/WASM_JIT.md`](WASM_JIT.md), Phase 5). **Ballistic** (github.com/pound-emu/ballistic) is an optional desktop x86 backend, consumed unmodified. Every recompiler is a replaceable component behind an abstract interface. The project is fully buildable and testable with:

- **No-op backend** (default), for building and testing everything except actual game execution
- **Interpreter backend**, slow but correct, unblocks homebrew and HLE testing
- **wasm_jit backend**, primary target on web, wired in when instruction coverage is sufficient
- **Ballistic backend**, optional on desktop, wired in when upstream coverage is sufficient

dynarmic is no longer an interim target; the interpreter covers the gap on desktop. This removes the only C++ dependency from core.

**Nothing in the project except playable performance depends on any recompiler being complete.**

---

## 1.5 Non-Goals

To keep the project focused, several things are explicitly NOT goals. Contributors proposing features that fall under these will be redirected here.

- **Faster than Ryujinx on desktop.** Mature native emulators are ahead on raw performance and compatibility on desktop and will stay ahead. Voland's contribution is *deployment surface* (browser + every native platform), not speed. The desktop builds exist to support development and reach users on platforms where browser deployment isn't appropriate, not to compete on benchmark numbers.

- **Day-one Switch 2 support.** Switch 2 is a future target, not a current one. Voland's architecture extends to Switch 2 (the softmmu's 39-bit guest address space is already in place, and memory64 is the named route to Switch 2's larger RAM, §4), but the project is not racing to be first.

- **Hosting games or distributing Nintendo IP.** Voland never includes, distributes, or operates infrastructure that touches Nintendo's copyrighted material. Users provide their own keys, their own decrypted game files, from hardware they own. See §1.6 for the legal scope this implies.

- **Wii U, GameCube, or other console emulation.** The architecture is Switch-specific.

- **Server-side emulation or cloud streaming.** Everything runs client-side. Voland operates no game-execution servers.

- **Nintendo online-service emulation (NPLN / Pia / NSO).** Emulating Nintendo's online multiplayer backend — `bsd:` sockets against Nintendo servers, NPLN/Pia session brokering, NSO auth, `friends:` presence — is out of scope: the server side is Nintendo's (gone the moment they pull it) and reimplementing it is the aggregation-server pattern §1.6 bans. Distant play of titles' **local-wireless modes** is instead served by relaying `ldn:` over WebRTC with a remote room code (§20, surface 3) — existing transport, no online-stack emulation, and no claim that NSO-gated online modes work. LAN-mode titles get plain-socket support (§20). Voland never connects to Nintendo's real servers.

- **Frame interpolation.** Removed as a goal entirely. The earlier design assumed motion vectors could be harvested from the Maxwell 3D engine; no such vectors exist. Doing this properly means optical-flow motion estimation — out of scope.

- **Replacing reference implementations.** Ryubing, dynarmic, yuzu (archived) are studied as references and reimplemented under Voland's architecture. We do not fork them.

- **Shipping or curating mod content.** Voland ships the mod-repository *mechanism* (§19) but zero repos, no featured list, no index server, no CORS proxy — Switch mods are saturated with Nintendo-derived assets, and hosting/curating them is the §1.6 distributor pattern. Host-side plugin code is categorically excluded (no sandbox for it).

- **Aggregated cache or community-shared compiled artifacts.** Per the Yuzu shader cache shutdown precedent (March 2024 settlement), no server distributing cache derived from Nintendo binaries — and per §1.6's data rule this holds **user-hosted too**: neither the companion server (§20) nor the cloud-sync backends (§15) will gain a cache-sharing function. Per-user caches stay local; manual export is the ceiling.

---

## 1.6 Legal Scope Boundaries

Voland's design avoids functionality that has been the subject of recent emulator-targeted legal action. These boundaries are non-negotiable scope decisions, not optimizations to revisit later.

### No decryption of Nintendo-encrypted content

Voland accepts only **pre-decrypted** game files. Users decrypt NSP/XCI files using separate tools (hactool, nxdumptool, or equivalent) before providing files to Voland. The Voland codebase does not contain NCA decryption logic, does not consume Nintendo's prod.keys for decryption, and does not implement Nintendo's key-derivation scheme.

**Why:** Section 1201 of the DMCA prohibits software that circumvents technological measures controlling access to copyrighted works, regardless of whether the user provides their own keys, regardless of the project being non-commercial, regardless of the user owning the games. This is the legal theory that:

- Killed Yuzu (March 2024 settlement)
- Killed Citra (same case, both Tropic Haze projects)
- Triggered Suyu's DMCA pause and pre-decrypted-ROM transition (April 2026)

Voland adopts the pre-decrypted-input posture from the start to avoid the same fate. The user-experience cost is real (users must learn a separate decryption tool); the alternative is being shut down.

### No distribution of derived caches

Per the Yuzu settlement's shutdown of shader cache distribution, Voland does not operate any server that aggregates compiled or transformed game-derived data. The "Increase performance for others" toggle (§15) operates locally with manual export only — Voland infrastructure never holds user cache data.

### User-hosted and third-party services: what data, not who hosts

The boundary above is about **data provenance, not infrastructure operator**. Voland ships save backup & sync to user-chosen backends (§15) — the user's own cloud storage (Google Drive, OneDrive) or a self-hostable companion server (§20). Both touch only user-owned data (save files, room codes, session metadata), which is why they are permitted. The inverse rule is absolute: **anything serving Nintendo-derived data is banned regardless of who hosts it** — a user-run bcat mirror or a friends' shader/PTC-cache distribution server is the Yuzu/Boxcat pattern with the operator swapped, and purpose-built server code for it does not enter this repository. Voland operates no server instance of any kind, ships no default companion URL, and collects no telemetry.

### No distribution of Nintendo IP in any form

No keys, no firmware, no game files, no derivatives in the Voland repository or any Voland-operated infrastructure. The emulator is generic ARM64 runtime infrastructure; the user supplies the data. This is the same legal posture as Wine (doesn't decrypt Windows binaries) and QEMU (doesn't decrypt ARM firmware).

### What this looks like to users

```mermaid
flowchart LR
    HW["User's own<br/>Switch hardware"]
    LP["Lockpick_RCM<br/>(separate tool)"]
    KEYS["prod.keys<br/>(user holds)"]

    DUMP["nxdumptool /<br/>hactool<br/>(separate tools)"]
    NSP["NSP / XCI<br/>(encrypted)"]
    NCA["Decrypted NCA<br/>(user holds)"]

    VOLAND["Voland<br/>(consumes only<br/>pre-decrypted NCA)"]

    HW --> LP
    LP --> KEYS
    KEYS -.->|"used by user<br/>with separate tools"| DUMP
    HW --> NSP
    NSP --> DUMP
    DUMP --> NCA
    NCA --> VOLAND

    style VOLAND fill:#e8f4ff,stroke:#0066cc
    style KEYS fill:#fff4e8,stroke:#cc6600
    style NCA fill:#fff4e8,stroke:#cc6600
```

Voland's role is the rightmost box. Everything to the left is the user's responsibility, performed with tools that are not part of Voland.

### What this means for code organization

The loader subsystem (`core/hle/loader/`) accepts already-decrypted NCA files and parses their internal structure (RomFS, ExeFS, npdm). It does **not** contain encryption-handling code. There is no `nca_decrypt.c`, no key-derivation functions, no AES handling for game content, and no NSP/XCI extraction logic that operates on encrypted input.

If a user attempts to load an encrypted NSP or XCI file, Voland reports an error directing them to decrypt using separate tools first.

The CPU backends (`core/cpu/`) implement the A57's instruction set, including the Cryptographic Extension's AES, SHA and PMULL instructions (v3.28; WASM_JIT.md J17 question 1). That is not decryption code. When a game executes AESD, the game's own code is processing its own data, as on hardware, just as its save crypto runs inside the emulator and Voland never does it (§20). Voland's host code never uses these instructions and never supplies a key. Leaving them undefined would stop nothing, since guest code can compute AES in software on any CPU; it would only break the titles that use them. QEMU, the posture model above, implements the same instructions. The review tripwire's standing exception for them is listed in CONTRIBUTING.md.

---

## 2. Repository Structure

```
voland/
  CMakeLists.txt
  global.json
  .gitmodules

  docs/
    DESIGN.md                # this file
    DUMP.md                  # separate-tools guide (keys + decryption happen there, never in Voland)
    WASM_JIT.md              # wasm_jit specification: ARM64→WASM translator (§10–11)
    GPU_COMMAND_STREAM.md    # versioned CPU→GPU worker command format (§13)
    # planned, written when their subsystem lands:
    SAVE_FORMAT.md           # save data and save states (§15)
    TRACE_FORMAT.md          # trace buffer events (§23)
    CONSENT_FLOWS.md         # normative consent-flow state machines (§17)
    COMPANION_API.md         # emulator↔companion server protocol (§20)

  core/                      # C11, platform-agnostic
    emulator.{h,c}           # emulator_create/destroy: wires layout, vmm, backend, HLE
    cpu/
      cpu.h                  # abstract CPU backend interface (§8)
      cpu.c                  # backend wiring
      a64/                   # shared by the interpreter and wasm_jit (WASM_JIT.md J3, J5)
        decoder.{h,c}        #   generated A64 decoder (Phase 2)
        insn.h               #   predecoded record + per-form metadata: the IR
        state.h              #   per-thread A64_State: register file, V regs, JIT control block
      dispatch.{h,c}         # block cache, regions, table slots, invalidation; run() loop (§11)
      backends/
        noop/                # default, always builds
        interpreter/         # ARM64 interpreter (predecoded form from Phase 5)
        wasm_jit/            # Voland's ARM64→WASM translator (§10, Phase 5, web build only)
        ballistic/           # optional Ballistic x86 integration (§10)
    hle/
      hle.h
      hle.c                  # syscall dispatch table
      kernel/
        page_allocator.{h,c} # guest PHYSICAL page allocator over guest RAM (§4):
                             # hands vmm_map its guest_pa; bump-only until the
                             # memory HLE needs release
        address_space.{h,c}  # Horizon region carve-up (code/alias/heap/stack/
                             # tls_io) - the single source GetInfo answers from
        process.{h,c}        # §12 bootstrap steps 2-4: map NSOs via vmm, stack,
                             # TLS, main-thread entry ABI
        tls.{h,c}            # per-process TLS page allocator: 0x200-byte blocks
                             # (IPC command buffer first), pages mapped via vmm
        svc_memory.{h,c}     # SetHeapSize/SetMemory*/MapMemory/UnmapMemory/QueryMemory,
                             # transfer and shared memory SVCs: thin layer
                             # over vmm (§12)
        shared_memory.{h,c}  # pages services own and the guest maps (§4)
        svc_info.{h,c}       # GetInfo: answers from the bootstrap's own state
        scheduler.{h,c}      # guest thread scheduler (§7)
        thread.{h,c}         # guest thread objects: CPU_State + TLS block,
                             # tpidrro_el0 armed once at creation
        sync.{h,c}           # kernel sync objects (events, mutexes, arbiters)
        ipc.{h,c}            # HIPC/CMIF framing + service-object dispatch (§12);
                             # split from the SVCs themselves in v3.30, mirroring
                             # the memory.{h,c}/svc_memory.{h,c} split above
        svc_ipc.{h,c}        # ConnectToNamedPort, SendSyncRequest, CloseHandle
      services/
        sm/ fsp/ audio/ hid/ nfc/ network/ time/ applet/
        account/ friends/ ssl/ set/ apm/
        service_handles.{h,c}  # events and shared memory services hand out
        nvdrv/
          nvdrv.{h,c}          # the service: files, ioctl dispatch, completion drain
          nv_device.h          # driver errors, ioctl encoding, device interface
          syncpoint.{h,c}      # the counters (§13)
          nvmap.{h,c}  nvhost_ctrl.{h,c}  nvhost_ctrl_gpu.{h,c}
          nvhost_as_gpu.{h,c}  nvhost_gpu.{h,c}   # one per /dev node
          nvhost_host1x.{h,c}  # both video nodes: nvdec and vic (stub, §13)
        vi/
          vi.{h,c}             # vi:u, layers, the binder driver, the vsync
          buffer_queue.{h,c}   # one layer's slots and their states
          parcel.{h,c}         # binder parcels: bounds-checked read and write
          present.{h,c}        # one queued buffer into a §6 slot
      loader/
        ## PRE-DECRYPTED input only. See §1.6. No NCA decryption code.
        byte_source.{h,c}      # read-callback + slice abstraction every parser
                               # consumes: game files are browser `File`s read
                               # via blob.slice() (§15), never a core-owned buffer
        nca_parse.{h,c}  romfs.{h,c}  exefs.{h,c}  npdm.{h,c}
        nso.{h,c}              # NSO executables (LZ4 segments) — uses third_party/lz4
        nro.{h,c}              # homebrew format (Phase 2 goal)
    gpu/
      framebuffer.{h,c}      # §6 framebuffer slots: publish / consume
      block_linear.{h,c}     # GOB and block offsets, untiling
      gpu.h  gpu.c
      command_stream.{h,c}   # versioned command records for the GPU ring, and the ring (§13)
      decoder.{h,c}          # channels' queues: pushbuffers → command records (§13)
      executor.{h,c}         # carries out the records that only touch memory (§13)
      surface.{h,c}          # rows of a pitch or block-linear surface in guest memory
      maxwell.h              # class, method and field numbers
      push_buffer.{h,c}      # GPFIFO entries and method headers
      macro.{h,c}            # the 3D engine's macro processor
      completion.{h,c}       # GPU→CPU completion ring: syncpoints/fences (§13)
      engines/
        engine_2d.c  engine_3d.c  engine_compute.c
      memory/
        gmmu.{h,c}           # GPU memory management unit: GPU address → guest physical ranges
        address_map.{h,c}    # the renderer's copy of that, from MAP records
      renderer/              # links webgpu.h; its own wasm module on web (§13)
        renderer.{h,c}         # drains the ring, shows frames
        guest_draw.{h,c}       # draw records on WebGPU
        web_module.{h,c}       # the module's exports
      shader/
        decompiler.{h,c}     # Maxwell SASS/NVN microcode → IR
        backends/
          wgsl.{h,c}             # primary: web drainer + Dawn/wgpu-native (§13)
          spirv.c                # tier-2 native Vulkan only
      texture/
        decode.{h,c}  transcode.c   # ASTC → BC7/ETC2 via compute shader
      video/
        nvdec_bitstream.{h,c}  # slice+param structs → feedable bitstream (all platforms)
        vic.{h,c}              # video image compositor HLE
        backends/              # native only: videotoolbox / mediacodec / ffmpeg
                               # (web: WebCodecs in gpu.worker.ts, no C vtable)
    audio/
      audio_ring.{h,c}       # the audio ring (§14)
      audio_dsp.{h,c}        # integer mixing, resampling
      audio_output.{h,c}     # 5 ms ticks: the ring's one producer
      audio.h                # native drainers' interface (planned)
      backends/  wasapi/ coreaudio/ pipewire/
      ## No webaudio backend directory: on web, the AudioWorkletProcessor
      ## reads the ring directly (§14); the C side only writes the ring.
    third_party/
      lz4/                   # THE ONLY third-party code in core/: upstream
                             # lz4.{c,h} + LICENSE (BSD-2), pinned to a release
                             # tag, built with allocation entry points compiled
                             # out (§12, §26)
    common/
      arena.{h,c}            # arena allocator, no malloc in hot paths
      log.{h,c}              # structured logging to trace buffer
      assert.h
      result.h               # Result/Error types (§3)
      vmm.{h,c}              # guest virtual memory manager / softmmu (§5)
      layout.{h,c}           # linear memory layout: region reservation + exports (§4)

  platform/web/
    vite.config.ts  tsconfig.json  index.html  manifest.json
    bindings/
      core.ts                # typed WASM exports
      layout.ts              # linear-memory region offsets (mirrors common/layout.h)
      protocol.ts            # worker message protocol types
    workers/
      cpu.worker.ts          # instantiates core module, runs scheduler loop
      gpu.worker.ts          # loads renderer.wasm (C, webgpu.h via emdawnwebgpu,
                             # §13); TS = loader + present glue + WebCodecs
      compiler.worker.ts     # WebAssembly.compile(); DEDICATED, not shared —
                             # Module structured-clone is restricted to the
                             # same agent cluster, and SharedWorkers get their
                             # own cluster (§11)
    worklets/
      audio-output.worklet.ts  # AudioWorkletProcessor, reads audio ring directly
    shared-workers/
      save-sync.shared-worker.ts       # serialised OPFS save writes
                                       # (async OPFS API only: createSyncAccessHandle
                                       # is unavailable in SharedWorkers)
      compatibility.shared-worker.ts   # game compatibility DB
    sw.ts                    # service worker
    build-files.ts           # Vite plugin: hashed C modules, file list in index.html (§16)
    src/
      main.ts  router.ts  store/  components/  styles/
      sync/                  # SaveSyncBackend + google-drive / onedrive /
                             # companion implementations (§15)

  platform/{ios,macos,tvos,visionos}/  # SwiftUI + Metal
  platform/{android,android-tv}/       # Jetpack Compose + Vulkan
  platform/cli/                        # voland-cli (no Qt; §17), every native host
  platform/{windows,linux}/            # Qt GUI over the voland-cli core
                                       # renderer: Dawn/wgpu-native (§13)

  companion/                 # self-hostable Node.js server (§20): signalling,
                             # save-sync backend, TURN pairing. User-hosted only;
                             # Voland operates no instance. User-owned data only.

  recompiler/                # Ballistic git submodule (unmodified; optional desktop
                             # backend, §10); added when the backend is unlocked

  tests/
    cpu/ hle/ gpu/ games/
```

Changes from v2: `audio.worker.ts` deleted (§14). `vmm` promoted from "Switch 2, planned" to a Phase 1 subsystem (§5). `layout.{h,c}`, `dispatch.{h,c}`, `scheduler.{h,c}`, `command_stream.{h,c}` added. The Xbox platform directory is removed from the committed tree (§17).

---

## 3. Core Principles

### The core/platform boundary: defer mechanism, never policy

**The guest must never be able to tell which platform it's running on.** Everything that determines guest-observable behavior — timing, memory semantics, scheduling, HLE results, what gets rendered — lives in core. Everything that merely *realizes* an effect the core already decided — present these pixels, decode these bits, emit these samples, persist these bytes — defers to the platform. Core decides; platforms actuate.

Every deferral carries a **conformance contract** that normalizes platform variance at the boundary: the video decoder must land NV12 block-linear in guest memory whatever the platform codec did internally (§13); every audio drainer obeys the same never-wait/silence-on-underrun rules as the worklet (§14). The contract is what makes a deferral guest-invisible.

Known leaks, pre-rejected: **SIMD semantics** — NEON maps to platform SIMD only where bit-exact; denormal/NaN differences leak into game physics as per-platform divergence, so core owns vector semantics and platform SIMD is a proven-exact optimization, never a behavior deferral. **Timing** — platform clocks and callback cadences vary; guest time is virtual (§7), wall-clock coupled only at the pacing layer. **Platform auto-backup** (iCloud/Android app-data backup) — opaque conflict semantics can corrupt saves behind the emulator; the §15 explicit backends are the only sync, and native builds exclude save directories from OS auto-backup.

The rule is falsifiable: per-platform golden-image and interpreter-vs-JIT differential runs (voland-cli, §17; the web harness for `wasm_jit`, WASM_JIT.md J12) surface any leaked deferral as cross-platform divergence in CI.

Corollary cost, paid knowingly: core targets the **intersection** of platforms — written against the most constrained one (web), native follows for uniformity. See §5 for the largest bill (native fastmem) and its escape hatch.

### Language

- **Core:** C11 strictly. No C++ in core, period. (The dynarmic wrapper exception is gone with dynarmic.)
- **Web platform:** TypeScript strict mode throughout. No `any`. No implicit returns.
- **Native platforms:** Swift (Apple), Kotlin (Android), C++ (Qt desktop, UI layer only).
- **No exceptions in C code.** Explicit error returns everywhere.
- **No dynamic allocation in hot paths.** Arena allocators.

### Naming conventions (DAMP, Descriptive and Meaningful Phrases)

```c
// Good, intent is clear without comments
void hle_dispatch_ipc_request(HLE_Context* context,
                              uint64_t     target_session_handle,
                              IPC_Message* message);

// Bad, abbreviated to the point of obscurity
void hle_dipc(HLE_Ctx* c, uint64_t h, IPC_Msg* m);
```

### No magic numbers

```c
// Bad
if (error_code == 0xF001) { ... }

// Good
#define HLE_ERROR_SERVICE_NOT_FOUND 0xF001
if (error_code == HLE_ERROR_SERVICE_NOT_FOUND) { ... }
```

### Immutability in TypeScript

Never mutate state passed into a function. Always return new state:

```typescript
// Bad
function addGameToLibrary(library: Game[], game: Game): Game[] {
  library.push(game);
  return library;
}

// Good
function addGameToLibrary(library: Game[], game: Game): Game[] {
  return [...library, game];
}
```

### Error handling

```c
// C, explicit result type, no exceptions
typedef enum Result {
  RESULT_OK               = 0,
  RESULT_OUT_OF_MEMORY    = 1,
  RESULT_INVALID_ARGUMENT = 2,
  RESULT_NOT_FOUND        = 3,
  RESULT_IO_ERROR         = 4,
  RESULT_NOT_IMPLEMENTED  = 5,
  RESULT_MEMORY_FAULT     = 6, // guest VA unmapped or permission denied (§5)
  RESULT_NOT_CONTIGUOUS   = 7, // vmm_guest_to_host across non-adjacent pages (§5)
  RESULT_ENCRYPTED_INPUT  = 8, // loader input is not pre-decrypted (§1.6, §12)
  RESULT_ALREADY_EXISTS   = 9, // host-side registration under an existing key (sm, §12)
} Result;

typedef struct {
  Result      code;
  const char* message; // static string, never heap allocated
} Error;

#define OK         ((Error){ .code = RESULT_OK, .message = NULL })
#define ERR(c, m)  ((Error){ .code = (c), .message = (m) })
```

```typescript
// TypeScript, Result type, no thrown exceptions in business logic
type Success<T> = { readonly success: true;  readonly value: T };
type Failure    = { readonly success: false; readonly error: string };
type Result<T>  = Success<T> | Failure;
```

---

## 4. Memory Architecture

**There is exactly one memory: the core module's shared wasm32 `WebAssembly.Memory` of 65535 pages, 4 GiB minus one 64 KiB page** (v3.29; memory64 through v3.28). Guest RAM, the register files, the page tables, the framebuffer slots, the audio ring, the GPU rings, the input and output regions, the control region and the trace buffer are all regions inside it. On native platforms `core/common/layout.c` carves the same regions, with guest RAM as its own OS reservation (below).

This is forced, not chosen. Emscripten-compiled C can only dereference addresses inside its own linear memory. A separate `SharedArrayBuffer` handed in from JS is unreachable from the core — there is no operation that turns an external ArrayBuffer into a `void*`. The v2 design allocated guest RAM as a standalone 4GB SAB; that design could never have run.

### Consequences

- **The guest gets the application pool, not the whole console** (v3.29). Horizon splits the console's 4 GB: the application pool, 3285 MiB in the retail 4 GB arrangement, and the applet and system pools, about 811 MiB, for the OS, its services and the applets. Voland's HLE *is* that OS. So guest physical RAM is the application pool plus a small **HLE carve-out** for guest pages that system services own on hardware and map into the title: `pl:u`'s shared fonts (about 17 MiB) and the `hid:`, `time:` and applet shared memory. The title's own memory (heap, code, stacks, TLS, transfer and code memory) draws from the application pool, and HLE-owned shared memory from the carve-out; the last 32 MiB of guest RAM are for the latter (v3.65), with their own page allocator, so neither side can take the other's pages; that leaves the title 16 MiB of slack beyond the pool. `GetInfo`'s total-memory queries report the application pool, on every platform (§3).
- **wasm32, not memory64** (v3.29). Guest RAM and the host budget below fit in 4 GiB, so the core is a wasm32 module:
  - On 64-bit hosts, engines implement wasm32 bounds checks with guard regions, so they cost nothing. The softmmu makes three linear-memory accesses per guest access (two table loads and the data, §5), so this compounds.
  - Safari can run Voland, as can every engine with threads and SIMD (§16 browser table). Through v3.54 this section said Safari had not shipped memory64; that is wrong for Safari 27.2, where a shared `i64` memory constructs (found by hand in November 2026 with no feature flags set, §16). The choice stands, because the budget fits in 4 GiB. What changes is the Switch 2 path below.
  - The boot allocation is 4 GiB instead of 5.25 GiB (§28).
  - The renderer uses emdawnwebgpu in its mainstream configuration (§13), and pointers cross the JS boundary as Numbers.

  v3.28 called memory64 "mandatory for Switch 1". That rested on sizing guest RAM at the console's full 4 GB, which no retail title can use.
- **The 4 GiB ceiling is hard, so host memory is budgeted:**

  | Consumer | Budget | Notes |
  |---|---|---|
  | Guest RAM: application pool | 3285 MiB | fixed by Horizon's 4 GB arrangement |
  | Guest RAM: HLE carve-out | 48 MiB | `pl:u` fonts plus service shared memory; revisited as services land |
  | Fixed layout regions | ≈22 MiB | `layout.h`: framebuffer slots, rings, input/output/control regions, trace buffer |
  | vmm L2 tables | 32 MiB | §5 |
  | Everything else | ≈709 MiB | Emscripten static data and stacks; the malloc heap (HLE state, loader staging); predecoded records and the JIT emission buffer (§11); the renderer's heap (§13 gate 3) |

  The renderer's part of the last row is fixed at 64 MiB, at the bottom of the memory (`LAYOUT_RENDERER_BASE` to `LAYOUT_RENDERER_END`, v3.71, §13). It uses little of that so far. Its `malloc` fails at the end of the range instead of growing into the core.

  The SD card's files take 32 MiB of it (v3.88, §12 item 5), allocated at boot and touched only where files are.

  Every consumer in the last row gets a cap, and a defined behavior at the cap, when its subsystem lands. Caches evict: predecoded records and regions go through the invalidation path (§11). Everything else fails with an `Error`. Running out is never a surprise out-of-memory later. Compiled region code, textures, pipelines and shader modules live in the engine and the GPU process, outside linear memory, so they don't count.
- **memory64 is the Switch 2 path, not a second build.** Switch 2's 12 GB doesn't fit in wasm32. When Switch 2 work starts (a non-goal today, §1.5), memory64 returns with its costs: explicit bounds checks (roughly 5–15% on memory-heavy code, engine-dependent), a browser cap of about 16 GB per memory (12 GB of guest RAM plus host overhead barely fits, so the sparse-commit VMM has to earn its keep), and whatever Safari has shipped by then (27.2 constructs shared `i64` memory, §16; whether its loads and stores perform has not been measured). Until then there is one web build. Under application-pool sizing, memory64 gives a Switch 1 guest nothing, and a second build would double the core, renderer, JIT, PTC and e2e matrices. `wasm_jit` keeps the address width inside one emitter helper (WASM_JIT.md J7.3), so the change stays local. **Multi-memory** remains the named alternative: guest RAM in a second memory addressed only by JIT-emitted code. It is blocked because Clang and Emscripten give C no way to touch a second memory, which would gut the softmmu's one-implementation property. Cheap to write down, expensive to rediscover.
- **Memory size is fixed at boot: `initial === maximum`, growth disabled.** Growing a shared memory doesn't detach existing views; it leaves them short, still ending at the old size. Every worker would have to notice and rebuild its views, and Emscripten pays for the same problem with growable-heap wrappers on every JS heap access. Fixing the size removes that class of bug. The Switch's memory needs are known at boot; nothing legitimate requires growth.
- **Nothing ends at 2^32.** The memory is 65535 pages, not 65536: a region ending exactly at 2^32 has an end pointer that wraps to 0 in a 32-bit `size_t`.
- **Native builds use the same pool sizes** (§3) and reserve guest RAM without committing it: `MEM_RESERVE` on Windows, committing pages as `page_allocator` hands them out, and `MAP_NORESERVE` on Linux and Android (macOS ignores the flag; anonymous pages there commit on first touch anyway). Committing the whole region at boot charges all of it against the Windows commit limit before a page is touched. The commit goes through `layout_guest_ram_commit()` (`layout.h`), which `page_allocator_allocate` calls for every run it hands out; on every platform but Windows it only validates the range. Nothing is decommitted before `layout_destroy()`, so a freed page keeps its previous owner's bytes when it is handed out again. A page reads as zero after its first commit only, and whoever maps reused pages zeroes them where the guest expects zeroed memory: svcSetHeapSize zeroes the recycled pages it maps and leaves never-used ones alone (v3.53, next item).
- **Guest pages are never touched eagerly** (a rule since v3.55; the mechanism landed in v3.53). On iOS, allocation is not what kills a tab; residency is. The 4 GiB allocation succeeded every time, and the tab died only once about 2 GiB of it had been written (§16 browser table, §28). So the core does not write large runs of guest pages the guest hasn't asked to have written.
  - **What landed.** Pages never handed out are already zero: the browser zeroes the whole memory when it is created, and a native reservation commits zero pages. `layout_guest_ram_fresh_base()` marks where they start, one mark for the title's part of guest RAM and one for the shared part (v3.65: with a single mark, one used page at the top would make the whole heap look recycled), `page_allocator_allocate_tracked` reports how much of a run lies below that mark, and svcSetHeapSize clears only that part (§12 "Process bootstrap"). Any later code that needs a large zeroed run does the same.
  - **What still zeroes everything.** The bootstrap's .bss, stack and TLS zeroing. Those runs are small beside the heap, so they are left as they are until a measurement says otherwise.
  - **Known gap.** A second title in the same WebAssembly instance reuses the same heap memory, so its heap is cleared and becomes resident. On iOS, loading a second title should therefore start from a fresh page.
  - **Reuse first is now a requirement.** The allocator already serves freed runs before advancing the bump cursor (first fit over the freelist), which keeps the set of touched pages close to the guest's peak. That order becomes a rule, not an implementation detail.
  - **Resident-size data** (recording is not implemented). Each part's `layout_guest_ram_fresh_base()` only ever rises, so the two together are an upper bound on resident guest RAM. The page allocator's `used_bytes` is not: it shrinks when the last run is freed. The trace buffer should record the bound per title and the compatibility database (§25 Phase 5) report it, so that a title's fit in an iOS tab can be read from data instead of tried. It is not `GetInfo`'s used memory, which is what the kernel charges (§12).
  - **Not measured.** Whether writing zeros costs as much as writing data on iOS is unknown. iOS compresses memory and zero pages compress well, so the saving may be smaller than the page count suggests (§16).
- **The budget is a compile-time check** (v3.31). `layout.h` mirrors the memory size as `LAYOUT_LINEAR_MEMORY_PAGES` (65535), and `layout.c` static-asserts that guest RAM, the fixed regions and the vmm L2 arena leave at least the table's ≈709 MiB for "everything else". A change to a fixed size that eats into the host budget fails the build, and this table is updated in the same PR. On Emscripten guest RAM is carved from the arena with one spare page so its base can be rounded up to a VMM page: malloc aligns to 16 bytes, and PTEs keep permissions in the low 12 bits of the host offset (§5).

### Layout

```
WebAssembly.Memory (shared, wasm32, initial == maximum == 65535 pages ≈ 4 GiB)

  0x0000_0400  the renderer module: its static data, stack and heap (64 MiB, §13)
  0x0400_0000  Emscripten static data, stacks, malloc heap: with the above, the host budget (≈709 MiB)
               ├─ per-guest-thread register files (A64_State)
               ├─ page tables (L1 + on-demand L2s, §5)
               ├─ predecoded records + JIT emission buffer (§11)
               ├─ framebuffer slots ×2 + publish/consume counters (§6)
               ├─ audio ring (§14)
               ├─ GPU command ring + completion ring (§13)
               ├─ input region + output region (§18)
               ├─ control region: the CPU worker's wake word + heartbeat (§6)
               └─ trace buffer (§23)
  GUEST_RAM_BASE                                  ┐
               guest physical RAM:                │ arena-carved at boot,
               application pool (3285 MiB)        │ page-aligned
               then the HLE carve-out (48 MiB)    │
  GUEST_RAM_BASE + GUEST_RAM_SIZE                 ┘
  0xFFFF_0000  end of memory (the 65536th page is never part of it)
```

### Ownership and exports

`core/common/layout.c` reserves every region in one pass at `emulator_create()` and exports the offsets:

```c
// core/common/layout.h
typedef struct {
  uint64_t guest_ram_base;        // linear-memory offset of guest physical RAM
  uint64_t guest_ram_size;        // application pool + HLE carve-out (§4)
  uint64_t page_table_l1_base;    // §5
  uint64_t framebuffer_slot_base; // §6: 2 slots + publish counter
  uint64_t audio_ring_base;       // §14
  uint64_t gpu_ring_base;         // §13
  uint64_t gpu_completion_ring_base; // §13: GPU→CPU syncpoint completions
  uint64_t input_region_base;     // §18
  uint64_t trace_buffer_base;     // §23
  uint64_t breakpoint_region_base;// §23
  uint64_t output_region_base;    // §18: rumble + player LEDs, CPU→main (appended v3.32)
  uint64_t control_region_base;   // §6: wake word + heartbeat (appended v3.48)
} Memory_Layout;  // fields are appended, never reordered: platform/web reads them by index

const Memory_Layout* layout_get(void);
```

The two v3.29 fields are proposals: `layout.h` gains them through header review, with the tasks that first use them (§25).

JS-side consumers never allocate shared buffers; they receive the `WebAssembly.Memory` object plus `layout_get()` offsets and construct views:

```typescript
// platform/web/bindings/layout.ts
function guestRamView(memory: WebAssembly.Memory, layout: MemoryLayout): Uint8Array {
  return new Uint8Array(memory.buffer, Number(layout.guestRamBase), Number(layout.guestRamSize));
}
```

Views are constructed once at worker init and are valid forever (no growth).

### What "guest RAM" means here

`GUEST_RAM_BASE + n` is guest *physical* address `n`: the application pool first, then the HLE carve-out. Guest code never sees physical addresses — every guest access is a *virtual* address translated by the softmmu (§5). JIT-emitted code therefore never emits `load(guest_address + GUEST_RAM_BASE)` directly; it emits the translation sequence, whose output is a linear-memory offset with the base already folded into the page-table entry.

### Small shared buffers

`frameSync`-style tiny standalone SABs from v2 are gone. Every cross-worker shared region lives in linear memory, because the C core writes to all of them and maintaining duplicate C-side and JS-side write paths for the same data is how the two drift.

---

## 5. Guest Virtual Memory (Softmmu)

The Switch exposes a 36-bit (1.1.0) to 39-bit (2.0.0+) guest virtual address space. Mappings are non-contiguous, permissioned, and remapped at runtime (`MapMemory`, `UnmapMemory`, mirrors, guard pages, stack/heap/alias regions). Native emulators build a host-`mmap` fastmem region with page aliasing; WASM has no aliasing primitive, so Voland uses a **softmmu**: page-table translation on every guest memory access.

This is the single largest performance and correctness decision in the project, which is why it is a numbered top-level section and a Phase 1 deliverable, not a footnote.

### Page tables

Two-level table for a 39-bit VA with 4KB pages (27-bit VPN):

```
L1: 8192 entries (VPN bits 26..14), each an 8-byte linear-memory offset
    of an L2 table, or 0 if absent
L2: 16384 entries (VPN bits 13..0), each an 8-byte PTE
    L2 table = 128KB, allocated on demand from an arena
    one L2 spans 64MB of guest VA

PTE layout (page-aligned host offsets leave the low 12 bits free):
  bits 63..12  linear-memory offset of the backing page
  bit  5       permission locked  (remembered only, v3.76)
  bit  4       uncached           (remembered only, v3.76)
  bit  3       kept for WASM_JIT.md's write watch
  bit  2       execute permission
  bit  1       write permission
  bit  0       read permission
  PTE == 0     unmapped
```

Bits 4 and 5 hold what the guest set with SetMemoryAttribute (§12). No walk looks at them. They are in the PTE so that QueryMemory splits its answers at the right pages and unmapping forgets them, with no table on the side that could fill up.

**Proposed for header review (v3.29), not adopted: 32-bit PTEs holding guest-physical frames.** With guest RAM under 4 GiB on every platform (§4), a PTE could hold the guest-physical frame and the permission bits in 32 bits, with the walk adding `guest_ram_base` afterwards. On wasm32 that add is free, riding in the load's offset immediate as a session constant relocated like the others (§10 requirement 3); on native it is one add. Page tables would halve (64 KB L2 tables, a 16 MB L2 arena), and the guest-physical recovery MapMemory and SetHeapSize do today (`vmm_guest_to_host` minus `guest_ram_base`, v3.27 changelog) would go away. It changes `vmm.h` and the JIT's walk, so header review decides it; until then the layout above stands.

### Translation fast path

```
vpn      = gva >> 12
l1_index = vpn >> 14
l2_index = vpn & 0x3FFF
l2_base  = load64(PAGE_TABLE_L1_BASE + l1_index * 8)   ; 0 → fault
pte      = load64(l2_base + l2_index * 8)              ; perm bit clear → fault
host     = (pte & ~0xFFF) | (gva & 0xFFF)
```

Two dependent loads plus masking. The JIT emits this sequence (or a call to a per-module local helper function — never a JS import) for every guest load/store; the fault path exits the block with `CPU_EXIT_FAULT` and the faulting GVA, handled by the dispatcher in C. Tier 1 keeps a one-entry TLB per direction in WASM locals and walks only on a miss (§10 requirement 2, WASM_JIT.md J7.3), as the interpreter does (below). A software TLB that survives across calls (a small direct-mapped cache of recent translations, checked before the walk) is a measured Phase 5+ optimization, not a Tier 1 requirement.

An access that crosses a page boundary translates both pages before it moves a byte, so it is all-or-nothing (`vmm.h`); the JIT calls a core helper for it (WASM_JIT.md J7.3). Under wasm32 (§4) the two table loads and the data access carry no engine bounds checks.

A second later optimization: because Voland controls physical layout, the main heap can usually be mapped contiguously, letting the JIT skip translation for accesses statically provable to land in it. Noted here so nobody designs it in early — it is an optimization on top of a correct softmmu, not a substitute for one.

The intersection-targeting cost (§3), named: **native builds forgo host-`mmap` fastmem** — the page-aliasing scheme that gives mature native emulators near-free guest access — so that one memory model and one JIT lowering run everywhere. A native fastmem backend for vmm is the escape hatch: guest-invisible by definition if correct (it implements the same mapping), but it bifurcates the JIT's memory-access lowering into two modes, so it is gated exactly like Tier 2 Vulkan and per-core workers — on profiling showing the softmmu is the native bottleneck, and not before Phase 8.

### One MMU, three consumers

```c
// core/common/vmm.h
typedef struct VMM_Context VMM_Context;

typedef enum {
  VMM_PERM_NONE = 0, VMM_PERM_R = 1, VMM_PERM_W = 2, VMM_PERM_X = 4,
} VMM_Permission;

VMM_Context* vmm_create(void);   // tables carved from layout regions
void         vmm_destroy(VMM_Context* ctx);

// Mapping (called by kernel memory SVCs)
Error vmm_map(VMM_Context* ctx, uint64_t gva, uint64_t guest_pa,
              uint64_t size, uint32_t perms);
Error vmm_unmap(VMM_Context* ctx, uint64_t gva, uint64_t size);
Error vmm_reprotect(VMM_Context* ctx, uint64_t gva, uint64_t size, uint32_t perms);
Error vmm_query(VMM_Context* ctx, uint64_t gva, /* out */ VMM_Region_Info* info);

// Access (interpreter + HLE; JIT emits the equivalent inline)
Error vmm_read8 (VMM_Context* ctx, uint64_t gva, uint8_t*  out);
Error vmm_read16(VMM_Context* ctx, uint64_t gva, uint16_t* out);
Error vmm_read32(VMM_Context* ctx, uint64_t gva, uint32_t* out);
Error vmm_read64(VMM_Context* ctx, uint64_t gva, uint64_t* out);
Error vmm_write8 (VMM_Context* ctx, uint64_t gva, uint8_t  value);
// ... write16/32/64, read/write block variants for HLE buffer copies

// Translation (for HLE code that needs a host pointer to a guest buffer;
// result valid only within the mapped extent it was checked against).
//
// BORROW SEMANTICS: the returned pointer is a handler-scoped borrow — valid
// only until the current HLE handler returns, NEVER stored in service state.
// Green threading guarantees no guest thread (and thus no MapMemory/UnmapMemory)
// runs while a handler executes; a stored pointer outlives that guarantee and
// becomes a remap race — and the Phase 8 per-core-worker experiment voids the
// guarantee entirely. Long-lived references hold GVAs and re-translate at use;
// bulk data uses vmm_read/write_block copies.
// Debug builds enforce this: the HLE dispatcher (and any loader doing a
// section-copy pass) brackets its work in vmm_borrow_scope_begin/end; every
// borrow is recorded; guest_to_host outside a scope asserts; any
// vmm_map/unmap/reprotect overlapping a live borrow asserts; and scope end
// (handler exit) RELEASES every borrow made inside it — there is no explicit
// release call, so nothing can "remain" to assert on. Release builds compile
// the scope calls to no-ops. (The GPU command ring is exempt by design: its
// records carry guest PHYSICAL ranges, and stale-physical reads after guest
// remapping are real-hardware DMA semantics that games already fence against.)
Error vmm_guest_to_host(VMM_Context* ctx, uint64_t gva, uint64_t size,
                        uint32_t required_perms, /* out */ void** host_ptr);
void  vmm_borrow_scope_begin(VMM_Context* ctx);
void  vmm_borrow_scope_end(VMM_Context* ctx);
```

`vmm_guest_to_host` additionally requires the backing pages to be host-contiguous across the whole extent — a single pointer cannot span scattered physical pages — and returns `RESULT_NOT_CONTIGUOUS` otherwise, so callers can fall back to `vmm_read_block`/`vmm_write_block` programmatically. Translation faults from the checked API return `RESULT_MEMORY_FAULT`, with the detailed `VMM_Fault` (kind, required perms, faulting GVA) retained in `vmm_last_fault()` for HLE to map onto a Horizon result. A PTE with a nonzero host offset and zero permission bits is a mapped-but-inaccessible page (guard/reserved), distinct from unmapped (`PTE == 0`); `vmm_query` reports it as mapped with `VMM_PERM_NONE`. L2 tables come from a vmm-owned 32MB arena (`VMM_L2_TABLE_CAPACITY` = 256 tables = 16GB of mappable VA) and are recycled through a freelist when their last page is unmapped; exhaustion is `RESULT_OUT_OF_MEMORY` with no partial mutation — every `vmm_map/unmap/reprotect` validates its whole range before touching a table.

`vmm_guest_to_physical` (v3.69) answers where a guest range is in guest *physical* memory, one contiguous run per call. The GPU command decoder needs it, because command records name memory by physical range (§13).

The interpreter calls `vmm_read*/write*`. HLE services call `vmm_*` directly — **HLE never routes memory access through the CPU backend**; the backend's job is instruction execution, not address translation. The JIT emits the inline fast path against the same tables.

The `Error`-returning functions above are the *checked* calling convention, correct for HLE and lethal for the interpreter — a call, a struct return, and a branch per guest access on the hottest loop in the web build. `vmm.h` therefore also exposes `static inline` walk/read/write helpers operating directly on the tables (fault reported via a `VMM_Fault*` out-param); `vmm.c`'s checked functions are thin wrappers over them. One implementation, two calling conventions. The interpreter uses the inline path, and additionally keeps a 1-entry TLB per access direction (last translated page) in its loop — two fields, and it covers the dominant same-page sequential case. The review rule is unchanged: raw guest-RAM pointer arithmetic outside `vmm.{h,c}` is still rejected; the inline helpers *are* vmm.

All guest addresses crossing any interface in this codebase are **virtual** unless a parameter is explicitly named `guest_pa`.

### Self-modifying code

Translations are invalidated by the events that architecturally signal a code change, not by write-protecting translated pages (v3.28; WASM_JIT.md J8.5):

- **Mapping changes.** `vmm_map`, `vmm_unmap` and `vmm_reprotect` notify a mutation observer, which the emulator wires to the CPU backend's `invalidate_cache` (§8). Every unmapped, remapped or reprotected range drops its translations. The observer is a `vmm.h` addition, reviewed with `wasm_jit`'s headers.
- **Guest cache maintenance.** Guest code that writes code must, architecturally, issue `IC IVAU` and then a context-synchronizing event (ISB) before executing what it wrote. `IC IVAU` queues the line's guest-*physical* page; the next ISB (or the next exit) invalidates translations made from that page. A write through a CodeMemory RW alias therefore invalidates code translated from its RX alias.

The v3.27 plan, write-protecting translated pages and catching the fault, is rejected. `QueryMemory` reports PTE permission bits, so a W bit cleared by the JIT would be guest-visible (§3). And Horizon enforces W^X for applications, so code is never written at its executable address anyway. A software PTE bit, `VMM_PTE_WRITE_WATCH`, is specified as the fallback for code that skips `IC IVAU`; it is not built. The mechanism lives in `dispatch.c` (§11).

---

## 6. Threading Model

### Host thread layout

```mermaid
flowchart TB
    subgraph Main["Main Thread"]
        UI["Solid.js UI rendering"]
        GP["Gamepad polling → input region<br/>(seqlock write each rAF)"]
        HID["WebHID / WebNFC /<br/>WebBluetooth (main only)"]
        NAV["Navigation API routing"]
        ORCH["Worker orchestration"]
    end

    subgraph CPU["CPU Worker (Dedicated)"]
        CORE["Core WASM module instance<br/>(owns the linear memory)"]
        SCHED["Guest thread scheduler (§7)"]
        BACK["Active CPU backend"]
        HLED["HLE syscall dispatch"]
        NVD["nvdrv: pushbuffer decode →<br/>GPU command ring"]
    end

    subgraph GPU["GPU Worker (Dedicated)"]
        OFF["OffscreenCanvas (transferred)"]
        DRAIN["Drains GPU command ring"]
        WGPU["WebGPU device + encoding"]
        SHC["Shader decompilation +<br/>pipeline cache (§13)"]
    end

    COMPW["Compiler Worker (Dedicated)<br/>WebAssembly.compile only, stateless<br/>(same agent cluster as CPU Worker:<br/>Module transfer works, §11)"]

    AWP["AudioWorkletProcessor<br/>(audio thread; reads audio<br/>ring directly, §14)"]

    subgraph SHARED["Shared Workers (one per origin)"]
        SAVE["Save Sync (OPFS writes,<br/>async API only)"]
        DB["Compatibility DB"]
    end

    SW["Service Worker<br/>(app shell, WASM cache,<br/>COOP/COEP injection)"]

    Main -->|postMessage: lifecycle only| CPU
    Main -->|postMessage: lifecycle only| GPU
    Main <-->|MessagePort| SHARED
    CPU <-->|MessagePort| SHARED

    Main -.->|"linear memory:<br/>input region"| CPU
    CPU -.->|"linear memory:<br/>framebuffer slots,<br/>GPU command ring"| GPU
    CPU -.->|"linear memory:<br/>audio ring"| AWP
    GPU -.->|"linear memory:<br/>completion ring,<br/>wake word"| CPU
    CPU -.->|"linear memory:<br/>output region"| Main
```

Dashed lines are shared linear memory + Atomics. Solid lines are postMessage, reserved for lifecycle events (init, pause, shutdown, resize, device connect/disconnect) — never per-frame data. There is **no Audio Worker**; the worklet processor reads the ring itself (§14).

### Shared regions (all inside linear memory, §4)

| Region | Producers | Consumers | Sync |
|---|---|---|---|
| Guest RAM | CPU Worker | CPU Worker, GPU Worker (via GPU ring references) | per-structure |
| Framebuffer slots ×2 + publish counter | CPU Worker | GPU Worker | seq counter, Atomics.notify / waitAsync |
| GPU command ring | CPU Worker (nvdrv) | GPU Worker | SPSC ring indices |
| GPU completion ring | GPU Worker | CPU Worker (syncpoint signal) | SPSC ring indices |
| Audio ring | CPU Worker (DSP) | AudioWorkletProcessor | SPSC ring indices, no waiting |
| Input region | Main thread | CPU Worker | seqlock |
| Output region (rumble, player LEDs) | CPU Worker (`hid:`) | Main thread | seqlock |
| Control region (wake word) | GPU Worker; the CPU Worker's own message handlers | CPU Worker driver | `Atomics.add` + `notify`; `waitAsync` |
| Trace buffer | all workers | UI thread, Chrome extension | atomic write index |
| Breakpoint region | debugger | CPU Worker | atomic flag bits |

### Frame handoff: double-buffered, pipelined

The v2 design serialized CPU and GPU: CPU emulated a frame, waited for the GPU to present it, then started the next — a two-stage pipeline deliberately stalled to one stage. Replaced with a two-slot publish scheme:

```
FRAMEBUFFER_SLOT_BASE:
  +0    publish counter (u32, atomic): count of frames published by CPU
  +4    consume counter (u32, atomic): count of frames consumed by GPU
  +8    slot metadata ×2, 24 bytes each: width, height, format, reserved (u32),
        guest address the frame was copied from (u64, diagnostics)
  +128  framebuffer slot 0: tightly packed RGBA8 rows, room for 1920×1080
  +128 + 1920·1080·4   framebuffer slot 1
```

- CPU finishes frame N → writes into slot `N % 2` → atomic-increments publish counter → `Atomics.notify` → **immediately begins frame N+1**.
- **Backpressure never blocks the worker** (v3.29). Before writing slot `(N+1) % 2`, if `publish - consume >= 2`, the frame waits in the guest's own buffer queue (§13): the queued buffer is copied once a slot frees, and a game that runs out of free buffers sleeps until one is free, as it would on hardware (it waits on the queue's event before `DequeueBuffer`, §13). That is a WAITING guest thread (§7), not a waiting worker. v3.28 parked the worker in a blocking `Atomics.wait` with a 100ms timeout "so pause/shutdown messages are never starved"; it delivered none, because a timeout ends the wait, not the task (see the driver below).
- GPU waits for `publish > consume` using **`Atomics.waitAsync`**: a worker parked in blocking `Atomics.wait` cannot service `postMessage` (resize, shutdown, WebGPU device-lost). It presents the newest published slot, then **stores the publish value it read into consume** and notifies the CPU Worker's wake word. A store, not an increment (v3.29): after a skipped frame, an increment leaves consume behind the frame just shown, and the next wake presents it again.
- The rule is safe because, for the publish value P the GPU read, it reads slot `(P-1) % 2`. The CPU writes that slot again only for frame P+1, which needs `publish - consume < 2`, so consume ≥ P, which the GPU stores only after it has finished reading.

If the GPU falls behind, the newest-slot rule means it presents the latest frame and skips stale ones, which is the correct behavior for an emulator (latency beats completeness).

**As landed (v3.56).**

- **Core:** `core/gpu/framebuffer.{h,c}`. A producer calls `framebuffer_begin()`, which returns NULL while both slots are taken, writes linear RGBA8 pixels, then calls `framebuffer_publish()`. The core wakes the GPU worker itself with `memory.atomic.notify`, so publishing needs no call into JS. The header also has the consumer half, for native frontends and the tests.
- **GPU worker:** `src/presenter.ts` is the loop and the renderer module draws and frees the slot (§13, v3.71). After each frame the loop waits for the next display refresh. That skips stale frames when the guest outruns the display, and it keeps the worker's event loop running: a loop that never awaits anything pending would starve it.
- **Scaling:** the canvas takes the frame's size, and CSS (`object-fit: contain`) scales it to the window. The `resize` message is not used by this path.
- **Shell:** the opaque UI shell covers the canvas, so the GPU worker posts one `presenting` message with its first frame and the shell hides. It returns when the guest stops or halts. An in-game menu comes with the settings UI.
- **Test frame:** `emulator_publish_test_frame_ffi` publishes a diagnostic frame through the real handoff, with no guest program involved. `e2e/framebuffer.spec.ts` publishes five and checks the colours in a screenshot.
- **Guest frames (v3.64):** `vi:` is the producer (§13). When it gets NULL the frame stays in the guest's buffer queue and is tried again at the next vsync.

This blit-style handoff is the Phase 3 rendering path. From Phase 4 the GPU command ring (§13) carries real rendering; the framebuffer slots remain for the final present of software-composited surfaces.

### CPU worker driver: slices, yields, idle (v3.29)

The core never blocks and never calls into JS (§11), yet the CPU Worker has to hear the outside world: lifecycle messages, compiled batches from the Compiler Worker (§11), OPFS completions. A worker receives messages only when JS returns to its event loop, and a blocking `Atomics.wait` doesn't return there: its timeout ends the wait, not the task. So `cpu.worker.ts` drives the core in slices:

```typescript
// platform/web/workers/cpu.worker.ts (sketch)
async function drive(core: Core, control: Int32Array): Promise<void> {
  for (;;) {
    const slice = core.runSlice(SLICE_MS);  // scheduler rounds (§7) until the slice ends or nothing can run
    if (slice.kind === "idle") {
      // Waiting without blocking: the event loop stays live, so messages still arrive.
      await Atomics.waitAsync(control, WAKE_WORD_INDEX, slice.observedWake, slice.timeoutMs).value;
    } else {
      await yieldToEventLoop();             // one MessageChannel round trip
    }
    // Lifecycle messages and compiled-batch installation (§11) run here, between slices.
  }
}
```

- **Running:** `runSlice` returns after about 4ms of scheduler rounds, and the driver yields through a `MessageChannel` message to itself. Not `setTimeout`: nested timers are clamped to at least 4ms. A lifecycle message is therefore handled within one slice.
- **Idle:** when no virtual core can run before its next deadline, or the pacer holds virtual time back (§7), `runSlice` reports idle with a timeout, and the driver awaits `Atomics.waitAsync` on the control region's **wake word**. Whatever can make a guest thread runnable increments the word and notifies it: the GPU Worker after pushing a completion or consuming a frame (§13, the frame handoff above), and the CPU Worker's own message handlers, so a pause or resume takes effect at once.
- **No blocking waits in this worker.** A worker parked in `Atomics.wait` can't take a pause, a compiled module or a shutdown. The GPU Worker follows the same rule.
- §11's single-writer invariant rests on this boundary: compiled batches are installed by the driver between slices, never during one.
- Native builds call the same slice entry point from a host thread and wait on a condition variable where the web build awaits `waitAsync`.

#### As landed (v3.48, Sched-2)

- **Core side.** `emulator_run_slice_ffi(slice_ms, host_now_ms)` (`core/stubs/wasm_entry.c`) runs one `scheduler_run_slice` and returns its kind; getters return the IDLE timeout, the stop reason and the stopping thread's PC, so no struct crosses the boundary. `host_now_ms` is `performance.now()` as a double. The sketch's `observedWake` is gone: the driver reads the wake word itself, *before* each slice, so a wake that lands during a slice makes the next wait return at once.
- **Pause** is the core's: `emulator_pause` makes every slice IDLE with no timeout (a stop still wins), and `emulator_resume` restarts the pacing origin so the paused wall time is not caught up. The worker's `pause`/`resume` handlers call them and bump the wake word.
- **Control region** (`layout.h`, the 12th `Memory_Layout` field): 64 bytes of int32 words. Word 0 is the wake word. Word 1 is a heartbeat the core stores after each slice, the scheduler's virtual time in ms (wrapping): the main thread reads liveness there with no per-slice message, and the browser e2e asserts on it. The rest is reserved and zero. It is 8-byte aligned (the arena's alignment), which `Atomics` needs; the 64-byte cache-line alignment first proposed is not guaranteed by the arena and not needed.
- **Worker side.** `platform/web/src/driver.ts` is the loop, pure and injected with the core and the host, so it is unit-tested under Node. `cpu.worker.ts` starts it after a successful load and bumps the wake word after every load, pause, resume and halt. A halt ends the loop and `halted` is posted once it has; a stop posts the new lifecycle message `stopped` (reason, PC), which `main.ts` logs.
- **Slice length.** A slice is measured in virtual time, so the driver steers it toward 4 ms of wall time: 1–16 virtual ms, at most doubled or halved per slice, measured only on RUNNING slices.
- **IDLE includes paced slices that ran.** When the pacer stops a slice partway (§7), the slice reports IDLE with a short timeout even though rounds ran in it; the driver waits and goes on. This is why progress is measured by the heartbeat, not by counting RUNNING slices.
- **Engines without `Atomics.waitAsync`** (it is ES2024) poll every 4 ms instead: each poll is one cheap IDLE slice, and no guest code runs while paused. The browser e2e runs on all three engines in CI.
- **Deferred: the native host loop.** Tests call `emulator_run_slice` directly, and so does `voland-cli` (v3.59, §17): it runs in deterministic mode only, where no host clock is read and nothing outside the loop can wake the guest. The host thread and condition variable land with the first paced native frontend (windowed `run`).

---

## 7. Guest Thread Scheduling

The Switch runs games on 3 application cores. Games depend on this: threads spin on flags written by other threads, set core affinities, and assume preemption. A CPU backend that runs until the guest stops would hang on the first cross-thread spinlock. This section defines how Voland multiplexes guest threads; §8 defines the backend interface it drives.

### Model: green threads in one CPU worker

**Decision: all guest threads are green-threaded inside the single CPU Worker for Phases 2–7.** One worker per guest core (true parallelism over shared memory) is a Phase 8+ experiment, gated on profiling showing single-worker throughput is the bottleneck. The hybrid named below comes earlier (v3.51): once `wasm_jit` tier 1 works, under the same gate.

Rationale:

- Correctness first. Green threading makes the entire HLE layer single-threaded: no locks in any service, no memory-ordering bugs in kernel objects.
- Exclusive monitors (LDAXR/STLXR) become trivially correct: a per-thread monitor flag cleared on every context switch. Nothing truly runs concurrently, so no host atomics are needed for guest atomics. (The GPU worker does write guest memory; §13, v3.72.)
  **Starvation guard** — budget expiry landing between LDAXR and STLXR clears the monitor, fails the store, and restarts the sequence; repeated unlucky preemption is a livelock. Three layers: (1) **budget check events (see "Bounded execution" below) are skipped while the exclusive monitor is open**, so preemption never lands inside the window, in any backend and for any region shape (v3.28: replaces "region formation never splits an exclusive pair", which bound only the JIT and only for straight-line pairs; compare-and-swap loops branch inside the window); (2) a grace cap: once the budget is `EXCLUSIVE_GRACE_CYCLES` past exhaustion with the monitor still open, the next check event preempts anyway and clears it, so a guest that takes a monitor and never stores can't hold the scheduler. One definition serves the interpreter and the JIT (WASM_JIT.md J7.6); (3) scheduler backstop: a per-thread consecutive-STLXR-failure counter grants an uninterrupted grace window after N failures, converting pathological interleavings into bounded delay.
- Per-core workers are an **architecture fork, priced here so the Phase 8 gate is honest.** Invariants that currently hold by single-thread construction and are demolished: JIT emits real `atomic.rmw`/`cmpxchg` for guest exclusives; every kernel object, the handle table, and scheduler queues need locking; §3's arenas are single-threaded; virtual time becomes a contended counter; the GPU command ring's SPSC breaks (multi-producer nvdrv decode); the §5 borrow guarantee is voided; the hid writer's sampling-number protocol goes from decorative to load-bearing; §11's block cache and funcref table are per-worker (wasm tables cannot cross threads → per-worker instantiation of shared modules); and — hardest — **vmm page tables vs concurrent inline JIT walks**: a walker races unmap into torn PTEs, and the two-load fast path cannot afford a lock, so mutation needs a quiesce protocol or RCU-style epochs.
  **The named intermediate, designed before the full fork is ever attempted:** execution workers + one kernel worker. Guest CPU execution parallelizes; SVCs marshal to the kernel worker; **HLE stays single-threaded** (the largest demolition item avoided). Page-table mutation quiesces at the yield points that already exist — budget checks at block entry are safe points: unmap requests all execution workers exit at the next block boundary, applies, resumes. Cost: real atomics, the quiesce protocol, SVC round-trip latency. Evidence gate unchanged: profiling must show single-worker guest-CPU throughput is the bottleneck. Two other browser Switch emulators run a similar split; their reported gains and the races they hit are in [PRIOR_ART.md](PRIOR_ART.md). **Order (v3.51):** one worker until `wasm_jit` tier 1 works, then this hybrid if the gate passes. The serial scheduler stays as the default for tests and as the reference for WASM_JIT.md C8, because several workers aren't deterministic.

### Virtual cores (v3.29)

Green threading removes parallelism, not cores. Horizon schedules each core on its own: a core runs the highest-priority runnable thread assigned to it, while the other cores run theirs at the same time, whatever their priorities. A single global run queue can't express that. A priority-44 thread that spins on a flag a priority-45 thread on another core will set works on hardware. Under one global queue the spinner wins every pick, and ending its slice on YIELD changes nothing, because the next pick is the spinner again: a livelock that exists only in the emulator. v3.28 had exactly that queue, with affinity as a tie-break.

So the scheduler models the cores the title's npdm allows (cores 0–2 for retail applications), with one run queue per virtual core:

- A thread has an **ideal core** and a 64-bit **affinity mask** (`SetThreadCoreMask`), not a single hint. It is queued on its ideal core, and a core with nothing runnable may take a thread whose mask allows it.
- Each core applies Horizon's per-core rules: priority order, the yield variants of `SleepThread` (0, −1, −2), and Horizon's periodic rotation at its preemption priority. switchbrew is the reference for each, checked when the Phase 2 scheduler lands.
- `GetCurrentProcessorNumber` reports the virtual core the thread is running on.
- A thread spinning on another thread's write makes progress because the writer runs on its own core in the same round (below), not because preemption happens to favor it.

### Bounded execution

The scheduler owns the loop. The backend runs one guest thread for a bounded budget and reports why it stopped:

```c
typedef enum CPU_ExitReason {
  CPU_EXIT_CYCLES_ELAPSED, // budget consumed; thread is preempted
  CPU_EXIT_SVC,            // svc_handler ran; thread may now be blocked
  CPU_EXIT_HALT,           // guest executed a halting condition
  CPU_EXIT_BREAKPOINT,
  CPU_EXIT_FAULT,          // MMU fault or undefined instruction
} CPU_ExitReason;
```

Every backend must be able to stop when the budget expires. **Preemption happens only at check events** (v3.28): when a taken backward direct branch (target at or below its own address) or an indirect branch (BR, BLR, RET) retires with the budget exhausted, the thread stops with its PC at the branch target. Every backend counts cycles as retired guest instructions, one each.

Check events are properties of the guest program. Block and region boundaries are not: they depend on what has been compiled, and compiles finish on wall-clock time. So the interpreter and the JIT preempt at identical points whatever is compiled, which keeps runs reproducible and interpreter-vs-JIT differentials exact (§3). Every infinite path passes check events infinitely often, because a path of forward-only branches strictly increases the PC; so the budget's overshoot is bounded. For the JIT this is a per-block decrement of a local plus a test on backward edges and indirect exits (`wasm_jit` requirement 1, §10; WASM_JIT.md J7.6). YIELD, WFE and WFI also end the core's quantum early: spin-wait loops use them, and the round moves on to cores that can make progress. `run(entry_point)`-until-done does not exist in the interface.

### Scheduler

```c
// core/hle/kernel/scheduler.h (sketch; the header goes through review in Phase 2)
typedef struct Guest_Thread {
  CPU_State*  cpu_state;        // one register file per guest thread
  uint64_t    tls_gva;          // 0x200-byte TLS block; tpidrro_el0 armed once at creation (§12)
  uint32_t    priority;         // 0 (highest) .. 63, Switch convention
  int32_t     ideal_core;       // Horizon ideal core
  uint64_t    affinity_mask;    // cores it may run on (SetThreadCoreMask)
  uint32_t    current_core;     // virtual core it last ran on (GetCurrentProcessorNumber)
  Thread_Run_State run_state;   // CREATED, RUNNABLE, WAITING, SLEEPING, DEAD
  uint64_t    wake_at_vt;       // SleepThread / timeouts, in virtual time
  Wait_Object* waiting_on;      // kernel sync object, if WAITING
  // intrusive run-queue links, arena-allocated
} Guest_Thread;

void            scheduler_tick(Scheduler* sched);    // one round over the virtual cores
Scheduler_Slice scheduler_run_slice(Scheduler* sched, uint32_t slice_ms);
                                                     // §6 driver entry: ticks until the slice
                                                     // ends; reports idle + a timeout when
                                                     // nothing can run
```

`scheduler_tick` runs one **round**: each virtual core, in fixed index order, gets a quantum of `VT_QUANTUM_CYCLES`. The core runs its highest-priority runnable thread with `backend->run(thread->cpu_state, remaining)` and dispatches on the exit reason, continuing with its next runnable thread until the quantum is spent or nothing on it is runnable; it then idles for the rest of the round.

- `CYCLES_ELAPSED` → the quantum is spent. The thread stays current on its core and resumes next round; Horizon would not have switched away from it.
- `SVC` → the SVC handler already ran inside `run()`. A blocking SVC (`WaitSynchronization`, `SleepThread`, `ArbitrateLock`) left the thread WAITING or SLEEPING on a wait object or timer, so the core picks its next runnable thread. After a non-blocking SVC the thread continues.
- `FAULT` → guest crash handling. Self-modifying code never arrives as a fault: invalidation is driven by mapping changes and `IC IVAU` (§5).

Threads become RUNNABLE again when another thread signals the wait object, a virtual timer fires, or a host completion arrives (the GPU completion ring, §13). The fixed core order and quantum make the interleaving deterministic: the same inputs give the same run on every host and backend (§3, WASM_JIT.md C8).

### Virtual time

Virtual time is one 64-bit cycle count. It backs `CNTVCT_EL0`, the `time:` services, `SleepThread` and every timeout, and it schedules each periodic producer: vsync (§13), the hid writer (§12) and audio frame production (§14).

- **Rounds, not sums** (v3.29). Each round advances virtual time by the quantum, because the cores run in parallel on hardware. Inside a round, a thread reading `CNTVCT_EL0` sees the round's start plus the cycles its own core has run so far, so the cores never disagree by more than one quantum. v3.28 added every thread's consumed budget to one counter, which made guest time run up to 3× fast whenever three threads were busy.
- **Counter conversion.** Cycles are retired instructions, one each (Bounded execution, above). With `VT_CPU_HZ` = 1 020 000 000 and `VT_COUNTER_HZ` = 19 200 000 (`CNTFRQ_EL0`), counter ticks are `cycles × 8 / 425` and nanoseconds are `cycles × 50 / 51`. These are the reduced fractions, computed from the absolute cycle count, so the results are exact and monotonic and can't overflow in a session. This is "the scheduler's formula" that WASM_JIT.md J7.7 refers to; both backends call one shared C definition.
- **Open, decided in Phase 4, once titles boot:** the A57 retires more than one instruction per cycle on typical game code, so at one cycle per instruction a title that fits its frame budget on hardware can miss it in virtual time on any host. The knob is the cycles-per-instruction ratio (a faster virtual console), which vsync-locked titles tolerate. Measure it on the first titles that boot.
- **Idle skipping.** When no virtual core has a runnable thread, virtual time jumps to the earliest pending deadline: a timer, a sleep, a timeout, the next vsync or audio period. With no deadline pending, the scheduler is waiting on the host (a GPU completion, a lifecycle event) and reports idle to the driver (§6). WASM_JIT.md J17 question 6 proposed a `CPU_EXIT_YIELD` that would let a core spinning in WFE count as idle here; v3.47 decided against it for now ("As landed", below).
- **Pacing.** Virtual time is authoritative; wall-clock time only throttles it. The scheduler never lets virtual time run more than one frame (1/60 s) ahead of wall-clock time since boot or the last resume. When it would, it reports idle until that wall time, and the driver waits (§6). When emulation is slower than real time, virtual time falls behind and the guest sees a slower console: whole frames, never skipped time, and no catch-up burst afterwards. Pausing stops both clocks. Two other browser Switch emulators instead jump virtual time forward to the wall clock when they fall behind, so the game drops frames and keeps its speed ([PRIOR_ART.md](PRIOR_ART.md)). Reviewed in v3.51 and not adopted: slow motion stays the default. A capped jump may be offered as an opt-in setting if players ask for it, never in deterministic mode.
- **Deterministic mode.** Tests, voland-cli golden runs and interpreter-vs-JIT differentials turn the throttle off and keep idle skipping, so a run's result never depends on host speed (§3).
- The audio worklet consumes in wall time while the DSP produces in virtual time. §14's rate controller absorbs the difference while emulation keeps up, and underruns are reported when it doesn't.

### As landed (v3.47, Sched-1)

`core/hle/kernel/scheduler.{h,c}` implements the model above; the §6 driver landed in v3.48 (Sched-2, §6 "As landed"). The values this section left open, from Horizon's behavior (rotation period and priorities checked against Atmosphère's open-source kernel; yields are approximations, as noted):

- **Quantum:** `VT_QUANTUM_CYCLES` = 1 ms of virtual time (1 020 000 cycles). A round advances virtual time by exactly one quantum; a run's overrun past its budget (at most one loop body, §8) is charged to that core's next quantum.
- **Rotation:** every `SCHEDULER_ROTATION_ROUNDS` (10) rounds, the first runnable thread at a core's preemption priority (59 on cores 0-2, 63 on core 3) moves to the back of that priority. Below that priority, equal-priority threads do not time-slice.
- **Yields:** `SleepThread(0)` moves the thread to the back of its priority. `-1` also moves it to the first other allowed core that has no runnable thread of equal or better priority. `-2` moves it to the next allowed core in index order. Both are approximations of Horizon's suggested-thread migration, to be refined with the threading SVCs.
- **Migration:** a core with no runnable thread of its own takes the best runnable thread another core holds when that thread's mask allows it and it is not that core's first. A thread runs on at most one core per round.
- **Exit reasons (WASM_JIT.md J17 question 6, decided):** no `CPU_EXIT_YIELD`. YIELD, WFE and WFI exit as `CPU_EXIT_CYCLES_ELAPSED` with cycles left, and the scheduler ends the core's quantum either way. A distinct reason would pay off only if a core spinning in WFE counted as idle for idle skipping, which waits for evidence from a title.
- **Clock:** `cpu.h` gains `set_time_base`. Before each run the scheduler sets the state's clock to the round start plus what its core has run, or to the thread's own clock when that is later, so `CNTVCT_EL0` stays within a quantum across cores and never goes back for a thread, even when it changes core.
- **Wakes:** deadlines are checked at round starts, so a wake is never early and at most one quantum late while cores are busy; idle skipping makes it exact when nothing else runs. A woken thread's SVC results are written by a wake handler (the threading SVCs install it).
- **Host completions (v3.58):** an optional round handler runs just before deadlines are checked, at the start of a round and before a slice reports idle or skips idle time. `Emulator` installs the GPU completion ring's drain (§13). A completion therefore wakes its thread in the same round, wins over a timeout due at the same moment, and is never skipped past.
- **Outside deadlines (v3.64):** an optional deadline handler, called with the round handler's userdata, names the next moment outside work is due. Idle skipping stops there and an idle report's timeout covers it, as for a thread's own deadline. `Emulator` installs `vi_next_deadline` (the next vsync, only while a frame is queued or the guest holds the vsync event), so an idle program without a display still reports that it is waiting for the host. Such deadlines can follow one another without waking a thread, so an idle slice also ends once its budget has passed.
- **Process exit (v3.60):** `scheduler_exit_all` ends and unregisters every thread at once, in whatever state, without running the wake handler. It is safe inside the caller's own SVC: no core finds a thread once `run()` returns, and the slice stops with `SCHEDULER_STOP_ALL_EXITED`.
- **Pacing:** the driver passes its host clock into `scheduler_run_slice`, so the core reads no clock. A slice is measured in virtual time (`slice_ms` of it); the driver adjusts `slice_ms` from measured wall time (Sched-2, §6 "As landed").
- **Deviation from the sketch above:** threads are registered by pointer in a fixed table (`SCHEDULER_MAX_THREADS` = 128) and ordered within a priority by a sequence number, instead of intrusive run-queue links. With tens of threads a scan is cheap, and the order is deterministic by construction.

### CPU_State is per guest thread

A `CPU_State` is a register file plus a pointer to the shared `VMM_Context` — cheap. The backend's translation cache is shared across all `CPU_State`s of the same process (same address space, same code).

---

## 8. CPU Backend Interface

This interface is the most important abstraction in the project. Every backend implements it exactly. Nothing outside the backend code knows or cares which backend is active.

```mermaid
flowchart TB
    SCHED["Guest thread scheduler (§7)"]

    subgraph BACKENDS["CPU_Backend (vtable)"]
        NOOP["CPU_BACKEND_NOOP<br/>(default, always builds)"]
        INT["CPU_BACKEND_INTERPRETER<br/>(slow but correct)"]
        WJIT["CPU_BACKEND_WASM_JIT<br/>(primary target, web;<br/>Phase 5, §10)"]
        BAL["CPU_BACKEND_BALLISTIC<br/>(optional, desktop x86)"]
    end

    subgraph CB["Callbacks (set by emulator)"]
        SVC["CPU_SVC_Handler → HLE dispatch"]
        UND["CPU_Undefined_Handler"]
        BP["CPU_Breakpoint_Handler"]
    end

    VMM["VMM_Context (§5)<br/>shared across states"]

    SCHED -->|"run(state, budget)"| BACKENDS
    BACKENDS -->|on SVC| SVC
    BACKENDS --> VMM
```

### Header

```c
// core/cpu/cpu.h
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "common/vmm.h"

typedef struct CPU_State   CPU_State;
typedef struct CPU_Backend CPU_Backend;

// Common architectural state, embedded by every backend. Layout is fixed:
// wasm_jit's emitted code addresses it by offset (A64_State, WASM_JIT.md J5.1).
typedef struct CPU_Register_File {
  uint64_t x[31];   // X0–X30; index 31 does not exist (see get_reg note)
  uint64_t sp;
  uint64_t pc;
  uint32_t pstate;  // NZCV
} CPU_Register_File;

typedef enum CPU_ExitReason {
  CPU_EXIT_CYCLES_ELAPSED,
  CPU_EXIT_SVC,
  CPU_EXIT_HALT,
  CPU_EXIT_BREAKPOINT,
  CPU_EXIT_FAULT,
} CPU_ExitReason;

// Callbacks set by the emulator, called by the backend
typedef void (*CPU_SVC_Handler)(CPU_State* state, uint32_t swi, void* userdata);
typedef void (*CPU_Undefined_Handler)(CPU_State* state, uint32_t instruction, void* userdata);
typedef void (*CPU_Breakpoint_Handler)(CPU_State* state, uint64_t address, void* userdata);

typedef struct CPU_Backend {
  // Lifecycle. One CPU_State per guest thread; vmm is shared.
  CPU_State* (*create)(VMM_Context* vmm, void* userdata);
  void (*destroy)(CPU_State* state);

  // Execution. Runs the thread whose register file is `state` until
  // `cycle_budget` is exhausted, stopping at the next check event (§7: a
  // taken backward branch or an indirect branch). Never runs to completion.
  // (v3.29 doc fix; cpu.h's own comment changes in the WASM_JIT.md J15 review.)
  CPU_ExitReason (*run)(CPU_State* state, uint64_t cycle_budget);
  CPU_ExitReason (*step)(CPU_State* state);

  // Exit details, valid after run()/step() returns
  uint64_t (*get_fault_address)(CPU_State* state);   // CPU_EXIT_FAULT
  uint64_t (*get_cycles_consumed)(CPU_State* state); // for virtual time

  // General purpose registers X0–X30 (index 0–30).
  // Index 31 is INVALID at this interface. ARM64 encoding field 31 means
  // XZR or SP depending on instruction context; that disambiguation is
  // internal to each backend's decode. SP has dedicated accessors below.
  // Backends must debug-assert index <= 30.
  uint64_t (*get_reg)(CPU_State* state, uint8_t reg_index);
  void     (*set_reg)(CPU_State* state, uint8_t reg_index, uint64_t value);

  uint64_t (*get_pc)(CPU_State* state);
  void     (*set_pc)(CPU_State* state, uint64_t value);
  uint64_t (*get_sp)(CPU_State* state);
  void     (*set_sp)(CPU_State* state, uint64_t value);
  uint32_t (*get_pstate)(CPU_State* state);   // NZCV
  void     (*set_pstate)(CPU_State* state, uint32_t value);

  // Fast path for HLE. Every SVC reads/writes 6–10 registers; paying an
  // indirect call per register on the hottest HLE path is waste. Backends
  // embed this struct as their architectural state and return a pointer
  // that is stable for the state's lifetime. HLE reads regs->x[8] directly.
  // The accessors above remain for the debugger and tests.
  CPU_Register_File* (*get_register_file)(CPU_State* state);

  // SIMD&FP registers V0–V31 (v3.36): CPU_VECTOR_REGISTER_BYTES (16) bytes,
  // little-endian (byte 0 = bits 7:0, so Sn/Dn are the low 4/8 bytes). No
  // reserved index: V31 is a real register. Index >= 32 reads as zero and
  // its write is ignored. FPCR and FPSR stay on get_sys_reg/set_sys_reg;
  // a write keeps only the bits the Cortex-A57 implements (v3.38):
  // FPCR & 0x07F70000, FPSR & 0xF800009F (cpu/a64/fp.h).
  void (*get_vector_register)(CPU_State* state, uint8_t index, uint8_t out[16]);
  void (*set_vector_register)(CPU_State* state, uint8_t index, const uint8_t value[16]);

  uint64_t (*get_sys_reg)(CPU_State* state, uint32_t encoded_reg);
  void     (*set_sys_reg)(CPU_State* state, uint32_t encoded_reg, uint64_t value);

  // Code cache management. Called by the SMC path (§5) and module loaders.
  // Shared across all CPU_States of the same process.
  void (*invalidate_cache)(CPU_State* state, uint64_t guest_va, uint64_t size_bytes);
  void (*clear_cache)(CPU_State* state);

  void (*set_svc_handler)(CPU_State* state, CPU_SVC_Handler handler);
  void (*set_undefined_handler)(CPU_State* state, CPU_Undefined_Handler handler);
  void (*set_breakpoint_handler)(CPU_State* state, CPU_Breakpoint_Handler handler);

  const char* name;          // "noop", "interpreter", "wasm_jit", "ballistic"
  const char* version;
  bool        supports_jit;
} CPU_Backend;

extern const CPU_Backend CPU_BACKEND_NOOP;
extern const CPU_Backend CPU_BACKEND_INTERPRETER;
extern const CPU_Backend CPU_BACKEND_WASM_JIT;  // web build only; Phase 5 (§10)
extern const CPU_Backend CPU_BACKEND_BALLISTIC; // optional desktop; only if -DCPU_BACKEND=ballistic

const CPU_Backend* cpu_get_active_backend(void);
```

Changes from v2: `create` takes `VMM_Context*` instead of `(guest_ram, ram_size)` — backends never see raw guest RAM, they see the MMU. `run` is bounded and returns an exit reason. `run_until` deleted (the debugger uses breakpoints + `step`). `halt`/`is_halted` deleted (halting is an exit reason; run state lives in the scheduler). Register index 31 is documented invalid. `supports_wasm` deleted (an emitter detail, not an interface property).

### Register index reference

```c
// X0-X7: args/returns   X29: FP   X30: LR
// (X8 is NOT the syscall number on Horizon — the SVC immediate is. §12.)
#define CPU_REG_X0   0
#define CPU_REG_X29  29
#define CPU_REG_X30  30
// There is no CPU_REG_XZR / CPU_REG_SP constant at this interface.
// SP: get_sp/set_sp. XZR: not architectural state; nothing to access.
```

---

## 9. No-Op Backend

The no-op backend is the default. It builds on all platforms with zero dependencies. It maintains register state so HLE services can read and write registers, and it honors the exit-reason contract so the scheduler can be developed against it. It does not execute any ARM instructions.

**Every subsystem except actual game execution can be built and tested with the no-op backend** — the frontend, storage, worker architecture, Service Worker, scheduler, and HLE scaffolding. This decouples Voland's development from any recompiler's development entirely.

```c
// core/cpu/backends/noop/noop.c (abridged; accessor boilerplate as in v2)

typedef struct {
  uint64_t general_regs[31];
  uint64_t pc, sp;
  uint32_t pstate;
  uint8_t v[32][16];        // V0–V31 (v3.36): kept like the GPRs
  uint64_t tpidrro_el0;
  uint32_t fpcr, fpsr;      // via get/set_sys_reg; implemented bits only (v3.38)
  uint64_t fault_address;
  uint64_t cycles_consumed;
  VMM_Context* vmm;
  void* userdata;
  CPU_SVC_Handler svc_handler;
  CPU_Undefined_Handler undefined_handler;
  CPU_Breakpoint_Handler breakpoint_handler;
} NoopState;

static CPU_ExitReason noop_run(CPU_State* state, uint64_t cycle_budget) {
  NoopState* s = (NoopState*)state;
  // Pretend the budget was consumed so virtual time advances and the
  // scheduler loop is exercised end-to-end.
  s->cycles_consumed = cycle_budget;
  return CPU_EXIT_CYCLES_ELAPSED;
}

static uint64_t noop_get_reg(CPU_State* state, uint8_t index) {
  assert(index <= 30);
  return ((NoopState*)state)->general_regs[index];
}
// ... remaining accessors identical in shape to v2, minus halt/run_until
```

Tests can drive HLE by setting registers and invoking the SVC handler directly — the same path a real backend takes on an SVC exit. Since v3.36 the no-op backend also keeps V0–V31, FPCR and FPSR (the rest of a thread's context), so HLE and thread-context code see the same register state on either backend; every other system register still reads 0. Since v3.38 both backends mask FPCR and FPSR writes the same way (§8).

**FPSR's cumulative exception bits are never set (v3.38, a documented divergence).** IOC, DZC, OFC, UFC, IXC and IDC keep whatever value MSR FPSR last wrote: no FP instruction sets them, on the interpreter or (later) `wasm_jit`, so the two agree (WASM_JIT.md J7.8; J17 question 7, decided December 2026). A guest that reads them after an operation sees them clear where hardware would have set them. The soft-float library computes them anyway (`A64_FP_Env.flags`) and its tests check them, so requiring them later changes only the backends. QC, the SIMD saturation flag, is not affected.

---

## 10. JIT Backends

### Decision (v3.28)

**The web JIT is Voland's own ARM64→WASM translator, `wasm_jit`** (`core/cpu/backends/wasm_jit/`, Phase 5), specified in [`docs/WASM_JIT.md`](WASM_JIT.md). **Ballistic is an optional desktop x86 backend, consumed unmodified.** Neither is a dependency of anything except playable performance. The interpreter remains the execution path on every platform until a JIT reaches coverage.

Why the v3.27 plan ("wait for Ballistic-WASM") was retired, as observed in the Ballistic repository in October 2026:

- **The working backend does not use the IR.** Ballistic's tier-1 x86 compiler decodes ARM64 and emits x86 from per-instruction templates with a sliding-window peephole; lowering happens inside its x86 assembler. The IR in its design doc is not on any executing path, so there is no portable IR for a WASM backend to target.
- **The IR-based compiler was removed, not paused.** The tier-2/IR code was deleted upstream on 2026-06-19, with the author's note that it "will need to be rewritten regardless". What v3.27 waited on, "the IR API stabilizes", gates nothing that exists.
- **There is no WASM work upstream**, and the design-input channel this section relied on (the Pound Discord) no longer reaches the maintainer. GitHub issues on `pound-emu/ballistic` are the remaining channel.
- **Ballistic's memory interface is fast-path oriented.** Hosts describe guest regions that map linearly to host memory, and the JIT inlines direct loads against them. That is the opposite of §5's rule that every access walks the softmmu. It may be workable for an x86 integration (open question below), but it is not a shape the web path can adopt.

**Forking Ballistic was considered and rejected.** It is legally possible (both projects are GPLv2), but the IR-based Ballistic never existed as a working compiler: the emitter and tier-2 worker were a few hundred lines when removed. "Restoring" it would mean writing the IR inside someone else's codebase and carrying that divergence against an active upstream. Writing the translator against Voland's own §5, §7 and §11 contracts is less work and has no merge cost.

**The IR is the predecoded interpreter's record format.** One generated A64 decoder (Phase 2) produces fixed-size records carrying static per-form metadata: registers and flags read and written, memory access, and how the instruction ends a block. The predecoded interpreter executes the records; `wasm_jit` groups them into regions and lowers them to WASM. There is no SSA or micro-op layer, because the browser's WASM tiers (Liftoff→TurboFan, BBQ→OMG, baseline→Ion) already do register allocation, CSE, DCE, constant folding and instruction selection. What the browser cannot know is ARM semantics. So `wasm_jit`'s own optimizations are the ARM-aware ones: guest registers cached in WASM locals for a whole region, lazy NZCV, and a per-region one-entry TLB in front of the §5 walk. All three need only the per-instruction facts the records carry. Sharing the records also means the JIT can never decode differently from the interpreter. Rationale and rejected alternatives: WASM_JIT.md J3.

### Backend matrix

```mermaid
flowchart LR
    NOOP["noop<br/>(default, always builds)"]
    INT["interpreter<br/>(unblocks homebrew)"]
    PRE["predecoded interpreter<br/>(all platforms)"]
    WJIT["wasm_jit<br/>(browser JIT,<br/>primary target)"]
    BX86["ballistic-x86<br/>(optional desktop JIT,<br/>unmodified upstream)"]

    NOOP -->|"Phase 2"| INT
    INT -->|"Phase 5"| PRE
    PRE -->|"Phase 5, web"| WJIT
    PRE -.->|"when upstream coverage suffices"| BX86

    style WJIT fill:#e8f4ff,stroke:#0066cc
```

### Desktop: the WASM path is the web build, not an embedded engine

Desktop users who want `wasm_jit` run the web build in a desktop browser: `wasm_jit` emits WASM, and the browser's engine compiles it to native code. That is the supported "ARM → WASM → native" path on desktop, and it costs nothing beyond the web build itself.

**A native build (voland-cli, the Qt app) does not embed V8, JSC or any other WASM engine to run `wasm_jit` output.** Region modules import the core's shared memory and the core's `funcref` table (requirements 5 and 7). In a native build the core is native code, so neither exists. Bridging them would need function imports (banned by requirement 5) plus a per-engine shim exposing the native linear-memory mapping as a WASM memory. V8 is also a large C++ build dependency, and JSC exposes WASM only through a JS context. Embedding an engine to run the *whole* core module instead is just the web build in a different shell, with more packaging.

Native builds therefore run the predecoded interpreter, plus ballistic-x86 once its coverage suffices. A Voland-owned native emitter is not planned. Revisit in Phase 8 only if profiling shows a desktop-browser gap that matters, under the same gate as native fastmem (§5).

**Testing consequence:** `wasm_jit`'s interpreter-vs-JIT differential runs execute the core module under Node (V8, shared wasm32 memory) or the existing headless-Chrome harness, not under voland-cli. The translator itself is plain C and builds natively, so its emission tests run under ctest (WASM_JIT.md J12).

### wasm_jit requirements

These were filed against Ballistic as design input in v3.27. They are now Voland's own requirements on `wasm_jit`, refined where WASM_JIT.md settled the details, plus one new requirement (8):

1. **Bounded execution.** Emitted code decrements a cycle budget and exits when it is exhausted, at the deterministic check events of §7 (backward and indirect branches), so preemption never depends on what happens to be compiled. Required by §7.
2. **MMU-aware loads and stores.** Every emitted guest memory access performs the §5 page-table walk, behind a per-region one-entry TLB held in locals, with the walk itself in a module-local helper. `iN.load offset=0` against raw guest addresses is not a valid emission.
3. **Host-provided constants.** The page-table L1 base comes from `layout_get()`, and context field offsets and helper table indices from the core build. None are constants the translator picks. The session-specific ones are relocated when a module is assembled, so cached bodies carry none (WASM_JIT.md J5.5).
4. **Exit-code ABI, no traps for control flow.** Region functions return the next guest PC (i64), with the exit reason in the thread context's control block, the "mailbox". Exits write their reason and *return*. They never emit `unreachable`: a WASM trap unwinds through the JS boundary as a RuntimeError, which is orders of magnitude more expensive than a return, for no benefit.
5. **No function imports; two non-function imports.** Region modules import (a) the shared memory and (b) the core module's `funcref` table. Region functions have the type `(i32 ctx) → i64`: the parameter points at the guest thread's `A64_State` (register file, V registers, control block), so one translation serves every thread of the process. The table import lets the C dispatcher's `call_indirect` reach regions, and lets regions reach core C helpers the same way, all without JS (§11).
6. **Region-granularity modules**, batched: each module carries several region functions, one per region. See §11.
7. **Shared wasm32 memory type** (v3.29; memory64 through v3.28). Emitted modules import the core's shared memory with matching limits, 65535 pages (§4), or instantiation throws. Guest addresses stay `i64` in locals; only the host address the walk produces is `i32` (WASM_JIT.md J7.3).
8. **Position-independent code** (new in v3.28). Emitted code computes every guest address from a page base the dispatcher supplies and embeds no absolute GVA. Without this, §11's GVA-free content-hash cache key would serve wrong branch targets once ASLR moves code.

### Design summary

WASM_JIT.md is the specification. These are its decisions that shape the rest of this document:

- **Regions** (§11): one WASM function each, a `loop` around a `br_table` with forward edges as plain `br` and back edges through the selector. A region has multiple entries (BL return sites), is formed only for hot code, and is specialized on FPCR's mode bits.
- **Coverage is incremental.** An instruction the translator does not handle yet ends its region and is interpreted. Per-form fallback counters decide what to translate next.
- **Determinism (§7).** The interpreter and `wasm_jit` produce identical state, cycle counts and preemption points regardless of compile timing. This is what makes interpreter-vs-JIT differential testing (§3) meaningful.
- **Exact FP (§3).** NaN results are fixed up to ARM's rules. FMA is emulated exactly: baseline WASM has no fused operation, and relaxed SIMD's may not fuse. Non-default rounding modes fall back to the interpreter.
- **Invalidation (§5, §11)** follows mapping changes (a vmm observer) and guest `IC IVAU` + ISB, not write-protection.
- **Translation cache (§11, §15):** stores region function bodies keyed by content. Warm starts assemble modules from cached bodies without translating.

### Carried forward from the 2026 WASM backend draft

Voland's maintainer wrote a tier-1 WASM backend design for Ballistic (Round 4, July 2026) before upstream dropped the IR. It is Voland's own work, so it is reused directly rather than under the rule-2 constraint. Its IR coupling is gone: its input is now decoded ARM64 records, not `bal_ir_block_t`. Carried into WASM_JIT.md: the three-layer split (assembler, module builder, translator), the hot-path emission contract, all-`i64` locals with width as a property of the operation, 5-byte padded-LEB size patching, branch-free ARM division, alignment hints, the bitfield-move lowering (the draft's question Q-B), the stated locals cap, layered tests, and the bisectable landing order.

**Superseded by Voland's contracts:**

| Draft decision | Replaced by | Why |
|---|---|---|
| Guest address = linear-memory offset; `iN.load offset=0` on the guest address | Requirement 2: every access walks the §5 page table | No GVA identity exists (§1, load-bearing decision 2) |
| Fixed `BAL_REGFILE_BASE` above a 4GB guest window | Requirement 3: context offsets from the core build, layout from `layout_get()` | Collision avoidance is the layout's job (§4) |
| One module per block | Requirement 6: batched region modules | One `WebAssembly.compile` per block, plus a JS bounce per inter-block jump |
| Signature `() → ()`, next PC stored to a slot | Requirements 4 and 5: `(i32 ctx) → i64` returns the next PC | The draft's objection, that cap-terminated blocks fall off the end with an empty stack, goes away: every region exit goes through one epilogue that returns the PC |
| `OPCODE_TRAP` → store reason, `unreachable` (draft Q-A: not resumable) | Requirement 4: write the mailbox, then `return` | Return-based exits make every fault resumable without a function import. The cost, writing back cached registers on a fault exit, is paid once, in a shared epilogue, and faults are precise (WASM_JIT.md J7.3). |
| Memory-only import | Requirement 5: memory **and** the core's `funcref` table | `call_indirect` between dispatcher, regions and helpers without JS |
| Compiler *Shared* Worker | Dedicated Compiler Worker (§11) | SharedWorkers are a separate agent cluster and cannot hand Modules back |
| Cache key `(guest_address, ir_build_id)` | Content-hash key over position-independent bodies (§11) | GVAs are unstable under ASLR and title updates |

### Engine features beyond baseline WASM

Summary; details and status are in WASM_JIT.md J11. The baseline is wasm32 with threads (shared memory and atomics), SIMD128 and bulk memory, which every browser Voland supports ships, Safari included (§16 browser table). memory64 is not part of it (§4).

- **Branch hinting** is adopted in tier 1. Engines without support ignore the section, so it has no cache-key impact.
- **Wide arithmetic** is feature-detected at boot for SMULH/UMULH and the carry and overflow flags, and its bit joins the §11 cache key.
- **Relaxed SIMD** is excluded for anything ARM defines exactly: `relaxed_madd` may or may not fuse, depending on the host.
- **Tail calls** (WASM 3.0) are not used in tier 1. They are the mechanism for tier-2 linking between regions.
- **JSPI** is not needed: nothing blocks inside WASM (§7).
- The **JIT interface proposal** is a watch item.
- **Compilation hints** (`metadata.code.compilation_priority`) are a watch item too: they would mark region functions for early optimization. V8 has them as experimental, off by default (WASM_JIT.md J11). With or without them, regions reach the engine's optimizing tier through real execution only. Running them on synthetic input to warm the engine up is rejected, because a region writes the running guest's memory (WASM_JIT.md J13, J18).

### Ideas inherited from Ballistic

Ideas only. Hard rule 2 applies to Ballistic exactly as to any emulator: read for behavior, reimplement, never copy. Inherited:

- **Differential fuzzing against Unicorn.** Random ARM64 instructions run through Voland's interpreter and through Unicorn from the same pre-state, and the post-states are compared. This is a native-only test harness that is never shipped (Unicorn is GPLv2). It checks the Phase 2 interpreter, and through it the decoder that `wasm_jit` shares. It generates vectors in the same encoding / pre-state / post-state form as the hand-written instruction tests. *Landed, v3.35:* `tests/a64_unicorn_fuzz.c`, built only with `-DVOLAND_UNICORN_FUZZ=ON` (off by default, so CI's default jobs neither need nor link Unicorn; the option wants libunicorn 2.0.1 or newer and Python 3). It draws instruction words from the same `forms/*.forms` tables the decoder is generated from (`tools/a64gen/fuzz_patterns.py` turns them into patterns at build time): fixed bits kept, fields randomised with a bias toward boundary values, register aliasing and pointers into the mapped windows. Each word runs once from one randomised pre-state (X0-X30, SP, NZCV, the thread pointers, the code and data windows) through `CPU_BACKEND_INTERPRETER` and through Unicorn (Cortex-A57 model), and exit class, PC, registers, SP, NZCV and memory are compared. A divergence is shrunk toward the vector-test baseline and printed as an `a64_vectors.inc` entry. A family the harness does not model (FP/SIMD and the Crypto Extension once they decode) is skipped and listed, never compared on incomplete state. The comparison is constrained where Unicorn is not the right oracle: it runs at EL1 and Voland at EL0, so MRS and MSR are limited to NZCV, TPIDR_EL0 and TPIDRRO_EL0, SYS to DC ZVA/CVAC/CVAU/CIVAC and IC IVAU, and WFE/WFI (which halt Unicorn) are not generated; CONSTRAINED UNPREDICTABLE encodings (a load pair with `Rt == Rt2`, writeback with the base equal to a transfer register) are not generated; memory is not compared after an abort, where the architecture leaves a partly completed store unknown; and a faulting DC ZVA is accepted with Unicorn's PC one instruction late, a Unicorn defect (Voland's PC is checked against the architecture). The exclusive family adds three things. A store-exclusive whose status register is also a transfer register or the base, and a load-exclusive pair with `Rt == Rt2`, are CONSTRAINED UNPREDICTABLE and not generated. Both sides run a CLREX before every iteration, because Unicorn and Voland's `step()` both keep the monitor between instructions (so every store-exclusive faces a closed monitor, and the monitor itself is tested in `interpreter_test.c`). And three Unicorn (QEMU 5.0) differences are accepted, each only in its exact shape: QEMU checks its monitor before alignment, so a misaligned store-exclusive fails quietly where the Arm ARM (`AArch64.ExclusiveMonitorsPass`) and Voland fault first; it performs a misaligned LDAR or STLR, which the architecture faults on; and it marks a closed monitor with the address -1, so a byte store-exclusive to -1 looks armed and faults where Voland fails the store. Findings of the first campaign (seeds 1-7, about 18 million instructions over the 233 modelled forms): no divergence in the decoder or the interpreter once those constraints applied. Injected faults in the interpreter (a wrong UDIV edge case, a wrong STP element) were each caught within the first ten thousand iterations. Findings of the exclusives campaign (seeds 1-4, about 300 thousand instructions each over the 266 comparable forms): no Voland defect; the three Unicorn differences above were the only divergences, plus two harness bugs of ours (the monitor carried over between iterations on each side). Injected faults in the pair alignment mask and the failure status were caught within the first sixty thousand iterations; address matching and the LDAR/STLR alignment fault are out of the fuzzer's reach and are covered, and mutation-tested, in `interpreter_test.c`. The data window is mostly zero, so loaded values are weakly checked here; the vectors check them. *v3.36, FP-1:* the pre-state adds V0–V31 (random, a quarter with a zero upper half), FPCR (within the A57 mode bits AHP, DN, FZ, RMode) and FPSR (cumulative flags and QC), all compared after every instruction; Unicorn needs CPACR_EL1.FPEN set to "no trap" first, since it runs at EL1. MRS FPCR/FPSR are generated; MSR FPCR/FPSR are not, because QEMU stores FPCR's trap-enable bits where the Cortex-A57 has them RAZ/WI (a random write would compare two behaviours that both differ from the hardware). A SIMD&FP load pair with `Vt == Vt2` is CONSTRAINED UNPREDICTABLE and not generated. One Unicorn difference is accepted: after a faulting SIMD&FP load, Vt and Vt2 are not compared, because the Arm ARM leaves a faulting load's destination registers UNKNOWN; QEMU fills an FP pair element by element into the register file, so a fault on the second element has already written Vt, where Voland is precise (asserted in `interpreter_test.c`). Findings (seeds 1-8, about a million instructions each over 347 of 349 forms, WFE/WFI excepted): no divergence in Voland beyond that one. Planted faults (no upper-byte zeroing, FMOV to Vd.D[1] landing in the lower half, a Q register offset scaled by 8, a pair store taking both elements from Vt) were each caught within the first 1,700 iterations. *v3.38 (FP-2):* the FP arithmetic families are modelled, so all forms but WFE/WFI are compared. V registers are seeded with FP edge values (zeros, infinities, both kinds of NaN, denormals, the extremes, values near 1, and short fractions whose sums round exactly halfway), FPCR with random RMode, FZ, DN and AHP, and MSR FPCR/FPSR are generated. Two differences are by design and compared accordingly: FPSR's cumulative bits are compared only after MSR FPSR and must otherwise keep their old value on Voland (QEMU sets them; §9), and FPCR/FPSR bits the A57 does not implement are masked off QEMU's side (QEMU stores the FPCR trap enables, which read as zero on the A57). Every FP result, NaN payload and NZCV was otherwise identical to QEMU's soft-float: seeds 1-8, a million instructions each, 403 of 405 forms, no divergence. Planted bugs in rounding ties, NaN order, FZ output flushing and FNMUL were each caught within 35,000 instructions. *v3.39 (FP-3):* the conversion families are modelled. The seeds add half-precision edges in the low 16 bits of V registers (0x7FFF is 131008 under AHP), exact quarters (ties for FRINT* and FCVT*), the integer range limits 2^31, 2^32, 2^63 and 2^64 with a neighbour on each side, the binary32 and binary16 range edges as doubles, and general registers holding integers that SCVTF/UCVTF round exactly halfway. Findings (seeds 1-8, a million instructions each, 487 of 489 forms): no divergence, half precision and AHP included; QEMU 5.0 flushes no half-precision result under FZ, as Armv8.0 says. Planted bugs (ties-away rounded to even, AHP ignored, a NaN payload not truncated, a W result not zero-extended, FRINTX/FRINTI ignoring FPCR, no saturation, an unsigned conversion letting negatives through, signedness ignored by SCVTF, FZ flushing half) were each caught, the NaN payload last, at about 79,000 instructions. *v3.40 (SIMD-1):* the Advanced SIMD integer families are modelled. Half the V registers are seeded with integer lane edges (0, 1, -1, the signed limits and their neighbours, small shift counts) at a random lane width, and some equal their neighbour so compares see equal lanes. Findings (seeds 1-8, a million instructions each, 734 of 736 forms): no divergence; QEMU 5.0 agrees with the Arm ARM on every SIMD-1 form, so no difference is tolerated. Planted bugs (SRHADD without rounding, a large SSHL count not giving zero, SADDLV without sign extension, ZIP halves swapped, SMOV to W keeping bits 63:32, CLS counting the sign bit, an SLI mask, a `2` narrowing form clobbering the lower half, MSL shifting in zeros, pairwise ops reading only Vn, ABS ignoring the lane sign) were each caught within 1,400 instructions. *v3.41 (SIMD-2):* the Advanced SIMD floating-point families are modelled. A third of the V registers hold FP edge values in every lane, single or double precision, in both halves (the scalar FP edges above, in each lane), so pairwise and across-lanes forms meet two NaNs in one reduction and the estimates meet denormals, infinities and negative inputs; the other two thirds keep the SIMD-1 integer lanes and the scalar FP low half. Findings (seeds 1-8, a million instructions each, 1020 of 1022 forms): no divergence. QEMU 5.0 agrees with the Arm ARM pseudocode on every SIMD-2 form, the 8-bit estimates (FRECPE, FRSQRTE, URECPE, URSQRTE), FRECPX, the inverted NaN sign of FRECPS/FRSQRTS, FCVTXN's round-to-odd and the order of the pairwise reductions included, so no difference is tolerated. Planted bugs (FMLA rounding the product first, FABD keeping a NaN's sign, FCMEQ treating unordered as equal, pairwise operands swapped, FCVTN2 clobbering the lower half, FCVTXN rounding to nearest, FMINNMV as FMINV, a by-element index ignored, DN ignored, FMULX without its infinity-times-zero case, FRECPS without the NaN sign inversion, the reciprocal estimate table off by one, FRSQRTE keeping the bottom bit, FRECPE's denormal path) were each caught, the last at about 32,500 instructions. *v3.42 (SIMD-3):* the structure loads and stores are modelled; their random bases reach the window edges, so about a fifth of all iterations now end in a fault. One Unicorn difference is accepted, the same as FP-1's: QEMU performs a structure load element by element into the register file, so a fault part-way has already written some registers of the list, which the Arm ARM leaves UNKNOWN after a faulting load; after a faulting structure load no register of its list is compared (`vec_is_unknown_after_fault`), and Voland's precise behaviour is asserted in `interpreter_test.c`. That was the only divergence the first run showed. Findings (seeds 1-8, a million instructions each, 1296 of 1298 forms): no divergence. Planted bugs (LD1 of several registers ignoring the repeat, LDn not interleaved, the element size ignored, a list not wrapping past V31, a Q = 0 load keeping bits 127:64, a lane load zeroing the other lanes, the lane index ignored, lane stores in reverse order, replicate filling one lane, replicate with Q = 0 filling the upper half, post-index by register using the immediate, writeback before the access, the H lane index bits swapped, LD3 and LD1 of three registers swapped) were each caught within 1,250 instructions. For SIMD-4 the fuzzer models the saturating, long/wide/narrow, by-element, scalar-integer and table families, seeds a quarter of the lanes with saturation edges (signed minimums, shift counts, table indices just in and out of range) and compares FPSR.QC; seeds 1–8 at about 1M instructions each over 1,626 of 1,628 forms found no divergence and no Unicorn difference to tolerate, and 19 planted bugs (QC never set, wrong clamps, missed 64-bit overflow, rounding dropped, `2` forms on the wrong half, by-element index errors, TBL range and wrap) were each caught within 4,750 instructions. For the Cryptographic Extension and CRC32 (v3.45) the fuzzer models the four families and PMULL of 64-bit elements, which Unicorn's Cortex-A57 model implements; random V and general registers cover them without special seeding. Seeds 1–8 at about 1M instructions each over 1,663 of 1,665 forms found no divergence and no Unicorn difference to tolerate, and 16 planted bugs (ShiftRows direction, a MixColumns coefficient, one S-box or inverse S-box entry, SHA rotate amounts and operand halves, the PMULL high half, the CRC32C polynomial, the CRC width, bits 63:32 of the CRC result, SHA1H's upper bytes) were each caught within 10,000 instructions, most within 1,700.
- **A generated A64 decoder.** Voland writes its own generator, not Ballistic's tables. It lands with the Phase 2 interpreter and emits the record format `wasm_jit` consumes (WASM_JIT.md J3). *Deviation, v3.34:* the generator reads a Voland-authored encoding table (`core/cpu/a64/forms/*.forms`, one form per line in the style of ARM's encoding diagrams), not ARM's machine-readable XML. The table is the project's own text, so no ARM data and no license question enters the tree (WASM_JIT.md J17 question 2). Its correctness is not taken on trust: the decoder is checked against LLVM's assembler and disassembler as an independent oracle, and the Unicorn differential fuzzer above closes the question (v3.35).
- **A cheap tier 1 with peephole rewrites during emission.** A Voland tier 2 is gated on profiling, since the browser already tiers compiled WASM.
- **Structured SSA, if a compiler IR is ever needed beyond the predecoded records.** Ballistic's IR design uses structured control flow (if/loop scopes, symmetric yields). WASM's control flow is also structured (`block`/`loop`/`if`), which fits far better than a flat basic-block IR. It stays in reserve and is not built speculatively.
- **Cache-footprint discipline for C hot paths:** hoist loads past aliasing hazards in loops, 64-byte-align shared singletons, order struct fields largest-first, and pad explicitly. This applies to the vmm walk, the scheduler, the dispatcher and the register file; `A64_State`'s control block is one cache line for this reason.
- **Behavior facts**, for example: treat `PACIASP`/`AUTIASP` as NOPs and strip X30's upper bits.

Not inherited: direct host loads against host-mapped regions (contradicts §5); mapping ARM flags onto host CPU flags (WASM has no flags register, so NZCV is lazy); recovering guest state through exception handling (contradicts requirement 4); clang-only and Lua tooling (Voland builds with GCC, Clang/emcc and MSVC, §25).

**Clean-room procedure:** `wasm_jit`'s interface headers and translation spec go through the normal header review before any implementation. Implementation works from that spec, not with Ballistic's source open alongside it.

### Ballistic-x86 (optional desktop backend)

- Consumed as the unmodified `recompiler/` submodule, against Ballistic's public `bal_*` API only: no vendored headers, no patches, no fork. Integration code lives in `core/cpu/backends/ballistic/`, which stays off-limits until the maintainer unlocks it (CLAUDE.md rule 10).
- **Open question, resolved at integration:** how Voland answers Ballistic's region-description callback. One candidate is "never describe a region": every access goes through the translate callback, which is correct but slow. The other is "describe page-granular runs that vmm guarantees stable until the next `vmm_unmap` or reprotect, with JIT-cache invalidation on change". The second needs an invalidation hook upstream does not expose yet; §5's vmm mutation observer is the Voland side of it.
- Nothing in the project depends on ballistic-x86 landing. If it never reaches coverage, desktop runs the predecoded interpreter, and the web build is the fast path on desktop too.

### Executable memory abstraction per platform

```c
// Native (Linux/macOS/Android): mmap RW → mprotect RX (W^X)
// Windows: VirtualAlloc / VirtualProtect
// WASM: no executable memory. wasm_jit assembles module bytes in the JIT
//       emission buffer (§4); cpu.worker.ts pulls each finished batch and
//       the Compiler Worker compiles it (§11, WASM_JIT.md J8.4).
```

### NEON ↔ WASM SIMD

ARM V0–V31 (128-bit) are `v128` locals in `wasm_jit`. Lane operations map to WASM SIMD only where they are bit-exact (§3), for example `vadd.i32` → `i32x4.add` and `vld1.32` → `v128.load` through the softmmu; everything else is emulated or interpreted (WASM_JIT.md J7.8). `-msimd128` remains a required core build flag (§24): without it, the C side (interpreter, helpers) loses WASM SIMD, and vertex-heavy code drops by about 4x.

---

## 11. JIT Compilation Pipeline

The mechanics below are summarized from [`docs/WASM_JIT.md`](WASM_JIT.md), which is the specification.

### Compilation unit: regions, not blocks

One `WebAssembly.Module` per basic block does not scale: thousands of instantiations, per-module baseline-compile overhead, and, worst, no block chaining, so every block exit crosses back into the dispatcher. Voland compiles **regions** (WASM_JIT.md J4):

- **Start** at a hot entry GVA; the predecoded interpreter counts block entries. Follow direct branches, including both arms of conditionals. A BL's fall-through joins the region as an extra **entry**, since control returns to it through RET; the callee is not followed.
- **Stop growing** at: an indirect branch, SVC, BRK or undefined encoding, YIELD/WFE/WFI, MSR FPCR, an instruction the translator does not cover yet (it is interpreted instead), a debugger breakpoint, or a size cap (~64KB of emitted WASM).
- **Emit each region as one function**, `(i32 ctx) → i64`. The body is a `loop` enclosing a `br_table` over the region's guest blocks, with the selector in an `i32` local. Blocks are laid out so that a forward edge is a plain `br`; only entries and back edges go through the `br_table`. Indirect branches leave the region.
- **Why one function, not one function per block:** if blocks were functions and intra-region jumps were calls, a guest loop (`A → B → A`) would grow the WASM call stack on every iteration until it overflowed, and an overflow is a trap (§10 requirement 4). Structured branches keep the stack depth constant. They also keep guest registers in WASM locals across the whole region, so the register file in linear memory is touched only at entry and exit.
- **Region exits** all go through one shared epilogue. It writes back every guest register the region writes, materializes NZCV, stores the PC and the budget, records the exit reason in the context's control block, and returns the PC (§10 requirement 4). Faults are precise: guest state is exactly as it was before the faulting instruction (WASM_JIT.md J7.3).
- **Entries and overlap:** the block cache maps each entry GVA to `(slot, block index, page base)`. Regions may overlap in guest code, and invalidation drops every region that covers an affected range.
- **Batching:** a module carries up to 16 region functions. The unit of translation and caching is the function body; the unit of compilation is the batch.
- **Memory budget** (v3.29): predecoded records, block-cache entries and the JIT emission buffer live in the core's host budget (§4), each with a cap. At a cap, the coldest blocks and regions are dropped through the invalidation path, and recompiled if they turn hot again.
- **Considered and rejected: one function per block, linked with WASM tail calls (`return_call`).** It also keeps the stack constant, but every intra-region jump would cross a function boundary. Guest registers would then have to be spilled to linear memory and reloaded per block (or passed as parameters), which gives up the main reason to form regions. Tail calls *are* the tier-2 mechanism for linking whole regions to each other (WASM_JIT.md J13), where the exit state is already in memory.

### The dispatcher

`core/cpu/dispatch.c` is C code inside the core module: the hot loop of `run()`, shared with the predecoded interpreter.

```
loop (until a non-resume exit):
  entry = block_cache_lookup(pc, fp_mode)    // GVA → (slot, block, page_base)
  if miss:
      interpret up to the next block that has a region, or an exit event
      count hotness; request a region compile when hot (once per region)
      continue
  next_pc = call_indirect(entry.slot, state) // execute the compiled region
  switch state.control.exit_reason:
      RESUME_DIRECT:   continue              // inter-region jump
      RESUME_INDIRECT: check event (§7); continue
      SVC:             invoke svc_handler; return CPU_EXIT_SVC to the scheduler
      BUDGET, YIELD:   return CPU_EXIT_CYCLES_ELAPSED
      FAULT:           return CPU_EXIT_FAULT
      ...              (full table: WASM_JIT.md J5.4)
```

How the C dispatcher reaches region code: **the core module's `funcref` table (`__indirect_function_table`) is exported, and region modules import it.** At boot the host grows the table once, by a fixed slot capacity, and fills every new slot with an "unlinked" trampoline. Growing it needs `-sALLOW_TABLE_GROWTH=1`, a §24 change that lands with `wasm_jit`. The trampoline matters because a call to an empty slot traps, so no slot is ever empty. At installation (the cold path) the host `table.set`s each region function into the slot the core reserved for it, and the block cache stores slot indices.

On Emscripten a C function pointer *is* a table index, so the dispatcher calls a region as an ordinary function pointer: one genuine in-wasm `call_indirect`, with zero JS on the dispatch hot path. Emscripten's own `addFunction` uses the same mechanism. Regions call core C helpers (page-crossing accesses, exact f64 FMA, estimate tables) the same way, through the imported table, still without function imports.

Wasm tables cannot be shared across threads, but this table never needs to be: the core instance and every region instance live in the same CPU Worker under the current single-worker design. Per-core workers (§7) would force per-worker tables and per-worker instantiation; that cost is on §7's fork price list. Instantiation itself uses the synchronous `new WebAssembly.Instance(module)`, which is legal and fast in a worker for an already-compiled module; do not add an async hop on the instantiate side. This exact shape (shared memory and table imports, cross-instance `call_indirect` and `return_call_indirect`, synchronous instantiation) was verified on V8 in October 2026, with a memory64 memory (WASM_JIT.md, status note). The wasm32 re-check, on all three engines, rides with the §25 wasm32 task.

**Block-cache single-writer invariant, stated because it is enforced by construction rather than by code:** every mutation (installation on compile-message receipt, `table.set`, cache registration, invalidation) executes on the CPU worker thread. None of it can interleave mid-`run()`, because synchronous WASM blocks the worker's event loop; messages queue until the current slice returns to the driver (§6). No locks exist because none are needed *on this design*. Any change that introduces a second mutator (per-core workers, moving instantiation elsewhere) inherits the §7 fork price.

The interpreter is the mandatory fallback while compiles are in flight (`WebAssembly.compile` is async); for hot code the gap closes after one compilation. **The hand-off is pull-based:** the core never calls into JS to request a compile. `cpu.worker.ts` pulls finished batches between slices (§6; WASM_JIT.md J8.4), which keeps `core/` platform-agnostic.

### End-to-end flow (web)

```mermaid
flowchart TD
    HOT["dispatcher: a block becomes hot<br/>(predecoded interpreter counts entries)"]
    INTERP["keep interpreting meanwhile<br/>(immediate progress)"]
    REGION["region formation over predecoded records<br/>+ hash of the region's code bytes"]
    PTCQ{"translation cache (PTC):<br/>body for this key?"}
    TRANS["wasm_jit translates<br/>→ position-independent body"]
    BATCH["module builder: batch bodies,<br/>patch relocations → bytes in the<br/>JIT emission buffer"]
    PULL["cpu.worker.ts pulls the batch between slices,<br/>copies the bytes, posts them to the Compiler Worker<br/>(dedicated: SharedWorkers are a separate<br/>agent cluster and cannot structured-clone<br/>Modules back)"]
    COMPILE["WebAssembly.compile(bytes)"]
    INST["new WebAssembly.Instance(module,<br/>{ env: { memory, table } })<br/>(imports: shared memory +<br/>core funcref table only)"]
    REG["table.set each region into its slot;<br/>the core registers entries in the block cache"]
    STORE["append new bodies to the PTC<br/>(OPFS, CPU worker)"]

    HOT --> INTERP
    HOT --> REGION --> PTCQ
    PTCQ -->|hit| BATCH
    PTCQ -->|miss| TRANS --> BATCH
    BATCH --> PULL --> COMPILE --> INST --> REG --> STORE
```

### Cache keying

**Key = `hash(each block's offset from the region's base page ‖ its code bytes) ‖ entry offsets ‖ FP mode ‖ ir_build_id ‖ backend_version ‖ engine_features`, namespaced by titleId** (WASM_JIT.md J10). It does not include the guest address: ASLR and title updates make GVAs unstable and collision-prone. The GVA lives in the in-memory block-cache *entry*, never in the persistent key.

**The key is correct only because translated code is position-independent** (§10 requirement 8). Bodies compute every guest address from a page base the dispatcher supplies, and session-specific host constants are relocated at module assembly, so a cached body is valid at any address and in any session. v3.27 assumed this property without requiring it.

`engine_features` is the bitset of feature-detected emission paths in use (§10, e.g. wide arithmetic): bytes emitted for one engine must never be served to an engine that lacks the feature. `ir_build_id` covers any translator change that alters emitted bytes for identical input; `wasm_jit` bumps it whenever its golden emission tests change.

### Persistence reality

Voland cannot persist a compiled `WebAssembly.Module`, only its bytes; Chrome removed IndexedDB module caching years ago. Consequence, stated plainly: **the PTC eliminates translation cost (ARM→WASM emission), not compile cost (`WebAssembly.compile`).** Every session pays baseline compilation of cached bytes. Baseline compile throughput is tens of MB/s of wasm, so this is acceptable. Warm sessions skip translation for every region already in the cache, and still compile each batch as its regions become hot. That is why AOT pre-translation (Phase 7) is more valuable here than it would be natively: it front-loads translation, which is the part the cache can save.

**What an engine can persist that Voland can't** (v3.32, read from source in October 2026). Chrome caches the optimized code of a module compiled by *streaming* from a URL:
- As the module tiers up, V8 offers its compiled code in chunks (`src/wasm/module-compiler.cc` at `b7d0728`).
- Blink stores it with the response, under a SHA-256 of the module bytes (`v8_wasm_response_extensions.cc`).
- The next streaming compile of the same URL and bytes starts from that code, with every function it held already optimized.

It applies only to streamed responses that Blink gives a code-cache handler. So:
- the core module, which streams (§16), can benefit;
- region batches, compiled from bytes in memory, cannot (WASM_JIT.md J17 question 10).

WebKit's streaming path has no such cache (`Source/WebCore/bindings/js/JSDOMGlobalObject.cpp`). Expect Safari to compile the core in full on every launch. Firefox is measured, not assumed (WASM_JIT.md J12). For region code, the statement above holds on every engine: the PTC saves translation, never compilation.

The same agent-cluster rule that forces the compiler to be a dedicated worker also means compiled Modules can never be shared across tabs. Cross-tab sharing exists only at the byte level, which the OPFS PTC already is; there is nothing a SharedWorker could have added here.

### Self-modifying code

Invalidation is driven by the events that architecturally signal a code change: vmm mapping changes (through a mutation observer) and guest `IC IVAU` followed by ISB. It does not write-protect translated pages (§5; WASM_JIT.md J8.5). It drops predecoded blocks and regions that overlap the range, resets their table slots to the trampoline, and lets GC reclaim any instance that no slot references any more. It runs only between region calls, so no region is invalidated while it executes.

---

## 12. HLE Service Layer

HLE intercepts Switch OS syscalls and implements them directly in the host rather than running Switch OS code. This is how all Switch emulators operate.

### Syscall dispatch flow

```mermaid
flowchart LR
    GUEST["Guest code<br/>SVC instruction"]
    BACKEND["Active CPU backend<br/>(invokes svc_handler,<br/>then exits run() with<br/>CPU_EXIT_SVC)"]
    DISPATCH["hle_on_svc()<br/>switch on SVC immediate (swi)"]

    subgraph Handlers["Syscall handlers"]
        MEM["Memory → vmm (§5)"]
        THR["Threading → scheduler (§7)"]
        IPC["IPC"]
        SYNC["Synchronisation → scheduler"]
    end

    SERVICES["Services<br/>(sm:, fsp-srv, hid:,<br/>nvdrv:, audio:, time:, ...)"]

    GUEST --> BACKEND
    BACKEND --> DISPATCH
    DISPATCH --> MEM
    DISPATCH --> THR
    DISPATCH --> IPC
    DISPATCH --> SYNC
    IPC --> SERVICES
```

Two structural rules introduced by §5 and §7:

1. **HLE memory access goes through `vmm_*`, never the CPU backend.** Reading a guest IPC buffer is `vmm_read_block` / `vmm_guest_to_host`, not backend memory poking. All guest pointers arriving in SVC arguments are virtual addresses.
2. **Blocking SVCs don't block.** `WaitSynchronization`, `SleepThread`, `ArbitrateLock` mark the current guest thread WAITING/SLEEPING on a kernel object or timer and return; the scheduler (§7) doesn't re-enqueue the thread. There is no busy-wait or host-thread block anywhere in HLE. The entire HLE layer is single-threaded and lock-free by construction under the green-threading model.

### The call surface: SVC → HIPC → CMIF

An IPC "call" a game makes to a service crosses three layers, and all three are Voland's to implement. This is the highest-volume code in the project; it needs a fixed shape, not per-service improvisation.

**Thread-local storage is the transport.** Every guest thread owns a 0x200-byte TLS block; its first 0x100 bytes are the IPC command buffer. `tpidrro_el0` points at the block. Consequences: the kernel thread code allocates TLS blocks from a TLS page allocator (guest-visible pages, mapped via vmm); `Guest_Thread` carries `tls_gva`; thread creation arms `tpidrro_el0` once, in the thread's own `CPU_State`, through the backend's sys-reg interface (v3.26). Each thread has its own register file, so a context switch changes nothing, and JIT-emitted `mrs tpidrro_el0` reads it from the per-thread state. IPC cannot be stubbed without TLS existing — it is a Phase 1 dependency, not a detail.

**HIPC (kernel transport).** `SendSyncRequest` parses the command buffer from the caller's TLS via vmm: header words, handle descriptor (send-PID flag, copy handles, move handles), buffer descriptors (X = pointer, A = send, B = receive, C = receive-list), then the aligned data payload. Buffer descriptors carry guest VAs + sizes; handlers access them **only** through `vmm_guest_to_host(gva, size, perms)` — a descriptor is untrusted input, never a raw pointer.

**CMIF (service protocol).** Inside the HIPC payload: `SFCI` magic + command ID inbound, `SFCO` + Result outbound. Sessions can be converted to **domains** — multiple service objects multiplexed over one session, requests addressed by object ID. Games use domains heavily; a session/domain split that arrives "later" arrives as a rewrite. Domains exist from day one, even while most services are stubs.

*As landed (v3.54, Phase 2 "Basic IPC routing").* `ipc.{h,c}` parses everything libnx's request builder produces except exchange (W) buffers: Request and Control messages with or without a context, X, A and B descriptors, the indexed C receive list, copy handles, and the domain header. Responses carry a payload, copy and move handles, out objects and out pointers. A message past the end of the command buffer, a move handle in a request or an invalid buffer mode fails the SVC with InvalidCombination, as the kernel does, and a copy handle that is not open fails it with InvalidHandle. The pid a handler sees is the process's own (`PROCESS_GUEST_PROCESS_ID`, `0x51`), never the guest's bytes.
- **Domains.** `ConvertCurrentObjectToDomain` puts the session's object in a domain. After that, out objects are ids on the same session instead of new handles, and an object's Close drops only that object. A clone of the session is on the *same* domain, because libnx's `fs` uses one session's ids on its clones. A domain therefore belongs to all its sessions, not to one, and its objects go with the last of them. Ids come from one pool of 4096 entries per process and are reused last-in first-out, as on Horizon.
- **Control commands.** `ConvertCurrentObjectToDomain`, `CopyFromCurrentDomain`, `CloneCurrentObject`, `CloneCurrentObjectEx` and `QueryPointerBufferSize`, whose answer each `Service_Interface` declares.
- **Object lifetime.** An interface may declare `retain` and `release`. Sessions and domains then hold references, and a response that never reaches the guest (the command failed, a table is full, the TLS write faulted) gives back every object and handle it prepared.
- **Deviations.** An unknown command, domain object or domain message type is answered with a Result and the session lives on; Horizon's servers close the session, which would hide which call was missing. Guest buffers are checked when a handler touches them, so a bad one fails the command instead of the SVC. Handlers copy through `ipc_buffer_read` and `ipc_buffer_write` (`vmm_read_block`, `vmm_write_block`) rather than borrowing with `vmm_guest_to_host`: a guest buffer's pages need not be contiguous in host memory. The `TRACE_UNIMPL_CMD` event waits for the trace buffer's writer; until then an unknown command is only logged. Not supported: W buffers, the two non-indexed receive-list modes (servers use them, clients do not), and TIPC.

**TIPC (deferred).** Firmware 12 added a second, lighter service protocol: the HIPC type field carries `16 + command id` (15 is Close) and there is no `SFCI` header. Nintendo's SDK reaches `sm:` over TIPC on 12.0+, so retail titles need it before Phase 4's first boot. libnx does not: it sends RegisterClient and GetServiceHandle over CMIF on every firmware and uses TIPC only for RegisterService, which Voland never implements (§25 Phase 1). The parser recognises TIPC and answers `NOT_IMPLEMENTED`; supporting it is a parser branch plus a second command table per TIPC-capable interface, not a redesign.

**The C service-object pattern.** The C# references use classes; Voland's shape is one struct + a sorted command table per interface:

```c
typedef struct IPC_Request  IPC_Request;   // parsed HIPC+CMIF views (buffers via vmm)
typedef struct IPC_Response IPC_Response;  // writer for SFCO + out handles/objects

typedef HLE_ServiceResult (*Service_Command_Fn)(
    Service_Object* self, IPC_Request* req, IPC_Response* res);

typedef struct Service_Command {
  uint32_t           command_id;
  Service_Command_Fn handler;
  const char*        name;      // for trace/coverage output
} Service_Command;

typedef struct Service_Interface {
  const char*            name;            // "IApplicationDisplayService"
  const Service_Command* commands;        // sorted by command_id, bsearch
  size_t                 command_count;
} Service_Interface;
```

Dozens of services × dozens of commands makes this the prime candidate for the `/new-hle-service` scaffolding command once the pattern is proven on `sm:`.

**Handle table.** Per-process, fixed-size (Horizon caps at 1024), each entry carrying a generation counter so stale handles fault instead of aliasing. Pseudo-handles `0xFFFF8000` (current thread) and `0xFFFF8001` (current process) are resolved before table lookup. All kernel objects (threads, events, sessions, shared memory, transfer memory) live behind it.

*As landed (v3.49, Thread-1).* `core/hle/kernel/handle_table.{h,c}`: 1024 entries per process (`HLE_Context.handles`), each naming a kind (thread or session so far) and a slot in that kind's storage. A handle is `(linear_id << 15) | index`; the linear id is the generation counter, 1..0x7FFF, wrapping and never 0, so the first handle is `0x8000`, the main thread's (`PROCESS_MAIN_THREAD_HANDLE`, already in X1 at entry), and a closed handle stays invalid after its index is reused. The lowest free index is used first. Pseudo-handles never resolve in the table; the SVC layer turns `0xFFFF8000` into the calling thread. IPC sessions moved onto it: `IPC_Session_Table` is now slot storage only (`ipc_session_alloc/at/free`), and SendSyncRequest reads the *calling* thread's TLS. Threads live in a fixed 128-slot `Thread_Pool` (`thread.h`, `Emulator.threads`, `HLE_Context.threads`); the main thread is adopted into slot 0 with thread id 1, and ids count up from there. A thread's slot is reclaimed only once it is DEAD, no handle names it and it is not the thread inside `run()` now; the check runs on CreateThread and CloseHandle, so closing a running thread's handle leaves it running. A thread that was never started goes with its last handle, as nothing could start it any more. The thread SVCs (`svc_thread.{h,c}`): CreateThread, StartThread, ExitThread, SleepThread, Get/SetThreadPriority, Get/SetThreadCoreMask, GetCurrentProcessorNumber, GetThreadId, and CloseHandle for every kind. Priorities are checked against the npdm's range and cores against the process's; results are libnx's `KernelError_*` values. Unload resets the scheduler, then the pool (its threads' TLS blocks and CPU states), then the handle table. *Deviations:* the pool sits behind a pointer in `HLE_Context` because `thread.h` includes `hle.h`; SetThreadCoreMask's core −1 ("don't care") takes the mask's lowest core, as the scheduler always needs a preferred core; CreateThread rejects a stack top that is not 16-byte aligned with InvalidAddress, a Voland check.

*As landed (v3.50, Thread-2).* Events and the synchronization SVCs (`svc_sync.{h,c}`; the register ABI is in that header). `event.{h,c}`: a fixed 256-slot `Event_Pool` in `HLE_Context.events`. CreateEvent (0x45) returns a writable handle in W1 and a readable one in W2, two handle kinds naming one slot; a slot is OPEN while either half has a handle, CLOSED once both are gone, and FREE again only when no thread still waits on it, so a waiter can never alias a new event in a reused slot. Events are manual-reset: SignalEvent (0x11, writable half only) wakes every waiter and stays signaled; ClearEvent (0x12) takes either half; ResetSignal (0x17) takes the readable half and fails with InvalidState if the event is not signaled. WaitSynchronization (0x18) waits on up to 64 readable events and threads (a thread is signaled once it has exited) and returns the index of the object that woke it; a timeout of 0 polls, a negative one waits forever. CancelSynchronization (0x19) wakes a thread blocked in WaitSynchronization with Cancelled, or else is remembered and makes that thread's next WaitSynchronization that would block return Cancelled instead; a signaled object or a zero timeout comes first and leaves the cancel pending. Mutexes (ArbitrateLock 0x1A, ArbitrateUnlock 0x1B) follow libnx's word protocol: the word holds the owner's handle, with `0x40000000` set while threads wait. Unlock hands the mutex to the highest-priority waiter (first come among equals), writes its handle (with the waiters bit if others still wait) and moves the other waiters behind it; with no waiter the word becomes 0. Condition variables (WaitProcessWideKeyAtomic 0x1C, SignalProcessWideKey 0x1D): waiting releases the mutex, writes 1 to the key and blocks; a timeout returns TimedOut without retaking the mutex. Signalling wakes up to the given count (≤ 0: all) in priority order: each takes its mutex if the word is 0, otherwise sets the waiters bit and queues behind the owner the word names, with no deadline. Once no thread waits on the key, the key is written 0. A blocked SVC's result is written when its thread wakes, by the scheduler's wake handler `hle_on_thread_wake`, which `Emulator` installs. Misaligned sync words fail with InvalidAddress, unmapped or read-only ones with InvalidCurrentMemory. *Deviations:* no priority inheritance; waiters are found by scanning the scheduler's threads rather than kept in per-object queues; `Wait_Object` moved to its own header, `wait_object.h`; `Guest_Thread` gains `sync_result` (the result a mutex or condition-variable wake writes) besides the proposed fields; `hle_on_thread_wake` is declared in `svc_sync.h`, not `hle.h`. Checked against the behavior of Atmosphère's open-source kernel: the key going 1 then 0, InvalidState when a signalled waiter's mutex word names no thread, the remembered cancel, and InvalidCurrentMemory for unusable mutex words. One difference is kept: a misaligned or unmapped key fails here, where the kernel aligns it down and ignores a failed write. WaitForAddress and SignalToAddress (0x34/0x35) are not implemented yet.

*As landed (v3.57), transfer memory.* CreateTransferMemory (0x15) is in `svc_memory.{h,c}`, whose header has the register ABI, the kernel's order of checks and which ranges qualify; `transfer_memory.{h,c}` is a fixed 32-slot pool in `HLE_Context.transfer_memory`, Horizon's limit for an application. The source range (heap, or a module's `.data`/`.bss`) takes the requested permission and is locked: SetHeapSize cannot shrink across it, MapMemory cannot use it as a source, and QueryMemory reports exactly that range with attribute bit 0 set. Closing the handle makes it RW again, and so does unloading the program, before the process is torn down. *Deviation:* Horizon keeps the range locked until the last reference goes, including one a service took over IPC; Voland's services hold none, so the range is free as soon as the guest closes its handle. Before a service reads or writes such memory, the object must count that service's reference. MapTransferMemory and UnmapTransferMemory (0x51/0x52) are the receiving process's half and stay unimplemented.

*As landed (v3.76), SetMemoryPermission (0x02) and SetMemoryAttribute (0x03).* In `svc_memory.{h,c}`, whose header has the order of checks and which memory qualifies. libnx makes both calls before `main` in programs linked with RELRO, and marks memory it shares with the GPU as uncached.

- **They work on the heap and on module data.** So QueryMemory now reports a module's `.data` and `.bss` as type 4 (mutable code), as Horizon does; before, all of a module was type 3.
- **"Uncached" has no effect of its own:** guest memory is coherent with the GPU here. But such a page, like one that is not RW, refuses to become transfer memory or a MapMemory source, and SetHeapSize does not shrink across it.

*As landed (v3.65), shared memory.* MapSharedMemory (0x13) and UnmapSharedMemory (0x14) are in `svc_memory.{h,c}`, whose header has the register ABI and the order of checks; `shared_memory.{h,c}` is a fixed pool of 8 objects and 16 mappings. A service creates an object (`service_handles.h`) from the shared part of guest RAM (§4), zeroed, writes it through `vmm_physical_to_host`, and hands out handles. The guest maps the whole object, with the one permission the object allows, anywhere in the ASLR region outside the heap and alias regions. QueryMemory reports the exact mapping as type Shared. *Deviations:* an object lives until the program is unloaded, since its service holds it, so closing the last handle frees nothing. A program may have 16 mappings at once; a further one is OutOfMemory. CreateSharedMemory (0x50) is for system programs and stays unimplemented. Because the guest may map into the TLS region, the TLS allocator steps over pages that are taken.

*As landed (v3.60), ExitProcess.* ExitProcess (0x07) is in `svc_thread.{h,c}`. It takes no arguments and does not return. Every thread ends, including blocked and never-started ones: no blocked SVC completes, and no register, mutex word or condition-variable key is written. All threads are dead before their exit objects are signaled, so a thread joining another is not woken. The scheduler then stops with `SCHEDULER_STOP_ALL_EXITED` (§7), the same stop as when the last thread calls ExitThread. Handles, the objects they name and guest memory stay until `emulator_unload_program`, which releases them in the order it always has; no guest code is left to see the difference, and a host can still read the program's memory. libnx's exit path calls this SVC when it was entered with a NULL context pointer (X0), which is how Voland enters an NRO. *Not confirmed by libnx or switchbrew:* both say only that the process exits, so the teardown order is Voland's own.

### Process bootstrap — what "load a game" actually does

1. Parse decrypted NCA → ExeFS. ExeFS contains **NSO** executables (`rtld`, `main`, `subsdk*`, `sdk`): per-segment **LZ4-compressed** .text/.rodata/.data plus bss. The loader tree gains `nso.{h,c}` and `nro.{h,c}` (NRO is the homebrew format — required for the Phase 2 goal, not optional). *NRO as landed (v3.46):* an NRO is one flat, uncompressed image whose file offsets are its memory offsets; there is no ExeFS, npdm or rtld, so `process_bootstrap_nro` maps it as the process's only module, enters at its first instruction, and synthesizes the process descriptor (39-bit space, 1 MiB main-thread stack, every SVC allowed). `emulator_load_program` recognises an NRO by its magic, so the web file picker needs no change. The main thread's entry state is a title's (X0 = 0, X1 = main thread handle); the hbloader environment block (argv, next-load path, service overrides) is not provided yet. LZ4 (single-file, BSD) joins the core dependency list; it is the only third-party code in `core/`.
2. `npdm` supplies address-space type, main-thread priority/core/stack size, and the kernel capability list.
3. Map NSOs at an ASLR'd base inside the 39-bit space; carve heap/alias/stack regions per the Horizon layout; vmm answers the `GetInfo` region queries from this same layout — one source of truth — and its total-memory queries report the application pool (§4).

   *GetInfo as landed (v3.52).* `svc_info.{h,c}` answers 0x29 from the `Address_Space`, `Process` and `Thread_Pool` themselves; the register ABI and the kernel's order of checks are in its header. Used memory is what the kernel charges: code, committed heap, the main thread's stack and the npdm's system resource. It is not the page allocator's high-water mark. TLS pages are not charged; the carve-out's 16 MiB of slack (§4) covers them, so total minus used can really be allocated, which libnx relies on when it sizes its heap. *Deviations:* RandomEntropy is expanded from the load call's `aslr_seed`, because the core never reads a host RNG (§3), so it is fixed until the platform passes a real seed; SystemResourceSizeUsed is 0; FreeThreadCount counts free `Thread_Pool` slots. ResourceLimit, IdleTickCount, ThreadTickCount, UserExceptionContextAddress, IsSvcPermitted, IoRegionHint and TransferMemoryHint are logged and answered `NOT_IMPLEMENTED`. *Heap clearing (v3.53):* without an hbloader environment, libnx asks for almost the whole pool as heap (3280 MiB). SetHeapSize therefore clears only recycled pages. `layout_guest_ram_fresh_base()` marks where guest RAM has never been committed and still reads as zero, and `page_allocator_allocate_tracked` reports how much of a run lies below it. Recreating the emulator in the same WebAssembly instance reuses the same heap memory, so there the mark starts past the reused part.
4. Allocate the main thread: TLS block, stack, and the Horizon entry ABI — **X0 = 0, X1 = main thread handle**, PC = rtld entry. From here the scheduler runs it like any other guest thread.

### hid: is a shared-memory service

`hid:` IPC commands mostly activate npads and hand out a **shared-memory handle** (~0x40000 bytes). Games never poll input over IPC; they read per-npad state rings (17-entry, sampling-number-stamped) directly from that memory. The emulator's real obligation is therefore a **HID shared-memory writer**: a task on a virtual-time period (§7) that transforms the §18 input region into the guest-visible HID layout — button/stick state, connection/style bits, incrementing sampling numbers. §18's seqlock region is the *host-side* transport; this writer is the *guest-side* contract. Implement the sampling-number ordering protocol for real from day one, even though green threading makes torn guest reads impossible today — under §7's per-core fork it becomes load-bearing, and retrofitting ordering into a writer games already depend on is the worst time to do it. The same shape recurs later for `time:` (clock-context shared memory).

The writer must present **N independent npads with per-controller style bits**, not just player 1 — this is the entire mechanism for same-console multiplayer (§20, surface 2). A writer that only populates the first npad silently breaks every couch co-op title. The §18 input region is already sized for 8 controllers; the obligation is that the HID layout reflects each connected controller's style (handheld / dual / single-L / single-R) and connection state independently. The writer also fills each npad's six-axis state and the touch-screen state from the input region, and drains vibration values and player LEDs into §18's output region (v3.29).

*As landed (v3.66).* `services/hid/`: `hid.{h,c}` has the commands, `npad.{h,c}` turns a pad of the input region into a controller state (pure functions), and `hid_shared_memory.{h,c}` writes the guest's layout. The controllers are sampled every 5 ms of virtual time, in the scheduler's round handler. Samples that fall due together are written under numbers of their own, at most a ring's worth. A sample is a scheduler deadline only while a program holds a style event, so an idle program still skips time.
   - A controller shows when the program has activated npads and supports both its id and its style, and the player has one connected. A player may ask for a style (§18's flags). If the program does not support it, the first supported one of Pro Controller, pair, handheld, left and right is used. Only the first slot can be handheld.
   - A single Joy-Con held sideways gets the buttons and stick of the pad turned to match, SL and SR from L and R.
   - Each vibration band of an output slot is the stronger of the controller's two motors. An unloaded program leaves every slot silent.

   *Deviations:* six-axis states stay empty, though the input region carries motion; so do the debug pad, mouse, keyboard and gesture blocks. Merging two Joy-Con and `DisconnectNpad` are accepted without effect. A style event is also signaled when it is acquired, so that a program reads the styles once. The stick axes of a sideways Joy-Con are not confirmed on hardware.

### Firmware-free policy

Voland neither requires nor accepts Nintendo firmware. Services that conventionally lean on firmware data get synthesized replacements: `pl:u` shared fonts from open-licensed fonts repackaged into the shared-font format at build time; `time:` timezone rules converted from IANA tzdb at build time; Mii database **synthesized**: procedurally generated defaults, zero Nintendo data — an empty DB makes Mii-consuming titles (Mario Kart class) misbehave, so "stub empty" (v3.2) is revised here. This is a §1.6-adjacent scope rule: contributors proposing "let the user supply firmware dumps" are redirected here — it reintroduces the distribution-and-decryption questions §1.6 exists to avoid, for data we can synthesize.

### Unimplemented-surface policy

Uniform across the project, decided once:

- **Unknown SVC:** log + `HLE_RESULT_NOT_IMPLEMENTED` in W0 (as in the dispatch table's default arm).
- **Unknown service command:** log service name + command ID, emit a `TRACE_UNIMPL_CMD` trace event, return a not-implemented Result in the CMIF response. **Never silently return success by default.**
- **Explicit stub allowlist:** where returning success is known to unblock boot (common for fire-and-forget applet/account calls), the stub is a named entry in the service's command table with a `_stub` handler — grep-able, reviewed, never implicit.
- First-hit unknown commands feed the trace buffer and, from Phase 5, the compatibility DB — "hangs at scene X" reports come with the exact missing surface attached.

### Stub upgrade map

Where the traditional desktop-emulator stub is not the ceiling. Three tiers, so the intent survives contributor turnover:

**Web-native implementations** (the browser gives these a real backing that desktop emulators lack): the **controller applet** ("Change Grip/Order" — games block on it before couch-multiplayer sessions; an HTML overlay assigning Gamepad-API pads to npad slots); `swkbd` and inline keyboard via an HTML overlay (real IME, mobile keyboards — games block on this for save names); the offline web applet by rendering RomFS HTML in a locked-down sandboxed iframe (Voland *is* a browser); `set:sys` language/region from `navigator.language` with a settings override; `caps` screenshots to an OPFS album (the §22 gallery already assumes it); `grc` 30-second video capture via `VideoEncoder` in the GPU Worker → WebM in OPFS; `psm` battery from the Battery Status API where present.

**Correctness-bearing, implement properly everywhere:** `apm` docked/handheld (games pick render targets from it — a hardcoded answer locks every title to one profile); `nifm` connectivity reported honestly (connected iff an LDN session is active or a §20 server entry is active for the running title); `mii` synthesized default database (see firmware-free policy); `account` local profiles in IndexedDB.

**Deliberately stubbed, with reasons:** `prepo` (telemetry to Nintendo — stub success forever); `bcat` (bcat payloads are Nintendo content — a server changes the operator, not the data; §1.6's data rule bans it user-hosted or not; local import of the user's own console-dumped data is the ceiling); `olsc` (the IPC service stays stubbed forever — the *feature*, cross-device save sync, is emulator infrastructure via §15's backends: the user's own Google Drive/OneDrive, or the §20 companion server); `npns` (nothing to push; the companion server's presence channel is where an npns-lite would land if a friends layer ever exists). Proposals to "fix" these get redirected here.

### Dispatch table

```c
// core/hle/hle.c
void hle_on_svc(CPU_State* cpu_state, uint32_t swi, void* userdata) {
  HLE_Context* context = (HLE_Context*)userdata;

  // Horizon ABI: the syscall ID is the SVC instruction's IMMEDIATE — the
  // `swi` value the backend already passed in. It is NOT in X8; that is the
  // Linux ARM64 convention and does not apply here. (v2/v3.1 of this doc
  // dispatched on X8. That was a bug; it would fail on the first SVC.)
  //
  // Per-SVC register ABI (switchbrew is authoritative per SVC): arguments
  // arrive in W0–W7 / X0–X7, the Result code returns in W0, additional
  // outputs in W1/X1 onward. Handlers read/write these directly through
  // the register file struct (§8), not through per-register accessors.
  CPU_Register_File* regs = context->cpu_backend->get_register_file(cpu_state);

  switch (swi) {
    // Memory
    case 0x01: hle_svc_set_heap_size(context, cpu_state);          break;
    case 0x02: hle_svc_set_memory_permission(context, cpu_state);  break;
    case 0x03: hle_svc_set_memory_attribute(context, cpu_state);   break;
    case 0x04: hle_svc_map_memory(context, cpu_state);             break;
    case 0x05: hle_svc_unmap_memory(context, cpu_state);           break;
    case 0x06: hle_svc_query_memory(context, cpu_state);           break;
    // Threading
    case 0x07: hle_svc_exit_process(context, cpu_state);           break;
    case 0x08: hle_svc_create_thread(context, cpu_state);          break;
    case 0x09: hle_svc_start_thread(context, cpu_state);           break;
    case 0x0A: hle_svc_exit_thread(context, cpu_state);            break;
    case 0x0B: hle_svc_sleep_thread(context, cpu_state);           break;
    case 0x0C: hle_svc_get_thread_priority(context, cpu_state);    break;
    // Synchronisation
    case 0x18: hle_svc_wait_synchronization(context, cpu_state);   break;
    case 0x19: hle_svc_cancel_synchronization(context, cpu_state); break;
    case 0x1A: hle_svc_arbitrate_lock(context, cpu_state);         break;
    case 0x1B: hle_svc_arbitrate_unlock(context, cpu_state);       break;
    case 0x1C: hle_svc_wait_process_wide_key_atomic(context, cpu_state); break; // condvar wait
    case 0x1D: hle_svc_signal_process_wide_key(context, cpu_state);      break; // condvar signal
    // Events / shared memory (games touch these before first frame)
    case 0x11: hle_svc_signal_event(context, cpu_state);           break;
    case 0x12: hle_svc_clear_event(context, cpu_state);            break;
    case 0x13: hle_svc_map_shared_memory(context, cpu_state);      break;
    case 0x14: hle_svc_unmap_shared_memory(context, cpu_state);    break;
    case 0x15: hle_svc_create_transfer_memory(context, cpu_state); break;
    // IPC
    case 0x1F: hle_svc_connect_to_named_port(context, cpu_state);  break;
    case 0x21: hle_svc_send_sync_request(context, cpu_state);      break;
    // Handles / Info (CloseHandle is 0x16; 0x26 is Break - libnx svc.s)
    case 0x16: hle_svc_close_handle(context, cpu_state);           break;
    case 0x29: hle_svc_get_info(context, cpu_state);               break;

    default:
      log_warn("[HLE] Unimplemented SVC 0x%02X at PC 0x%016llX", swi, regs->pc);
      trace_emit(TRACE_UNIMPL_SVC, /*thread*/ 0, swi, 0); // feeds coverage (§12 policy)
      regs->x[0] = HLE_RESULT_NOT_IMPLEMENTED;
      break;
  }
}
```

The table above is the boot-critical core, not an enumeration. Two entries are easy to underestimate: **0x1C/0x1D are the condition-variable SVCs** — every nnsdk mutex and condvar is built on them plus the address arbiters (0x1A/0x1B), so no threaded game code runs without them — and `GetInfo` (0x29) is fired dozens of times at boot to discover the address-space layout (alias/heap/ASLR/stack region base+size, total/used memory, among others); the memory HLE must answer the full region-query set from vmm's layout, not stub it.

### HLE result type

```c
#define HLE_RESULT_SUCCESS               0x00000000
#define HLE_RESULT_NOT_IMPLEMENTED       0x4201  // KernelError_NotImplemented=33
#define HLE_RESULT_INVALID_HANDLE        0xE401  // InvalidHandle=114
#define HLE_RESULT_INVALID_POINTER       0xCC01  // InvalidAddress=102
#define HLE_RESULT_OUT_OF_MEMORY         0xD001  // OutOfMemory=104
#define HLE_RESULT_NOT_FOUND             0xF201  // NotFound=121
#define HLE_RESULT_ALREADY_EXISTS        0xF401  // AlreadyExists=122
#define HLE_RESULT_INVALID_SIZE          0xCA01  // InvalidSize=101
#define HLE_RESULT_INVALID_MEMORY_STATE  0xD401  // InvalidMemoryState=106
#define HLE_RESULT_INVALID_MEMORY_RANGE  0xDC01  // InvalidMemoryRange=110
#define HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION 0xD801 // InvalidMemoryPermissions=108
#define HLE_RESULT_OUT_OF_SESSIONS       0x0E01  // OutOfSessions=7
#define HLE_RESULT_OUT_OF_RANGE          0xEE01  // OutOfRange=119
#define HLE_RESULT_CONNECTION_CLOSED     0xF601  // ConnectionClosed=123

// Horizon Result encoding: (description << 9) | module. Module 1 is the
// kernel — the constants above are genuine kernel results, e.g.
// 0xE401 = (114 << 9) | 1. Service-specific results use their own module.
#define HLE_MAKE_RESULT(module, description) \
  ((uint32_t)(((description) << 9) | ((module) & 0x1FF)))
```

**Deviation, memory SVCs (§25 checkbox 5):** `HLE_RESULT_OUT_OF_MEMORY` was `0x1A01` from v3.0 through the Phase 0 stub — a value with no corresponding `KernelError_*` entry — because nothing had ever actually returned it to a guest register. The memory SVCs (SetHeapSize/SetMemory*/MapMemory/UnmapMemory/QueryMemory, `core/hle/kernel/svc_memory.{h,c}`) are the first code to do so, so it was corrected against libnx's `result.h` (`KernelError_OutOfMemory=104`) in the same change, along with three new constants those SVCs need. Two further simplifications are documented in `svc_memory.h` itself rather than repeated here: `UnmapMemory` requires an exact match against a recorded `MapMemory` call (no partial unmap — real Horizon allows it, but the only real-world caller, libnx's `threadCreate`/`threadClose`, always unmaps the exact range it mapped); and `QueryMemory`'s `MemoryInfo.type`/`attr` model only the subset of Horizon's ~30 memory types reachable by a Phase 1 title (code/heap/stack/TLS/unmapped) rather than the full enum, since the rest describe kernel objects (mapped transfer memory, IPC buffers, module code) no SVC before Phase 5+ can create. Since v3.57 `attr` bit 0 is set on a transfer memory source.

**Deviation, IPC SVCs (§25 Phase 1 "Minimal IPC + sm: stub", v3.30):** three more constants had never reached a guest and were wrong in the same way — `NOT_IMPLEMENTED` was `0xF601` (that is ConnectionClosed, description 123), `NOT_FOUND` `0xE002` and `ALREADY_EXISTS` `0xFA02` (both module 2, FS). The IPC SVCs return them, so all three were corrected against libnx's `result.h`. `NOT_FOUND` matters beyond correctness: libnx's `smInitialize` retries `ConnectToNamedPort("sm:")` for as long as it returns exactly the kernel's NotFound. The dispatch table above also had CloseHandle at `0x26` (Break); it is `0x16`.

### Services implementation priority

Games will not boot past the first frame without these, in order:

1. **`sm:`** — all other services connect through this
2. **Memory SVCs** — SetHeapSize, SetMemoryPermission, SetMemoryAttribute, QueryMemory, MapMemory, UnmapMemory (thin layer over vmm)
3. **IPC** — ConnectToNamedPort, SendSyncRequest
4. **Threading + sync** — CreateThread, StartThread, SleepThread, WaitSynchronization (thin layer over scheduler)
5. **`fsp-srv`** — filesystem, RomFS, save data (pre-decrypted NCA per §1.6)

   *As landed (v3.66).* `services/fsp/`: `fsp-srv` opens the program's own RomFS (`OpenDataStorageByCurrentProcess`) as an `IStorage`, read from the file the program was loaded from: the RomFS section of an NCA, or the asset section of an NRO (`nro_open_romfs`). The platform therefore keeps that file readable until the program is unloaded (§15). An NCA whose RomFS section is still encrypted fails to load, with §1.6's explanation. A malformed NRO asset section, or an NCA section layout the loader does not support, costs the program its RomFS, with a warning. Deviations:
   - There is no save data, other title's data or patch data yet. Each answers with the error a console gives when it is absent. The SD card is below.
   - A read takes no virtual time, and it is synchronous: the handler reads the host file in 64 KiB steps.

   *As landed (v3.88), the SD card.* `OpenSdCardFileSystem` gives an `IFileSystem` over `memory_fs`, a filesystem in the core's memory: 32 MiB in blocks of 16 KiB, 1024 files and directories, 64 of them open. Programs keep their settings there, and some stop at startup without one.
   - **It lasts as long as the program.** Every load starts with an empty card, and nothing of it reaches the host. So runs stay repeatable. Files that outlive a run come with save data (§25 Phase 6).
   - **Names** are found in any case (ASCII only), as on FAT and exFAT. A file is open for reading many times or for writing once, and what is open cannot be deleted or renamed. Both are from documentation and other implementations' behavior, not measured on a console.
   - **Deviations:** time stamps are answered as not valid; QueryEntry and OperateRange are NotImplemented; new bytes of a file are 0, which a console does not promise; nothing takes virtual time.
6. **`nvdrv:`** — ioctl surface (/dev/nvmap, /dev/nvhost-as-gpu, /dev/nvhost-gpu, /dev/nvhost-ctrl, /dev/nvhost-nvdec, /dev/nvhost-vic), GPFIFO submission → GPU command ring, syncpoints, video decode (§13)

   *As landed (v3.58, a stub: nothing is drawn).* `services/nvdrv/`, registered with `sm:` as `nvdrv`, `nvdrv:a`, `nvdrv:s` and `nvdrv:t` over one state. Commands Open, Ioctl, Ioctl2, Ioctl3, Close, Initialize and QueryEvent, plus three allowlisted stubs (SetAruid, SetAruidWithoutCheck, SetGraphicsFirmwareMemoryMarginEnabled). Every command succeeds as CMIF and carries the driver's own error in its payload; an unknown ioctl is NotImplemented, logged. Ioctls are matched on group and number alone, because clients disagree on the direction bits, and the argument is copied back even when the ioctl fails, because event waits return their id along with a timeout.
   - `/dev/nvmap`: 4096 reference-counted objects over memory the guest supplies. An id and a handle are the same number, since there is one process.
   - `/dev/nvhost-ctrl`: syncpoint reads, the CPU increment, and 64 event slots (§13).
   - `/dev/nvhost-ctrl-gpu`: the Tegra X1's constants, and a GPU clock on virtual time.
   - `/dev/nvhost-as-gpu`: reservations and mappings, which `core/gpu/memory/gmmu` translates (v3.70). Memory kinds are accepted, also for part of a mapping (MODIFY), and not kept (v3.76): Voland compresses nothing and takes the tiling from the registers, so no kind would change a byte.
   - `/dev/nvhost-gpu`: channels. A submission is queued, and decoded from the next scheduler round on (v3.70, §13).
   - `/dev/nvhost-nvdec` and `/dev/nvhost-vic` (v3.62): one implementation for both. A submission completes at once and nothing is decoded (§13 "Video decode").

   *Deviations:* SYNCPT_WAIT and SYNCPT_WAITEX block on hardware; a handler may not (§7), so an unreached fence is an immediate Timeout, logged. Changing the kind of part of a mapping is NotSupported. Mapped memory is not marked DeviceShared. Default GPU address ranges are Voland's own, and the guest reads them through GET_VA_REGIONS. The two references disagree on ALLOC_AS_EX's field order, so whichever field holds a valid page size is taken. *Transfer memory:* Initialize checks only that the handle `nvInitialize` passes is open. It keeps no reference and never touches the memory, so closing the handle unlocks the range (§12 "Handle table"). Not yet tried with a real libnx program.
7. **`vi:` + buffer queue (nvnflinger)** — the present path. Games render via nvdrv but *present* via the vi display service and `IHOSBinderDriver`: an Android-style BufferQueue spoken in parcels (dequeue/queue buffer, vsync event). Without this there are no pixels (§13)

   *As landed (v3.64).* `services/vi/`: `vi:u` with `IApplicationDisplayService` and `IHOSBinderDriver`, over up to four layers, each with its own buffer queue. `vi:s` and `vi:m` are for system programs and are not registered; libnx asks for them first and falls back to `vi:u`. One display, `Default`, 1280x720. Implemented: the display, its resolution and its vsync event; stray layers, which a program creates itself; managed layers, which the applet service will create through `vi_create_managed_layer`; the native-window parcel; and the transactions libnx sends (connect, disconnect, set a preallocated buffer, dequeue, request, queue, cancel, query). A buffer in a slot holds a reference on its nvmap object. How a frame gets from there to the screen is in §13. Deviations:
   - A `DequeueBuffer` that may wait, with no buffer free, answers `WOULD_BLOCK` at once, because an IPC reply cannot be deferred yet. libnx waits on the queue's event first, which is signaled exactly while a dequeue would succeed, so its thread sleeps in the scheduler. The first refused one on a layer is logged.
   - `SetLayerScalingMode` is accepted and ignored: a frame is always scaled to fit. `AdjustRefcount` checks the binder id only. `OpenLayer` does not check the applet resource user id, since there is one process.
   - `SetPreallocatedBuffer` and `CancelBuffer` have empty replies, so a refused one is only logged.
8. **`appletOE` / `appletAE`** — lifecycle

   *As landed (v3.65).* `appletOE` with its proxy, `ICommonStateGetter`, `ISelfController`, `IWindowController` and `IApplicationFunctions` (`services/applet/`), plus the two services libnx opens before it: `set:sys` (`services/set/`), which answers the firmware version only, and `apm` (`services/apm/`). `appletAE` is for library and system applets and is not registered. A program is one application, in focus from the start, handheld, at 1280x720. It finds one `FocusStateChanged` message waiting, and the message event is signaled exactly while a message is queued. `CreateManagedDisplayLayer` gives it a layer of item 7. `Exit` ends every thread, as ExitProcess does; libnx sends it for an application and then sleeps. `applet_request_exit` queues an exit request for the host; nothing calls it yet. Deviations:
   - The firmware version is a constant, 18.1.0, for every program, with a synthesized hash and title. libnx picks its commands by it, so it may only change together with the services that see the difference (`set_sys.h` lists them).
   - `apm` remembers a configuration per mode and does nothing with it: virtual time has one speed. The mode is always Normal until the docked toggle of the stub upgrade map.
   - Notification switches, screenshots, idle detection, auto sleep and CPU boost are accepted without effect.
   - The audio, display, library applet and debug interfaces open, but every command on them is NotImplemented, logged.
9. **`hid:`** — shared-memory writer + npad activation (see "hid: is a shared-memory service" above, which also says what landed in v3.66)
10. **`audio:`** — `audout:u` (plain playback), then `audren:u` (IAudioDevice, IAudioRenderer)

    *As landed (v3.81).* `services/audio/audout.{h,c}`: `audout:u` with `IAudioOut`, all commands, up to four outputs of 32 buffers each. 48 kHz 16-bit samples in 1, 2 or 6 channels, mixed to stereo. Samples are read through `vmm` in the 5 ms tick that plays them (§14), and a buffer is released, with its event, at the end of the tick that plays its last sample. Deviations:
    - Samples that cannot be read are silence, logged once.
    - Stop releases every queued buffer. The console's own behavior is not confirmed; this one never leaves a program waiting.
    - `audout:a` and `audout:d` went away with 11.0.0 and are not registered.

    *As landed (v3.82).* `services/audio/audren.{h,c}`: `audren:u` with `IAudioRenderer` and `IAudioDevice`, for clients of revisions 1 to 4 (libnx uses 4). `audio_renderer.{h,c}` takes RequestUpdate's description and renders a tick from it: up to 256 voices of 16-bit PCM or ADPCM, resampled, with their biquad filters, through submixes and the final mix to one device sink; `audren_wire.h` has the layouts. An update is checked whole before anything changes. The event is signaled at every tick while the renderer is started, which is what paces a program's audio thread. Deviations, each logged once:
    - Later revisions are refused, so programs built for newer firmware than 4.x may get no sound. They change the layouts and are a later change.
    - Effects do nothing: sound passes through unchanged. Sound that goes to a splitter is silent, circular buffer sinks are ignored.
    - Resampling is a cubic through four samples (§14) and not the console's filter, whose tables are firmware data.
    - Memory pools are answered and not enforced, no voice is dropped, and performance data is empty.
    - The names of the three audio devices are not confirmed on a console.
11. **`time:`** — IStaticService (backed by virtual time, §7)

    *As landed (v3.65).* `services/time/`: `time:u` with its clocks, `ITimeZoneService` and the shared memory libnx reads the time from since 6.0. The steady clock counts virtual seconds since the program was loaded. The user, network and local clocks are that plus one offset. The core reads no host clock (§3), so the platform passes the wall clock in: the web's CPU worker does after every load and resume, because virtual time stands still while paused. Without it the clocks start at 2020-01-01, which keeps the CLI and the tests repeatable. Deviations:
    - The only time zone is UTC. Commands that load or take a zone rule are NotImplemented until zone data is shipped and parsed.
    - A program may not set a clock (0x274). The meaning of that code fits, but the console's own answer from `time:u` is not confirmed.
    - `time:a`, `time:s`, `time:r` and `time:su` are for system programs and are not registered.

### Loader subsystem note

Per §1.6, `core/hle/loader/` operates on pre-decrypted NCA only. On encrypted input it returns `RESULT_ENCRYPTED_INPUT` with a message directing the user to `docs/DUMP.md`. Detection is structural, in two stages: an encrypted NCA's header is ciphertext, so a missing `NCA3`/`NCA2` magic is reported as encrypted-or-not-an-NCA (same user action either way); a header that parses over sections lacking their own structure magic (`PFS0`, RomFS header) is a half-decrypted dump and gets the same result from `nca_probe_section()`. Nothing is hash- or signature-verified: those layers guard encrypted media against tampering, and a user's own plaintext dump has no adversary — bounds are enforced everywhere because the input is untrusted for *memory safety* (§19), never for authenticity. All parsers read through `byte_source.h` (a synchronous read callback plus bounded slices) rather than a whole-image buffer, because on web the image is a `File` read piecewise via `blob.slice()` (§15).

---

## 13. GPU Architecture

### CPU↔GPU split and the command ring

nvdrv pushbuffer decoding happens in the CPU Worker (it is HLE); the WebGPU device lives in the GPU Worker. Between them sits the **GPU command ring**: an SPSC ring in linear memory carrying decoded, versioned command records defined in `core/gpu/command_stream.h` and documented in `docs/GPU_COMMAND_STREAM.md`.

```mermaid
flowchart LR
    GAME["Game code"]
    NV["nvdrv HLE<br/>(CPU Worker)"]
    PARSE["pushbuffer parse +<br/>engine dispatch<br/>(2D / 3D / compute)"]
    RING["GPU command ring<br/>(linear memory, SPSC)"]
    DRAIN["GPU Worker drains ring"]
    PIPE["pipeline cache +<br/>shader path (below)"]
    ENC["WebGPU command encoding"]
    OFF["OffscreenCanvas present"]

    GAME --> NV
    NV --> PARSE
    PARSE --> RING
    RING --> DRAIN
    DRAIN --> PIPE
    PIPE --> ENC
    ENC --> OFF
```

Command records reference guest memory (vertex/index/uniform data) by guest physical ranges resolved by the CPU-side decoder; textures are the exception and are named by GPU address (v3.80, below); the GPU Worker reads them through its guest-RAM view. Record format is versioned so the two workers can never silently disagree.

*As landed (v3.69), the parts of the decoder that stand alone:*
- **`core/gpu/command_stream.{h,c}`**: the ring and version 1 of its records, for syncpoints, semaphores, inline writes, copies and color clears ([GPU_COMMAND_STREAM.md](GPU_COMMAND_STREAM.md)). Records vary in size, so this is its own ring, not `common/ring_buffer`. The region has a 64-byte header in front of its 4 MiB (§4), so that the capacity stays a power of two.
- **`core/gpu/memory/gmmu.{h,c}`**: a GPU address to guest physical ranges, through the mapping table and then the softmmu. *Deviation:* the table is one sorted list of mappings (8192, over all address spaces), not page tables. A lookup happens per segment or surface, not per access, and page tables would cost memory for every 4 KiB page.
- **`core/gpu/push_buffer.{h,c}`**: GPFIFO entries, and pushbuffer words to method writes. Looking at a word and accepting it are separate steps, so a method that cannot be carried out yet is offered again.
- **`core/gpu/macro.{h,c}`**: an interpreter for the 3D engine's macros. It can stop at any instruction, for a parameter or a write that was refused, and go on later without repeating a write. A macro is stopped after 2^20 instructions.

*As landed (v3.70), what connects them:*
- **`core/gpu/decoder.{h,c}`**: each channel has a queue of 4096 items (segments, input fences, output fences), which `nvhost-gpu` fills and the scheduler's round handler works through, 2^18 words or macro instructions a round, channels in turn. A full queue is Busy, which libnx retries. Method writes keep the engines' registers, and those that do something become records: channel and engine semaphores, syncpoint increments, inline uploads, constant buffer updates, copy engine transfers and color clears. A wait stops its channel, and only that one. While decoding is left, idle time passes a round at a time instead of being skipped. When the ring is full, the method is offered again later.
- **Output fences.** A submission's fence is normally reached by its own commands. If they do not get there, because a segment is not mapped or a method is not known, the decoder issues the rest, so that no program waits forever for work that was skipped. A closed channel's fences are reached too.
- **`core/gpu/executor.{h,c}`**: carries out the records that only touch memory, in plain C. Since v3.72 it runs inside the renderer on web ("the renderer drains the ring" below); native builds, and a page without a renderer, still run it on the CPU side, right after decoding. Clears support the 8-bit RGBA and BGRA formats, with and without alpha and sRGB, and RGB565. As WebAssembly on an Apple M-series machine, a 1280x720 clear or copy takes about 1.2 ms, and a clear of some channels only about 6 ms.
- **Not there yet**, each logged once per channel and skipped: compute, 2D blits, stencil clears (depth clears since v3.77), copies that rearrange components, semaphore arithmetic, and blocks that are not one GOB wide and deep. Counters read 0. The one firmware call deko3d makes (writing a chip register) reports success and does nothing.

*As landed (v3.74), draw records.* The CPU side turns a draw into one record. The renderer carries it out (v3.75, below). Where none runs, the executor logs the first one and skips them all.
- **One self-contained record** (version 2 of the stream, [GPU_COMMAND_STREAM.md](GPU_COMMAND_STREAM.md)): target, viewport, scissor, culling, attributes, and the memory of its programs, constants, vertices and indices. The consumer keeps no state from one record to the next.
- **Right or skipped.** A draw that needs something the record cannot say is skipped as a whole, and logged with the reason: some blending (v3.78, below), stencil tests with a depth target, some depth tests (v3.77, below), several targets or samples, other shader stages, per-instance streams, primitive restart, quads (fans are drawn since v3.89, below), wide lines and points, and rarer state (the table in `decoder.c`).
- **Drawn pixels reach guest memory at the next fence,** or before another record touches them. BARRIER is for what no fence follows. Unloading a program records one if needed and waits for it.
- **`core/gpu/surface.{h,c}`**: reading and writing surfaces, taken out of the executor for the renderer to share.
- **Deterministic mode** (§17): while another consumer of the ring has records left, idle time passes one round at a time.
- **Winding** is judged as the picture looks with row 0 at the top, unless the register that turns it round is set. deko3d sets that bit only for programs that store their pictures upside down. Voxelcraft, a real deko3d program, showed that the first version had it backwards.

*As landed (v3.89), triangle fans.* WebGPU has no fans. The renderer draws each as a triangle list, through indices that it makes for the draw, whether or not the guest has indices of its own.
- Each triangle is written as its own two corners, then the one that all share. So the front stays the front, and a flat input comes from the same corner as on the console with the first-vertex convention. The last-vertex one is refused as for other triangles.
- A fan takes three indices for each corner after the second, 16 bits wide where that is enough. It has to fit the stream buffer as any other draw.
- The record is unchanged: `topology` already was the engine's number.

**The reverse path: completions and syncpoints.** The command ring is CPU→GPU; fences need GPU→CPU. Games synchronise on **syncpoints** — u32 counters incremented on GPU work completion, waited on through nvhost-ctrl events. A small **GPU completion ring** (same SPSC discipline, opposite direction, in the §4 layout) carries `(syncpoint_id, value)` records from the GPU Worker back; the CPU Worker drains it at scheduler-tick cadence and signals the corresponding kernel wait objects. Each push also bumps the CPU Worker's wake word, so an idle CPU Worker wakes at once (§6). The vsync event games wait on is the same mechanism driven by the frame pacer.

*As landed (v3.58).* `core/gpu/completion.{h,c}`: a 64-byte header (write index, read index) and 4096 records of 8 bytes. A record means "this syncpoint has reached at least `value`", so a producer facing a full ring can merge records. `syncpoint.{h,c}` holds 192 syncpoints, each with a completed and a submitted count that never go back, even when a syncpoint changes owner. The scheduler's round handler (§7) drains the ring, advances the counts and signals the nvhost-ctrl event slots they reach. A guest wait never blocks in the driver: WAIT_EVENT and WAIT_EVENT_EX arm a slot and answer Timeout, and the thread sleeps on the slot's kernel event. The CPU worker is the ring's producer too (v3.70): the executor pushes a completion for each syncpoint record, and stops at a full ring until it is drained.

**The present path is vi:, not raw framebuffers.** `vi:` + the buffer-queue service (`IHOSBinderDriver`, Android BufferQueue semantics over parcels) is how a game's completed frame reaches the display: the game dequeues a buffer, renders into it via nvdrv, queues it back. Voland's buffer-queue implementation feeds queued buffers into the §6 framebuffer-slot handoff (or, past Phase 4, directly into the GPU Worker's composition). The §6 slots are the *transport*; vi/BufferQueue is the *contract* games program against.

*As landed (v3.64).* `core/hle/services/vi/{vi,buffer_queue,parcel,present}.{h,c}` and `core/gpu/block_linear.{h,c}`.
- **Vsync** is every 17,000,000 cycles of virtual time (60 Hz) on a fixed grid from 0, run from the scheduler's round handler after GPU completions are drained. It signals the vsync event, then each layer takes its oldest queued frame if the last one has been up for its swap interval and the new one's fences are reached. A frame with swap interval 0 replaces the unseen ones in front of it. After an idle spell one vsync runs, and the count catches up.
- **The visible layer** is the newest one that has queued a frame. Others take their frames on time without showing them. There is no composition.
- **Copying.** `present_buffer()` reads the surface through the softmmu, one 64-byte by 8-row tile at a time, untiles block-linear ones, applies crop and flips, and writes RGBA8 into the §6 slot. RGBA8888, RGBX8888, BGRA8888, RGB565 and RGBA4444 are supported, pitch or block-linear, up to 1920x1080. A 90-degree rotation is logged and ignored. A frame that cannot be shown (another format, outside its nvmap object, unmapped) is dropped with a log line and its buffer is freed.
- **This is a CPU copy.** It is right for programs that draw in software. Once the GPU worker renders (Phase 4), frames it drew should be presented there without returning to guest memory.

### Video decode: NVDEC/VIC

The Switch's NVDEC (`/dev/nvhost-nvdec`) decodes H.264/VP8/VP9 cutscene bitstreams; VIC (`/dev/nvhost-vic`) converts/scales the output. **Games wait on syncpoints for decode completion — a stub that signals its syncpoints is mandatory from Phase 4 or cutscene-bearing titles deadlock.**

*As landed (v3.62, a stub: nothing is decoded).* `services/nvdrv/nvhost_host1x.{h,c}` serves both nodes. SUBMIT checks the whole request, then completes its syncpoints through the command ring (v3.70), so the guest sees them at the next scheduler round. Each engine has one syncpoint, kept from its first Open until unload. MAP_CMD_BUFFER gives nvmap objects 32-bit device addresses, the same for both engines, counted per engine and dropped when the engine's last file closes. The command buffers are not read, which has these consequences:

- **Deviation: the output is untouched, not black** as this section first asked. Finding the output surface takes the command-buffer parsing that real decode needs, and no guest frame is shown before Phase 4. Zeroed NV12 displays as green, so painting it black is a Phase 4 task (§25).
- Decode status structures stay unwritten. All zero means "no error" to the one client checked (an FFmpeg port for the Switch); no commercial title has been checked.

GET_SYNCPOINT returns the syncpoint's id. switchbrew describes a value, but libnx's clients use the answer as an id. The device addresses and the clock rate reported before the guest sets one are Voland's own. `/dev/nvhost-nvjpg`, `-msenc` and `-tsec` do not exist yet.

Real decode rides existing infrastructure:

1. **Bitstream reconstruction (platform-independent C, `core/gpu/video/nvdec_bitstream.{h,c}`).** NVDEC submissions are raw slices + decomposed picture-parameter structs, not a container stream. Synthesize SPS/PPS NALs (H.264 AnnexB) / rebuild the VP9 uncompressed frame header from the parameter structs. yuzu's codec code is the behavioral reference.
2. **Transport reuse.** Decode requests are GPU-command-ring records (bitstream guest range, output surface, syncpoint ID); completions return on the GPU completion ring like any fence.
3. **Web backend = WebCodecs `VideoDecoder` in the GPU Worker** — hardware decode, cross-browser (Chromium 94+, Safari 16.4+, Firefox 130+), worker-available. Per output `VideoFrame`: `copyTo` in the frame's own format (NV12 or I420, see the hand check below; `copyTo` cannot convert between YUV formats) → swizzle to **block-linear** (NVDEC's output layout, which the guest GPU consumes) → write into the guest surface via the guest-RAM view → post `(syncpoint_id, value)` on the completion ring → `frame.close()`. Decode latency hides behind the games' own frame buffering.
4. **VIC HLE** implements the post-decode convert/scale ops (compute shader or CPU on the decoded surface).
5. **Zero-copy is a later optimization:** `importExternalTexture` for the decode→VIC→present fast path, skipping readback+swizzle — layered on top of the write-back path, never replacing it, because games sample decoded surfaces as ordinary textures.

**Hand check (v3.55).** A throwaway page outside the repository (not covered by CI) encoded a synthetic 60-frame 1920x1080 clip with `VideoEncoder` and decoded it in a Worker, in Chrome and in Safari on macOS (Chrome's version was not recorded; Safari was 27.2 in the earlier checks). One machine, synthetic content.

- **The frame format depends on the decoder.** Chrome returned NV12 from the hardware decoder and I420 from the software one. Safari returned NV12 for both preferences. The write-back path therefore accepts both, and interleaves the chroma planes when it gets I420.
- **VP8 has no hardware decode in Chrome.** `hardwareAcceleration: 'prefer-hardware'` failed there while `'prefer-software'` worked, so configure with `'no-preference'` (or retry in software). The browser's own software decoder is then the fallback, and it is still WebCodecs. Safari decoded VP8 under both preferences.
- **Throughput is not the constraint.** H.264 and VP9 decoded at about 665 to 1300 fps and VP8 at about 320 to 390, in both browsers. Hardware was not faster than software here (VP9 software was faster in both). The case for hardware is CPU and battery, which this check did not measure, and Safari's results do not show whether it used hardware at all.
- **Readback is cheap.** A 1080p frame (2.97 MiB) cost a median of 1.3 to 2.2 ms to `copyTo` from Chrome's hardware decoder, about 1 ms or less elsewhere, and 7 ms at worst (Safari's timers are 1 ms coarse).
- **`copyExternalImageToTexture` from a Chrome hardware frame took 0.5 to 1.0 ms**, but it yields RGB, not the NV12 planes, so it serves the decode, VIC and present fast path only (item 5), not the write-back path.
- **Not covered.** The encoder refused 1080p baseline and main H.264 in both browsers, so decode of those profiles is untested; real clips are needed. `isConfigSupported` was optimistic in Safari, which answered yes for encoder configurations that then failed.

Native backends mirror the audio-drainer pattern: shared C reconstruction, then VideoToolbox / MediaCodec / FFmpeg behind a small vtable; on web the C vtable is never instantiated (the GPU Worker's TS side is the backend, as with rendering).

**Fallback policy:** unsupported codec → the syncpoint-signalling black-frame stub plus a per-title compatibility note. No FFmpeg-WASM software decoder — a multi-MB core dependency for a near-empty case (H.264/VP9/VP8 hardware decode is universal on Voland's targets).

**Shader decompilation runs in the GPU Worker.** It owns the device and the pipeline cache. *Deviation (v3.73):* the CPU worker does not ship microcode by content hash, as this section first asked. The renderer reads it from guest memory, like everything else a draw needs, and knows by its bytes whether it has compiled it before.

The Phase 3 framebuffer-blit path (§6) bypasses the ring; it dies in Phase 4 when the ring carries real rendering.

### Shader pipeline: async compile, honestly

The v2 design specified an "uber-shader" fallback that renders any shader state with zero compile latency. **That strategy is not available for this hardware and has been removed.** Uber-shaders work where the pipeline state space is enumerable (Dolphin's GC/Wii fixed-function-era pipelines). Switch games ship arbitrary compiled Maxwell shader programs; a variant "matching state S" would have to be a GPU-side interpreter for Maxwell ISA — a research project neither yuzu nor Ryujinx attempted, for this reason.

The real pipeline:

1. **First encounter** of a shader program: kick async decompilation (Maxwell SASS/NVN microcode → IR → WGSL/GLSL/MSL/HLSL) + pipeline creation.
2. While compiling, per user setting:
   - **Stall** (default): the frame waits for the pipeline. Accurate, stutters on first encounters.
   - **Skip**: the draw is dropped for this frame. Fast, visible pop-in/flicker.
3. **Persistent pipeline cache** in OPFS keyed by `hash(shader microcode) + decompiler_version + backend`. First-encounter stutter is first-*session*-per-title, not first-frame-per-play.
4. **AOT pre-translation** (Phase 7, opt-in per game) walks known shaders up front.

Terminology fix carried through the codebase: games contain **Maxwell SASS / NVN-compiled microcode**, not PTX. `core/gpu/shader/decompiler.{h,c}` inputs are named accordingly.

*As landed (v3.73), the translator, for programs that run from top to bottom.* The draws call it (v3.75, under the renderer below).

- **`shader/decompiler.{h,c}`**: microcode to a list of operations, plus what the program reads and writes. It knows moves, float and integer arithmetic, shifts, constant buffers, attributes and interpolation. Everything else but texture sampling (v3.79, below), predicates, discard (v3.83, below), jumps (v3.84, below), bit logic and number conversions (v3.85, below), functions and the integer multiply (v3.86, below) is refused with the instruction's offset and word, so that a draw is skipped rather than drawn wrongly. Encodings are from envytools and NVIDIA's `cla097sph.h`.
- **`shader/backends/wgsl.{h,c}`**: that list as WGSL. Registers are `u32` variables. The guest's viewport is applied in the vertex shader. Attributes and varyings get counted locations, because WebGPU promises 16 and Maxwell has 32.
- **Differences from the hardware:** NaN payloads, denormals, and the last bit of a reciprocal or a fused multiply-add are the host GPU's. A flat varying takes the first vertex's value, WebGPU's only choice; the draws must refuse the other convention.
- **Checked** against instructions assembled by hand from the published encodings, and by drawing with the result on a real adapter. No shader from a real compiler has been tried.

*As landed (v3.83), predicates and discard.*

- **Predicates:** FSETP, ISETP and PSETP set them, SEL chooses by one, and any instruction can run under one. They are `bool` variables in the WGSL.
- **NaN** is found by its bits. WGSL may assume that there is none, so its own comparisons cannot be trusted with one.
- **Discard:** KIL drops the pixel, and the program runs on, as WGSL's `discard` does. That it runs on is how Mesa's compiler uses KIL. A KIL that the program header does not announce is refused.
- **Sampling under a predicate:** WGSL refuses `textureSample` where neighboring pixels may differ in what they run. The hardware takes it, with an undefined mip level. Such a program turns the check off with `diagnostic(off, derivative_uniformity)`.
- **Checked** on a real adapter: every comparison code with ordered, equal, infinite and NaN operands, and every way to combine three predicates.

*As landed (v3.84), branches and loops.*

- **Taken:** BRA, EXIT, and SSY, PBK and PCNT with SYNC, BRK and CONT. Each jump must have one known target, so the stack of pushed addresses must be the same on every way to an instruction. Calls, indexed and absolute jumps, and jumps that a condition code decides are refused.
- **Only code that can be reached is decoded.** Compilers leave a branch to itself behind the end. `Shader_Program.bytes` therefore reaches to the last instruction that was looked at, also when the program is refused; the renderer compares that much to find a program again.
- **No goto in WGSL.** The blocks stay in the order of their addresses. A variable `next` says at which block to go on, and a block that a jump can pass is inside `if (next <= k)`. A backward jump makes a loop of the range it spans; loops that cross are widened until they nest. This takes any jumps, also into the middle of a loop, without copying code or recognizing patterns.
- **A loop that no path leaves is refused.** It would hang the host's GPU. One that merely never ends with the numbers it gets is not noticed; the browser or driver then resets the device.
- **Sampling** with an automatic mip level in a guarded block or a loop turns WGSL's check off, as under a predicate.
- **Limits:** 512 blocks, 64 loops, 254 different pushed addresses.
- **Checked** by running 150,000 random programs with two interpreters, one for the microcode and one for the blocks and loops, and by drawing 150 on a real adapter.

*As landed (v3.85), minimum, bit logic, conversions and results of comparisons.*

- **Taken:** FMNMX, IMNMX, LOP, LOP32I, FSET, ISET, FCMP, ICMP, I2F, F2I, and F2F from 32 bits to 32, all with 32-bit operands. Conversions of 8, 16 and 64 bits, the `.X` and `.CC` forms, LOP3, bit fields and wide shifts are refused.
- **Float to integer** checks the range itself: too large or too small gives the nearest integer there is, and NaN gives 0. WGSL's own conversion stops at the last float before the limit (`0x7FFFFF80`), and what NaN gives depends on the browser.
- **Minimum and maximum** of a number and NaN give the number. WGSL leaves that open, so NaN is found by its bits. Which zero comes from 0 and -0 is the host GPU's, also for F2F.
- **Integer to float** rounds to nearest, halves to even; the other roundings are refused.
- **Checked** bit for bit on a real adapter: each conversion with each rounding around the limits, halves, infinities and NaN, every way of LOP, and every comparison code. What the hardware does with NaN and out-of-range numbers is from documentation, not measured.

*As landed (v3.86), sine and the like, and the integer multiply.*

- **Functions:** MUFU's sine, cosine, 2 to the x, logarithm to base 2 and square root, as WGSL's own. NaN gives NaN, and so do the root and logarithm of a negative number; both are checked by hand, because browsers and GPUs differ. The halves of 64-bit functions are refused.
- **RRO,** which brings an operand into the format that sine, cosine and exponent want, is a plain move here. A program that used its result for anything else would be drawn wrongly, not refused; Mesa's compiler never does.
- **XMAD** multiplies two 16-bit halves and adds. Compilers build a 32-bit product from two or three. Each is translated by itself, so they are right in any order. `CSFU` and `.X` are refused.
- **Precision** is the host GPU's, which WGSL promises for sine and cosine only between -pi and pi. The sine of infinity is the host's as well.
- **Checked** on a real adapter: all 256 combinations of XMAD's options, and Mesa's two sequences against a * b + c; the functions against the C library (sine and cosine to 0.001 up to 1000, the exponent to 5e-5, the others to 1e-6), and their special values. What the hardware gives for these has not been measured.

*As landed (v3.87), what real programs needed.*

- **Nine compiled programs of a released homebrew** (Moonlight-Switch), and the copy of NanoVG's in another, showed two things that Voland's own tests had not. Seven of the nine translate now.
- **A jump to a word of hints** goes to the first instruction behind it. Mesa's compiler names a group of instructions that way; v3.84 refused it.
- **FMUL's scale,** 1/8 to 8, is a second multiplication by that power of two. Only a product that is out of range before it is scaled can differ from the hardware's.
- **Still refused** of the nine: two that ask for a texture's size (TXQ) and fetch single texels (TLDS).
- **Not seen in any of them:** sine, exponent, logarithm and XMAD. They are still tried only with Voland's own programs.

### ASTC texture transcoding

Maxwell uses ASTC; not all target GPUs support it natively.

```mermaid
flowchart TD
    LOAD["Texture load"]
    CHECK{"texture-compression-astc<br/>available?"}
    DIRECT["Upload ASTC directly"]
    CACHE{"OPFS transcode<br/>cache hit?<br/>(key: texture hash +<br/>transcoder version)"}
    UP2["Upload cached BC7/ETC2"]
    CS["Compute-shader transcode<br/>ASTC → BC7 (desktop) / ETC2 (mobile)"]
    W["Write to OPFS cache"]

    LOAD --> CHECK
    CHECK -->|yes| DIRECT
    CHECK -->|no| CACHE
    CACHE -->|hit| UP2
    CACHE -->|miss| CS
    CS --> W --> UP2
```

### GPU backend interface

Two tiers, not four backends — hand-written Metal and D3D12 backends **do not exist and will not**:

- **Tier 1 (every platform, web included): one C renderer against the standard `webgpu.h`** — compiled natively linking Dawn or wgpu-native (both implement the header; writing to it keeps either viable), and to WASM via **emdawnwebgpu** for the web. Not Emscripten's `-sUSE_WEBGPU`: that binding is unmaintained and frozen against an old header revision; emdawnwebgpu is Dawn's own Emscripten binding, tracking the stabilized header (futures-based async, string views). One implementation of the texture cache, pipeline cache, and the compute-shader fallbacks for WebGPU's Maxwell gaps (geometry shaders, transform feedback) — the alternative is two complete renderers (TS + C) drifting forever, every golden-image bug debugged twice.
- **Tier 2 (performance, later, one codebase): `GPU_BACKEND_VULKAN`** — Windows/Linux/Android, justified only where device features pay measurably over Tier 1 (native geometry shaders, transform feedback, bindless). Apple via MoltenVK only if profiling ever demands it.

On web, the renderer ships as a **second WASM module instantiated in the GPU Worker**, importing the same shared memory (wasm32, §4; how two modules share it is gate 3 below) and reading the command ring, completion ring, and guest RAM directly through §4 layout offsets (WebGPU objects are worker-local; all GPU work already lives there). The GPU Worker's TS reduces to module loader, canvas/present glue, WebCodecs decode, and the Phase 3 blit path. The precise rule the old "no webgpu.h on web" statement was protecting survives narrowed: **no WebGPU bindings in the CPU Worker's core module, ever** — the renderer is a separate module in the GPU Worker. The contract between CPU side and renderer is the versioned command stream on every platform. `compile_shader` takes decompiled source; decompiler outputs are **WGSL primary** (Dawn/wgpu ingest it everywhere) and **SPIR-V second** (Tier 2 Vulkan only) — the MSL and HLSL backends are deleted.

Three gates before renderer C is written (Phase 3 spike; clean fallback = the TS drainer, i.e., status quo, never a crisis):

1. **Shared wasm32 import, and pointers above 2 GiB** (v3.29; through v3.28 this gate was "memory64 import"). The renderer imports the core's shared wasm32 memory, which is emdawnwebgpu's mainstream configuration, so v3.28's worry about memory64 glue is gone. What remains is the same failure class turned around: most of guest RAM sits above 2 GiB, so any glue path that treats a pointer as signed (`| 0`, `HEAP32`-style indexing, a missing `>>> 0`) corrupts every offset up there. Audit the data-pointer paths (`writeBuffer`, texture upload, mapped ranges) on the pinned toolchain.
2. **Per-call WASM→JS marshalling is measured, not assumed away:** the C renderer pays a trampoline per WebGPU call, thousands per frame on draw-heavy titles, where the TS drainer called the browser API directly. Viable (major engines ship through these bindings) but mitigation vocabulary — render bundles, encoder batching — is designed in from the first command-stream consumer, not retrofitted.
3. **Two modules, one memory: decide the linking first** (v3.29). The renderer is linked on its own but instantiated against the core's memory. By default an Emscripten module puts its static data at `GLOBAL_BASE` and its stack and `malloc` heap after it, so two separately linked modules land on the same addresses and corrupt each other. Two ways out, chosen by the Phase 3 spike:
   - **Relocatable renderer, disjoint range.** Build the renderer position-independent and instantiate it with its memory base inside a region the core's layout reserves; its static data, stack and allocator stay in that region. This keeps the rule above: no WebGPU bindings in the CPU Worker's core module.
   - **One program, two instances.** Link the renderer into the core program and run the GPU Worker as an Emscripten pthread holding the transferred OffscreenCanvas, so static data and the allocator are shared by construction (`PTHREAD_POOL_SIZE=1`, §24). This puts WebGPU imports into the module the CPU Worker instantiates, so the rule above would narrow to "the CPU Worker never calls them".

   Either way, the renderer's heap is a line in §4's host budget.

*Spike result (v3.61): the shared C renderer goes ahead, as a separate module at a fixed address range below the core. Gates 1 and 3 pass in Chromium, Firefox and WebKit, gate 1 with one binding replaced; gate 2 passes on condition that the renderer filters redundant state, because of Firefox.* A throwaway C renderer ran in a GPU worker beside the real core in a CPU worker, in the one 65535-page shared memory. Built with Emscripten 6.0.9 and the `emdawnwebgpu` of Dawn v20261223.164059 (the release `cmake/Dawn.cmake` pins), on an Apple M5, in Playwright's Chromium 153, Firefox 155 and WebKit 26.6. Headless Firefox offered no adapter there ("disabled by blocklist"), so Firefox ran with a window.

1. **Pointers above 2 GiB: pass, with one binding replaced.** `writeBuffer`, `writeTexture` and mapped ranges returned the right bytes from sources below, across and above 2 GiB and near the end of guest RAM; so did the core's test frame read from its slot, dynamic bind-group offsets, and error strings. It also passed with the renderer's own stack, heap and static data at 3.5 GiB.
   - **`SetBindGroup` with dynamic offsets fails in Firefox as shipped.** On all three encoders `emdawnwebgpu` passes the whole `HEAPU32` plus an index, and Firefox rejects a view larger than 2 GB, wherever the pointer is. The renderer calls its own small `EM_JS` binding instead, which passes only the offsets (`HEAPU32.subarray`); with it, every check passes in all three browsers. A `--js-library` override did not replace the packaged function.
   - `wgpuBufferGetMappedRange` copies through a block of the renderer's heap, so uploads use `writeBuffer` and `writeTexture` straight from guest RAM.
2. **Marshalling: affordable with state filtering.** Median CPU time in the worker to encode and submit one frame, against a TypeScript drainer reading the same work as records (C / TS, ms, with the replaced binding). Firefox ran twice, and both results are shown where they differ:

   | Frame | Chromium | WebKit | Firefox |
   |---|---|---|---|
   | 2,000 draws, 5 calls each | 0.48 / 0.26 | 0.84 / 0.52 | 2.4–3.6 / 0.9–1.6 |
   | 2,000 draws, 2 calls each | 0.16 / 0.13 | 0.34 / 0.24 | 0.8–1.2 / 0.6–1.2 |
   | 10,000 draws, 5 calls each | 2.2 / 1.3 | 4.1 / 2.1 | 16.2–16.5 / 6.1–6.8 |
   | 10,000 draws, 2 calls each | 0.76 / 0.67 | 1.4 / 1.1 | 6.2–7.0 / 3.6 |
   | 2,000 draws in one bundle (C only) | under 0.01 | under 0.01 | 0.14–0.16 |

   At 10,000 draws of 5 calls the binding adds about 20 ns a call over TypeScript in Chromium, 40 ns in WebKit and 200 ns in Firefox, where that frame takes all of a 60 Hz frame's 16.7 ms. So these are requirements, not later optimizations: the renderer skips state that has not changed from its first version on (the 2-call rows), merges small uploads (2,000 of 256 B took 0.38 ms in Chromium and about 2 ms in Firefox; the same bytes in one call, 0.12 and 0.2 ms), and uses bundles for content that repeats. Firefox stays the engine to measure against. Not measured: slower machines, a real game's draw counts, and the browser's GPU process.
3. **Two modules: a third way, simpler than both above.** Neither position-independent code nor a pthread is needed: `-sGLOBAL_BASE` places a normally linked module's static data, stack and heap at a fixed address. The renderer keeps the default base and the core's moves up to the end of the renderer's range (64 MiB in the spike). The core and its layout ran unchanged there, and a checksum of its static data, stack, early heap and every region after guest RAM was the same before and after the renderer ran and filled its heap.
   - **The renderer's heap needs its own limit.** Emscripten's `sbrk` stops only at the end of the whole memory. Without a limit the renderer's heap grew into the core, which then crashed; the spike replaced `sbrk` with one that fails at the range's end. With both modules at the default base, the core's memory was overwritten on load.
   - **Below the core, not above it.** A renderer at 3.5 GiB works too, but then the core's heap needs a limit as well, and every renderer pointer is above 2 GiB.
   - The rule above holds as written: no WebGPU bindings in the core module.
   - The binding has a C++ part, so the renderer links with `-sDEFAULT_TO_CXX=1`. Its own source stays C11.

   The renderer's range is 64 MiB (v3.71), out of §4's host budget.

*As landed (v3.71), the renderer module.* `core/gpu/renderer/`: `renderer.{h,c}` over `webgpu.h`, and `web_module.{h,c}`, its exports on web.

- **What it does:** it takes the newest frame from the §6 slots, draws it, and frees the slot. That replaces both earlier blits, the web's TypeScript one and `voland-cli`'s. Guest geometry came with v3.75.
- **The device comes from outside.** The GPU worker makes it with the browser's API and imports it with the canvas's view; `voland-cli` makes it through `webgpu.h`. The renderer waits for nothing.
- **Sharing the layout:** each module has its own copy of `layout.c`'s state, so the renderer adopts the core's `Memory_Layout` (`layout_adopt`). It refuses one that lies inside its own range, which means a core built without the reservation. The service worker's wasm cache is versioned for the same reason: an older core must not be served beside the renderer.
- **`e2e/renderer.spec.ts`** loads both modules into one memory, fills the renderer's heap to the end and checks that nothing of the core's below guest RAM changed. It needs no adapter, so every engine runs it.
- **Deviation:** the spike asked for a test with data above 2 GiB and dynamic offsets when the renderer lands. Nothing used either then, since the frame slots are in low memory. Both came with the draws (v3.75).

*As landed (v3.72), the renderer drains the ring.* On web the GPU worker carries out the command records and is the completion ring's only producer. Native builds kept doing it on the CPU side until v3.75, and still do without `--renderer webgpu`.

- **The loop** is `src/gpu-drain.ts`: up to 1024 records per call of `renderer_drain`, one turn of the event loop in between, then `Atomics.waitAsync` on the ring's write index. It bumps the §6 wake word when it has done something. A full completion ring is tried again after 1 ms. It goes on when the device is lost: draws are then skipped, and the other records need none.
- **Who drains is agreed on, never assumed.** The core starts as the consumer. Once the renderer runs, the CPU worker calls `emulator_set_external_gpu`, which is refused while a program is loaded, and only then the GPU worker starts. Without an adapter nothing changes hands.
- **Changing programs waits for the GPU.** Queued records write the old program's memory. The CPU worker ends the slice loop, waits until `emulator_is_gpu_idle`, unloads, then loads. The wait is asynchronous and in TypeScript; the core only refuses to load or unload before that. After 10 s the load fails with a message. The ring is not reset between programs, since its consumer is running.
- **Guest memory now has a second writer.** A guest that waits for a fence is ordered by the completion ring. One that polls a semaphore is ordered by its own barriers, which the interpreter therefore carries out as host fences (WASM_JIT.md J7.4).
- **Measured** (Chromium, Apple M5, a program that clears 3.5 MiB 60 times per second, as much as one 1280x720 frame): the CPU worker's slices take about 8 ms per second instead of about 240.
- **Timing on web is no longer repeatable:** a fence completes when the other worker gets to it. Golden images come from native builds.

*As landed (v3.75), the renderer draws.* `core/gpu/renderer/guest_draw.{h,c}`, on web and in `voland-cli --renderer webgpu`. A program with deko3d-like commands draws the same triangles in both.

- **Guest memory stays the truth.** The first draw loads the target into a texture; draws to it share one render pass. The pixels go back to guest memory before a fence, a semaphore, a barrier, a draw to another target, or a record that touches the target, so everything after sees them. `renderer_drain` then returns "waits for the GPU" instead of waiting, and its caller calls again. Presenting without that way back comes later.
- **A draw's inputs are copied when it is taken from the ring,** so constants can change between two draws of one pass. A draw whose vertices, indices or constants overlap what the pass has drawn waits for the store. Its programs are not checked for that: the record names a 64 KiB window, which may run into anything.
- **Compiled on first use, and stalls.** Programs are known by their bytes, pipelines by their state; a cache that is full is emptied. No cache outlives the session. State that has not changed is not set again (gate 2).
- **Right or skipped,** as for the records. Skipped and logged once per reason: programs the translator refuses, formats other than 8-bit RGBA and BGRA, more than 7 constant buffers or 8 vertex streams with a used attribute (WebGPU promises 8 of each, and the renderer takes one of the buffers), offsets and strides that are not multiples of 4, and flat inputs that take the last vertex's value. If the GPU refuses a pass or is lost, its pixels are dropped, and fences are still reached.
- **`SetBindGroup` is replaced on web,** as the spike asked, by a binding that passes the offsets as an array. `e2e/draw-memory.spec.ts` draws with every input and the target below, across and above 2 GiB; it passes in Chromium, Firefox and WebKit (by hand on macOS; in CI only Chromium has an adapter).
- **`voland-cli`** drains the ring after every slice of virtual time and waits for the GPU there, so a run is as repeatable as before. A failure of the GPU ends the run with the renderer's exit code.
- **Measured** (1280x720 target, Apple M5, median): one frame from guest memory to the GPU and back takes 5 ms in Chromium, 4 ms in WebKit and 8 ms in Firefox, of which 3 to 4.5 ms is the renderer's own CPU time. 2,000 draws in that frame add 0.1 to 0.6 ms of CPU time when nothing changes between them or only constants do. Shader compiling is not included.
- **Firefox looks for finished GPU work only every 100 ms,** or when something is submitted, so the same frame first took 100 ms there. `waitForQueue` (`src/gpu-drain.ts`) submits nothing every millisecond while it waits.
- **Tried by hand** with Voxelcraft 1.0.0, a small deko3d program: the renderer accepts both of its shaders (built with `uam`), and its triangles come out right once the program gets that far. It starts since v3.76, and its world is drawn right since v3.77.

*As landed (v3.77), depth.* Version 3 of the command stream adds CLEAR_DEPTH, and a depth target and test to DRAW.

- **One format,** D32_FLOAT, deko3d's default. All eight comparisons, with and without writing.
- **The depth buffer is part of the target.** It is loaded, stored and waited for as the color target is. It is attached when the draw that starts the pass names one, and draws that do not test share that pass. A test on another depth target, or in a pass without one, stores and starts a new pass. Depths are written back only if a draw could write them, and only where draws could reach.
- **Loading is a draw.** WebGPU copies this format out of a texture but not into one, so a triangle over the whole target writes each pixel's depth from an ordinary float texture. *Limits:* while a pass is open, depths from guest memory count as clamped to [0, 1], and numbers too small to be normal floats may become 0. Inside the rectangle that is written back, they stay so.
- **The guest's depth range** becomes WebGPU's viewport range. A reversed range, which WebGPU does not have, is turned round in the vertex shader.
- **Skipped, and logged once per reason:** a tested draw with another depth format, a depth target that is 3D, smaller than the color target or in the same memory, depth bounds, depth bias, depth clamping instead of clipping, and depth ranges that leave [0, 1] or that the viewport's limits would cut. The same draw without a test is drawn, without the depth target.
- **Measured** (`voland-cli`'s renderer, 1280x720, Apple M5, median, one draw): from guest memory to the GPU and back takes 2.9 ms without depth, 4.6 ms with a depth target that is only read, and 5.8 ms with one that is written.
- **Tried by hand** in Chromium and WebKit on the same machine: Voxelcraft shows 60 frames per second. Firefox has not been tried with depth.

*As landed (v3.78), blending.* Version 4 of the command stream adds the blend functions and the blend constant to DRAW.

- **All five operations and fifteen factors,** by Direct3D's numbers or OpenGL's, shared by all targets or set for the first one, with alpha blended as color is or on its own. WebGPU does the blending, in linear light for sRGB targets.
- **What WebGPU sees differently:** minimum and maximum take factors of one there, and ignore them here. A target without alpha (the X8 formats) has alpha 1 for the guest, so factors that read it become one or zero. The constant is cut to [0, 1], as the guest's targets have no other values.
- **One register starts as 1:** "blend alpha on its own", per target. deko3d sets a target's alpha functions but never this register. *That it starts as 1 is a conclusion from this, not something documented.*
- **Skipped, and logged once per reason:** a second source color, "advanced" equations, and a color function that takes both the constant's color and its alpha, since WebGPU has one constant for both.
- **Accuracy:** the test compares every pair of factors with a simple reference, on random pixels. An Apple GPU stays within one step of 255; the test allows three, because software adapters round every product to 8 bits. The last bits can differ from the Tegra X1's.

*As landed (v3.79), textures: decoding and sampling.* Draws use them since v3.80, below.

- **`core/gpu/texture/decode.{h,c}`**: what the guest says about a texture (its header and its sampler, 32 bytes each), and where each mip level lies. Two-dimensional textures of one layer and one sample, up to 8192 pixels, pitch or block-linear, in 22 formats: 8-bit, 10-bit, 16-bit float and packed float ones, and BC1 to BC7. WebGPU has all of them, so no texel is converted. Field positions are from NVIDIA's `clb197tex.h`; format numbers and the shrinking of blocks in small levels were read from deko3d.
- **Refused by name and number,** so that the draw is skipped: ASTC, integer, 16-bit normalized and depth formats, arrays, cubes, 3D, multisampled and sparse textures, coordinates in pixels, borders, and the "mirror once" and "clamp" wraps. Comparison samplers are read as plain ones, since only programs that compare are refused.
- **Sampling instructions** in the translator: TEX, and TEXS with 32-bit results, on a 2D texture, with the level automatic, zero, biased or given. The handle is a word of the constant buffer the guest names for handles; a program can have 16 of them. TEXS's short 16-bit form, gathers, fetches and handles from registers are refused.
- **In WGSL,** textures and samplers are in group 3. The text also rearranges components and adds the bias of texture and sampler, because WebGPU's views and samplers cannot. A program used with other swizzles or biases is therefore compiled again.
- **Vertex programs** have no automatic level, so they use level 0. Biases are cut to WebGPU's range, -16 to 15.99.
- **`texture_hash`** is Voland's own and not cryptographic. It is for noticing that a texture's memory has changed.
- **Checked** against sizes and hashes from a separate script, and by sampling a small texture on a real adapter, from both stages. No header, sampler or program made by a real program has been tried.

*As landed (v3.80), textured draws.* Version 5 of the command stream adds the MAP record, and to DRAW where the texture pools and the handles are.

- **The renderer finds a draw's textures.** *Deviation:* every other input of a draw is named by guest physical ranges, but its textures are named by GPU address. Programs write handles, headers and pixels by command, often right before the draw. When the CPU side decodes the draw, those writes are still in the ring, so it would read old values. The consumer reads them in order: the handle in the constant buffer, header and sampler in their pools, then the pixels.
- **MAP records** give it the addresses. The CPU side notes what programs map and unmap, and publishes that before the next draw. `core/gpu/memory/address_map.{h,c}` keeps it: 32768 entries, 1 MiB. More than 256 changes between two draws, and the address spaces they are in are published anew.
- **Textures are kept** in up to 256 MiB of the GPU's memory, 1024 of them. Those unused for longest go first. A texture has the levels its header shows; textures that differ only in component order or bias share their pixels.
- **When a kept texture is checked.** Nothing tells the renderer when a program changes a texture from the CPU. So it trusts a texture until a fence, semaphore, barrier or MAP record, or a record that writes to its memory. The next draw that uses it hashes its memory, and uploads it again if the hash is another one. A program that changes a texture while a draw may still read it can see the old pixels until the next fence.
- **Drawing to a texture and then reading it** works through guest memory: the open pass is stored first. That is also so if a texture that the pass uses has changed, so earlier draws keep the old pixels. A draw that reads its own target sees what was there before it.
- **BC formats** need the WebGPU feature `texture-compression-bc`. The page and `voland-cli` ask for it if the adapter has it.
- **Skipped, and logged once per reason:** what the header, the sampler or the instruction is refused for (above); BC textures without the feature, or whose size is not a multiple of 4; an sRGB texture whose sampler asks for the stored values; textures not wholly mapped, in more than 4096 pieces, or larger than the cache; and handles outside their buffer or pool.
- **Known limit:** the renderer keeps the addresses of a closed address space until they are mapped again. They always lead to guest RAM, so at worst a broken program draws with the wrong pixels.
- **Measured** (Apple M5, median): in `voland-cli`'s renderer, a 1280x720 frame of one draw takes 2.9 ms, and a texture of the same size or blending adds nothing measurable. Checking that texture each frame adds 0.15 ms, uploading it each frame 1.7 ms. In the browser, checking costs 2.6 ms per frame for 20 MiB of textures in use and 13 ms for 100 MiB in Chromium; 3.7 and 18 ms in WebKit. *So a program that uses 100 MiB per frame does not reach 60 frames per second this way.*
- **Checked** on a real adapter: every format in both layouts, against values worked out by the test; scattered pages, all levels, filters, wraps, component orders, both stages, and the order of commands and draws. `voland-cli`, Chromium and WebKit draw the shared test program's texture, which the copy engine uploads right before the draw. Not tried: a real program with textures, and Firefox.

WebGPU-in-worker (transferred OffscreenCanvas, `getContext("webgpu")`, adapter/device, render pass inside a DedicatedWorker) is verified working on current Chromium, Firefox, and Safari 26; the Playwright matrix is meant to assert it per engine as a regression guard (since v3.56 `e2e/framebuffer.spec.ts` draws a frame wherever the engine offers an adapter, which in CI is Chromium with its software adapter; §16 browser table), since worker-context capabilities have shifted across Safari point releases before.

Frame interpolation is removed (see §1.5): the premise that motion vectors could be harvested from the Maxwell engine was false.

---

## 14. Audio Pipeline

### Architecture: the worklet reads the ring itself

There is no Audio Worker. `AudioWorkletProcessor` already runs on the browser's real-time audio thread and can read shared memory — inserting a dedicated worker between the ring and the worklet (as v2 did) adds a hop, a copy, and a scheduling hazard for nothing.

```mermaid
flowchart LR
    DSP["DSP HLE (CPU Worker)<br/>writes Float32 frames"]
    RB["Audio ring<br/>(linear memory)"]
    AWP["AudioWorkletProcessor<br/>reads ring in process()"]
    OUT["System audio output"]

    DSP --> RB
    RB --> AWP
    AWP --> OUT
```

Rules:

- The worklet **never waits** — no `Atomics.wait` on the audio thread. `process()` is invoked on the audio device's schedule; the worklet reads whatever frames are available.
- **Dynamic rate control (the drift mechanism):** the host DAC crystal and virtual-time-paced production are free-running clocks; ppm-scale drift monotonically fills or drains the ring over a session, so a fixed-rate consumer guarantees periodic failure. The worklet resamples by a ratio adjusted from ring-fill error (PI controller, setpoint = half capacity, bounded ±1%; `src/audio-rate.ts`) — RetroArch/Dolphin-proven, pitch deviation inaudible, drift absorbed continuously. Native drainers implement the same controller (§3 conformance contract).
- **Underrun policy (backstop, not mechanism):** output silence for the shortfall and increment the underrun counter in the ring's header (through v3.80 this said the trace buffer, which nothing writes yet). Never block, never stretch. An underrun is counted only while a program is playing. With rate control in place, underruns indicate production stalls, not clock drift.
- **Priming:** the worklet starts once the ring is half full (43 ms), and again after it ran dry, so a stall is one gap rather than a crackle. If more has piled up, as before the page may play sound, it starts with the newest half. A sound that has ended is played to its end, however short.
- The worklet receives the memory's buffer and the ring's offset via `processorOptions` at construction.
- **A full ring drops new frames** and counts them. That is the normal state while nobody listens: browsers allow sound only after the user has clicked, typed or touched. The guest never notices, so a run is the same with and without sound.

### Ring layout — specified in frames

The v2 spec measured capacity in "samples" and then computed latency as if they were frames; the number and the unit disagreed. The unit is **frames** (one frame = one sample per channel):

The Switch audio renderer is **48kHz native**. The web side opens `new AudioContext({ sampleRate: 48000 })` and the DSP writes 48kHz frames end to end — no gratuitous resample. If the hardware forces a different rate, the browser resamples once internally; still better than resampling twice.

```
AUDIO_RING_BASE:
  +0   write index (Int32, atomic; in frames, written by DSP)
  +4   read index  (Int32, atomic; in frames, written by worklet)
  +8   active      (Int32, atomic; 1 while a program is playing something)
  +12  dropped     (Int32, atomic; frames lost because the ring was full)
  +16  underruns   (Int32, atomic; written by worklet)
  +20  reserved, 0
  +64  Float32 data: capacity_frames × channel_count, interleaved L R L R …

Both indices count up and wrap at 2^32; frame n is in slot n % capacity.

capacity_frames default: 4096  → ~85ms at 48kHz stereo
low-latency target:      2048  → ~43ms; raise if underrun counter climbs
```

### The core's side

*As landed (v3.81).* `core/audio/`:

- **`audio_output.{h,c}`** is the ring's one producer. Every 5 ms of virtual time (the console's renderer period), on a fixed grid, each playing service adds 240 stereo frames to one mix, which is clamped to 16 bits and written as float. The scheduler's deadline (§7) includes the next tick while something plays, so a program that sleeps through its music is not a deadlock. While nothing plays there are no ticks.
- **`audio_dsp.{h,c}`** mixes in integers: samples as int32 in 16-bit scale, gains in Q15, changes of gain ramped over a tick. The console's audio processor is fixed-point too, and integers give the same bytes on every host and compiler, which `voland-cli --expect-audio-hash` (§17) relies on. 5.1 becomes stereo with the center and rear at -3 dB and without the LFE channel.
- **`audio_ring.{h,c}`** has the layout above. The consumer's index is not trusted: a bad one costs sound, never a write outside the region.

On the web, `src/audio.ts` opens the 48 kHz context, `worklets/audio-output.worklet.ts` takes the frames, and the context is suspended while the page is hidden (§16). There is no native drainer yet: `voland-cli` records sound and does not play it.

### Native backends: drainers, not sinks

One producer path everywhere: **the DSP always writes the ring.** Native backends are ring *drainers* — a callback or thread pulling frames from the same ring into the platform API — exactly what the worklet is on web. This deletes the `submit_frames` push path (two producer conventions is how they drift) and makes the underrun counter meaningful on every platform.

```c
// core/audio/audio.h — native platforms only; web's drainer is the worklet
typedef struct Audio_Backend {
  // Starts draining the audio ring at AUDIO_RING_BASE into the platform
  // output. Same never-wait / silence-on-underrun rules as the worklet.
  void* (*create)(uint32_t sample_rate, uint32_t channel_count,
                  const Memory_Layout* layout);
  void  (*destroy)(void* ctx);
  const char* name;
} Audio_Backend;

extern const Audio_Backend AUDIO_BACKEND_WASAPI;
extern const Audio_Backend AUDIO_BACKEND_COREAUDIO;
extern const Audio_Backend AUDIO_BACKEND_PIPEWIRE;
```

On web, the C side's only job is writing the ring.

---

## 15. Storage Architecture

### What goes where

| Data | Storage | Reason |
|---|---|---|
| Game files (decrypted NCA) | `FileSystemDirectoryHandle` | User owns; never copy multi-GB into browser storage |
| Save data | OPFS | Emulator managed, fast I/O, explicit quota errors |
| Pipeline (shader) cache | OPFS sync access handle (Worker) | Frequent small reads on render hot path |
| Translation cache (PTC) — **WASM region bodies** | OPFS sync access handle (CPU Worker) | See §11: bytes only, modules cannot be persisted; bodies are assembled into modules per session (WASM_JIT.md J10) |
| Downloaded mods | OPFS | Emulator managed |
| Large mod packs | `FileSystemDirectoryHandle` | User owns, read directly |
| Compatibility DB | Compatibility Shared Worker memory | Shared across tabs |
| Settings | IndexedDB | Small structured data |
| Amiibo .bin files | OPFS | Small, emulator managed |
| Transcoded textures | OPFS | Keyed by texture hash + transcoder version |

### Cache keys and invalidation

Validity metadata lives in IndexedDB; blobs live in OPFS.

```typescript
interface TranslationCacheMetadata {
  readonly titleId:         string;
  readonly backendVersion:  string;  // wasm_jit semver
  readonly irBuildId:       string;  // bumps when emitted code changes for identical input
  readonly entryCount:      number;
  readonly lastUsedAt:      number;  // LRU eviction
  readonly byteSize:        number;
}
```

Per §11: PTC entries are position-independent region function bodies, keyed by a **content hash of the region's code bytes and in-page layout**, plus FP mode, `irBuildId`, `backendVersion` and the engine-feature bitset, and namespaced by titleId. They are never keyed by guest address (WASM_JIT.md J10). Pipeline cache entries are keyed by shader-microcode hash + decompiler version (§13).

### LRU eviction

- **Soft cap:** 8 GB total OPFS usage across all caches
- **Eviction trigger:** `QuotaExceededError` on write, or startup check when over soft cap
- **Order:** `lastUsedAt` ascending, per-title
- **Never evicts:** save data, settings, user-supplied content

### Durability: ask for persistent storage (v3.29)

Voland's own LRU never evicts saves, but the browser can. Origin storage is best-effort until the site is granted persistence, and best-effort data can be cleared under storage pressure or by browser policy; Safari's rule for sites without user interaction in seven days is the sharpest case. Before the first save write, call `navigator.storage.persist()`. If it is denied, keep a visible notice that saves can be lost, pointing to the backup backends below. `navigator.storage.estimate()` feeds the soft cap, so Voland's eviction starts before the browser's quota does.

**Saves are written when the guest commits them** (v3.55). iOS can kill a hidden or memory-pressed tab without any event (§16), so no save write waits for pause, `pagehide` or session end. When a guest commits a save filesystem through `fsp-srv`, the commit goes to the save-sync worker at once and is written through to OPFS. How the guest's reply waits for that write is settled with `fsp-srv`'s save data (§25 Phase 6). The cloud push below is separate: it uses the same write point, after the writes settle.

### "Increase performance for others" toggle (local-only, per §1.6)

- **Off (default):** PTC written to OPFS under normal LRU.
- **On:** larger cap, gentler eviction. Manual export to a file via Settings; manual import of a friend's export via Settings.

Voland never uploads cache data to any server. There is no cloud cache.

### Save backup & sync (cloud providers + companion server)

The olsc IPC service stays stubbed forever (§12); the *feature* — cross-device save continuity — is emulator infrastructure the game never sees, behind one abstraction:

```typescript
// platform/web/src/sync/backend.ts — provider-agnostic
interface SaveSyncBackend {
  readonly name: string;   // "google-drive" | "onedrive" | "companion"
  list(titleId: string): Promise<Result<readonly RemoteSave[]>>;
  pull(save: RemoteSave): Promise<Result<Uint8Array>>;
  push(titleId: string, saveId: string, blob: Uint8Array,
       revision: number): Promise<Result<void>>;
}
```

- **Conflict model** (identical across backends): per-save monotonic revision stored as provider file metadata; push with a stale revision → keep both, surface to the user. Never silent last-write-wins.
- **Backends:** Google Drive (`drive.file` / `appDataFolder` scope), OneDrive (`special/approot`), companion server (§20). All three are "app folder + custom metadata" — that's why one interface fits.
- **OAuth realities:** PKCE SPA flows; client IDs are public and ship with the official PWA, but redirect URIs are origin-locked, so **self-hosters must register their own client IDs** (deployment docs). Only non-restricted scopes (`drive.file`/appdata) — never full-drive — which keeps Voland out of restricted-scope verification audits. Occasional re-auth popups are the accepted design (provider token policies differ; Safari ITP makes silent renewal unreliable) — and they work under §16's strict `same-origin` COOP (required for cross-origin isolation, which severs `window.opener` regardless of COOP value) because the callback page hands the result back via `BroadcastChannel`, not `window.opener`, per §16.
- **Optional E2E encryption:** WebCrypto AES-GCM with a user passphrase, so the provider cannot read saves. Off by default; enabling it shows a "lost passphrase = lost backups" warning.
- **Timing:** pushes hook the save-sync worker's existing OPFS write-serialization point — after write quiesce / session end, never mid-write.

### Filesystem Access API handles — and the non-Chromium fallback

Directory/file handles persist in IndexedDB; permission is re-confirmed once per browser session via `handle.requestPermission({ mode: "read" })`.

The picker methods (`showDirectoryPicker` etc.) are **permanently Chromium-only**: Mozilla holds a negative standards position and Apple has not committed to shipping them. This is a standards split, not a lag — and with WebGPU cross-browser and the web build on wasm32 (§4), FSA pickers are the *only* thing between Safari 26 / Firefox users and running Voland, so the fallback is a requirement, not a nicety:

- **Fallback path (Firefox, Safari):** `<input type="file" multiple>` per session. Hold the returned `File` objects; random access works fine via `blob.slice()` for RomFS reads. No persistence — the user re-picks their game files each session, with a one-line banner explaining why. Feature-detect on `"showDirectoryPicker" in window`.
- **Never** fall back to copying multi-GB game files into OPFS.
- Large mod packs on non-Chromium follow the same per-session pattern.

Both paths end in `File` objects: a handle's `getFile()` on Chromium, the input element elsewhere. So the CPU Worker receives `File[]` (§16; a title is several NCAs) and reads slices synchronously with `FileReaderSync`, which dedicated workers have. That is how `byte_source`'s synchronous read callback is served on web (§12). The worker keeps the file until the next load, because `fsp-srv` reads the RomFS while the program runs (v3.66).

### OPFS sync access handles

Cache reads on hot paths use `createSyncAccessHandle()` inside a Worker — synchronous, no promise overhead. Never the async OPFS API on a hot path. Unchanged from v2.

### Save states: the contract binds now (v3.29)

Save states appear in the worker protocol (§16) and the companion app (§22) and land in Phase 7, but their contract binds now, while the HLE services are being written:

- **Captured:** the guest RAM pages `page_allocator` has handed out, every guest thread's `CPU_State`, kernel objects and the handle table, every HLE service's state, virtual time (§7), and the guest-visible GPU state (syncpoints, nvdrv and nvmap objects; guest GPU memory is guest RAM).
- **Rebuilt, never captured:** predecoded records, regions and table slots (§11), compiled modules, the renderer's caches.
- **Service state is plain data.** It holds guest addresses, handles and indices, never host pointers of any kind; interfaces are referenced by ID. §5's borrow rule already forbids storing host pointers. Each service also registers a versioned serialize/deserialize pair, and a service that can't serialize blocks save states, visibly, for the titles that reach it.
- **Versioned.** A state from another format version is refused, never migrated silently. The format is documented in `docs/SAVE_FORMAT.md` (planned, §2).

---

## 16. Web Platform Layer

### Required HTTP headers

**These headers must be set on every response or the entire architecture fails** (no cross-origin isolation → no shared memory):

```
Cross-Origin-Opener-Policy: same-origin
Cross-Origin-Embedder-Policy: require-corp
Content-Security-Policy: frame-ancestors 'none'
```

**Correction (verified against shipping Chromium, not assumed):** an earlier revision of this document specified `same-origin-allow-popups` here on the theory that it both enables `crossOriginIsolated` and lets OAuth popups (§15) retain opener access. Only the second half is true. Tested directly: `same-origin-allow-popups` + `require-corp` yields `crossOriginIsolated === false`; only strict `same-origin` yields `true`. The two properties `same-origin-allow-popups` was chosen for are not jointly available from COOP alone — cross-origin isolation requires the strict value. This is not a regression to fix later; it means Voland was never going to get both from one header, and doesn't need to: the §15 OAuth callback already uses `BroadcastChannel`, not `window.opener` (see "No window messaging API" below), so nothing about the popup flow actually depended on the weaker COOP value. Also **severs cross-origin openers** the same way `same-origin-allow-popups` would have (a cross-origin `window.open("voland.app")` lands in a different browsing-context group; the opener's WindowProxy detaches, postMessage is dead) — that property was never unique to the popups variant. Do not "fix" this back to `same-origin-allow-popups`; it silently disables cross-origin isolation while looking correct in code review.

`frame-ancestors 'none'` is **load-bearing for the consent architecture**, not hygiene: an embedding iframe gets a message channel and, worse, UI redressing of the §19/§20 consent prompts — a clickjacked consent button defeats every override/bridge/CA control in the system. The main build is never embeddable; the sole exception is the kiosk build below, which is embeddable precisely because those consent surfaces don't exist in it.

**No `script-src`, and any future one must include `'wasm-unsafe-eval'`.** `wasm_jit` compiles generated module bytes at runtime (§11). A `script-src` without that source would make the JIT stop compiling while the interpreter kept running: a performance cliff with no error a user would see (WASM_JIT.md J9).

### Kiosk build (build-time flag, self-host only)

A separate build artifact for creators previewing **their own homebrew** (Patreon-preview pattern: embed a playable build on their own site). Shaped as a *reduction* of surface, never an addition of API:

- **Build-time, separate artifact.** `-DKIOSK=1` produces it; the official deployment never ships it, dormant or otherwise — compiled-out code cannot be socially engineered on ("enable the flag to use our integration" has no target on the main instance).
- **Pinned title (or small picker), auto-boot.** Library, settings, repositories, save-sync configuration, server directory, override sets: **absent from the bundle**, not hidden.
- **NRO only — the line that makes this shippable.** A kiosk instance serves its title from its own origin, i.e., it is a hosted-game player. Restricted to the homebrew format, that means creators distributing their own work; accepting NCA would make it a first-party piracy-portal frontend whose predominant foreseeable use violates §1.6's spirit. Commercial titles structurally cannot be repackaged as NROs; the loader in this build refuses everything else.
- **Embedding allowed, operator-scoped:** the operator configures a `frame-ancestors` allowlist for their site. Safe here and only here — no consent prompts exist to clickjack.
- **Embedding is technically expensive for the embedder — say so up front.** A `crossOriginIsolated` iframe requires the **embedder's top-level page** to serve COOP+COEP and delegate `allow="cross-origin-isolated"` on the frame; COEP breaks every non-CORP resource that page loads (video embeds, ad scripts, most CDN images). Consequences, in order of recommendation: (1) **standalone kiosk page + link** (styled, branded via `kiosk.json`) — zero embedder burden, what most creators should do; (2) **same-origin embedding** (kiosk served under a path of the creator's origin) — the page still pays COI but no cross-origin delegation; (3) cross-origin iframe — only for sites prepared to go fully cross-origin-isolated. Without this note the kiosk build generates "SharedArrayBuffer undefined in my iframe" reports forever.
- **Scroll-out pause needs no messaging:** the kiosk self-observes top-viewport intersection (`IntersectionObserver`, implicit root — the ad-visibility mechanism) and auto-pauses when scrolled out — closing the one legitimate "but embedders need a pause API" objection without a listener.
- **Configuration, not messaging:** a static `kiosk.json` served by the instance (title, branding, control hints) covers everything an embedding page legitimately needs. **No postMessage API exists in this build either** — the §16 no-window-messaging rule is unconditional; the kiosk use case is declarative start-state, which is config, not conversation.
- Saves persist in the kiosk origin's OPFS (patrons keep progress); the origin split means nothing from a user's main Voland — tokens, library, handles — exists on the creator's instance.
- The §16 link parameters are **not recognized** in this build: `?add-repo=` has no UI to open, and `?join=` presumes companion-server configuration that doesn't exist here. The kiosk parses zero query parameters.

### No window messaging API

There is no postMessage configuration surface, and none will be added. The sanctioned link actions (`?add-repo=`, `?join=` above) already have a channel — the URL: static, address-bar-visible, one-shot, user-initiated. Window messaging is that channel minus every one of those properties — invisible, repeatable, programmatic — i.e., automation of exactly the flows this design makes deliberately manual. With COOP severing openers and `frame-ancestors 'none'` banning embedders, no legitimate sender exists.

Enforcement is structural: **zero `message` listeners on window/document anywhere in the codebase** (review-greppable; worker-scoped postMessage is unaffected). The one flow that traditionally wants opener messaging — the §15 OAuth popup callback — uses `BroadcastChannel` instead: same-origin by construction, validated against the PKCE state nonce, so no window listener ever exists to attack or to scope-creep.

Set in hosting config AND re-injected by the Service Worker on cached responses. **The SW-injection path requires one reload:** on the first-ever visit, the SW isn't controlling the page yet, so `crossOriginIsolated` is false even after registration. Boot handles this explicitly (step 2 below) — without it, self-hosted deployments file "SharedArrayBuffer undefined" bugs forever. Self-hosters should set real headers and treat SW injection as fallback only; this is documented in the deployment notes.

### Boot sequence

```mermaid
flowchart TD
    START["main.ts boot()"]
    SWREG["register Service Worker"]
    COI{"crossOriginIsolated?"}
    RELOAD["SW newly activated +<br/>no controller before?<br/>→ one guarded reload"]
    FATAL["fatal error (specific cause)"]
    WGPU{"navigator.gpu?"}
    OPFS{"OPFS available?"}
    LOCK{"instance lock<br/>(Web Locks) acquired?"}
    MEM["create ONE WebAssembly.Memory<br/>(shared, wasm32,<br/>initial === maximum<br/>= 65535 pages)"]
    MEMFAIL{"allocation<br/>succeeded?"}
    CANVAS["transfer canvas →<br/>OffscreenCanvas"]
    WORKERS["start cpu.worker (instantiates core,<br/>reads layout_get()),<br/>gpu.worker, register audio worklet"]
    LAYOUT["cpu.worker posts layout offsets<br/>back to main → forwarded to<br/>gpu.worker + worklet processorOptions"]
    APP["mount Solid.js app"]

    START --> SWREG --> COI
    COI -->|"no"| RELOAD
    RELOAD -->|"already reloaded once"| FATAL
    COI -->|yes| WGPU
    WGPU -->|no| FATAL
    WGPU -->|yes| OPFS
    OPFS -->|no| FATAL
    OPFS -->|yes| LOCK
    LOCK -->|"no: running<br/>in another tab"| FATAL
    LOCK -->|yes| MEM
    MEM --> MEMFAIL
    MEMFAIL -->|"no (see risk register)"| FATAL
    MEMFAIL -->|yes| CANVAS --> WORKERS --> LAYOUT --> APP
```

```typescript
// platform/web/src/main.ts (abridged)
async function boot(): Promise<void> {
  if ("serviceWorker" in navigator) {
    await navigator.serviceWorker.register("/sw.ts", { type: "module" });
  }

  if (!crossOriginIsolated) {
    // First visit under SW-injected headers: reload once so the SW controls
    // the page. Guarded to prevent loops; real headers make this a no-op.
    if (!sessionStorage.getItem("coi-reload-attempted")) {
      sessionStorage.setItem("coi-reload-attempted", "1");
      await navigator.serviceWorker.ready;
      location.reload();
      return;
    }
    showFatalError("Cross-origin isolation is not active. Ensure the server sets COOP and COEP headers.");
    return;
  }

  if (!("gpu" in navigator)) {
    showFatalError("WebGPU is not available. Update your browser (WebGPU is Baseline since Jan 2026: Chrome/Edge 113+, Safari 26+, Firefox 141+; Firefox on Linux/Android is still rolling out).");
    return;
  }
  if (!("storage" in navigator) || !("getDirectory" in navigator.storage)) {
    showFatalError("Origin Private Filesystem (OPFS) is not available.");
    return;
  }

  // One instance per origin (§16, below): a second tab allocates nothing.
  if (!(await acquireInstanceLock())) {      // navigator.locks, ifAvailable: true
    showFatalError("Voland is already running in another tab.");
    return;
  }

  // ONE memory. Guest RAM lives inside it (§4). No separate SABs.
  // wasm32 (v3.29): Number page counts and no `address` key. memory64
  // needed `address: "i64"` with BigInt counts (an `index` key is
  // silently ignored); §4 keeps that for Switch 2.
  let memory: WebAssembly.Memory;
  try {
    memory = new WebAssembly.Memory({
      initial: TOTAL_MEMORY_PAGES,   // 65535: 4 GiB minus one 64KB page (§4)
      maximum: TOTAL_MEMORY_PAGES,   // fixed: views never go stale
      shared:  true,
    });
  } catch {
    showFatalError("Could not allocate emulator memory (~4GB). Your browser or device limits shared memory; use a native build.");
    return;
  }

  const canvas    = document.getElementById("game") as HTMLCanvasElement;
  const offscreen = canvas.transferControlToOffscreen();

  const cpuWorker = new Worker("workers/cpu.worker.ts", { type: "module" });
  const gpuWorker = new Worker("workers/gpu.worker.ts", { type: "module" });

  cpuWorker.postMessage({ type: "init", memory });
  // cpu.worker instantiates the core module with `memory`, calls
  // emulator_create() → layout_get(), and posts the layout back:
  const layout = await onceMessage<MemoryLayout>(cpuWorker, "layout");

  gpuWorker.postMessage({ type: "init", canvas: offscreen, memory, layout }, [offscreen]);

  const audioContext = new AudioContext({ sampleRate: 48000 }); // Switch-native rate (§14)
  await audioContext.audioWorklet.addModule("worklets/audio-output.worklet.ts");
  const node = new AudioWorkletNode(audioContext, "voland-audio-output", {
    processorOptions: { buffer: memory.buffer, audioRingBase: layout.audioRingBase },
  });
  node.connect(audioContext.destination);

  startInputWriter(memory, layout);  // §18: seqlock writes each rAF
  mountApp({ cpuWorker, gpuWorker, memory, layout });
}
```

### Visibility handling

`requestAnimationFrame` stops in hidden tabs, freezing input writes; audio may keep pulling. Emulation **auto-pauses on `visibilitychange` to hidden** (a lifecycle postMessage to the CPU worker) and resumes on visible. This is the policy, written down so nobody "fixes" the frozen-input symptom instead.

**Pause is never when state becomes durable** (v3.55). iOS can kill a hidden or memory-pressed tab without firing another event, `pagehide` included. So nothing waits for pause, `pagehide` or unload to be written: saves reach OPFS when the guest commits them (§15).

### Allocation order and reloads (v3.55)

The guarded cross-origin-isolation reload in the boot sequence runs before the memory is created. A first visit therefore allocates once, in a page that has allocated nothing large. Two rules follow from the reload report in the browser table's notes (below):

- **The `WebAssembly.Memory` is the first large allocation**, and JS-side buffers stay small views or short-lived copies. The boot sequence already has this order; it is now a rule.
- **A failed allocation on a reload is reported as possibly transient.** When the navigation type is `reload`, the fatal message asks the user to close the tab and open Voland in a new one, before it suggests a native build. This is specified, not implemented: `main.ts` reports one message today.

### Routing

Navigation API intercepts client-side navigation; the Service Worker serves `index.html` for all navigate requests (hard refresh at `/game/:titleId` works). Route table and `startViewTransition` wrapping as in v2:

```typescript
const routes = [
  { pattern: /^\/$/, view: "library" },
  { pattern: /^\/settings(\/(graphics|controls|audio))?\/?$/, view: "settings" },
  { pattern: /^\/game\/([0-9A-Fa-f]{16})\/?$/, view: "game", param: "titleId" },
  { pattern: /^\/game\/([0-9A-Fa-f]{16})\/(saves|mods)\/?$/, view: "game-sub", param: "titleId" },
  { pattern: /^\/compatibility\/?$/, view: "compatibility" },
] as const;
```

### Link parameters — prefill, never perform

Exactly two query parameters are recognized; both open the corresponding manual UI pre-filled, mutate nothing before the user acts, and label the prompt as externally linked with zero inherited trust:

- `?add-repo=<https-url>` — opens the §19 add-repository prompt ("Add to Voland" buttons on community sites).
- `?join=<room-code>` — opens the §20 room-join flow (multiplayer invite links). Codes are short-TTL rendezvous values; the param must never be reused for long-lived secrets (URLs leak via history and referrer).

Rules: **references only, never payloads** — no inline manifests, host lists, or base64 blobs (rejected at parse; untraceable inline data bypasses the repo accountability model). One pending link-prompt at a time. Params arriving during active emulation queue to the library view — a link never raises a consent prompt over gameplay. **Nothing else is URL-addressable, categorically:** servers, DNS overrides, CA trust, bridge approvals, and sync backends are reachable only through their entry-driven consent flows; a query param into those prompts is an attacker-composable deep link that prompt fatigue converts into approval. Auto-add with undo is prohibited — undo-framing is perform-then-ask.

### Worker message protocol — lifecycle only

Per §6, per-frame data (input, frames, audio, GPU commands) never travels over postMessage. What remains:

```typescript
// Main → CPU Worker
type MainToCPUMessage =
  | { type: "init";       memory: WebAssembly.Memory }
  | { type: "load-game";  titleId: string; files: readonly File[] }  // every NCA of the title (§15)
  | { type: "pause" } | { type: "resume" }
  | { type: "gpu-ready" }   // the renderer can carry out GPU commands (§13)
  | { type: "save-state"; slot: number } | { type: "load-state"; slot: number }  // Phase 7 (§15)
  | { type: "controller-connected";    index: number; profileId: string }
  | { type: "controller-disconnected"; index: number };

// CPU Worker → Main
type CPUToMainMessage =
  | { type: "layout";      layout: MemoryLayout; layoutPtr: number }
  | { type: "gpu-handed-over" }  // the command ring is the renderer's from now on
  | { type: "fps";         value: number }
  | { type: "game-loaded"; titleId: string; title: string }
  | { type: "error";       message: string }
  | { type: "halted" };

// Main → GPU Worker
type MainToGPUMessage =
  | { type: "init";   canvas: OffscreenCanvas; memory: WebAssembly.Memory; layout: MemoryLayout; layoutPtr: number }
  | { type: "drain" }      // once, after "gpu-handed-over"
  | { type: "resize"; width: number; height: number };

// CPU Worker ↔ Compiler Worker (dedicated, §11: batches of region functions).
// The compiler is stateless: the PTC holds bodies the core assembles itself
// (WASM_JIT.md J9, J10), so no cache key travels here.
type CPUToCompilerMessage = {
  readonly batchId: number;
  readonly bytes:   ArrayBuffer;   // transferred: a copy of one batch module
};
type CompilerToCPUMessage =
  | { readonly batchId: number; readonly module: WebAssembly.Module }
  | { readonly batchId: number; readonly error:  string };
```

The CPU Worker handles these between slices, so a message waits at most one slice (about 4ms) after it is posted (§6).

### Service Worker

The worker serves **one whole build, the newest one** (v3.91), with `addCrossOriginIsolationHeaders()` applied to every served response:

| Request | Strategy |
|---|---|
| Navigation, any route | `index.html` from the network, past the browser's HTTP cache; the stored one when the server can't be reached or answers with an error |
| `/assets/` | cache-first: every name there is made from the file's contents |
| `/api/` | network only |
| Anything else | network-first |

- **JavaScript, core and renderer come from the same build.** `index.html` names the page's JavaScript, and that names the C modules. For this the production build (`platform/web/build-files.ts`) puts the four module files into `/assets/core-<hash>/`, with one hash over all four. If a deploy lands while a page loads, a file of the old build is missing and the load fails. It never gets the new build's file instead, and a reload repairs it.
- **The stored page always works offline.** `index.html` lists its build's files in `<meta name="voland-files">`. The worker stores a new `index.html` only once it has all of them, and until then keeps the previous build, whole. It then deletes the files that neither of the two builds uses.
- **`/core/` stays in the build's output** as an unhashed copy of `public/core`, which the browser tests read. The page doesn't use it.

*Deviation from v2 (v3.91):* v2 had the shell and `.wasm` cache-first. Returning visitors then kept the first `index.html` they had ever loaded, and after a deploy its scripts were gone from the server. A navigation now costs one small request.

**The core module streams, and that constrains how it is served** (v3.32). Emscripten's glue loads `switch_core.wasm` with `instantiateStreaming` when it can; this has to be confirmed on the first web build that serves the core.
- Every engine rejects the stream unless the response is CORS-same-origin, has an OK status, and is typed `application/wasm`.
- Chrome compares the whole `Content-Type` header, so `application/wasm; charset=utf-8` fails.
- A rejected stream doesn't fail the boot. The glue falls back to compiling an ArrayBuffer, which silently loses Chrome's code cache (§11).

So every server Voland documents (dev, e2e and self-hosting) sends exactly `Content-Type: application/wasm`, and the service worker's header injection preserves it. A check that fails the e2e on the glue's fallback warning belongs with this rule; it is not written yet. Whether Chrome keeps its code cache for a module this service worker serves from Cache Storage is open (WASM_JIT.md J17 question 10).

### Progressive enhancement

Capability detection (`webGPU`, `opfs`, `crossOriginIsolated`, `showDirectoryPicker`, WebHID, WebNFC, wake lock, vibration) as in v2; hard requirements fail at boot, the rest degrade per-feature.

### One instance per origin (v3.29)

Boot takes a Web Lock (`navigator.locks`, `ifAvailable: true`) and holds it for the page's lifetime. A second tab that can't get it shows "already running" and allocates nothing. Two instances would mean two ~4 GiB allocations, a fight over OPFS's exclusive sync access handles (the PTC and pipeline cache, §15), and two writers for one title's saves.

### Browser requirements (v3.29)

One table for every browser fact this document relies on.

| Feature | Needed for | Chromium | Firefox | Safari | Asserted by e2e |
|---|---|---|---|---|---|
| Cross-origin isolation (`SharedArrayBuffer`) | §4, §6 | 92 | 79 | 15.2 | Chromium |
| Shared wasm32 memory of 65535 pages | §4 | verified (Playwright build, v3.31) | to verify | verified (Playwright WebKit 26.6, macOS, v3.31); verified by hand on Safari 27.2 (macOS) and an iPhone 15 Plus (iOS 27.2), v3.55 | Chromium, Firefox, WebKit |
| Wasm SIMD128 | §10, §24 | 91 | 89 | 16.4 | — |
| `Atomics.waitAsync` | §6 | 87 | 145 | 16.4 | — |
| WebGPU | §13 | 113 | 141 (Windows; Linux and Android rolling out) | 26 | — |
| WebGPU in a worker (transferred `OffscreenCanvas`) | §6, §13 | current | current | 26 | Chromium in CI (software adapter, v3.56); others where an adapter exists |
| OPFS sync access handles in workers | §15 | 102 | 111 | to verify | — |
| Web Locks | §16 | 69 | 96 | 15.4 | — |
| AudioWorklet | §14 | 66 | 76 | 14.1 | — |
| WebCodecs `VideoDecoder` (Phase 6) | §13 | 94 | 130 | 16.4 | — |
| memory64 | not required (§4) | 133 | 134 | 27.2: shared `i64` memory constructs, checked by hand with no feature flags set (v3.55); webassembly.org's feature data still lists a flag | — |
| Resident memory in a tab (Safari) | §4, §17, §28 | not measured | not measured | macOS, Safari 27.2: all 4095 MiB written, tab survived (machine RAM not recorded). iPhone 15 Plus (6 GB), iOS 27.2: tab killed in all 20 runs; the last finished step averaged 1995 MiB of 4095 (median 1984, min 1920, max 2304), with the first five runs reaching further (mean 2131) and the last ten all landing in 1920 to 1984 (v3.55) | — |
| Resident memory outside Safari (iOS, native test app) | §4, §17, §28 | not measured | not measured | iPhone 15 Plus (6 GB, 5661 MiB reported), iOS 27.2, free Personal Team, no entitlements. App process: `os_proc_available_memory()` plus footprint gave 3071 MiB in every safe run, and all 6 run-to-death runs were killed at the step after 3008 MiB written (footprint 3025 to 3030). `WKWebView` content process in the same app: killed in all 13 runs, last finished step mean 2599 MiB (median 2624, min 2176, max 2880) (v3.55) | — |

The browser columns give the first release with the feature, from vendor release notes; they were recorded in v3.29 and Voland has not verified them, except where a cell says "verified". "To verify" means nobody has checked. The last column is what the Playwright e2e asserts today. Since v3.31 `playwright.config.ts` runs Chromium, Firefox and WebKit projects, because Safari is the reason the core is wasm32. Each project asserts the 65535-page shared allocation in that engine on a page served with Voland's real COOP/COEP headers. The full boot path is asserted wherever the engine build exposes `navigator.gpu`: boot allocates only after the WebGPU and OPFS gates (above), so an engine build without WebGPU stops before allocating, and that test is skipped with its reason instead of passing. Where the compiled core is served (CI), the boot test also asserts the layout handshake's guest RAM size (§4).

The v3.55 hand checks ran from a throwaway test page outside the repository, served with the same COOP/COEP headers, so nothing in CI covers them. The resident-memory row wrote random (incompressible) data to every page, in steps of 16 to 256 MiB, until the tab died. The iOS result is 20 runs on one device, almost all in 64 MiB steps (one in 16 MiB), from a page that does no allocation work at load. Four earlier runs read by hand on a coarser page (1792 to 2560 MiB) are not counted. The kill point sat at about 1.9 to 2.0 GiB of written data, close to a third of the phone's 6 GB, but the early runs reached further and the cause of that drift is not known. The figure is written data, so the process's own overhead sits on top of it. Whether the limit scales with the device's RAM is unknown, and other iPhone models have not been measured. The native figures come from a throwaway Xcode test app outside the repository, signed with a free Personal Team and no entitlements. It fills memory with random data in 64 MiB steps, once in the app process and once inside a `WKWebView` (a separate WebContent process, as a Safari tab is). The app's own cap was constant: every safe run read 3071 MiB and every death run ended at the same step. The web process's kill point varied: 13 runs in two sessions under different conditions, with means of 2560 (8 runs) and 2662 (5 runs) and overlapping ranges, so no difference between the conditions is established. Two earlier runs (2432 and 2560) are not counted. A WebContent process is not charged to the app's footprint, so the two caps are separate. Safari's tab (mean 1995) sits about 600 MiB below a bare `WKWebView` (mean 2599); the cause is unknown. Other tabs and processes, and the Safari page's shared `WebAssembly.Memory` against the test app's plain `Uint8Array` chunks, are candidates. Every native run used the build that carries the Game Mode keys and games category; the build without them was not run, so an effect of the category is not excluded, though the limit did not move between runs.

Three properties of these figures bound how far they can be read (v3.55):

- **They are a worst case for data.** Random data does not compress. iOS compresses memory under pressure, and a title's RAM holds zero pages, code and repeated assets, which do compress. How iOS charges compressed pages against the limit is not established here, so a real title may hold more than these figures show. A run with realistic data is listed in §28.
- **They hold for one OS release.** Users of MeloNX, a Ryujinx-based iOS emulator, report on Apple's developer forums that an iPadOS 26.4 update cut an 8 GB iPad from about 6 GB to about 3 GB. Voland has not checked this. Each figure carries its iOS version and is rerun on each major iOS release.
- **They may depend on reloads.** WebKit bug 269777 (2024, iOS 17) reports allocatable wasm memory falling from about 1 GB on a first visit to about 300–500 MB after a reload, on one reporter's devices. WebKit traced it to wasm memories and `SharedArrayBuffer`s sharing one reserved region, the Gigacage (bug 269937), and enlarged that region in 2024 (bugs 272171 and 272217). No Safari release is named for the fix. The test page did not record whether each run started from a fresh load or from Safari reloading the killed tab, and the early runs' drift is unexplained, so a reload effect is not excluded.

---

## 17. Native Platform Layers

All native platforms link the C core directly. No IPC between UI and core — function calls through the backend vtables. On native, §4's linear memory is one large anonymous mapping; the layout code is identical.

### Platform matrix

| Platform | UI | Renderer | Audio | CPU execution | Distribution |
|---|---|---|---|---|---|
| Web | Solid.js | WebGPU | AudioWorklet (§14) | `wasm_jit` → the browser's WASM tiers | URL / PWA |
| iOS / iPadOS | SwiftUI | WebGPU-native (Dawn→Metal) | CoreAudio | predecoded interpreter (no native JIT, below) | Sideload (AltStore) |
| tvOS / visionOS | SwiftUI (+focus / RealityKit) | WebGPU-native (Dawn→Metal) / CompositorServices | CoreAudio | predecoded interpreter | Sideload |
| Android / Android TV | Jetpack Compose | WebGPU-native (Dawn→Vulkan); Vulkan tier 2 | AAudio | predecoded interpreter | APK sideload |
| macOS | SwiftUI | WebGPU-native (Dawn→Metal) | CoreAudio | predecoded interpreter; ballistic-x86 on Intel Macs once unlocked (§10) | Direct download, notarised |
| Windows | Qt over voland-cli core | WebGPU-native (Dawn→D3D12); Vulkan tier 2 | WASAPI | predecoded interpreter; ballistic-x86 once unlocked (§10) | Direct download |
| Linux | Qt over voland-cli core | WebGPU-native (Dawn→Vulkan); Vulkan tier 2 | PipeWire | predecoded interpreter; ballistic-x86 once unlocked (§10) | Direct download |

No native build JITs on an ARM64 host (v3.29): `wasm_jit` is web-only and Ballistic is x86-only (§10). On ARM64 devices the web build, running in the platform's browser, is the fast path.

**Desktop UI is Qt, deliberately.** WinUI 3 + GTK would replace one codebase with two (and add C++/WinRT) for zero functional gain — and Voland already carries SwiftUI, Compose, and Solid.js. UI count is a **security variable**: every toolkit reimplements the §19/§20 consent flows, whose wording and structure are load-bearing. All UI implementations render those screens from a normative spec, `docs/CONSENT_FLOWS.md` — toolkit divergence in consent language is a review rejection.

### UI strategy: share logic, not pixels

The four UI codebases are already family-level abstractions — SwiftUI (5 Apple targets), Compose (Android + TV), Qt (Windows/Linux), Solid (web): four codebases, ten targets. Cross-platform toolkits don't beat that arithmetic here, and proposals get redirected to this section:

- **React Native**: RN-Windows/macOS in maintenance limbo, tvOS a community fork, no Linux, and react-native-web would rebuild the flagship PWA on RN's weakest target. SwiftUI and Solid survive anyway → merges ~1 codebase, adds a JS runtime and Metro/bridge tooling to every native build.
- **Flutter**: canvas-rendered web (disqualifying for the primary PWA), no tvOS/visionOS, weak D-pad focus — the entire interaction model of the living-room targets — plus Dart in the stack.
- **A bespoke abstractor**: a UI framework project inside an emulator project, serving a thin chrome (library grid, settings, mod manager, consent dialogs). No.
- Under *any* abstractor, the hard seams stay per-platform native: render-surface embedding (Dawn swapchain), input latency path, file access. Toolkits abstract the chrome and complicate the seams.

What actually kills duplication:

1. **Settings are a schema, not screens** — one declarative definition (keys, types, ranges, dependencies, per-platform visibility) rendered by a generic form renderer per toolkit: written once + four thin renderers.
2. **Consent flows are state machines in CONSENT_FLOWS.md** — states, mandatory displayed fields, transition guards — with conformance tests per UI, converting "divergence is a review rejection" from reviewer vigilance into a CI check.
3. **Models live in the core**; toolkits render state, never own it.

One consolidation has defensible arithmetic and is the named Phase 8 revisit option if Qt friction materializes: **Compose Multiplatform** — already in the stack, CMP iOS stable, Compose Desktop retires Qt (→ three codebases) at the price of a bundled JVM on desktop. Not adopted now; recorded so the next toolkit proposal is compared against the one that could actually merge more than it adds.

### voland-cli: the first desktop artifact

The desktop core ships first as a CLI with **zero Qt dependency** — because the test infrastructure requires it, not as a convenience: Phase 3/4 golden-image tests and native differential runs (interpreter vs. Unicorn, and vs. ballistic-x86 if integrated; `wasm_jit` differentials run under Node and headless Chrome, §10) need a headless runner (offscreen render-to-texture via Dawn, hash, exit code). Subcommands: `run` (headless or windowed), `verify-dump` (hash-check decrypted input without booting), `ptc-precompile`, `cache` (inspect/evict), `save-export`/`save-import`. CI links voland-cli, never a GUI toolkit. The Phase 8 Qt app is a frontend over the same core — by then battle-tested by every CI run since Phase 3 — and the CLI doubles as the integration point for launcher frontends (EmulationStation-class).

*As landed (v3.59), the headless runner.* `platform/cli/`: a `voland_cli` library, so tests drive whole commands in process, and a `voland-cli` program. `cli.h` has the report line and exit codes, `options.h` the options.

- **`run <file>`** loads a decrypted NCA or an NRO and calls `emulator_run_slice` one quantum at a time in deterministic mode, until the frame goal, the program's end, a stop, a deadlock or the virtual time limit (`runner.h`). The same file and options give the same result on every host.
- **`test-frame`** publishes the core's diagnostic frame (§6) and takes it down the same path. `run --frames` has only synthesized programs in its tests; since v3.64 one of them shows its frame the way homebrew does, through `sm:`, `nvdrv` and `vi:` (`tests/frame_program.h`).
- **Hash:** SHA-256 over the frame as a binary PPM, alpha left out. `--dump-frame` writes those exact bytes, so `sha256sum` on the dump gives the reported hash.
- **Sound** (v3.81): `run --dump-audio` writes what was played as a WAV file, and `--expect-audio-hash` checks the SHA-256 of its samples (`audio_capture.h`). Time in which nothing plays is not recorded.
- **`--renderer webgpu`** draws the frame into a texture and reads it back (`offscreen.h`). The colours must equal the published frame's exactly, on every adapter. Since v3.71 the drawing is the shared renderer's (§13), fed through the framebuffer slots as on the web; the CLI makes the device and reads the result back. Since v3.75 `run` also has it carry out the program's GPU commands; without the option draws are skipped.
- **Dawn** is one release of `github.com/google/dawn`, pinned by tag, commit and SHA-256 in `cmake/Dawn.cmake`, used unmodified and downloaded only by the `native-cli` preset (§24). The code uses the standard `webgpu.h` and waits only with `wgpuInstanceProcessEvents`, to keep wgpu-native viable; it has not been built against wgpu-native.
- **No binary linked with Dawn is distributed yet.** Voland's licence is GPL-2.0 without "or later". Dawn is BSD, but it contains Apache-2.0 code (Abseil, SPIRV-Tools), which the FSF considers incompatible with GPLv2 alone. The maintainers settle this before any such binary ships; the native apps above have the same question.
- **Deviations:** one `platform/cli/` directory for all native hosts, not `platform/{windows,linux}/`; no host thread yet (§6); only `run`, `test-frame` and `help`, the other subcommands wait for the subsystems behind them.

**Xbox is demoted from the committed matrix to exploratory.** Three reasons, each sufficient: Dev-Mode sideloaded apps are memory-capped on older hardware well below Voland's ~4GB working set (must be re-verified against current caps per console generation before any commitment); the WinUI 2 / UWP stack is deprecated; and it competes for effort with platforms that reach more users. Two more make it categorical: JIT is Dev-Mode-only (retail UWP bans dynamic code generation, so distribution is a null set), and even the browser path fails — Edge on Xbox lives under the same memory regime, so the boot-time ~4GB allocation is refused at step one. **The exit condition is platform convergence, not porting effort:** if Microsoft's Windows/Xbox convergence direction ships consoles that run Windows applications, the Windows build works there unmodified and this row resurrects for free. Until then, no Xbox-specific code is written.

### iOS: no native JIT; the web build is the fast path (v3.29)

The native iOS app runs the predecoded interpreter. There is no native JIT on ARM64 hosts (§10), so the `dynamic-codesigning` entitlement buys nothing, and v3.29 drops it (through v3.28 this section asked for it). Safari's own engine compiles `wasm_jit` output with no entitlement, so on iOS the PWA is the fast path, for titles whose resident guest RAM fits what iOS lets a tab hold. iOS Safari accepts the ~4 GiB shared allocation, but on an iPhone 15 Plus (iOS 27.2) the tab was killed at about 1.9 to 2.0 GiB of it being written (mean 1995 MiB over 20 runs) (§16 browser table, §28), well under the 3333 MiB of guest RAM. Heavier titles will not run in the PWA on that hardware. A native app on the same phone, with no entitlement, was measured to hold 3071 MiB (killed at about 3.0 GiB written), still short of the 3333 MiB of guest RAM before the host's own memory; a `WKWebView` content process held 2.6 GiB on average (§16 browser table). The memory entitlements (`increased-memory-limit`, `extended-virtual-addressing`) need a paid developer account and are untried. Apple's sideloading policy now affects only the native app's distribution, not performance.

**What MeloNX shows** (v3.55). MeloNX is a Ryujinx-based iOS emulator. These points come from its repository and README, read in November 2026; Voland has measured none of them.

- **The memory entitlement is the lever.** MeloNX declares `increased-memory-limit`, and its README calls it required on every device and says 8 GB and 12 GB iPhones share a limit of about 6 GB. If that holds, an entitled native build clears the 3333 MiB of guest RAM, so the entitled measurement comes first in §28's list.
- **The guest address space needs no `extended-virtual-addressing`.** MeloNX maps guest memory onto host addresses and reserves the guest address space on the host, which is why it needs that entitlement on smaller devices. Voland's softmmu (§5) never reserves the 39-bit guest space. The native build reserves guest physical RAM and the host budget, about 4 GiB in all, as the web build does. Whether a reservation that size fits iOS's default address-space limit without the entitlement is not measured: the test app above allocated in 64 MiB chunks.
- **Untouched pages stay out of the footprint.** MeloNX skips zero-filling freshly mapped guest pages on iOS, so they never become resident. §4's never-touch-eagerly rule is the same idea.
- **Lifecycle.** MeloNX pauses when its scene leaves the active state, not only on entering the background. It handles neither memory warnings nor thermal state; the process is simply killed. Voland's native app pauses the same way and writes saves when the guest commits them (§15). It records memory warnings in the trace buffer with the bound on resident guest RAM (§4). A thermal policy is still open.

---

## 18. Input Handling

### Transport: seqlock region in linear memory, not postMessage

v2 forwarded gamepad state via postMessage every rAF: per-frame allocation, a task-queue hop of latency, and dead input in throttled tabs. Replaced by direct shared-memory writes:

```
INPUT_REGION_BASE: per controller slot (×8, 64 bytes; v3.29 adds motion):
  +0    sequence counter (u32, atomic)   // seqlock
  +4    buttons bitmask  (u32)
  +8    axes             (8 × i16)
  +24   flags            (u32: bit 0 connected, bits 1-3 style, bits 8+ profile id)
  +28   motion sample    (u32: increments per new IMU sample; 0 = no sensor)
  +32   accelerometer    (3 × f32, g)
  +44   gyroscope        (3 × f32, rad/s)
  +56   reserved         (8 bytes)
then one touch block (v3.29):
  +0    sequence counter (u32, atomic)   // seqlock
  +4    point count      (u32, ≤ 10)
  +8    points ×10       (finger id u32, x f32, y f32, in 1280×720 screen space)
```

**Implementation notes (§25 Phase 1).** The touch block is 128 bytes: 8 header bytes plus 10 points of 12 bytes. The region is 640 bytes (8 x 64 + 128), the output region 256. `seqlock_write_begin` uses a sequentially consistent fence, not a release fence: a release fence lets the plain payload stores that follow move above the odd sequence store, and the two-thread stress test in `tests/input_region_test.c` exists to catch exactly that. A reader that stays torn after `SEQLOCK_MAX_READ_RETRIES` (8) reports "not consistent" and the caller keeps its last snapshot. The C reader clamps a touch count above 10, so a hostile writer cannot steer a read outside the block.

**Values (v3.66).** Buttons are numbered as `hid:` numbers them, by the Switch's own labels: A, B, X, Y, left and right stick press, L, R, ZL, ZR, Plus, Minus, Left, Up, Right, Down, from bit 0. The writer has already swapped the face buttons of other pads. Axes 0 to 3 are left x, left y, right x and right y, with up and right positive and full scale 32767. The style is what the player wants to be: 0 automatic, 1 Pro Controller, 2 handheld, 3 a pair of Joy-Con, 4 left, 5 right. `input_region.h` and `bindings/input_region.ts` hold the same numbers, each checked against literals. The web page writes it as "Controller mapping" below says.

- **Main thread (writer), each rAF:** bump sequence to odd → write payload → bump to even (release ordering).
- **CPU Worker `hid:` service (reader), at guest HID poll rate:** read sequence (acquire); if odd, or changed across the payload read, retry. No torn reads, no waiting, no allocation.
- Connect/disconnect/profile changes go over postMessage (lifecycle events, §16).

**Output region (v3.29): rumble and player LEDs, CPU → main.** Games send vibration values and set player LEDs through `hid:`. Per-frame data can't ride postMessage, so it travels back the way input arrives:

```
OUTPUT_REGION_BASE: per controller slot (×8, 32 bytes):
  +0    sequence counter (u32, atomic)   // seqlock; writer = CPU Worker hid:
  +4    low band         (amplitude f32, frequency f32 Hz)
  +12   high band        (amplitude f32, frequency f32 Hz)
  +20   player LEDs      (u32 bitmask)
  +24   reserved         (8 bytes)
```

The main thread reads it each rAF and drives `GamepadHapticActuator` (dual-rumble) for standard pads, or HD Rumble reports over WebHID for Joy-Con and Pro Controllers.

Hidden-tab behavior is covered by the auto-pause policy in §16.

### Sources

```mermaid
flowchart LR
    GP["Gamepad API"]
    KB["Keyboard / pointer<br/>(canvas touch → touch block)"]
    HID["WebHID (Joy-Con,<br/>Pro Controller)"]
    NFC["WebNFC (physical amiibo,<br/>Chrome Android only)"]
    MOT["DeviceMotion (phones);<br/>Joy-Con / Pro IMU via WebHID"]
    MAIN["Main thread"]
    REGION["Input region<br/>(seqlock, linear memory)"]
    CPU["CPU Worker: hid:/nfc: HLE"]

    GP --> MAIN
    KB --> MAIN
    HID --> MAIN
    NFC --> MAIN
    MOT --> MAIN
    MAIN --> REGION --> CPU
```

### Controller mapping

Switch A/B and X/Y are swapped relative to the Standard Gamepad (Xbox) layout, so buttons are matched by position, not by label: a pad's bottom face button is the Switch's B.

*As landed (v3.68).* `src/input.ts` has the mapping (pure functions) and `src/input-capture.ts` the loop. Each rAF the main thread reads the gamepads and the held keys, and writes the slots whose state changed.

- **Gamepads:** only those with the browser's `standard` mapping, which is itself positional, so a Pro Controller needs no table of its own. Others are ignored with a line in the log, since their button order is unknown. The guide button is not passed on. Sticks get a radial dead zone of 0.1 and are held to the rim.
- **Slots:** a new gamepad takes the first free slot and keeps it until it is disconnected. The style is automatic.
- **Keyboard:** always player 1, together with the first gamepad, so a program has a controller from the start. Keys are physical (`KeyboardEvent.code`): left stick WASD, right stick TFGH, D-pad arrows, A B X Y on L K I J, L and R on Q and O, ZL and ZR on E and U, Plus on Enter, Minus on Backspace, stick presses on X and M. The shell lists them.
- **When keys are taken:** only while a program runs, not from a form control, and not together with Ctrl, Alt or Meta. Held keys are let go when the page loses focus or is hidden.
- **Not done:** remapping, touch, motion, WebHID, and driving rumble from the output region.

WebHID Joy-Con access (filters for 0x057E/0x2006–0x2009) and HD Rumble report forwarding as in v2 — progressive enhancement, Chrome-only, skipped silently elsewhere.

**npad style negotiation:** games request style sets per slot (single-Joy-Con horizontal, dual, pro, handheld); the hid shared-memory writer (§12) honors the requested style, including the button/axis remap horizontal single-Joy-Con implies. Designed in now — a retrofit touches every mapping table.

---

## 19. Mod System

### LayeredFS

```mermaid
flowchart TD
    REQ["Game requests<br/>/romfs/actor/Link.bfres"]
    M_A["OPFS: /mods/{titleId}/mod-a/..."]
    M_B["OPFS: /mods/{titleId}/mod-b/..."]
    BASE["Base game RomFS"]
    RET["Return file"]

    REQ -->|priority 1| M_A
    M_A -->|miss| M_B
    M_B -->|miss| BASE
    M_A -->|hit| RET
    M_B -->|hit| RET
    BASE --> RET
```

```typescript
interface ModMetadata {
  readonly id: string; readonly titleId: string;
  readonly name: string; readonly version: string;
  readonly enabled: boolean;
  readonly priority: number;      // lower = higher
  readonly sizeBytes: number; readonly installedAt: number;
  readonly source: "opfs" | "filesystem-handle";
  readonly sourceRepo?: string;   // repo URL if installed from a repository (below)
  readonly targetGameVersions?: readonly string[]; // title versions this mod targets
}
```

### Mod repositories (add-a-repo model)

Users add repositories by URL — a manifest-driven install/update mechanism modeled on Home Assistant add-on repos. Three constraints define it; each is a hard rule, not a v1 deferral.

**Voland ships zero repos.** No default repo, no featured/curated list, no built-in directory, no Voland-run index. Switch mod repos are saturated with Nintendo-derived assets; a default or curated repo makes Voland a distributor of that content — the §1.6 pattern. Voland ships only the *mechanism* (URL field + manifest spec), exactly the posture of the §20 DNS hook. The HA analogy breaks precisely here: HA can ship a default repo because automation containers aren't third-party IP.

**Guest-side content only; no host-side code — categorically.** The mod *type* is the security boundary:

- **Permitted (guest-side data):** RomFS/exefs replacements, IPS/pchtxt patches, and even executable *guest* code (NRO-style mods). To the host it is all data; it executes inside the emulated ARM sandbox. Worst case is whatever that title's HLE surface allows — its saves, its LDN traffic during a session — the user's informed choice, stated at its actual ceiling rather than a comfortable subset. Untrusted input to the LayeredFS/loader parsers, same as a locally-installed mod.
- **Excluded (host-side code):** no JS plugins, no wasm plugins, no UI extensions, no theme scripts. Host-side plugin code would run in the origin holding OPFS saves, persistent FS handles, and (§15) the user's cloud-storage OAuth tokens — one malicious repo entry = account-scoped compromise. There is no host sandbox for mods and none will be built; this is not deferred, it is excluded. (HA runs arbitrary add-on code *because* it has container isolation Voland's page context does not.)

**Repos must be CORS-enabled** (`Access-Control-Allow-Origin: *`) — required for CORS-mode fetch under the page's COEP (§16). GitHub raw/Pages/releases satisfy this and are where these repos live. **No Voland CORS proxy will ever be added**: a proxy relaying mod fetches is Voland distributing the content it carries (§1.6). A repo that isn't CORS-enabled is the repo's bug, surfaced to the user as such.

Manifest and flow:

```typescript
// repository.json at the repo root; entries keyed by titleId
interface ModRepositoryManifest {
  readonly schemaVersion: 2;   // v2 adds `servers`; v1 clients ignore it
  readonly name: string;
  readonly entries: readonly {
    readonly titleId: string;
    readonly modId: string;
    readonly name: string;
    readonly version: string;                       // semver; drives updates
    readonly type: "romfs" | "exefs-patch" | "cheats" | "guest-nro"; // NO host-code types
    readonly targetGameVersions: readonly string[]; // title versions supported
    readonly buildId?: string;   // REQUIRED for exefs-patch and cheats: NSO build ID
                                 // (Atmosphere convention). Version strings don't map
                                 // reliably to builds; buildId is authoritative.
    readonly artifactUrl: string;                   // .zip/.7z, same CORS rule
    readonly sha256: string;                        // mandatory, verified pre-extract
    readonly sizeBytes: number;
  }[];
}
```

- **Install:** fetch artifact → verify SHA-256 (reject on mismatch) → extract to OPFS → register with `sourceRepo` provenance. Trust root is the repo URL over HTTPS + the per-artifact hash; no signing/PKI in v1 (community-repo key management is complexity nobody operates correctly).
- **Update:** refetch manifest, compare versions in the ModManager, show available updates. `targetGameVersions` gates visibility so a title update doesn't silently enable a now-broken mod — the mismatch is shown, not hidden.
- **Matching:** for `exefs-patch` and `cheats`, the loaded NSO's build ID (extracted at §12 bootstrap) is the authoritative match; `targetGameVersions` is advisory display metadata. A buildId mismatch disables the entry with a visible reason — mis-applied executable patches are crash generators, never applied on version-string faith.
- **Repo list** lives in IndexedDB settings; adding/removing a repo never touches installed mods.

### Server directory entries (schemaVersion 2)

Repos may also advertise servers. **A server entry is a directory listing, not a distribution** — mods are static and hash-verifiable; servers are live infrastructure whose behavior no manifest can attest. Capabilities are claims. The rules that keep this from becoming a trust-laundering machine:

1. **Zero conveyed trust.** Advertised servers render as untrusted third-party infrastructure; repo provenance is shown, never framed as endorsement. Adding a repo connects to nothing; using an advertised server is a separate explicit action — with a first-use disclosure stating what that capability exposes: `signalling` learns your IP, the title, and session metadata, and joining public rooms delivers strangers' LDN packets to your *guest* (the accepted sandbox — identical to local wireless with a stranger); `turn` relays see DTLS ciphertext only; `game-server` gets the full §20 consent flow.
2. **Never save-sync.** Repo entries may advertise `signalling` / `turn` / `game-server`; the §15 save-sync backend list never auto-populates from repos. Saves go only where the user deliberately typed — data-gravity bright line.
3. **`game-server` entries feed the §20 hook** through the per-title consent flow defined there; the entry carries the titleIds, host overrides, and CA (by SHA-256 + URL) that flow presents.
4. **Verified where possible:** capabilities with a handshake (companion API version, TURN allocation probe) are checked at add-time; everything else displays as *unverified claim*.
5. **Transport honesty:** entries carry `transports`; the web client filters to browser-reachable ones (see §20 — raw TCP/UDP game servers are unreachable from a browser without a server-side WS/WebTransport bridge). Entries without a web transport show as native-only, not as silent failures.
6. **Third-party bridges are listable, destination-scoped, never Voland's.** A `bridge` entry is a third-party relay making native-only servers web-reachable — the TURN precedent generalized. Mandatory constraint: `bridgeFor` declares exact destination hosts, **no wildcards, client-enforced** — a scoped relay is game-server-adjacent infrastructure; an open proxy is refused at parse time. Composition is automatic: any `game-server` entry whose endpoints fall inside a bridge's allowlist can use it.
   **Destination approval is default-deny and need-driven.** Routed set = `bridgeFor` ∩ user-approved hosts, client-enforced. The approval unit is the **(title, game-server, bridge) triple**: consenting to a game-server entry that needs a bridge auto-computes the intersection of that server's endpoints with the bridge's allowlist and presents exactly those hosts, individually listed — never more hosts than the chosen server uses, so a 500-host bridge never produces a 500-checkbox prompt. Approval writes one record into the title's §20 override set (same provenance/toggle/revert machinery; no second approval store). Manual per-host approval exists as the advanced path when no game-server entry drives it. **Domain grouping is display-only collapse — group-level approval toggles are prohibited**: one click on "*.example.net (487 hosts)" is wildcard consent in a costume, laundering exactly what the parse-time rule refuses.
   Consent names **both** operators (bridge and server), and states plaintext honestly: TLS guest traffic (`ssl:` to a CA-pinned server) transits the bridge as ciphertext; plain-socket protocols are readable and modifiable by the bridge operator. Blast radius remains gameplay data only (never-connect rule: no real credentials exist in the guest). Voland still operates and recommends no relay, ever.

```typescript
readonly servers?: readonly {
  readonly serverId: string;
  readonly name: string;
  readonly capabilities: readonly ("signalling" | "turn" | "game-server" | "bridge")[];
  // "turn" implies ephemeral credential vending via the companion API at
  // `endpoints` (apiVersion handshake). Static TURN credentials are not
  // expressible in this schema — public creds in a public manifest are
  // relay-abuse fuel.
  readonly endpoints: readonly string[];
  readonly transports: readonly ("tcp-udp" | "websocket-bridge" | "webtransport")[];
  readonly apiVersion?: string;              // companion handshake target
  readonly titleIds?: readonly string[];     // game-server: scoped titles
  readonly hostOverrides?: readonly string[];// game-server: hostnames to redirect
  readonly ca?: { readonly sha256: string; readonly url: string }; // guest ssl: store ONLY
  readonly bridgeFor?: readonly {            // REQUIRED for "bridge"; NO wildcards —
    readonly host: string;                   // exact hostnames, enforced client-side.
    readonly ports?: readonly number[];      // omitted = any port on that host
  }[];
  readonly contact?: string;
}[];
```

### Archive extraction (client-side, no server)

| Format | Library |
|---|---|
| `.zip` | fflate (pure JS) |
| `.7z` / `.rar` | libarchive.wasm |

Extract to OPFS on install. Large packs (>500MB) stay as Filesystem Access handles and are read directly — never copied.

---

## 20. Multiplayer & Companion Server

The Switch has three multiplayer surfaces. They hit different service layers; conflating them is how emulators end up with half-working co-op.

1. **Same-console** (up to 4 players, one instance — split Joy-Con, passed controllers). Not networking at all: `hid:` multi-npad + the **controller applet** ("Change Grip/Order" player-select — a blocking library applet, §12 stub map) + npad **style negotiation** (§18). Input plumbing lands Phase 4; the applet overlay lands with the Phase 6 stub tier — until then, titles that mandate the applet can't start player 2.
2. **Local wireless (LDN)** — the `ldn:` service, tunneled peer-to-peer over WebRTC. The subsections below.
3. **Internet play** — split into three honestly distinct cases:
   - **Distant local-wireless** (the RyuLDN pattern): playing a title's *local-wireless mode* with far-away people is not a new subsystem — same `ldn:` service, same WebRTC relay, remote room code via companion-server signalling. This is what "online multiplayer in an emulator" has always actually meant. It does **not** unlock titles' NSO online modes — Animal Crossing's internet visits, Splatoon's online lobbies, and anything else Nintendo-stack-gated stay dead; the game must have a local-wireless mode.
   - **LAN mode** (MK8DX/Splatoon-class explicit LAN modes): plain `bsd:` sockets, no Nintendo backend — implementable, see the LAN-mode subsection below.
   - **Nintendo's online stack** (NPLN/Pia sessions, NSO auth, `friends:`): stays stubbed (§1.5 non-goal), **and — hard rule — Voland never connects to Nintendo's real servers** for any purpose: it requires real account credentials, violates ToS, exposes users to account/console bans, and re-enters the posture §1.6 exists to avoid. Voland ships zero Nintendo endpoints. `nifm` reports connectivity per the §12 stub map; NSO-gated modes fail honestly.

### Local wireless (LDN) transport

WebRTC DataChannel with unreliable transport (UDP semantics) matching the Switch LDN latency profile.

**Who runs the signalling server:** earlier revisions showed a signalling server without saying who operates it — an unresolved contradiction with §1.6's no-servers posture. Resolved: signalling is a function of the **user-hosted companion server** below. Voland runs no instance.

```mermaid
sequenceDiagram
    participant A as Player A (host)
    participant S as Signalling Server
    participant B as Player B (guest)

    A->>S: POST /rooms { titleId }
    S-->>A: { roomCode: "ABC123" }
    B->>S: POST /rooms/ABC123/join
    Note over A,B: offer/answer + ICE via signalling
    A<<->>B: P2P DataChannel established
    Note over S: signalling out of path
    A<<->>B: LDN packets over DataChannel
```

LDN packets are intercepted at the service boundary (`ldn_on_send_packet` / `ldn_deliver_packet` in `core/hle/services/network/ldn.c`); the game never knows it isn't on local WiFi. Symmetric NAT breaks P2P; users can configure their own TURN server (recommended: Coturn) in Settings — default is P2P-only. Known limitation: WebRTC timing differs from WiFi LDN; frame-perfect fighting games may behave differently (§28).

### The companion server (`companion/`, user-hosted, optional)

A single Node.js process + SQLite, configured in Settings by URL + user-generated bearer token. No accounts, no default URL, no telemetry. For most users the cloud-provider sync backends (§15) cover save continuity with zero infrastructure; the companion server exists for the functions no third-party provider can host, plus a self-sovereign sync option:

1. **LDN signalling + room codes** — the §20 flow above. Session metadata only.
2. **Save sync backend** — one `SaveSyncBackend` implementation among several (§15); same revision/conflict model.
3. **TURN pairing** — hands the client credentials for a coturn the user also self-hosts.
4. **WebSocket presence channel** — reserved; where an npns-lite would live if a friends/rooms layer ever exists. npns stays stubbed until then.

**Data rule (§1.6):** user-owned data only — saves, room codes, session metadata. No game files, no caches, no bcat payloads, ever.

**Web-platform requirements the server template MUST satisfy** (each is opaque breakage for self-hosters otherwise):

- `Cross-Origin-Resource-Policy: cross-origin` + standard CORS on every response — Voland pages run COEP `require-corp` and silently reject responses without it.
- TLS or localhost — the PWA is HTTPS; plain `http://LAN-IP` is mixed content, blocked outright (and PNA preflights presuppose a connection the mixed-content block never allows to start). The server bundles a **one-command cert utility** — generates CA + server cert for the LAN address, prints per-OS/per-browser trust-installation steps — because raw-LAN-IP self-hosters (NAS, secondary PC) are the common case, and a documented flow they must assemble themselves is a step most won't complete. Users self-hosting the PWA can co-host.
- `Access-Control-Allow-Private-Network: true` on preflights — Chromium's Private Network Access gate for public-page→LAN-address requests.

The emulator↔server protocol is versioned in `docs/COMPANION_API.md`; server responses are untrusted input (parsed defensively, never executable, never auto-applied configuration).

### LAN mode (surface 3, implementable subset)

Titles with explicit LAN modes speak plain BSD sockets. The `bsd:` HLE gets a pluggable transport:

- **Native:** guest sockets map to real OS sockets — LAN mode works against other Voland instances (or real consoles) on the network.
- **Web:** guest sockets tunnel over the surface-2 WebRTC room (same signalling, same mesh). TCP → a reliable-ordered DataChannel per connection; UDP → the unreliable channel. The non-obvious piece: LAN discovery is **UDP broadcast**, emulated as fan-out to every room peer.

### Community-server hook (hook, not feature)

The established mechanism for third-party server reimplementations is DNS redirection: `sfdnsres` **host-override sets** plus an `ssl:` service that can accept user-imported trusted CAs. Voland specifies the hook and ships **no overrides, no endpoints, no bundled CAs**; per-game community-server support remains a non-goal. The hook exists so advanced users aren't architecturally locked out — and so nobody is tempted to hardcode the alternative.

Mechanics, tightened now that §19 server entries can feed this hook:

- **Overrides are per-title sets, not a global table** — bound to titleIds, active only while that title runs, provenance-tracked (`sourceRepo` or "manual"), one toggle to disable, one action to remove. A global override table was always the worse design.
- **Consent flow states exactly what changes:** "route these N hostnames for title X to host Y; trust CA Z *inside the emulated console only*; active while X runs" — and when a bridge carries the connection, the same prompt names the bridge operator and lists the exact approved destination hosts (the (title, server, bridge) approval unit, §19 rule 6). The fetched CA bytes are verified against the manifest's SHA-256 **before** the consent prompt renders — hard reject on mismatch; the hash in the manifest is what the user consents to, not whatever the URL currently serves. CA trust lands in the emulated `ssl:` store exclusively — never the host trust store; blast radius is that title's guest traffic, which contains no real Nintendo credentials because the never-connect rule means the guest never holds NSO tokens.
- **Web transport reality:** browsers cannot open raw TCP/UDP, so a community game server is unreachable from web Voland unless the server terminates a WebSocket/WebTransport bridge. The `bsd:` pluggable transport gains a third backend (WS/WebTransport bridge) alongside OS sockets and the LAN-mode WebRTC tunnel; §19 entries declare `transports` and the web client filters accordingly. Servers that want web users run the bridge themselves, **or** a repo-listed third-party scoped bridge (§19 rule 6) covers them — either way the bridge is someone's infrastructure, never Voland's; native Voland connects directly.
- **Fail-closed egress — the load-bearing rule.** The guest has no general internet; enabling a server entry must not create it. The internet-capable `bsd:` backends are reachable **only** for destinations resolved through the active entry's `hostOverrides` — default-deny, the entry is the sole allow. Non-overridden hostnames (Nintendo's included) fail resolution; nothing falls through to real Nintendo servers, and the entry's pinned CA is consequently only ever exercised against hosts the entry already names.
- **Re-consent on change.** A repo update that alters an entry's `endpoints`, `hostOverrides`, or `ca` deactivates it and re-prompts with a diff of exactly what changed. Consent is to a specific routing configuration, not to an operator in perpetuity.

**Title-specific UGC sharing (design/creator IDs, dream addresses, level codes, plaza posts) — canonical answer:** not implementable in Voland, structurally. These IDs are keys into Nintendo's databases, assigned server-side — interop with real codes requires querying Nintendo's servers (hard rule above). A Voland-namespace equivalent would pass the §1.6 data rule (the content is user-created) but has no delivery path: making the in-game UI consume it means per-title server-protocol reimplementation (this section's named non-goal), and emulator-side save injection means implementing Nintendo's save-encryption schemes in-repo (§1.6 — the game's own code does its save crypto inside the emulator; Voland never does). What's coverable is already covered: save sync moves your own UGC across your devices; LDN visits show it live; and if a community project ever reimplements a title's portal protocol, this hook is how users reach it with zero per-game code in Voland. Proposals in this category get redirected here.

---

## 21. Amiibo

Virtual amiibo: `.bin` files in OPFS injected into the `nfc:` HLE service, or generated from the public amiibo API. Physical amiibo: WebNFC scan on Chrome Android only, progressive enhancement, file picker fallback everywhere else.

```mermaid
flowchart TD
    GAME["Game requests tag scan"] --> HLE["nfc: HLE"]
    HLE --> INJ{"injected tag data?"}
    INJ -->|yes| RES["return tag data"]
    INJ -->|no| PHYS{"WebNFC scan?"}
    PHYS -->|"success (Chrome Android)"| RES
    PHYS -->|"unavailable / cancelled"| EMPTY["return 'no tag'"]
```

---

## 22. Companion App

Lightweight phone/watch app talking to the running emulator via local WebSocket (mDNS-discoverable).

| Feature | watchOS | Phone | iPad |
|---|---|---|---|
| Status / FPS | ✓ | ✓ | ✓ |
| Remote controller input | limited | ✓ | ✓ |
| Save state management | — | ✓ | ✓ |
| Secondary display (touchscreen region) | — | ✓ | ✓ |
| Screenshot gallery / mod management | — | ✓ | ✓ |

The secondary-display feature streams the framebuffer region the Switch would render to its touchscreen.

---

## 23. Developer Tooling

### Trace buffer

Lives in linear memory at `layout.traceBufferBase` (§4).

```c
// core/common/log.h — 24 bytes/event
typedef struct Trace_Event {    // naturally 24 bytes: no packing attribute (§25 portability rule)
  uint64_t timestamp_ns;   // wall clock, one epoch for every writer (below)
  uint32_t event_type;    // TRACE_SVC, TRACE_GPU_CMD, TRACE_AUDIO_UNDERRUN, ...
  uint32_t thread_id;
  uint32_t payload[2];
} Trace_Event;
_Static_assert(sizeof(Trace_Event) == 24, "layout shared with JS readers");

#define TRACE_BUFFER_CAPACITY 65536
// +0: write index (Int32, atomic fetch_add — the buffer is MULTI-WRITER TODAY:
//     CPU worker C and GPU worker TS both emit. Slot reservation must be an
//     atomic RMW; load-then-store lets two writers claim one slot. Torn reads
//     of an in-flight event are acceptable for diagnostics; lost events are not.)
// +4: pad  +8: Trace_Event array (ring: slot = fetch_add(1) % capacity)

void trace_emit(uint32_t event_type, uint32_t thread_id,
                uint32_t payload0, uint32_t payload1);
```

Timestamps are wall-clock nanoseconds on one epoch (v3.29): each writer adds `performance.timeOrigin` to `performance.now()`, because every worker's `now()` starts at its own origin (native: the monotonic clock). Events that need virtual time (§7) carry it in their payload.

### Public interface for the Chrome extension

```typescript
// Exposed at boot: the memory object plus offsets (no separate SABs, §4)
window.__VOLAND_MEMORY__ = memory;                 // WebAssembly.Memory
window.__VOLAND_TRACE_METADATA__ = {
  version: 1, eventSizeBytes: 24, capacityEvents: 65536,
  traceBufferBase: layout.traceBufferBase,
  writeIndexOffset: 0, eventsOffset: 8,
  breakpointRegionBase: layout.breakpointRegionBase,
};
```

**Extension implementation note:** MV3 content scripts run in an isolated world and cannot see page globals. The extension must inject a main-world script (`world: "MAIN"` in its content-script registration) to read `window.__VOLAND_MEMORY__`. One sentence that saves a contributor a day.

The extension reads the trace buffer out-of-process directly from shared memory — zero overhead on the emulator during profiling.

### Hot-reload HLE (development builds only)

Debug Emscripten builds link the core as `MAIN_MODULE=1` with each HLE service as a `SIDE_MODULE=1`, allowing a single service to be recompiled and hot-swapped into a running tab without losing game state. Production builds are statically linked.

---

## 24. Build System

### CMake options

```cmake
# String choices are cache variables; option() is boolean-only.
set(CPU_BACKEND   "noop" CACHE STRING "noop|interpreter|wasm_jit|ballistic")  # wasm_jit: web only, Phase 5
set(GPU_BACKEND   "auto" CACHE STRING "webgpu|vulkan|auto")                   # no metal/d3d12 (§13); auto: no native renderer yet
set(AUDIO_BACKEND "auto" CACHE STRING "wasapi|coreaudio|pipewire|none|auto")  # web: none (§14)
```

### WASM build flags

```cmake
if(EMSCRIPTEN)
  # pthreads change codegen (shared-memory atomics), not just link behavior:
  # the flags go on the compile AND link lines.
  set(VOLAND_WASM_CODEGEN_FLAGS
    -msimd128                 # REQUIRED: NEON → WASM SIMD; ~4x slowdown without
    -pthread                  # implies SHARED_MEMORY (shared-memory atomics)
    -sSHARED_MEMORY=1         # redundant under -pthread; kept for explicitness
  )                           # no -m64: the core is wasm32 (§4, v3.29)
  add_compile_options(${VOLAND_WASM_CODEGEN_FLAGS})
  add_link_options(
    ${VOLAND_WASM_CODEGEN_FLAGS}
    -sWASM=1
    -sIMPORTED_MEMORY=1           # host creates the single WebAssembly.Memory (§16)
    -sINITIAL_MEMORY=4294901760   # 65535 pages: 4 GiB minus one page (§4); must equal
                                  # the host's initial; with growth disabled this IS
                                  # the maximum
    -sALLOW_MEMORY_GROWTH=0       # fixed at boot (§4); never enable
    -sMODULARIZE=1                # a factory function, not a self-executing script
    -sEXPORT_ES6=1                # ...as an ES module, so a worker can import() it
    -sENVIRONMENT=worker          # only ever instantiated inside a worker
  )
  # One list per module (v3.71): the core's, core/CMakeLists.txt ...
  set(VOLAND_CORE_MODULE_LINK_FLAGS
    -sGLOBAL_BASE=67108864        # LAYOUT_RENDERER_END: above the renderer's range (§13)
    -sEXPORT_NAME=createVolandCoreModule
    "-sEXPORTED_FUNCTIONS=[...]"  # the _ffi functions of core/stubs/wasm_entry.c
    "-sEXPORTED_RUNTIME_METHODS=['ccall','cwrap']"
  )
  # ... and the renderer's, core/gpu/renderer/CMakeLists.txt
  set(VOLAND_RENDERER_MODULE_LINK_FLAGS
    -sGLOBAL_BASE=1024            # LAYOUT_RENDERER_BASE
    -sEXPORT_NAME=createVolandRendererModule
    -sABORTING_MALLOC=0           # its heap has an end: malloc returns NULL there
    -sDEFAULT_TO_CXX=1            # emdawnwebgpu has a C++ part
    "-sEXPORTED_FUNCTIONS=[...]"  # core/gpu/renderer/web_module.h, and malloc for the heap test
    "-sEXPORTED_RUNTIME_METHODS=['WebGPU']"
  )
endif()
```

`CMakeLists.txt` matches the block above since the §25 Phase 1 wasm32 task (v3.31): wasm32, `INITIAL_MEMORY=4294901760`, and no `PTHREAD_POOL_SIZE` (default 0), because the core creates no threads (§7); it stays 0, because §13 gate 3 keeps the renderer a separate module (v3.61). Since v3.71 the build has two modules, `switch_core` and `switch_renderer`, side by side in `build/web/core/`. Each has its own `-sGLOBAL_BASE`; `platform/web/tests/unit/renderer.test.ts` checks both against `layout.h`. The renderer also takes Dawn's `emdawnwebgpu` as an Emscripten port, for compiling and linking; the first configure downloads it (`cmake/Dawn.cmake`, pinned by SHA-256). The memory size is stated in three places, `-sINITIAL_MEMORY`, `TOTAL_MEMORY_PAGES` (`platform/web/src/memory.ts`) and `LAYOUT_LINEAR_MEMORY_PAGES` (`layout.h`), and `platform/web/tests/unit/memory.test.ts` checks that they agree and that no `-m64` crept back. Raw i32 export results are signed in JS, so a pointer at or above 2 GiB comes back negative; the bindings normalise pointer returns with `>>> 0`.

Flag spellings are pinned to what Emscripten 6.0.9 accepts without `-Wdeprecated`. The following are **deliberately absent** and must not be reintroduced:

| Absent flag | Why |
|---|---|
| `-m64` / `-sMEMORY64=1` | The core is wasm32 since v3.29 (§4); memory64 returns only with Switch 2. (`-sMEMORY64=1` was in any case a deprecated alias of Clang's `-m64` on 6.0.9.) |
| `-sUSE_PTHREADS=1` | Deprecated alias of `-pthread`, which also implies `SHARED_MEMORY`. |
| `-sWASM_BIGINT=1` | On by default: `i64` values (guest registers, GVAs) still cross the JS boundary as BigInt, while pointers are Numbers under wasm32. A no-op. |
| `-sMAXIMUM_MEMORY=…` | With `ALLOW_MEMORY_GROWTH=0`, `INITIAL_MEMORY` *is* the maximum; emcc warns that a separate `MAXIMUM_MEMORY` is meaningless. The invariant it documented — memory fixed at boot, `initial === maximum`, views never go stale — lives on the `INITIAL_MEMORY`/`ALLOW_MEMORY_GROWTH` lines and in §4. At 4 GiB on wasm32, verify on the pinned emcc that an `INITIAL_MEMORY` above 2 GiB alone switches the glue to unsigned pointers (§13 gate 1); revisit this row if it doesn't. |

Changes from v2: `IMPORTED_MEMORY` (the boot sequence creates the memory), memory pinned to the full layout size with growth disabled, memory64 reclassified from Switch 2 prep to a Switch 1 requirement. Changes in v3.21: flag spellings modernized (see table). Changes in v3.29: wasm32 (§4); `PTHREAD_POOL_SIZE` dropped; the block synced with `CMakeLists.txt` (`MODULARIZE`, `EXPORT_ES6`, `EXPORT_NAME`, `ENVIRONMENT`, the `_ffi` exports).

**Pending with `wasm_jit` (Phase 5), not added before then:** `-sALLOW_TABLE_GROWTH=1`. It lets the CPU worker grow the core's `funcref` table once, at boot, by the JIT slot capacity, so region functions can be `table.set` into reserved slots (§11, WASM_JIT.md J8.3). Table growth is unrelated to memory growth: `ALLOW_MEMORY_GROWTH=0` stays (§4). Before the flag lands, its spelling is verified on the pinned Emscripten. (WASM_JIT.md J17 also asked whether wasm64 builds export a 32- or 64-bit-indexed table; under wasm32 the table is 32-bit-indexed, which settles it.)

### Platform build targets

```cmake
# Web:      cmake -DCMAKE_TOOLCHAIN_FILE=$EMSDK/.../Emscripten.cmake \
#                 -DCPU_BACKEND=wasm_jit -DGPU_BACKEND=webgpu ..
# Desktop:  cmake -DCPU_BACKEND=interpreter -DGPU_BACKEND=auto ..   # or =ballistic once unlocked (§10)
# CLI:      cmake --preset native-cli   # interpreter, GPU_BACKEND=webgpu: voland-cli with Dawn (§17)
# Apple:    cmake -G Xcode -DCMAKE_SYSTEM_NAME=iOS ..
# Android:  cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 ..
```

The `web` preset sets `CPU_BACKEND=interpreter` (v3.67) until `wasm_jit` lands, so the page runs guest code and CI's browser tests execute a program. The CMake default stays `noop`, which `native-noop` uses. In Chromium on an Apple Silicon Mac the interpreter ran a busy loop at about 6% of real time, some 60 million instructions a second.

Every native preset builds `voland-cli`. Only `native-cli` gives it WebGPU: its first configure downloads the pinned Dawn release, and it needs a C++ compiler, to link Dawn's static library; Voland itself has no C++ source. `FETCHCONTENT_SOURCE_DIR_DAWN_PREBUILT` points it at an unpacked copy instead. The WebGPU tests skip on a machine without an adapter. CI's `native-cli` job runs on Linux with Mesa's software Vulkan driver and fails if there is none.

---

## 25. Development Phases

```mermaid
flowchart LR
    P0["0 Skeleton"] --> P1["1 Load +<br/>Memory"] --> P2["2 First<br/>Instructions"]
    P2 --> P3["3 First<br/>Pixels"] --> P4["4 First<br/>Boot"] --> P5["5 Playable +<br/>Compat DB"]
    P5 --> P6["6 System<br/>Features"] --> P7["7 Advanced"] --> P8["8 Platforms"] --> P9["9 Ecosystem"]
```

### Phase 0 — Skeleton

- [x] Repository structure and CMake setup
- [x] **Linear memory layout** (`layout.{h,c}`): all regions reserved, offsets exported (§4)
- [x] Emulator core wiring (emulator_create, layout_get)
- [x] No-op CPU backend honoring the exit-reason contract (§9)
- [x] SVC hook + stub HLE dispatcher
- [x] Web scaffolding: single-memory boot sequence, CPU worker instantiates core, layout handshake (§16)
- [x] COOP/COEP + SW reload path working end-to-end

Build-verified: both the `native-noop` and `web` presets configure, compile, and (for `native-noop`) pass `ctest` under GCC 16.2.1 and Emscripten 6.0.9/Clang respectively (verified on Linux/WSL), and `native-noop` additionally builds and passes `ctest` under MSVC 19.51 (Visual Studio Build Tools 2026, Ninja) on Windows. `web` produces `switch_core.{js,wasm}`; `cpu.worker.ts` still fails loudly with a real error (rather than a fake "ready") until those files are copied to `platform/web/public/core/` - that copy step is still manual, not wired into CI - see the worker's header comment for the exact build + copy steps.

**Compiler-portability rule (resolved MSVC build break):** `core/` is compiled by GCC, Clang (via emcc), and MSVC. Any GCC/Clang-only extension (`__attribute__`, `__builtin_*`, statement expressions, etc.) must be wrapped in a guarded macro that expands to nothing on compilers that lack it; an unguarded extension is a hard `cl.exe` syntax error, not an ignorable warning. The first instance was `log_message`'s `__attribute__((format(printf, 2, 3)))`, which broke 7 of 12 `native-noop` translation units under MSVC; it is now `SWITCH_PRINTF_FORMAT(2, 3)`, defined in `core/common/log.h` under `#if defined(__GNUC__) || defined(__clang__)`. The attribute is diagnostic-only (format-string checking), so MSVC builds lose that one warning class and nothing else - no ABI or behavior difference. `SWITCH_PRINTF_FORMAT` lives inline in `log.h` for now; if a second portable-attribute macro is needed, move both into a shared `core/common/compiler.h` rather than defining a second inline.

### Phase 1 — Load & Memory

- [x] **Softmmu** (`vmm.{h,c}`): page tables, map/unmap/reprotect/query, read/write, guest_to_host (§5)
- [x] Decrypted-NCA parsing (RomFS, ExeFS, npdm — no encryption handling per §1.6) + **NSO loader** (LZ4 segments) and process bootstrap per §12
- [x] **TLS allocation + tpidrro_el0 plumbing** — IPC's transport; required before any sm: stub answers a real request. *v3.26: `tls.{h,c}` is the per-process TLS page allocator (0x200 blocks, pages mapped via vmm on demand); `thread.{h,c}` owns a thread's `CPU_State` + block and arms `tpidrro_el0` once through `CPU_SYSREG_TPIDRRO_EL0`; the bootstrap's main thread draws from the same allocator. The IPC layer's reading of the block (`TLS_IPC_COMMAND_BUFFER_BYTES`) belongs to the "Minimal IPC + sm: stub" item; the CreateThread SVC that calls `thread_create` is Phase 2.*
- [x] Load executable sections into guest memory *through vmm mappings*
- [x] **Memory HLE (SetHeapSize, MapMemory, QueryMemory) as thin vmm layers** — the checkbox's four SVCs (UnmapMemory is MapMemory's inverse, named alongside the other three in §12's priority list). *v3.27: `hle/kernel/svc_memory.{h,c}`; register ABI and MapMemory/UnmapMemory semantics verified against libnx's `svc.s`/`svc.h`/`thread.c` rather than assumed (SetHeapSize's size arrives in X1, not X0). Two scoped-down simplifications, documented in `svc_memory.h` and the "Deviation" note after §12's HLE result type: UnmapMemory requires an exact match against a recorded MapMemory call (no partial unmap); QueryMemory's `MemoryInfo.type`/`attr` model only the address-space regions reachable by a Phase 1 title, not Horizon's full ~30-value enum. `page_allocator.h` gained the release path (a small freelist) it had already anticipated needing for SetHeapSize's shrink and process teardown. Full account in the Changelog v3.26 → v3.27 entry.*
- [x] **Minimal IPC + sm: stub.** *v3.30: HIPC/CMIF framing, service-object dispatch and a Phase 1 session table in `hle/kernel/ipc.{h,c}`; ConnectToNamedPort (0x1F), SendSyncRequest (0x21) and CloseHandle (0x16) in `hle/kernel/svc_ipc.{h,c}` (split from `ipc` like `svc_memory` from `vmm`); `hle/services/sm/sm.{h,c}` answers RegisterClient (explicit stub) and GetServiceHandle against a host-side registry. Wire format verified against libnx's `sf/hipc.h`/`sf/cmif.h`, and tested with libnx's request bytes and libnx's response-reading logic. Close messages are accepted; TIPC is recognised and deferred (§12). Sessions are per-process: unload empties the table. Full account in the Changelog v3.29 → v3.30 entry.*
- [x] **wasm32 memory model** (v3.29, §4): guest RAM sized to the application pool plus the HLE carve-out; `-m64` dropped and `INITIAL_MEMORY` set to 65535 pages (§24); `main.ts` and the bindings on Number pointers; native guest RAM reserved without committing; Firefox and WebKit Playwright projects, with e2e asserting the allocation per engine. *v3.31: `layout.h` gains the pool, carve-out and linear-memory constants and `layout_guest_ram_commit()`, which `page_allocator_allocate` calls; Windows reserves with `MEM_RESERVE` and commits per allocation, POSIX maps with `MAP_NORESERVE`; the §4 host budget is a static assert; svcSetHeapSize zeroes the pages it maps, since freed pages are not decommitted; `bindings/layout.ts` narrows each field to a Number below 2^32; `src/memory.ts` holds the descriptor shared by boot and the e2e. Full account in the Changelog v3.30 → v3.31 entry.*
- [x] Input region + seqlock writer/reader (§18; v3.29 layout with motion and touch, output region reserved). *`common/seqlock.{h,c}` is the primitive; `hle/services/hid/input_region.{h,c}` reads and writes the 8 pad slots, the touch block and the output region over `layout_get()` bases; `bindings/input_region.ts` is the main-thread writer and output reader. `layout.h` moved the input region from the v3.0 32-byte slots to §18's 64-byte slots plus a 128-byte touch block (8 + 10 x 12), and gained `LAYOUT_OUTPUT_REGION_SIZE` and `output_region_base`, appended to `Memory_Layout` so existing field indices hold (11 fields now). The guest-visible `hid:` shared-memory writer stays Phase 4.*
- [x] User-facing error path for encrypted input → dumping guide. *The web shell gains a file picker; the CPU worker hands the `File` to the core as a `Byte_Source` (FileReaderSync over `File.slice()`, §15) through the new `emulator_load_program_ffi`, and `RESULT_ENCRYPTED_INPUT` renders as an explanation plus a link to `docs/DUMP.md` (`src/load-error.ts`). v3.33: covered end to end by `e2e/load-error.spec.ts` (run locally on Chromium; CI runs all three engines), which feeds a noise file through the real path and asserts the explanation and the guide link. Full account in the Changelog v3.32 → v3.33 entry.*

### Phase 2 — First Instructions

- [x] Interpreter backend (partial ARM64), all memory access via vmm. Its decoder is generated from an A64 encoding table and emits the record format `wasm_jit` shares (WASM_JIT.md J3), checked by Unicorn differential fuzzing (§10). *Landed in steps from v3.34 to v3.45, when the box was ticked: "partial" now means the Cortex-A57's EL0 instruction set, which is what a Horizon title can execute. `core/cpu/a64/` holds the generator's output (268 forms, with the per-form metadata table of WASM_JIT.md J3), and `core/cpu/backends/interpreter/` executes the integer set: arithmetic, logic, bitfield, multiply and divide, conditional select and compare, branches, single and pair loads and stores in every addressing mode, literal loads, exclusives with load-acquire/store-release and CLREX (the exclusive monitor of WASM_JIT.md J7.4), hints and barriers, SVC and BRK, and the system registers a Horizon title touches. *v3.36 (FP-1):* the SIMD&FP register file (V0–V31, FPCR, FPSR; `CPU_Backend.get/set_vector_register`) and its first instructions: LDR/STR of B, H, S, D and Q in every addressing mode, LDP/STP of S, D and Q (offset, pre, post), LDR S/D/Q literal, and FMOV (register, immediate, and to/from general registers including `Vn.D[1]`); 349 forms. *v3.37:* the non-temporal pairs LDNP/STNP (W, X, S, D, Q), executed as offset LDP/STP: their hint and weaker ordering have nothing to act on under green threading (§7); 359 forms. *v3.38 (FP-2):* scalar FP arithmetic in single and double precision: FADD, FSUB, FMUL, FNMUL, FDIV, FSQRT, FABS, FNEG, FMADD, FMSUB, FNMADD, FNMSUB, FMAX, FMIN, FMAXNM, FMINNM, FCMP, FCMPE (register and #0.0), FCCMP, FCCMPE and FCSEL; 405 forms. They compute through Voland's own soft-float library, `core/cpu/a64/fp.{h,c}`: integer-only C11 written from the Arm ARM pseudocode (FPRound with tininess before rounding, FPProcessNaNs order, fused FPMulAdd, FZ and DN), bit-exact on every host and in WebAssembly, which has neither rounding modes nor exception flags. Berkeley SoftFloat was not used (CONTRIBUTING allows only LZ4 as third-party code in `core/`) and QEMU's soft-float is GPL and an emulator (CLAUDE.md rule 2); host FP is not bit-exact across hosts. FPSR's cumulative bits are never set (§9). *v3.39 (FP-3):* conversions and rounding to integral: FCVT between half, single and double (all six directions; half precision follows Armv8.0, so FPCR.FZ does not apply to it and FPCR.AHP selects the alternative format), FRINTN, FRINTP, FRINTM, FRINTZ, FRINTA, FRINTX and FRINTI, FCVT{N,A,P,M,Z}{S,U} to W/X, SCVTF/UCVTF from W/X, and the fixed-point FCVTZS, FCVTZU, SCVTF and UCVTF; 489 forms, through the same library (FPConvert, FPRoundInt, FPToFixed, FixedToFP). *v3.40 (SIMD-1):* Advanced SIMD integer, on 8B/16B/4H/8H/2S/4S/2D arrangements: the three-same integer forms (ADD, SUB, MUL, MLA, MLS, halving and rounding-halving add/sub, SMAX/SMIN/UMAX/UMIN, SABD/UABD/SABA/UABA, SSHL/USHL/SRSHL/URSHL, the register compares and CMTST, ADDP and the pairwise min/max), the logic forms (AND, BIC, ORR, ORN, EOR, BSL, BIT, BIF), the two-register forms (REV16/32/64, CLS, CLZ, CNT, NOT, RBIT, ABS, NEG, the compares against zero, XTN/XTN2), the across-lanes reductions (ADDV, SADDLV, UADDLV, SMAXV, UMAXV, SMINV, UMINV), shifts by immediate (SSHR, USHR, SSRA, USRA, SRSHR, URSHR, SRSRA, URSRA, SHL, SLI, SRI, SHRN(2), RSHRN(2), SSHLL(2), USHLL(2)), MOVI/MVNI/ORR/BIC/FMOV (vector immediate), DUP, SMOV, UMOV, INS, and the permutes UZP1/2, TRN1/2, ZIP1/2 and EXT; 736 forms. A 64-bit operation zeros bits 127:64 of Vd. The saturating, long/wide/narrow-high, integer by-element, scalar-integer and table forms are SIMD-4. *v3.41 (SIMD-2):* Advanced SIMD floating point on 2S/4S/2D, with the scalar forms of the same instructions: FADD, FSUB, FMUL, FDIV, FMULX, FMLA, FMLS, FABD, FMAX, FMIN, FMAXNM, FMINNM, FRECPS, FRSQRTS, the register compares FCMEQ/FCMGE/FCMGT/FACGE/FACGT, the pairwise FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP; FABS, FNEG, FSQRT, the compares against zero, the estimates FRECPE, FRSQRTE, FRECPX, URECPE and URSQRTE; FRINT*, FCVT{N,M,P,Z,A}{S,U} (FCVTZS/FCVTZU also fixed point), SCVTF/UCVTF (also fixed point); FCVTL(2), FCVTN(2) and FCVTXN(2) (half precision included, Armv8.0); the across-lanes FMAXV/FMINV/FMAXNMV/FMINNMV and scalar pairwise reductions; and FMLA, FMLS, FMUL, FMULX by element; 1022 forms. *v3.42 (SIMD-3):* the structure loads and stores: LD1–LD4 and ST1–ST4 of multiple structures (LD1/ST1 of one to four registers, LD2–LD4/ST2–ST4 interleaved), LD1–LD4 and ST1–ST4 of a single structure to or from one lane (B, H, S, D), and LD1R–LD4R, each with no offset, post-index by the transfer size and post-index by register; 1298 forms. The transfer (at most 64 bytes) is one access through `vmm`, so a fault changes no register, base or memory (WASM_JIT.md J7); register lists wrap from V31 to V0; a lane load keeps the other lanes; no alignment is required. *v3.43 (SIMD-4):* the rest of Advanced SIMD integer, vector and scalar: the saturating three-same forms (SQADD, UQADD, SQSUB, UQSUB, SQSHL, UQSHL, SQRSHL, UQRSHL, SQDMULH, SQRDMULH) and PMUL; SUQADD, USQADD, SQABS, SQNEG, SQXTN(2), UQXTN(2), SQXTUN(2), SADDLP, UADDLP, SADALP, UADALP and SHLL(2); the saturating shifts by immediate SQSHL, UQSHL, SQSHLU and the narrowing SQSHRN, UQSHRN, SQRSHRN, UQRSHRN, SQSHRUN, SQRSHRUN (and `2`); the long, wide and narrow-high forms (SADDL/UADDL, SADDW/UADDW, SSUBL/USUBL, SSUBW/USUBW, ADDHN/RADDHN/SUBHN/RSUBHN, SABAL/UABAL, SABDL/UABDL, SMLAL/UMLAL, SMLSL/UMLSL, SMULL/UMULL, SQDMLAL/SQDMLSL/SQDMULL, PMULL of bytes, each with its `2` form); MUL, MLA, MLS, SQDMULH, SQRDMULH and the long multiplies by element; the scalar integer forms (every saturating instruction above at every size it has, the 64-bit compares, register shifts, ADD, SUB, ABS, NEG and SIMD-1 shifts by immediate, ADDP and DUP of an element); and TBL/TBX with one to four table registers, the list wrapping from V31 to V0; 1628 forms. Saturation sets FPSR.QC and never clears it; no other FPSR bit changes (WASM_JIT.md J7.8). PMULL of 64-bit elements belongs to the Crypto Extension and stays undefined. *v3.44:* the unprivileged LDTR/STTR family, executed as LDUR/STUR because titles run at EL0; 1641 forms. Lanes compute through `fp.{h,c}`, which gains FMULX, the fused step functions, the 8-bit estimates and round-to-odd from the Arm pseudocode. Half-precision arithmetic (Armv8.2) stays undefined. Every guest access goes through `vmm`. Tested by 5323 instruction vectors and decoder, bounded-execution and fault-precision suites, and run in CI under `native-interpreter` beside `native-noop`. *v3.45 (Crypto):* the Cryptographic Extension and CRC32, as decided in WASM_JIT.md J17 question 1 (guest CPU semantics, not decryption: §1.6): AESE, AESD, AESMC, AESIMC, SHA1C, SHA1P, SHA1M, SHA1H, SHA1SU0, SHA1SU1, SHA256H, SHA256H2, SHA256SU0, SHA256SU1, PMULL/PMULL2 of 64-bit elements, and CRC32/CRC32C of B, H, W and X; 1665 forms. They compute through `core/cpu/a64/crypto_ext.{h,c}`, one function per instruction's data operation from the Arm ARM pseudocode, FIPS-197 and FIPS 180-4, with no key expansion, cipher or hash routine; every form is interpreter-only (`jit_tier` 0, J7.9). What stays undefined, and why: half-precision FMOV, FP16 arithmetic and FP16 integer conversions are ARMv8.2, FJCVTZS ARMv8.3 and FRINT32*/FRINT64* ARMv8.5; SHA512, SHA3, SM3 and SM4 are ARMv8.2; the ARMv8.1 atomics are not on the Cortex-A57; and the privileged and debug instructions (SMC, HVC, HLT, DCPS, SYSL, EL1 system registers) are undefined at EL0 on the A57 too. A sweep of 300,000 random words through llvm-mc and the decoder (v3.44) found nothing else an EL0 title can execute that Voland does not decode. The predecoded form is Phase 5 (§11). The Unicorn differential fuzzer landed in v3.35 as an opt-in native test (§10), so it is no longer outstanding.*
- [x] NRO loader — homebrew is this phase's proof of life. *`hle/loader/nro.{h,c}` parses and validates the image (the optional asset section is detected, not read); `process_bootstrap_nro` and `emulator_load_nro` map it with .text RX (header included), .rodata R, .data and .bss RW, and arm the main thread. `nro_load_test` runs a synthesized NRO through the interpreter end to end: the header's start branch, the SetHeapSize SVC, stores to and loads from the heap it was given, and a BRK. Not yet shown: a real libnx program. That needs the scheduler, threading and sync HLE, and the hbloader environment block; the box ticks the loader, not the Phase 2 goal.*
- [x] **Guest thread scheduler** (§7): virtual cores, bounded run, exit reasons, wait objects, virtual time and pacing; the CPU worker driver (§6). *Sched-1, the scheduler in C, landed in v3.47 (§7 "As landed"): `core/hle/kernel/scheduler.{h,c}`, the emulator's main thread as its first thread, and `emulator_run_slice`. Sched-2, the web driver, landed in v3.48 (§6 "As landed"): the slice FFI, host pause/resume, the control region's wake word and heartbeat, the `cpu.worker.ts` loop (`src/driver.ts`) and its browser e2e. The native host loop moves to `voland-cli` (Phase 3), the first native frontend.*
- [x] Threading + sync HLE (CreateThread, StartThread, SleepThread, WaitSynchronization) on the scheduler *Thread-1 landed in v3.49 and Thread-2 in v3.50 (§12 "Handle table", as landed): the handle table, the thread pool and the thread SVCs, then events, WaitSynchronization and CancelSynchronization, and mutex and condition-variable arbitration. libnx's startup also calls GetInfo (0x29), landed in v3.52 (§12 "Process bootstrap").*
- [x] Basic IPC routing. *v3.54: control messages, domains, buffer descriptors, copy and move handles and response payloads, in `ipc.{h,c}` and `svc_ipc.{h,c}` (§12, as landed). No service beyond `sm:` is registered yet.*

### Phase 3 — First Pixels

- [x] Minimal nvdrv stub (nvmap + channel submit) + **syncpoint skeleton over the GPU completion ring**. *v3.58: `core/hle/services/nvdrv/` (§12 item 6, as landed) and `core/gpu/completion.{h,c}` (§13, as landed), with the address-space and GPU-property nodes that libnx opens on the way to a channel. Nothing is drawn, and no real libnx program has been tried against it.*
- [x] NVDEC/VIC **syncpoint-signalling stub** (cutscene titles deadlock without it, §13). *v3.62: `nvhost_host1x.{h,c}` (§13, as landed). Submissions complete; black output moved to Phase 4. Not tried with a real program.*
- [x] Framebuffer-blit path: double-buffered slots + publish counters (§6). *v3.56: `core/gpu/framebuffer.{h,c}` and `bindings/framebuffer.ts` (§6 "As landed").*
- [x] WebGPU renderer (texture upload + fullscreen quad), `Atomics.waitAsync` consumer. *v3.56: `src/presenter.ts` and `src/blit-renderer.ts` in the GPU worker. It shows the core's diagnostic frame, and guest frames since v3.64. v3.71: the drawing moved to the C renderer module (§13).*
- [x] Renderer spike against §13's three gates (pointers above 2 GiB, per-call marshalling, two modules in one memory). *v3.61: go, checked in Chromium, Firefox and WebKit. Firefox needs one binding replaced and makes state filtering a requirement. The renderer is a separate module in a fixed range below the core (§13, spike result).*
- [x] **voland-cli headless runner** (Dawn offscreen, golden-image hashing) — the native test harness (§17). *v3.59: `platform/cli/` (§17, as landed). Its golden image is the core's diagnostic frame.*

### Phase 4 — First Boot

- [x] **GPU command ring** (§13): versioned records, CPU-side decode, GPU-side drain. *v3.69 to v3.72. Draws are recorded since v3.74.*
- [x] Minimal shader path (stall-on-compile, no cache yet). *v3.73 to v3.75: translator, draw records, renderer (§13, as landed). Some blending is still skipped. Depth: v3.77. Blending: v3.78. Textures: v3.79 and v3.80. Predicates and discard: v3.83. Branches and loops: v3.84. Bit logic and conversions: v3.85. Functions and XMAD: v3.86. Jumps to hints and scaled products: v3.87.*
- [ ] Black output from the NVDEC/VIC stub: read the command buffers far enough to find the output surface (§13; zeroed NV12 shows as green)
- [x] **vi: + buffer queue (nvnflinger)** — the present contract; without it Phase 4 has no screen. *v3.64: §12 item 7 and §13, as landed. Frames are copied by the CPU; composition of several layers is not done.*
- [x] fsp-srv (RomFS on decrypted input), hid: **shared-memory writer (N independent npads + style bits — enables same-console multiplayer, §20)**, applet, time (virtual-time-backed). *v3.65: applet and time have landed, with the `set:sys` and `apm` commands and the shared memory SVCs libnx needs (§12 items 8 and 11, as landed). v3.66: fsp-srv and hid complete the box (§12 item 5 and "hid: is a shared-memory service"). Motion, an SD card and saves are not in it.*
- [x] Audio ring + AudioWorkletProcessor output (§14). *v3.81, with `audout:u` (§12 item 10) and sound capture in voland-cli (§17). v3.82: the audio renderer, `audren:u`.*
- [ ] Cycles-per-instruction ratio, measured on the first titles that boot (§7)

### Phase 5 — Playable Core (+ Compatibility Database)

- [ ] **Predecoded interpreter** (all platforms) on the shared dispatcher and block cache (§11): decode blocks once into the dense record form (op index + extracted operands, WASM_JIT.md J3) and execute that. 2–4x faster than fetch-decode-execute, backend-independent, and its block discovery and invalidation are the machinery the JIT uses. This is the execution path until a JIT reaches coverage: treat it as a deliverable, not a stopgap
- [ ] **`wasm_jit` tier 1** (§10, [WASM_JIT.md](WASM_JIT.md)): region translation meeting requirements 1–8, the exit-code ABI, table slots and pull-based installation, with interpreter-vs-JIT differentials under Node and headless Chrome on V8, JSC and SpiderMonkey
- [ ] PTC first cut (web, against `wasm_jit`): content-hash keys over position-independent bodies, OPFS, per-session compile
- [ ] Ballistic-x86 integration on desktop (optional; once unlocked and upstream coverage suffices, §10)
- [ ] Pipeline cache (OPFS, microcode-hash keys)
- [ ] Software TLB if profiling justifies it (§5)
- [ ] Hybrid multi-core: execution workers + one kernel worker (§7), after `wasm_jit` tier 1, if single-worker profiling shows guest CPU is the bottleneck
- [ ] **Compatibility database — first cut.** As soon as any game runs, users need a public works/doesn't/hangs-at-X list.

### Phase 6 — System Features

- [ ] Save data (OPFS) with a persistent-storage request (§15), settings (IndexedDB), library/settings UI
- [ ] Compatibility DB in the library UI
- [ ] Improved shader pipeline + ASTC transcode cache
- [ ] **Real video decode**: WebCodecs path per §13 (bitstream reconstruction, block-linear write-back, VIC)
- [ ] Stub upgrade map, first tier (§12): controller applet + swkbd overlays, set:sys locale, apm mode toggle, account profiles, caps screenshots

### Phase 7 — Advanced Features

- [ ] LayeredFS mods, amiibo
- [ ] **Mod repositories** (add-a-repo, §19): manifest fetch + SHA-256-verified install/update; guest-side content only; zero shipped repos, no CORS proxy
- [ ] **Save backup & sync framework** + Google Drive and OneDrive backends (§15) — depends only on Phase 6 OPFS saves; deliberately ahead of the companion server
- [ ] AOT pre-translation (opt-in per game; the answer to per-session compile cost, §11)
- [ ] Save states, on the contract in §15
- [ ] Improved audio accuracy

### Phase 8 — Platform Expansion

- [ ] Desktop Qt GUI over the voland-cli core, Android Compose UI, iOS SwiftUI (interpreter-only natively; the PWA is the fast iOS path, §17); consent screens per CONSENT_FLOWS.md across all UIs
- [ ] Full per-core-worker experiment (parallel HLE), gated on profiling the Phase 5 hybrid (§7)

### Phase 9 — Ecosystem & Polish

- [ ] WebRTC multiplayer (LDN) + **companion server v1** (signalling, companion sync backend, TURN pairing; COMPANION_API.md), companion apps
- [ ] **LAN-mode transport** (§20): bsd over OS sockets natively; WebRTC tunnel + broadcast fan-out on web
- [ ] **Server directory entries** (§19 schemaVersion 2) + per-title override sets and consent flow (§20) + bsd WS/WebTransport bridge backend
- [ ] Debug tooling (trace timeline UI, Chrome extension)
- [ ] Manual PTC export/import UI

---

## 26. Contributing

**If you know TypeScript/JavaScript:** start with the web platform layer. Everything there develops against the no-op backend. Begin with `platform/web/src/main.ts` and work outward.

**If you know C:** the highest-leverage early subsystems are `vmm` (§5) and the scheduler (§7) — they gate everything — followed by HLE services from the §12 priority list, using Ryubing's C# implementations as behavioral references.

**If you know compiler engineering:** `wasm_jit`, Voland's ARM64→WASM translator (§10). Its specification is [`docs/WASM_JIT.md`](WASM_JIT.md). The work opens in Phase 5 (the shared A64 decoder in Phase 2), and its interface headers go through header review first.

### Code review requirements

- No merge without tests for HLE services
- No C++ in core, no exceptions. Third-party code in core/ is exactly one library: vendored upstream LZ4 (`core/third_party/lz4/lz4.{c,h}`, BSD-2, pinned to a release tag) for NSO segment decompression (§12), compiled with `LZ4_STATIC_LINKING_ONLY_DISABLE_MEMORY_ALLOCATION` so its object contains no allocator calls; only `LZ4_decompress_safe` is called from core
- No `any` in TypeScript
- All guest addresses are virtual unless the parameter says `guest_pa`; HLE memory access goes through vmm — reviewers reject direct guest-RAM pointer arithmetic outside `vmm.c`
- No per-frame data over postMessage
- **No code that decrypts Nintendo content. No server-side aggregation of user-derived data.** See §1.6.

### Reference implementations (read, do not fork)

| Project | Language | Study for |
|---|---|---|
| [Ryubing](https://github.com/Ryubing) | C# | HLE service behavior |
| yuzu (archived) | C++ | Maxwell command buffer format, GPU approach |
| dynarmic | C++ | ARM instruction semantics, edge cases, test suite |
| Ballistic | C | tier-1 ARM64 translation techniques: ideas only, never code (§10) |
| MeloNX | C#, Swift | iOS constraints: memory entitlements, lazy guest commit, app lifecycle (§17) |

Other browser emulators and WASM translators, with what they measured and why their code can't be used, are in [PRIOR_ART.md](PRIOR_ART.md).

---

## 27. Reference Material

### Ballistic

- Repo: [github.com/pound-emu/ballistic](https://github.com/pound-emu/ballistic) (GPLv2; GitHub issues are the contact channel)
- Status (October 2026): a tier-1 x86 compiler translating ARM64 directly, without the IR; the tier-2/IR code was removed upstream; no WASM backend
- Role in Voland: optional desktop x86 backend, consumed unmodified, and a source of ideas (not code) for `wasm_jit` (§10)

### Nintendo Switch hardware

| Component | Details |
|---|---|
| CPU | ARM Cortex-A57, 4 cores (3 for applications), 1.02GHz docked and handheld |
| GPU | NVIDIA Maxwell, 768MHz docked |
| RAM | 4GB LPDDR4; application pool 3285 MiB in the 4 GB arrangement (§4) |
| Guest VA space | 36-bit (1.x) / 39-bit (2.0+) |
| System counter | `CNTFRQ_EL0` = 19.2 MHz (virtual time, §7) |
| NFC | Type A/B (amiibo) |

### Specifications

- ARM ARM A-profile: developer.arm.com/documentation/ddi0487
- WASM binary format: webassembly.github.io/spec/core/binary
- memory64 / SIMD / threads proposals: github.com/WebAssembly/{memory64,simd,threads}
- WebGPU / WGSL: gpuweb.github.io/gpuweb

---

## 28. Risk Register

| Risk | Severity | Likelihood | Mitigation / Notes |
|---|---|---|---|
| Nintendo legal action | High | Medium | §1.6 posture (no decryption, no cache aggregation, no IP redistribution) puts Voland on the safer side of the line that killed Yuzu/Citra. Reduced, not zero. Maintainer should not host on personal infrastructure. Contributors WILL propose decryption patches; they must be rejected. |
| iOS Safari refuses the ~4 GiB shared allocation, or kills the tab under its memory limits | High (iOS reach) | **Observed** (v3.55) | The allocation succeeds on an iPhone 15 Plus (iOS 27.2), but the tab was killed once about 1.9 to 2.0 GiB of it had been written (mean 1995 MiB over 20 runs on one device, lowest 1920, highest 2304; §16 browser table). Titles whose resident guest RAM exceeds roughly 2 GiB cannot be expected to run in the iOS PWA on that hardware, well short of the 3333 MiB of guest RAM. The native iOS app is interpreter-only (§17); measured on the same phone without entitlements it holds 3071 MiB, also short of 3333 MiB, and a `WKWebView` held 2.6 GiB on average (§16 browser table). Entitlements are untested (they need a paid account). Shrinking the guest pool is not a fix on its face, since titles size themselves for the retail pool (§4) and would likely break. What helps is keeping untouched guest pages out of residency (§4, never touched eagerly) and recording each title's bound on resident guest RAM (§4), so the compatibility database can say which titles fit. Next measurements, in order: (1) the entitled native build (MeloNX's README reports about 6 GB on larger iPhones, §17); (2) a run with realistic, compressible data; (3) a reload after a successful allocation; (4) the build without the Game Mode keys; (5) a rerun after a reboot; (6) other iPhone models; (7) each new major iOS release (§16). The e2e matrix checks the allocation per release (§16 browser table). Other platforms are unaffected. Replaces v3.28's `dynamic-codesigning` row: no native build JITs (§17). |
| **Host memory outgrows the wasm32 budget** (≈709 MiB beside guest RAM, §4) | Medium | Medium | Per-subsystem caps with a defined behavior at the cap; caches evict through the invalidation path (§11). Escape routes, in order: tighten caps; move the renderer's heap out of the shared memory (§13 gate 3); memory64 as a second build, which costs bounds checks (§4) and doubles the matrices; Safari 27.2 constructs shared `i64` memory (§16), so Safari support is no longer the main objection. Separately, memory64's ~16GB per-memory cap is a hard Switch 2 constraint. |
| ~4GB shared-memory allocation fails on constrained devices (5.25GB through v3.28) | Medium | Medium | Detect at boot, fail with a specific message directing to native builds (§16). No graceful degradation is possible — the address space is the requirement. |
| Softmmu overhead makes web performance unplayable for heavy titles | Medium | Medium | Two-load walk is the floor; software TLB and contiguous-heap fast paths are the measured escalations (§5). If insufficient, lighter titles remain viable on web and heavy titles are a native-build recommendation. |
| `wasm_jit` is a large, Voland-owned compiler effort | Medium–high for web perf | Medium | Tier 1 is direct translation over the predecoded records, with no compiler IR (§10); the browser's WASM tiers do register allocation and generic optimization. Coverage is incremental: untranslated instructions fall back to the interpreter, and per-form counters direct the work. The predecoded interpreter (§25 Phase 5) is a deliverable, so the web build works without the JIT. The shared generated decoder and Unicorn fuzzing exist from the Phase 2 interpreter, before the JIT starts. Contributor recruitment for it starts with Phase 5. |
| 32-bit (AArch32) titles don't run, Mario Kart 8 Deluxe among them | Medium | High | Bootstrap returns `NOT_IMPLEMENTED`, and no §25 phase covers them. Decided in v3.51: Phase 5 reserves room (cache keys and the dispatcher stay neutral about the instruction set), and support is built after the A64 `wasm_jit` works (WASM_JIT.md J17 question 16). |
| Exact FP semantics (NaN fixups, emulated FMA) cost too much on FP-heavy titles | Medium | Medium | Measured per instruction form in Phase 5. The NaN fixup's common path is one compare. A relaxed-SIMD FMA path is gated on evidence that it fuses deterministically (WASM_JIT.md J11). Inexact opt-in modes are not offered (§3). Heavy titles fall back to the native-build recommendation, as in the softmmu row. |
| Ballistic-x86 doesn't reach coverage, or its memory interface can't be reconciled with §5 | Low | Medium | Optional backend: desktop runs the predecoded interpreter, and the web build is the fast path on desktop too. Performance, not existence, is what's at stake. |
| Per-session `WebAssembly.compile` of PTC bytes is too slow at launch for large titles | Low–medium | Low | Baseline compile is tens of MB/s, and compilation is already lazy: batches compile as their regions become hot (WASM_JIT.md J4.7), not in bulk at boot. AOT (Phase 7) shifts the balance further. Separately, WebKit has no wasm code cache in its streaming path (§11), so the core itself compiles in full on every Safari launch; its cost is measured per engine (WASM_JIT.md J12). |
| WebGPU rendering differences across the three implementations (Dawn / wgpu / WebKit) | Medium | Medium | WebGPU is Baseline (Jan 2026) and worker-context support is verified on all three engines (§13); remaining gaps are Firefox Linux/Android rollout and per-implementation rendering differences. Boot-time capability check; golden-image tests run per engine in CI. |
| COEP `require-corp` breaks third-party assets | Medium | Medium | First-party assets only; documented for self-hosters; SW re-injects headers on cached responses (§16). |
| SW COOP/COEP injection first-visit reload confuses users/hosters | Low | Medium | Guarded single-reload in boot (§16); deployment docs say "set real headers." |
| Maintainer burnout | Medium | Medium | Multi-year effort; variable cadence acceptable; contributor recruitment starts Phase 5, not deferred. |
| ASTC transcoder bugs corrupt rendering | Low | Low | Cache key includes transcoder version; bump forces rebuild. |
| WebRTC LDN timing differs from WiFi | Low–medium | High | Documented limitation; frame-perfect multiplayer titles may differ. Not a project-killer. |

Removed from v2: the dynarmic row (dependency dropped), the frame-interpolation implications (feature deleted), and the Xbox rows (platform demoted to exploratory, §17). Added: memory64 overhead, softmmu performance, Ballistic contract rejection, PTC compile latency — the risks the v2 architecture couldn't see because it hadn't made the §1-Overview load-bearing decisions explicit. v3.28 replaced the three Ballistic rows with the `wasm_jit` effort, exact-FP cost, and optional ballistic-x86 rows. v3.29 replaced the memory64-overhead row with the wasm32 host-budget row, and the `dynamic-codesigning` row with the iOS Safari memory row.

The format of this register is "what could go wrong," not "what will go wrong." The genuine existential concern remains Nintendo legal action, which §1.6 addresses structurally. The Apple JIT entitlement, listed beside it through v3.28, no longer applies: no native build JITs (§17), and iOS reach now depends on Safari's memory limits (row above).

---

*Document version: 3.91.0*
*Last updated: January 2027*
*Maintained by: proxy-alt and Null6598*

### Changelog v3.89 → v3.91 (summary)

- **§16: the service worker serves the newest build, whole.** `index.html` is network-first, the C modules have content-hashed names, and a build is kept for offline use only once it is complete. *Deviation:* the shell and `.wasm` were cache-first. (v3.90 is https://github.com/voland-emu/Voland/pull/118.)

### Changelog v3.88 → v3.89 (summary)

- **§13: triangle fans** are drawn, as triangle lists with indices made for them.

### Changelog v3.87 → v3.88 (summary)

- **§12 item 5: an SD card in memory.** `fsp-srv` opens an empty one for every program, 32 MiB, and forgets it when the program is unloaded. §4's table names its memory.

### Changelog v3.86 → v3.87 (summary)

- **§13: shaders from a real compiler work.** A jump to a word of scheduling hints, which v3.84 refused, goes to the instruction behind it, and FMUL can scale its product.

### Changelog v3.85 → v3.86 (summary)

- **§13: shaders have sine, cosine, exponent, logarithm, square root and the integer multiply.** MUFU's 32-bit functions, RRO as a plain move, and XMAD without `CSFU`. The root and logarithm of a negative number are NaN on every browser.

### Changelog v3.84 → v3.85 (summary)

- **§13: shaders can convert numbers.** FMNMX, IMNMX, LOP, LOP32I, FSET, ISET, FCMP, ICMP, I2F, F2I and F2F, with 32-bit operands. Conversions to integers check range and NaN themselves, because WGSL's differ between browsers.

### Changelog v3.83 → v3.84 (summary)

- **§13: shaders can branch and loop.** BRA, SSY, PBK, PCNT, SYNC, BRK, CONT and EXIT under a predicate. Calls and indexed jumps are still refused.

### Changelog v3.82 → v3.83 (summary)

- **§13: shaders can compare and discard.** Predicates, FSETP, ISETP, PSETP, SEL and KIL. Branches are still refused.

### Changelog v3.81 → v3.82 (summary)

- **§12: `audren:u`**, the audio renderer: voices, submixes and a device sink, for revisions 1 to 4. *Deviations:* no effects, splitters or circular buffer sinks; Voland's own resampling filter.

### Changelog v3.80 → v3.81 (summary)

- **§14: sound output.** The ring's header is 64 bytes, with the underrun counter in it instead of in the trace buffer. Mixing is in integers. The worklet waits for half a ring before it starts.
- **§12: `audout:u`.** **§17:** `voland-cli` records sound.

### Changelog v3.79 → v3.80 (summary)

- **§13: textured draws.** Version 5 of the command stream, with MAP records; the renderer finds, uploads and keeps textures. *Deviation:* a draw's textures are named by GPU address, not by guest physical ranges.

### Changelog v3.78 → v3.79 (summary)

- **§13: texture headers, samplers, mip levels and sampling instructions.** Not used by draws yet.

### Changelog v3.77 → v3.78 (summary)

- **§13: blending.** Version 4 of the command stream; the renderer blends colors.

### Changelog v3.76 → v3.77 (summary)

- **§13: depth clears, tests and writes.** Version 3 of the command stream; the renderer draws with a depth buffer in the format D32_FLOAT.

### Changelog v3.75 → v3.76 (summary)

- **§12: SetMemoryPermission and SetMemoryAttribute.** The attributes are in two PTE bits that were free (§5).
- **§12: `/dev/nvhost-as-gpu` accepts a memory kind for part of a mapping,** and keeps none.

### Changelog v3.74 → v3.75 (summary)

- **§13: the renderer draws,** on web and in `voland-cli --renderer webgpu`; §25's shader box is ticked. The test with data above 2 GiB that v3.71 postponed has landed with it.
- **§17:** `voland-cli run --renderer webgpu` has the renderer carry out GPU commands, between slices of virtual time.

### Changelog v3.73 → v3.74 (summary)

- **§13: draws are recorded.** Version 2 of the command stream adds DRAW and BARRIER, and the decoder fills them in. Nothing draws yet, so §25's shader box stays open.

### Changelog v3.72 → v3.73 (summary)

- **§13: the first part of the shader pipeline,** a translator from Maxwell microcode to WGSL for programs without branches or textures. Nothing draws with it yet, so §25's box stays open. *Deviation:* the renderer reads microcode from guest memory; the CPU worker does not ship it by content hash.

### Changelog v3.71 → v3.72 (summary)

- **§13: the renderer drains the GPU command ring on web**, which completes the ring's §25 box. Native builds and pages without an adapter carry the records out on the CPU side as before. Loading another program waits until the GPU is done with the last one.
- **§16:** three lifecycle messages for the hand-over: `gpu-ready`, `gpu-handed-over`, `drain`.
- **WASM_JIT.md J7.4:** guest barriers and load-acquires become host fences, since the GPU worker writes guest memory. *Deviation* from "barriers are NOPs".

### Changelog v3.70 → v3.71 (summary)

- **§13: the shared C renderer exists.** One module for web and `voland-cli`, which shows frames; the two earlier blits are gone. *Deviation:* the test with data above 2 GiB waits for the draws.
- **§4, §24:** the web build has two modules in one memory. The renderer has the lowest 64 MiB, out of the host budget. The web build downloads `emdawnwebgpu`, whose files carry the MIT/NCSA and BSD-3-Clause licences.

### Changelog v3.69 → v3.70 (summary)

- **§13: pushbuffers are decoded and carried out.** Clears, copies, uploads, semaphores and syncpoints work, tested with a guest program whose frame is drawn that way, natively and in the browser. Draws and shaders do not. *Deviation:* the CPU worker drains the command ring for now, so the §25 box stays open for the GPU worker's side.
- **§12:** `nvhost-gpu` submissions no longer complete unread, and video submissions complete through the command ring.

### Changelog v3.68 → v3.69 (summary)

- **§13: the GPU command ring, address translation, pushbuffer parser and macro processor.** Tested apart; no program's work reaches them yet, so the §25 box stays open. Two deviations, both in §13: the GPU's mappings are a sorted list instead of page tables, and the command ring does not use `common/ring_buffer`.
- **§4:** the GPU command ring region grows by a 64-byte header.
- **§5:** `vmm_guest_to_physical`.

### Changelog v3.67 → v3.68 (summary)

- **§18: the web page sends gamepads and the keyboard to programs.** Details in "Controller mapping", as landed; it replaces the profile tables sketched there. A slot is written when its state changes, not on every rAF. `e2e/input.spec.ts` runs a program that ends only if it reads the expected states from `hid`'s shared memory.
- **First real libnx program:** SwitchTurboHzTester v1.0.1 was run by hand. It draws its screen, reads the controller and exits, in `voland-cli`'s run loop and in Chromium. It ran at 15 to 18% of real time (one run each). It is not part of the repository or of CI.

### Changelog v3.66 → v3.67 (summary)

- **§24: the `web` preset builds the interpreter instead of the noop backend.** Until now the page loaded programs without executing them. `e2e/romfs.spec.ts` no longer skips in CI, and fails on a core that runs no guest code. `e2e/driver.spec.ts` waits for less virtual time, since the interpreter is slower than real time. The vector, FP, crypto, `interpreter_test` and `scheduler_test` suites were run once as WebAssembly under Node, and passed; CI runs them natively only.

### Changelog v3.65 → v3.66 (summary)

- **§25 Phase 4, the startup services box is ticked:** `hid` and `fsp-srv`. Details and deviations in §12 item 5 and "hid: is a shared-memory service", as landed. Tested with synthesized requests, and with a synthesized program that makes libnx's startup sequence through the interpreter, not yet with a real libnx program.
  - **Headers:** new `fsp_srv.h`, `hid.h`, `npad.h` and `hid_shared_memory.h`. `input_region.h` names the button, axis and style bits (§18). `nro.h` gains `nro_open_romfs`. `emulator.h` gains the program's content, which holds its file open until unload, and the two services' state.
  - **§15:** the program's file stays readable after the load, on the web and in `voland-cli`. On the web, a load that is refused now unloads the running program too, because its file is already gone.
  - **Web fix:** the core passed read buffers to the page as signed 32-bit pointers, so a file read into the heap, which lies above 2 GiB, failed.
  - **Tests:** new `fsp_test`, `npad_test` and `hid_test`; additions to `nro_test`, `input_region_test`, `wasm_entry_test` and `cli_test`; `e2e/romfs.spec.ts` runs a program that reads its RomFS in the browser. That one needs an interpreter build of the core, and skips on the `web` preset's noop backend.

### Changelog v3.64 → v3.65 (summary)

- **§25 Phase 4, half of the startup services box:** `set:sys`, `apm`, `appletOE` and `time:u`, which libnx opens before `main`, and MapSharedMemory and UnmapSharedMemory (0x13, 0x14). The box stays open until `hid` and `fsp-srv` land. Details and deviations in §12 items 8 and 11 and "Handle table", as landed. Tested with synthesized requests, not yet with a real libnx program.
  - **§4:** guest RAM is split between the title and services, each part with its own page allocator and fresh mark.
  - **Headers:** new `shared_memory.h`, `service_handles.h`, `set_sys.h`, `apm.h`, `applet.h` and `time_service.h`. `vmm.h` gains `vmm_physical_to_host`; `layout_guest_ram_fresh_base` takes an address; `page_allocator_init_title` and `page_allocator_init_shared` replace `page_allocator_init_guest_ram`; `tls.h` gains `next_gva`; `emulator.h` gains the services' state and `emulator_set_wall_clock`.
  - **Web:** `emulator_set_wall_clock_ffi`, called by the CPU worker after a load and a resume.
  - **Tests:** new `shared_memory_test`, `set_sys_test`, `apm_test`, `applet_test` and `time_test`; additions to `layout_test`, `page_allocator_test`, `vmm_test`, `tls_test`, `vi_test` and `wasm_entry_test`.

### Changelog v3.63 → v3.64 (summary)

- **§25 Phase 4 "vi: + buffer queue"; the box is ticked.** A program that draws in software can put its picture on the screen. Details and deviations in §12 item 7 and §13, as landed.
  - **Headers:** new `gpu/block_linear.h` and `hle/services/vi/{vi,buffer_queue,parcel,present}.h`. `scheduler.h` gains the deadline handler (§7). `emulator.h` holds the `vi:` state.
  - **§6:** the guest's buffer queue now holds frames back when both slots are taken.
  - **Tests:** `block_linear_test`, `parcel_test`, `buffer_queue_test`, `vi_test` (SVC path, every pixel compared); additions to `scheduler_test`; `cli_test` runs a program through the interpreter that shows a frame. The libnx-side message code of `nvdrv_test` moved to `tests/libnx_client.h`.

### Changelog v3.62 → v3.63 (summary)

- **§25: Phase 3 closes and Phase 4 opens.** Every Phase 3 box is ticked. No guest frame reaches the screen yet, so the first Phase 4 task is `vi:` and the buffer queue. No design changes.

### Changelog v3.61 → v3.62 (summary)

- **§25 Phase 3 "NVDEC/VIC stub"; the box is ticked, the last one in Phase 3.** Details in §13 "Video decode", as landed.
  - **Headers:** new `nvhost_host1x.h`; `nvdrv.h` gains its state; `completion_has_space()` takes a record count, so a submission with several syncpoints is pushed whole or refused.
  - **Deviation stated:** output surfaces are left untouched instead of black. Painting them is a new Phase 4 box.
  - **Tests:** seven new cases in `nvdrv_test`; `completion_test` covers the record count.

### Changelog v3.60 → v3.61 (summary)

- **§25 Phase 3 "Renderer spike"; the box is ticked.** Results in §13 after the three gates, from Chromium, Firefox and WebKit. The shared C renderer goes ahead, as a separate module at a fixed address range below the core, and the TypeScript drainer stays only as the fallback. No code lands: the spike was throwaway.
- **§24:** `PTHREAD_POOL_SIZE` stays 0; the core's `-sGLOBAL_BASE` moves when the renderer lands.

### Changelog v3.59 → v3.60 (summary)

- **§12: ExitProcess (0x07).** A libnx program that ends normally is now reported as ended (`SCHEDULER_STOP_ALL_EXITED`), which `voland-cli` needs to report an exit. Details in §12 "Handle table" and §7, as landed.
  - **Headers:** `scheduler.h` gains `scheduler_exit_all`; `svc_thread.h` gains `hle_svc_exit_process`.
  - **Tests:** additions to `scheduler_test`, `svc_thread_test`, `svc_sync_test` (SVC path), and `loader_smoke` (an NRO that exits with a spinning and a blocked thread, on the interpreter).

### Changelog v3.58 → v3.59 (summary)

- **§25 Phase 3 "voland-cli headless runner"; the box is ticked.** Details, deviations and the open licence question in §17, as landed.
  - **Headers:** new `platform/cli/{cli,options,runner,frame_image,file_source,offscreen}.h`. `gpu/framebuffer.h` gains `framebuffer_publish_test_frame()`, moved out of the web entry point so both frontends show the same frame, and `framebuffer_published_count()`.
  - **Build (§24):** the `native-cli` preset and CI job, with a pinned Dawn release.
  - **§6:** the native host loop's thread stays deferred, now to the first paced native frontend.
  - **Tests:** `cli_options_test`, `frame_image_test`, `file_source_test`, `runner_test` (every outcome, over synthesized NROs), `cli_test` (whole commands) and, with WebGPU, `offscreen_test` and the program against the golden hash.

### Changelog v3.57 → v3.58 (summary)

- **§25 Phase 3 "Minimal nvdrv stub + syncpoint skeleton"; the box is ticked.** Details in §12 item 6 and §13 "The reverse path", as landed.
  - **Headers:** new `gpu/completion.h` and `hle/services/nvdrv/{nvdrv,nv_device,syncpoint,nvmap,nvhost_ctrl,nvhost_ctrl_gpu,nvhost_as_gpu,nvhost_gpu}.h`. `scheduler.h` gains the round handler (§7). `event.h` counts readable handles, so a service can hold an event and hand out a new handle each time it is asked. `layout_create()` zeroes the completion ring's header. `Emulator` keeps service state in an arena of its own.
  - **Deviations:** the blocking syncpoint waits time out at once; part of a mapping cannot change kind; no DeviceShared attribute. All in §12.
  - **Not confirmed by libnx or switchbrew:** the syncpoint count, that FENCE_GET adds one increment, that a wait with timeout 0 only polls, which error each failure returns, the ZCULL context size and the ZBC slot mask.
  - **Tests:** `completion_test` (byte layout, order, a full ring, index wrap, a producer thread), `syncpoint_test`, `nvdrv_test` (the SVC path with libnx-shaped messages, up to one thread waiting on another's submission), and additions to `event_test` and `scheduler_test`.

### Changelog v3.56 → v3.57 (summary)

- **§12: CreateTransferMemory (0x15) and closing its handle.** libnx's `nvInitialize` calls it before nvdrv's own Initialize, so no libnx homebrew could reach the Phase 3 nvdrv stub without it. Details in §12 "Handle table", as landed.
  - **Headers:** new `transfer_memory.h`; `svc_memory.h`, `hle.h` and `handle_table.h` gain the SVC, the pool, a handle kind and `HLE_RESULT_INVALID_NEW_MEMORY_PERMISSION` (0xD801). `hle_reset_process_state()` must now run before `process_teardown()`, as `emulator.c` already did.
  - **Deviation stated:** services hold no reference to transfer memory, so its source range unlocks when the guest closes the handle.
  - **Tests:** `transfer_memory_test`, `svc_transfer_memory_test`.

### Changelog v3.55 → v3.56 (summary)

- **§25 Phase 3 "Framebuffer-blit path" and "WebGPU renderer"; both boxes are ticked.** Details in §6 "Frame handoff", as landed.
  - **Headers:** new `gpu/framebuffer.h`. `layout_create()` zeroes the framebuffer region's header, so a new layout never starts with a stale frame pending.
  - **Exports:** `emulator_publish_test_frame_ffi` (§24).
  - **Messages:** `test-frame` (main to CPU worker, one-shot diagnostic) and `presenting` (GPU worker to main, once). Frames never cross `postMessage`.
  - **Web:** the `Atomics.waitAsync` helper moved from `cpu.worker.ts` to `src/wait-async.ts`, and both workers use it.
  - **CI:** Chromium runs headed under Xvfb with its software WebGPU adapter, so WebGPU in a worker is asserted for the first time. Headless Chromium on a machine without a GPU loses the WebGPU device at the first canvas it presents. Elsewhere the e2e uses full Chromium in headless mode, because Playwright's default `chromium_headless_shell` loses the device too.
  - **Tests:** `framebuffer_test` (byte layout, slot order, backpressure, newest frame, counter wrap, rejected frames, a producer thread), `wasm_entry_test`, `tests/unit/{framebuffer,presenter}.test.ts` and `e2e/framebuffer.spec.ts`.

### Changelog v3.54 → v3.55 (summary)

- **Safari and iOS memory, measured by hand (§4, §16, §17, §28).** Checked in November 2026 from a throwaway page with Voland's COOP/COEP headers, on Safari 27.2 (macOS, no feature flags set) and an iPhone 15 Plus (iOS 27.2). Nothing here is asserted in CI.
  - The 65535-page shared allocation succeeds on both. On macOS, writing random data to all 4095 MiB of it also succeeds and the tab survives.
  - Safari 27.2 constructs a shared `i64` memory, so "Safari has not shipped memory64" is corrected here and in WASM_JIT.md. The wasm32 decision is unchanged.
  - **iOS kills the tab during a write test.** The tab died in all 20 runs, with the last finished step averaging 1995 MiB (min 1920, max 2304). One device. The §28 iOS row goes from "Medium" likelihood to "Observed", and §17's claim that the PWA is the fast iOS path is narrowed to titles that fit.
  - **Native iOS app and `WKWebView`, same phone.** A test app without entitlements held 3071 MiB (killed at the step after 3008 MiB written, 6 of 6 runs). Its `WKWebView` content process died at a mean of 2599 MiB over 13 runs (min 2176, max 2880). Both are below the 3333 MiB of guest RAM. The memory entitlements need a paid account and are untested.
- **WebCodecs decode, hand-checked in Chrome and Safari (§13).** The decoded frame format is NV12 or I420 depending on the decoder, so the write-back path takes both. VP8 has no hardware decode in Chrome, so configure with `no-preference`. Baseline and main H.264 decode are untested. One machine, synthetic content.
- **What the measurements change in the design.** They were read alongside MeloNX's repository and WebKit's bug tracker.
  - **Guest pages are never touched eagerly (§4).** v3.53's heap clearing becomes a general rule, and so does reusing freed runs first. Recording the bound on resident guest RAM per title is specified, not implemented.
  - **Saves are written when the guest commits them (§15, §16).** iOS can kill a tab without an event, so pause and `pagehide` never carry durability. Not implemented (Phase 6).
  - **The memory is the first large allocation, and a failed allocation on a reload is reported as possibly transient (§16).** The order already holds; the message is not implemented.
  - **MeloNX joins the reference table (§17, §26),** and the §28 iOS row orders the next measurements, with the entitled native build first.

### Changelog v3.53 → v3.54 (summary)

- **§25 Phase 2 "Basic IPC routing"; the box is ticked.** Details in §12 "The call surface", as landed, with the deviations.
  - **§12 corrected:** a domain's object table belongs to all the sessions cloned from one another, not to a single session.
  - **Headers:** `ipc.h` gains the descriptor and domain wire constants, the framework's Results, `IPC_Buffer` with its accessors, `IPC_Domain`, and the session clone, convert and close calls. `Service_Interface` gains `pointer_buffer_size`, `retain` and `release`; `IPC_Request.guest_pid` becomes `pid`. `ipc_response_add_move_object` becomes `ipc_response_add_object`. `svc_thread.h` gains `svc_close_handle`, and `process.h` gains `PROCESS_GUEST_PROCESS_ID`.
  - **Result changed:** a malformed message now fails SendSyncRequest with InvalidCombination (`0xE801`), the kernel's own answer, instead of InvalidAddress.
  - **Tests:** `ipc_fixtures.h` gains libnx's Control, domain Close and a domain request with every descriptor kind, traced by hand. `ipc_test` covers the parser's bounds, the response writer, and session and domain lifetimes. `svc_ipc_test` drives a reference-counted test service through SendSyncRequest: control commands, domains and clones, both kinds of buffer, handles, and rollback on every failure path. 59 mutants: all caught but one, a retain on `sm:`'s object, which is not reference-counted.
- **§25: Phase 2 closes and Phase 3 opens.** Every Phase 2 box is ticked. Real homebrew does not run yet: libnx's startup needs services that §25 places in Phase 4.
- **§7, §25: the cycles-per-instruction decision moves to Phase 4.** It was due before Phase 2 closed, yet it is to be measured on the first titles that boot, which is Phase 4.

### Changelog v3.52 → v3.53 (summary)

- **§12: SetHeapSize clears only recycled pages**, so libnx's 3280 MiB default heap no longer makes the host back all of it. Details in §12 "Process bootstrap", as landed.
  - **Headers:** `layout.h` gains `layout_guest_ram_fresh_base`; `page_allocator.h` gains `page_allocator_allocate_tracked`.
  - **Tests:** the fresh base (`layout_test`), fresh, mixed and recycled runs (`page_allocator_test`), a mixed heap grow (`svc_memory_test`), and a second program's heap (`nro_load_test`).

### Changelog v3.51 → v3.52 (summary)

- **§12: GetInfo (0x29).** Details in §12 "Process bootstrap", as landed (v3.52), with the deviations.
  - **Headers:** `hle/kernel/svc_info.h` is new. `process.h` gains `random_entropy`, and `hle.h` gains InvalidEnumValue (`0xF001`).
  - **Tests:** the new `svc_info_test` drives every type through `hle_on_svc`, and on the interpreter a guest program makes libnx's startup queries itself.

### Changelog v3.50 → v3.51 (summary)

- **Decisions from other projects' measurements** ([PRIOR_ART.md](PRIOR_ART.md)). Design only; no code changes. Voland has not reproduced the measurements, so every number below is a starting point for Phase 5.
  - **WASM_JIT.md:** the hot threshold starts at 4,096, not 8 (J4.7). At most 8 guest registers are cached in locals (J7.1). SP-based accesses get their own TLB entry, and the page walk is built in both forms (J7.3). A probe of where V8 compiles comes before the compile pipeline (J16). Small-callee spanning is the first tier-2 item (J13). Reasons are in J18.
  - **§7, §25:** the hybrid multi-core split moves from Phase 8 to after `wasm_jit` tier 1, under the same profiling gate. The full per-core fork stays in Phase 8.
  - **§7 pacing:** reviewed and unchanged. Slow motion stays the default when the host is too slow.
  - **§28:** AArch32 titles: room is reserved in Phase 5, and support comes later.

### Changelog v3.49 → v3.50 (summary)

- **§25 Phase 2: threading + sync HLE, second slice (Thread-2); the box is ticked.** Details in §12 "Handle table", as landed (v3.50).
  - **Headers:** `hle/kernel/wait_object.h`, `event.h` and `svc_sync.h` are new. `thread.h` gains `Thread_Sync_Wait` and the `Guest_Thread` sync fields (`sync_wait`, `sync_addr`, `sync_key`, `sync_tag`, `sync_owner`, `sync_seq`, `sync_result`, `cancel_pending`) and takes `Wait_Object` from `wait_object.h`. `handle_table.h` gains the readable and writable event kinds. `hle.h` gains `events`, `next_sync_seq`, TimedOut (`0xEA01`) and Cancelled (`0xEC01`). `svc_thread.h` exposes `svc_thread_resolve`.
  - **Behavior changes:** a never-started thread reclaimed with its last handle now signals its exit first, so a thread waiting on it wakes.
  - **Deviations:** no priority inheritance; waiters found by scan; `wait_object.h`; the `sync_result` field; the wake handler declared in `svc_sync.h`. All in §12, with the details checked against Atmosphère's kernel.
  - **Tests:** `event_test` for the pool (halves, CLOSED vs FREE, a full pool, a reused slot starts clean); the new `svc_sync_test` drives every sync SVC through `hle_on_svc` and the scheduler (manual reset, ResetSignal, the 256-event limit, a slot kept while waited on, wake indices, polls and timeouts, both cancel paths, mutex hand-off by priority then arrival with the waiters bit, condition variables taking a free mutex or queueing behind a held one, count and wake-all, the key reset, a never-started thread waking its waiters). `loader_smoke` runs a hand-written A64 NRO on the interpreter: two workers add to a shared counter under a libnx-style mutex, each yielding inside the lock so every later lock takes the ArbitrateLock path (99 of 100); main joins them with WaitSynchronization, then signals a consumer on core 1 through a condition variable. Encodings from llvm-mc, cross-checked with Keystone. 59 mutants over the events, the sync SVCs, the scheduler signal path and the wiring: all caught, after two checks were added (an already-signaled wait at index 1, and a slot that only CreateEvent's sweep frees).

### Changelog v3.48 → v3.49 (summary)

- **§25 Phase 2: threading HLE, first slice (Thread-1).** The box stays open for Thread-2. Details in §12 "Handle table", as landed.
  - **Headers:** `hle/kernel/handle_table.h` and `hle/kernel/svc_thread.h` are new. `ipc.h` replaces the session table's handle API with slot storage (`ipc_session_alloc/at/free`, `IPC_NO_SESSION`). `thread.h` gains the `Thread_Pool`, `Guest_Thread.thread_id` and `exit_signal`, `THREAD_WAIT_CANCELLED`, and now holds `Wait_Object`. `scheduler.h` gains `scheduler_wake_thread`, waits on zero objects, and sizes its table from the pool. `hle.h` gains `handles`, `threads` and six kernel results; `svc_ipc.h` hands CloseHandle to `svc_thread.h`. `Emulator` gains `threads`.
  - **Deviations:** the pool is a pointer in `HLE_Context` (include order); SetThreadCoreMask −1 mapping; the stack-alignment check. All in §12. The thread-limit result is LimitReached (`0x10801`); the proposal's "OutOfResource" named that value wrongly.
  - **Tests:** `handle_table_test` (encoding, kinds, pseudo and stale handles, reuse, wrap, capacity); `ipc_test` for the slot storage; `thread_test` for the pool (adoption, ids, refs, the reclaim rule, a full pool, reset); `scheduler_test` for zero-object waits and `scheduler_wake_thread`; the new `svc_thread_test` drives every thread SVC and CloseHandle through `hle_on_svc` (success and rejection paths, the pseudo-handle, core −2, closing a running thread's handle, deferred reclaim, the pool and handle limits, unload); `svc_ipc_test` runs on the new handles. `loader_smoke` runs a hand-written A64 NRO on the interpreter in which the main thread creates two workers below its priority, starts them, sleeps, closes their handles and exits; the workers log their argument, id and core, and the test checks they ran in priority order and were reclaimed. Encodings from llvm-mc, cross-checked with Keystone. 38 mutants over the handle table, the pool, the SVCs and the wiring: all caught, after eight checks were added. One of the survivors was equivalent and showed that the pool's per-slot `adopted` flag was redundant; it was removed. Writing those checks also showed that a never-started thread whose handle closed lingered until unload; it now goes with its last handle.

### Changelog v3.47 → v3.48 (summary)

- **§25 Phase 2: the CPU worker driver (Sched-2); the scheduler box is ticked.** Details in §6 "As landed (v3.48, Sched-2)".
  - **Headers:** `layout.h` appends `control_region_base` to `Memory_Layout` (12 fields) with `LAYOUT_CONTROL_*` (64 bytes; word 0 wake word, word 1 virtual-time heartbeat); the small-regions padding grows to 128 bytes. `emulator.h` gains `emulator_pause`, `emulator_resume` and `Emulator.paused`.
  - **§24:** six exports join `EXPORTED_FUNCTIONS`: `_emulator_run_slice_ffi`, `_emulator_slice_timeout_ms_ffi`, `_emulator_slice_stop_reason_ffi`, `_emulator_slice_stop_pc_ffi`, `_emulator_pause_ffi`, `_emulator_resume_ffi`. `_emulator_run_ffi` stays exported and is deprecated. No other flag changes.
  - **Protocol:** CPU→main gains the lifecycle message `stopped` (reason, PC).
  - **Deviations:** the native host loop is deferred to `voland-cli` (Phase 3); the control region is 8-byte, not 64-byte, aligned; the heartbeat word was added to the approved control region; the stop message carries the stopping PC, as there is no guest thread id yet; engines without `Atomics.waitAsync` poll every 4 ms.
  - **Tests:** `layout_test` checks the control region; `loader_smoke` checks pause, resume, and no catch-up after a long pause under real pacing; the new `wasm_entry_test` compiles the entry file natively and drives the slice FFI (kinds, timeouts, the ms→ns host clock, pause, a fault's stop PC, the heartbeat, the values `src/driver.ts` mirrors). `driver.test.ts` runs the loop with a fake core and host. The browser e2e `driver.spec.ts` loads a spinning NRO and checks through the heartbeat that the guest advances, holds still while the tab is hidden, advances again when shown, and stops after a halt; it passed on Chromium locally, built with emsdk 6.0.9. 18 mutants over the driver, the core and the FFI: 17 caught, after one check was added; the survivor drops the control region's zeroing, which native builds cannot observe (the arena's pages are fresh), as for the input region. A worker mutant that drops the wake after resume is caught by the e2e.

### Changelog v3.46 → v3.47 (summary)

- **§25 Phase 2: the guest thread scheduler in C (Sched-1).** The box stays open for the §6 driver (Sched-2). Details in §7 "As landed".
  - **Headers:** `hle/kernel/scheduler.h` is new. `cpu.h`'s backend gains `set_time_base` (both backends; WASM_JIT.md J7.7's `vt_base`). `thread.h`'s `Guest_Thread` gains the §7 scheduler fields plus a per-thread clock. `HLE_Context` gains a `scheduler` pointer. `Emulator` gains the scheduler, `main_thread`, `deterministic_time` and `emulator_run_slice`.
  - **Decided:** WASM_JIT.md J17 question 6, no `CPU_EXIT_YIELD`. The rotation values recorded in §7 were checked against Atmosphère's kernel; the quantum is Voland's own and the yields are approximations.
  - **Deviation:** a fixed thread table with sequence-number order instead of intrusive run-queue links (§7 "As landed").
  - **Tests:** `scheduler_test` drives every rule through a scripted fake backend on both presets (priority, quantum, rotation at 59, two cores per round, stealing and its limits, SVC continuation, the YIELD hint, the three yields, sleep and idle skipping, wait objects with index and timeout, IDLE and STOPPED, pacing and resume, overrun carry, the per-thread clock across cores, determinism, validation) and runs real A64 on the interpreter: §7's cross-core spin, in both placements, and `CNTVCT_EL0` on two cores in one round. `loader_smoke` runs both programs through `emulator_run_slice`. 29 scheduler mutants and 10 wiring mutants, all caught after five checks were added; one equivalent mutant revealed a redundant line, which was removed.

### Changelog v3.45 → v3.46 (summary)

- **§25 Phase 2 "NRO loader" closed (the loader, not the phase goal).** `core/hle/loader/nro.{h,c}` is the NRO reader, validated like the NSO reader: magic and version, `size` against the source, .text at offset 0 covering the header, page-aligned ascending non-overlapping segments, per-segment and bss caps. `core/hle/kernel/process.c` gains `process_bootstrap_nro` and shares its stack and TLS step with `process_bootstrap`. `core/emulator.c` gains `emulator_load_nro`, and `emulator_load_program` dispatches to it on the NRO magic, so the web FFI and file picker are unchanged. Nothing in `platform/web/` or the Emscripten flags changed.
  - **Process descriptor for a program with no npdm** (§12): `PROCESS_NRO_*` in `process.h`. 39-bit address space, 1 MiB main-thread stack, priority 44 and core 0 (the thread priority and core are inert until the scheduler), thread info for priorities 24 to 63 on cores 0 to 2 (without it the scheduler would hold homebrew to core 0), every SVC allowed.
  - **Not provided, stated so nothing assumes it:** the hbloader environment block, the asset section's contents (icon, NACP, RomFS), and the embedded api_info, dynstr and dynsym tables. Whether a given libnx program starts without the environment block is unverified until a real program runs; that is the Phase 2 goal, not this box.
  - **Tests:** `nro_test` (parser, every rejection, asset probe), `nro_load_test` (mapping, permissions, bytes, entry state, ASLR, dispatch, rollback after a failed read, and, under the interpreter backend, running a program end to end through the SetHeapSize SVC), and an NRO fixture builder in `loader_fixtures`.

### Changelog v3.44 → v3.45 (summary)

- **§25 Phase 2: the Cryptographic Extension and CRC32 in the interpreter; the interpreter box is ticked.** Details in the §25 note. As decided in WASM_JIT.md J17 question 1, the instructions are guest CPU semantics in one clearly named file shared by every backend, `core/cpu/a64/crypto_ext.{h,c}` (§1.6; CONTRIBUTING.md's standing exception now names it). It holds one function per instruction (the AES round steps, the SHA-1 and SHA-256 hash and schedule steps, the 128-bit carry-less product, the CRC32 update) and no key expansion, cipher or hash routine. The interpreter box is ticked because the decoder now covers the Cortex-A57's EL0 instruction set: what stays undefined is listed in the §25 note with the reason for each.
  - **§10 / WASM_JIT.md J3:** four families, `CRYPTO_AES`, `CRYPTO_SHA3`, `CRYPTO_SHA2` and `CRC32`, with their `aux` codes in `insn.h`; PMULL of 64-bit elements is `VEC_ARITH3_DIFF` with size 3. All are `jit_tier` 0 (J7.9 gives them no helper).
  - **Tests:** `a64_crypto_test` regenerates both S-boxes from their definition, checks the AES and PMULL identities and 224 cases plus 24 CRC cases from an independent Python model, builds SHA-1 and SHA-256 of "abc" from the step functions against FIPS 180-4, and checks the CRC-32/CRC-32C check values. 96 decode cases (llvm-mc and hand-packed; Keystone, which lacks the Crypto mnemonics, also for CRC32), 16 rejections checked invalid with the llvm-mc disassembler, metadata checks, 116 instruction vectors from the model, and three interpreter sequences: SHA-256 of "abc" from guest SHA instructions, the FIPS-197 C.1 known answer from guest AESE/AESMC with the standard's round keys as data (encryption only), and the CRC check values from guest code. 31 mutants, all caught. The Unicorn fuzzer models the four families and 64-bit PMULL: seeds 1–8 found no divergence and 16 planted bugs were caught (§10).

### Changelog v3.43 → v3.44 (summary)

- **§25 Phase 2: LDTR/STTR.** The unprivileged loads and stores (LDTRB, LDTRH, LDTRSB, LDTRSH, LDTR, LDTRSW, STTRB, STTRH, STTR; W and X where they exist) decode as `LDST_SINGLE` with `A64_LS_MODE_OFFSET` (`40_ldst.forms`, `{ACC}_UNPRIV`) and execute as LDUR/STUR: Horizon titles run at EL0, where an unprivileged access is checked with the same EL0 permissions as an ordinary one. No header changes. The size 11 / opc 1x slots (no PRFM form) and V = 1 (no SIMD&FP form) stay unallocated. A sweep of 300,000 random words through llvm-mc and the decoder found these the last Armv8.0 instructions a title can execute at EL0 that Voland did not decode; what else LLVM accepts and Voland rejects is privileged or debug-only (SMC, HVC, HLT, DCPS, SYSL, EL1 system registers), undefined at EL0 on the A57 too, plus the Crypto Extension, which is next. *Tests:* 39 decode cases (llvm-mc and Keystone), 4 rejections checked invalid with the llvm-mc disassembler, metadata checks against LDUR/STUR, 26 instruction vectors; 4 form mutants caught by the suite; the Unicorn fuzzer (seeds 1–4, about 1M instructions each over 1,641 forms) found no divergence and caught 2 planted bugs within 170 instructions; 1641 forms.

### Changelog v3.42 → v3.43 (summary)

- **§25 Phase 2, SIMD-4: the rest of Advanced SIMD integer in the interpreter.** The Phase 2 box stays open: the Crypto Extension (AES, SHA1/SHA256, PMULL of 64-bit elements, CRC32) is next. Details in the §25 note.
  - **§10 / WASM_JIT.md J3:** `insn.h` gains `A64_IMPLICIT_FPSR_QC` (a form that may set FPSR.QC), `A64_VEC_RN_LIST` (with `A64_VEC_RN`: Vn starts a list whose length is in `aux`, TBL and TBX), the `A64_AUX_VEC_LONG`, `A64_AUX_VEC_ELEM` and `A64_AUX_VTBL` layouts and the new operation codes. Six families: `VEC_ARITH3_SCALAR`, `VEC_ARITH1_SCALAR`, `VEC_SHIFT_IMM_SCALAR`, `VEC_ARITH3_DIFF`, `VEC_ELEM`, `VEC_TABLE`; the saturating three-same, two-register and shift forms join the SIMD-1 families with new codes. `a64gen.py` accepts `rn+` in `vreads` and a `qc` token in `writes`.
  - **Deviations from the plan:** 330 forms, not the proposed ~230. Scalar forms are one per element size, so `datasize` is exact for each (as in SIMD-2); the by-element forms are one per element size, because H and S elements place the index and Vm differently; and the scalar three-different and scalar by-element saturating forms (SQDMLAL, SQDMLSL, SQDMULL, SQDMULH, SQRDMULH) are included as part of "every saturating form in scalar". Those scalar forms stay in `VEC_ARITH3_DIFF` and `VEC_ELEM`, marked by a scalar bit in `aux`, rather than in two more families; ADDP (scalar) is `VEC_REDUCE` over 2D and DUP (element, scalar) is `VEC_DUP_ELEM` with `datasize` the element width, both reusing their SIMD-1 executors.
  - **Tests:** 330 decode cases (llvm-mc and Keystone), 27 rejections checked invalid with the llvm-mc disassembler, and metadata checks (QC on exactly the saturating forms, Vd read by the accumulating and `2` narrowing forms, the Vn list on TBL/TBX only); 1470 instruction vectors from an independent model of the Arm pseudocode, biased to saturation edges, with FPSR preset in some (QC never cleared, other bits unchanged); the vector runner takes 6 V registers per state. `interpreter_test` gains a saturating audio mix (SQADD, SQXTN/SQXTN2, QC sticky), a TBL/TBX gather and an SMULL/SMLAL2 dot product. 56 deliberate mutations, every one caught: 53 at once; a 64-bit SUQADD whose sum wraps past 2^64 survived and gained 14 vectors; two equivalent mutants were replaced with real ones. Unicorn fuzzer (§10).

### Changelog v3.41 → v3.42 (summary)

- **§25 Phase 2, SIMD-3: structure loads and stores in the interpreter.** The Phase 2 box stays open. Details in the §25 note.
  - **§10 / WASM_JIT.md J3:** `insn.h` gains `A64_VEC_LIST` (with `A64_VEC_RD`: the field starts a list of `mem_count` registers, wrapping from V31 to V0) and the `A64_AUX_VSTRUCT` layout (lane size, addressing mode, structure elements, lane index); `mem_bytes` is the register width for multiple structures and the lane size for single-structure and replicate forms, and `mem_count` the registers in the list, so `mem_bytes × mem_count` stays the whole transfer. Three families: `VEC_LDST_MULTI`, `VEC_LDST_LANE`, `VEC_LD_REPL`. `a64gen.py` accepts `mem KIND BYTES count N` and `vreads`/`vwrites rd+`.
  - **Deviation from the plan:** 276 forms, not the proposed ~204. The replicate forms vary by lane size, as the lane forms do, so that `mem_bytes` is exact for every form; the lane size of multiple-structure forms stays in `aux`, since their `mem_bytes` is the register width.
  - **Tests:** 653 decode cases (llvm-mc and Keystone), 11 rejections and family-wide metadata checks; 653 instruction vectors with memory pre- and post-state from a model of the Arm pseudocode (lists that wrap past V31, unaligned and SP bases, both post-index forms; the vector runner now takes 8 memory values and 4 V registers per state); fault precision, an RGBA-to-planes sequence across page boundaries and an LD1/ST1 copy loop in `interpreter_test`; 32 deliberate mutations, every one caught (one, a post-index-by-register form not reading Rm, first survived and gained a metadata check); Unicorn fuzzer (§10).

### Changelog v3.40 → v3.41 (summary)

- **§25 Phase 2, SIMD-2: Advanced SIMD floating point in the interpreter.** The Phase 2 box stays open. Details in the §25 note. The plan's 285 forms landed as 286, with the scalar forms of the same instructions brought in from SIMD-4 as agreed.
  - **§9 / `fp.h`:** the library gains `a64_fp{32,64}_mulx`, `_recip_step`, `_rsqrt_step`, `_recip_estimate`, `_rsqrt_estimate`, `_recpx`, `a64_fp64_to_fp32_round_odd` and `a64_unsigned_{recip,rsqrt}_estimate`, written from the Arm ARM pseudocode (FPMulX, FPRecipStepFused, FPRSqrtStepFused, FPRecipEstimate, FPRSqrtEstimate, FPRecpX, FPConvert with round-to-odd, UnsignedRecipEstimate, UnsignedRSqrtEstimate). FPSR's cumulative bits stay unset (§9).
  - **§10 / WASM_JIT.md J3:** `insn.h` gains the `A64_AUX_VFP` layouts (lane width in bit 0, the U:a:opcode operation code, the by-element index) and `A64_AUX_VFP_CVT`; eight families `VEC_FP_ARITH3`, `VEC_FP_ARITH1`, `VEC_FP_ROUND_INT`, `VEC_FP_TO_INT`, `VEC_FP_FROM_INT`, `VEC_FP_CVT_PREC`, `VEC_FP_REDUCE`, `VEC_FP_ELEM`. `datasize` is the vector width for vector forms, the element width for scalar forms, the source width for reductions and the narrow side's width for FCVTL/FCVTN/FCVTXN. Every form is `fp_mode_dependent` except FABS, FNEG, URECPE, URSQRTE and FCVTZS/FCVTZU.
  - **Tests:** 83 library vectors in `a64_fp_test` and a host comparison of FMULX, FRECPS, FRSQRTS and FCVTXN; 310 decode cases (llvm-mc and Keystone), 21 rejections and family-wide metadata checks; 958 instruction vectors from an independent Python model of the Arm pseudocode (exact rationals), with FPCR varied; a Newton-Raphson reciprocal and a dot product in `interpreter_test`; 51 deliberate mutations, every one caught (one first attempt, FRINTX against FRINTI in the backends, differs only in the discarded flags and was dropped as equivalent; four others first survived and gained targeted vectors: double-rounded FMLA, pairwise NaN order, by-element H:L order, FMULX by element); Unicorn fuzzer (§10).

### Changelog v3.39 → v3.40 (summary)

- **§25 Phase 2, SIMD-1: Advanced SIMD integer in the interpreter.** The Phase 2 box stays open. Details in the §25 note. Advanced SIMD is split into SIMD-1 (integer), SIMD-2 (vector FP), SIMD-3 (LD1–LD4/ST1–ST4) and SIMD-4 (saturating, long, by-element, scalar and table forms), then the Crypto Extension.
  - **§10 / WASM_JIT.md J3:** `insn.h` gains the SIMD-1 aux layouts (lane size, U:opcode, shift amount, narrowing upper half, copy indices, permute kind, immediate combine); `decode_support.h` gains `a64_advsimd_expand_imm` (AdvSIMDExpandImm) and `a64_lowest_set_bit`. The copies use five families (`VEC_DUP_ELEM`, `VEC_DUP_GPR`, `VEC_MOV_TO_GPR`, `VEC_INS_GPR`, `VEC_INS_ELEM`) instead of the single `VEC_COPY` the proposal named. No SIMD-1 form is `fp_mode_dependent`; FMOV (vector, immediate) to `.8H` is ARMv8.2 and stays undefined.
  - **Tests:** 275 decode cases (llvm-mc and Keystone), 30 reserved-encoding rejections, family-wide metadata checks, 1151 instruction vectors from an independent Python lane model, a memchr loop and a CNT/ADDV popcount in `interpreter_test`; 41 deliberate mutations, every one caught (one first attempt was an equivalent mutant and was replaced); Unicorn fuzzer (§10).

### Changelog v3.38 → v3.39 (summary)

- **§25 Phase 2, FP-3: FP conversions and rounding to integral in the interpreter.** The Phase 2 box stays open. Details in the §25 note.
  - **Library:** `core/cpu/a64/fp.{h,c}` gains FPConvert (`a64_fp16_to_fp32` … `a64_fp64_to_fp16`), FPRoundInt (`a64_fp32/64_round_int`, with ties-away as `A64_FP_ROUND_TIES_AWAY` and the exact variant), FPToFixed (`a64_fp32/64_to_fixed`, saturating, NaN to 0, IOC instead of IXC on saturation) and FixedToFP (`a64_fixed_to_fp32/64`). Half precision follows Armv8.0: FZ does not apply to it (FZ16 is Armv8.2) and AHP selects the alternative format, which has no infinity or NaN (an infinity saturates to 0x7FFF and a NaN becomes ±0, both with IOC).
  - **§10 / WASM_JIT.md J3:** `insn.h` gains the aux layouts of the families `FP_CVT_PREC` (source width), `FP_ROUND_INT` (rounding, exact), `FP_TO_INT` and `FP_FROM_INT` (rounding, unsigned, 64-bit integer, fraction bits), and `A64_FP_ROUND_FPCR` for FRINTX/FRINTI; `decode_support.h` includes `fp.h` so the forms name its rounding codes. FCVTZS/FCVTZU are the only new forms that are not `fp_mode_dependent` (FZ changes only their flags, which no instruction records).
  - **Undefined, as on the Cortex-A57:** FP16 arithmetic and FP16 integer conversions (ARMv8.2), FJCVTZS (ARMv8.3), FRINT32*/FRINT64* (ARMv8.5), and the unallocated FCVT/FRINT/conversion encodings (type 10, opc == type, FRINT opcode 101, a W fixed-point scale below 32).
  - **Tests:** `a64_fp_test` adds 103 hand-checked conversion vectors; `a64_fp_host_test` compares rounding to integral, in-range conversions and single/double/half conversion with the host in all four rounding modes; 100 decode cases (llvm-mc and Keystone), 14 rejections, family-wide metadata checks, 487 instruction vectors from an exact rational model, a conversion chain in `interpreter_test`; 37 deliberate mutations, every one caught but one equivalent mutant; Unicorn fuzzer (§10).

### Changelog v3.37 → v3.38 (summary)

- **§25 Phase 2, FP-2: scalar FP arithmetic in the interpreter.** The Phase 2 box stays open. Details in the §25 note.
  - **New library:** `core/cpu/a64/fp.{h,c}`, Voland's own soft-float (`a64_fp32_*`, `a64_fp64_*`: add, sub, mul, div, sqrt, fused muladd, max, min, maxnum, minnum, compare). An `A64_FP_Env` carries FPCR in (RMode, FZ, DN) and the cumulative flags out. It is also the f64 FMA helper and the non-nearest rounding path `wasm_jit` needs (WASM_JIT.md J7.8, J7.9).
  - **§8 / §9:** FPCR and FPSR writes keep only the bits the Cortex-A57 implements, on both backends: `A64_FPCR_WRITE_MASK` 0x07F70000 (AHP, DN, FZ, RMode, Stride, Len; the trap enables and FZ16 read as zero) and `A64_FPSR_WRITE_MASK` 0xF800009F (NZCV, QC, the cumulative bits). The cumulative bits are never set by an instruction: the divergence WASM_JIT.md J17 question 7 asked about, accepted December 2026.
  - **§10 / WASM_JIT.md J3:** `insn.h` gains the aux layouts of the new families `FP_ARITH1`, `FP_ARITH2`, `FP_FMA`, `FP_CMP`, `FP_CCMP`, `FP_CSEL` (operation codes are the encodings' opcode fields; the FMA negations, FCMP's signal/zero bits and FCCMP's nzcv/cond/signal have pack macros). `fp_mode_dependent` is set for the first time: on every new form but FABS, FNEG and FCSEL. FP16 (type 11) and type 10 stay undefined, as do 2-source opcodes 9-15; FCMP #0.0 requires Rm = 0.
  - **Behaviour:** FNMUL negates the rounded product, NaN included; FMSUB, FNMADD and FNMSUB negate their operands before the fused multiply-add (Arm ARM order), so a NaN operand propagates with its sign flipped; FABS, FNEG and FCSEL are bit operations that do not quiet NaNs. Every result zeros the rest of Vd.
  - **Tests:** `a64_fp_test` (106 hand-checked library vectors: NaN order, DN, FZ input and output, tininess before rounding, overflow per rounding mode, signed zeros, min/max/maxnum, compares, flags); `a64_fp_host_test` (native only: add, sub, mul, div, sqrt and fma against the host's IEEE 754 in all four rounding modes, result bits and flags, 40,000 edge-weighted cases per op, mode and precision in CI, 300,000 in manual runs on seeds 2-4); 46 decode cases and 15 rejections; 85 instruction vectors (encodings checked against LLVM, Keystone and a hand-packed word; FPSR must stay 0); an FP loop and the FPCR/FPSR masks on both backends in `interpreter_test`. 43 planted mutations across the library, the executors, the forms and the masks were all caught. The Unicorn fuzzer models the new families (§10).

### Changelog v3.36 → v3.37 (summary)

- **§25 Phase 2: LDNP/STNP.** The non-temporal pair forms (mode 000 of the pair class) decode for W, X (`40_ldst.forms`) and S, D, Q (`41_vldst.forms`) as `LDST_PAIR` / `LDST_VEC_PAIR` with `A64_LS_MODE_OFFSET`, and execute as LDP/STP: under green threading neither the non-temporal hint nor their relaxed ordering has an observable effect (§7). There is no LDNPSW (opc 01, V = 0) and opc 11 stays unallocated; both are asserted rejected. No header changed. Tests: 25 decode cases, 11 vectors (encodings checked against LLVM, Keystone and a hand-packed word), 6 planted form mutations caught; the Unicorn fuzzer picks the forms up from the tables (seeds 1-5, about a million instructions each, 357 of 359 forms compared, no divergence; a planted scale bug was caught).

### Changelog v3.35 → v3.36 (summary)

- **§25 Phase 2, FP-1: SIMD&FP loads/stores and FMOV in the interpreter.** The Phase 2 box stays open. Details in the §25 note.
  - **§8:** `CPU_Backend` gains `get_vector_register`/`set_vector_register` (16 bytes, little-endian; index >= 32 reads zero, writes ignored). FPCR and FPSR stay on `get/set_sys_reg` and are 32-bit: a write drops bits 63:32 (RES0).
  - **§9:** the no-op backend keeps V0–V31, FPCR and FPSR.
  - **§10 / WASM_JIT.md J3:** `A64_Op_Info` gains `vec_reads`/`vec_writes` (`A64_VEC_RD/RN/RM/RA`); J3 had sketched them as `vreg_reads`/`vreg_writes`, and is updated to the landed names. `a64gen.py` reads `vreads`/`vwrites` and refuses a field named as both GPR and V register. New forms in `forms/41_vldst.forms` and `forms/60_fp.forms`; new families `LDST_VEC_SINGLE`, `LDST_VEC_PAIR`, `LDST_VEC_LITERAL`, `FP_MOV_REG`, `FP_MOV_IMM`, `FP_MOV_TO_GPR`, `FP_MOV_FROM_GPR`. `decode_support.h` gains `a64_vfp_expand_imm` (the FMOV immediate).
  - **Behaviour:** a scalar write (any SIMD&FP load, FMOV to Sd/Dd) zeros the rest of the 128-bit register; FMOV to Vd.D[1] keeps the lower half. SIMD&FP accesses need no alignment. A pair is one access (32 bytes for Q), so a fault changes no register, base or memory. LDP with `Vt == Vt2` (CONSTRAINED UNPREDICTABLE) lets the second element win. The interpreter's state holds `v[32][16]` (16-byte aligned) then FPCR and FPSR, J5.1's order.
  - **Tests:** decode cases and vectors for every new form, each encoding checked against LLVM, Keystone and a hand-packed word; the vector runner checks all 32 V registers, FPCR and FPSR on every vector; `interpreter_test` covers the accessors on both backends, precise faults, page crossing, a Q-pair copy loop and an FMOV round trip. 21 planted mutations were each caught. The Unicorn fuzzer models the new state (§10 bullet).

### Changelog v3.34 → v3.35 (summary)

- **§10 Unicorn differential fuzzer lands** as `tests/a64_unicorn_fuzz.c`, an opt-in native test (`-DVOLAND_UNICORN_FUZZ=ON`, off by default; Unicorn is GPLv2 and links into that one executable only). Details and the first campaign's findings are in the §10 bullet. §25 Phase 2 stays open for FP/SIMD, exclusives and the Crypto Extension.

### Changelog v3.33 → v3.34 (summary)

- **§25 Phase 2 opens; the interpreter backend lands in part.** `core/cpu/a64/` is the shared decoder (§10, WASM_JIT.md J3): `tools/a64gen/a64gen.py` turns `forms/*.forms` into `gen/a64_op.h` and `gen/a64_decode.c`, which are committed, and the `a64gen_check` test fails if they drift. `core/cpu/backends/interpreter/` is the backend, selected with `-DCPU_BACKEND=interpreter` (new `native-interpreter` preset and CI job). The Phase 2 checkbox stays open for FP/SIMD, exclusives, the Crypto Extension and the Unicorn fuzzer.
  - **Deviation: the generator reads a Voland-authored encoding table, not ARM's machine-readable XML** (§10 inherited ideas, §25). Decided with the maintainer. It removes the license question (WASM_JIT.md J17 question 2) and keeps ARM's data out of the tree. In exchange the decoder is validated externally: 413,000 words compared with LLVM's disassembler gave no false accepts and no missed encodings in the covered groups. WASM_JIT.md J3, J17 and J18 are updated.
  - **§7 as implemented:** one retired instruction is one cycle. The budget is tested only at check events (a taken backward direct branch, including a branch to itself, or any indirect branch), so a run can overrun it by up to one loop body. SVC retires, leaves PC past the instruction and exits `CPU_EXIT_SVC`. BRK and undefined encodings leave PC on the instruction, do not retire, and exit with `fault_address` set. YIELD, WFE and WFI retire and end the quantum. Faults are precise: a faulting load, store or pair leaves registers and writeback bases untouched.
  - **§8:** `CPU_Register_File.pstate` holds NZCV in bits 31:28 (`CPU_PSTATE_NZCV_SHIFT`, `_MASK`). `cpu.h` names the system registers the interpreter implements (TPIDR_EL0, TPIDRRO_EL0, NZCV, FPCR, FPSR, CTR_EL0, DCZID_EL0, CNTFRQ_EL0, CNTPCT_EL0, CNTVCT_EL0); any other MRS or MSR is an undefined exit, as is a write to a read-only one. DC ZVA clears a 64-byte block. The counter registers read `core/common/virtual_time.h`, the §7 formulas (`cycles × 8 / 425`, `cycles × 50 / 51`).
  - **Tests:** `a64_decode_test`, `a64_vector_test` (data-driven, encodings assembled by LLVM, expectations written by hand), `interpreter_test`, `a64gen_check`. `smoke_phase0`, `loader_smoke` and `thread_test` asserted the noop backend's "always burns the budget" contract; they now assert the interpreter's precise fetch fault when the backend is not noop.
  - Standing review note: `interpreter.c` allocates its state with `calloc` in `create()`, as `noop.c` does. It is not a hot path.

### Changelog v3.32 → v3.33 (summary)

- **§25 Phase 1 "User-facing error path for encrypted input → dumping guide" closed; Phase 1's task list is complete.** The web shell has a file picker (`App.tsx`). The CPU worker receives the `File` over `postMessage` as a lifecycle handle (§6: no file bytes cross it), exposes it to the core as `Module.volandSource`, and calls the new `emulator_load_program_ffi`. The core reads through a `Byte_Source` whose callback is an `EM_JS` shim doing a synchronous `FileReaderSync` read of `File.slice()` straight into linear memory (§15). A failed load returns its `Result` code, and `emulator_last_error_ffi` gives the core's message.
  - `RESULT_ENCRYPTED_INPUT` renders as a dedicated explanation (Voland loads decrypted NCA only, has no decryption code, never reads NSP/XCI) and a link to `docs/DUMP.md` (`src/load-error.ts`, pure and unit-tested). Every other failure shows the core's own message.
  - §24: `_emulator_load_program_ffi` and `_emulator_last_error_ffi` join `EXPORTED_FUNCTIONS`.
  - Tests: `e2e/load-error.spec.ts` drives a 16 KiB noise file through the whole path and asserts the panel and link; `tests/unit/load-error.test.ts` covers the view model; the core's own refusal is already covered by `loader_smoke` and `nca_parse_test`.
  - Fixed on the way: `bindings/core.ts` declared `ResultCode.Busy = 10`, which `result.h` does not define.
  - Known limits: the picker accepts any file and the core decides; the ASLR seed is fixed at 0 until the settings UI exists; a load that never reaches the core (worker crash) leaves the promise pending.

### Changelog v3.31 → v3.32 (summary)

- **Engine warm-up (§10; WASM_JIT.md J11, J13, J18).** Regions reach the engine's optimizing tier through real execution. Prewarming, calling regions on synthetic input until the engine optimizes them, is rejected: a region reads and writes guest memory through the session's real page tables, so a synthetic run would corrupt guest state and break determinism (WASM_JIT.md C8). It would also mistrain the engine's profiling and tune against tier-up counters the engines don't specify. Compilation hints (`metadata.code.compilation_priority`) join J11 as a watch item. J13's tier-1 exit criteria are measured in steady state, with warm-up reported separately per engine, and J13 now separates `wasm_jit`'s tiers from the engine's.
- **Engine compile and code caching, from source (§11, §16, §28; WASM_JIT.md J11, J12, J13, J17).** Read in October 2026: V8's `src/wasm/module-compiler.cc` at `b7d0728` and `src/flags/feature-flags.h`, Blink's `v8_wasm_response_extensions.cc`, and WebKit's `JSDOMGlobalObject.cpp`.
  - V8 lists compilation hints as experimental and wide arithmetic as staged (15.7), both off by default; J11 records what hints would do.
  - §11's "Persistence reality" is corrected: Chrome caches optimized code for streamed modules that have a code-cache handler, validated by a SHA-256 of the module bytes. That can serve the core, never region batches compiled from bytes. WebKit's streaming path has no such cache.
  - §16 requires the core to be served as exactly `application/wasm`, because a rejected stream silently falls back to an ArrayBuffer compile. The e2e check for that is noted, not written.
  - J12 gains per-engine compile measurements (core relaunch, batch instantiation, region warm-up), and J13 the Node flags that separate V8's tiers.
  - J17 gains question 10 (Chrome's code cache for service-worker responses, with a test method) and question 11 (whether JSC moves compile work into the CPU worker's synchronous instantiation).

### Changelog v3.30 → v3.31 (summary)

- **§25 Phase 1 "wasm32 memory model" closed.** The core is a wasm32 module in a 65535-page shared memory, as v3.29 designed. `CMakeLists.txt` drops `-m64` and `PTHREAD_POOL_SIZE`, and `INITIAL_MEMORY` is 4294901760; §24's pending note is gone.
- **Guest RAM is 3333 MiB:** `LAYOUT_GUEST_RAM_APPLICATION_POOL_SIZE` (3285 MiB) plus `LAYOUT_GUEST_RAM_HLE_CARVEOUT_SIZE` (48 MiB), with the carve-out starting at `LAYOUT_GUEST_RAM_HLE_CARVEOUT_BASE_PA`. `page_allocator` still spans both; the split arrives with `hid:` (Phase 4, §4). `Memory_Layout` keeps its shape, so the JS mirror's byte layout is unchanged.
- **Native reserve without commit (§4):** a new `layout_guest_ram_commit()` commits pages on Windows (`MEM_COMMIT`) and only validates the range elsewhere, and `page_allocator_allocate` calls it on both its freelist and bump paths, failing with the allocator unchanged. Guest RAM is reserved with `MEM_RESERVE` on Windows and `MAP_NORESERVE` on POSIX. Freed pages are never decommitted, so **svcSetHeapSize now zeroes every page it maps**, as Horizon does. Before this, a shrink then regrow handed the guest its old bytes back, on web too.
- **The §4 host budget is a static assert** in `layout.c`: guest RAM, the fixed regions and the vmm L2 arena must leave ≥709 MiB of the 65535-page memory. The old `sizeof(size_t) >= 8` assert in `layout.c` and `vmm.c`'s 64-bit-pointer assert are relaxed for wasm32.
- **Bug fixed in passing:** on Emscripten, guest RAM's base was only 16-byte aligned, because `arena_allocate` aligns relative to the arena's malloc'd base. It is now rounded up to a VMM page, which PTEs require (§5).
- **Web:** `layout_get_ffi` returns `uintptr_t` (a Number). `bindings/layout.ts`'s fields are Numbers, range-checked below 2^32. `src/memory.ts` holds the 65535-page descriptor used by both `main.ts` and the e2e. `memory.test.ts` cross-checks the size against `CMakeLists.txt` and `layout.h`.
- **e2e:** Firefox and WebKit Playwright projects join Chromium, and CI installs all three. Every engine asserts the 65535-page shared allocation. The full boot runs wherever `navigator.gpu` exists, otherwise it is skipped with its reason. With the core served, it asserts the layout handshake's 3333 MiB guest RAM. §16's browser table records what was verified.
- **Tests:** `layout_test` covers the sizes, `layout_guest_ram_commit`'s argument checks, zero-on-first-commit, idempotent commit and, on Windows, `VirtualQuery` reserved-vs-committed state. `page_allocator_test` checks that allocated pages are committed. `svc_memory_test` writes a pattern, shrinks, regrows and reads back zeros on both the cursor-retraction path and the freelist path. Tests that map fixed PAs without `page_allocator` now commit those pages first.

### Changelog v3.29 → v3.30 (summary)

- **§25 Phase 1 "Minimal IPC + sm: stub" closed.** `core/hle/kernel/ipc.{h,c}`: HIPC parsing and writing, CMIF framing, the §12 service-object dispatch pattern (`Service_Object`, `Service_Command`, `Service_Interface`, binary search over a sorted command table), and `IPC_Session_Table`, a Phase 1 stand-in for the per-process handle table (process.h, Phase 2) that hands out session handles only and is deleted, not migrated, when that table lands. `core/hle/kernel/svc_ipc.{h,c}`: ConnectToNamedPort (accepts only `"sm:"`), SendSyncRequest (the command buffer round-trips through a local copy via `vmm_read_block`/`vmm_write_block`) and CloseHandle. `core/hle/services/sm/sm.{h,c}`: RegisterClient (explicit stub) and GetServiceHandle against a host-side registry filled by `sm_register_service()`. RegisterService/UnregisterService are not implemented: in Voland's single-guest-process model every service is a host-side C object, so nothing could legitimately call them. `HLE_Context` gains the session table and the `Service_Object` the `"sm:"` port resolves to; `hle_reset_process_state()` empties the table on program unload. §2's tree lists `svc_ipc.{h,c}`.
- **Wire format verified against libnx** (`sf/hipc.h`, `sf/cmif.h`, `sf/tipc.h`, `sf/service.h`, `services/sm.c`, `kernel/svc.s` at switchbrew/libnx `b156b47`), the client every homebrew title links. The raw data section starts right after the last descriptor and its word count includes the padding in front of the 16-byte-aligned CMIF header; the CMIF header is four `u32`s (magic, version, command id or Result, token); a response's HIPC type is written as 0, which libnx never reads. Every field position and mask is a named constant in `ipc.h`, shared with the tests.
- **libnx message handling:** `serviceClose` sends a CMIF Close through SendSyncRequest before `svcCloseHandle`; Close marks the session's server end closed, writes nothing back, and later requests on it return ConnectionClosed. TIPC is recognised and deferred (§12 "TIPC"). A request's pid field is recorded as untrusted guest bytes (`IPC_Request::guest_pid`): libnx leaves it uninitialised and the real kernel overwrites it, and Voland has no process id before Phase 2.
- **No leaked sessions:** sessions opened for a response's out objects are closed again if the response cannot be delivered (table exhausted, or the TLS write-back faults); a full table is OutOfSessions; program unload empties the table, so one program's handles never reach the next.
- **ConnectToNamedPort** reads the port name a byte at a time up to its NUL, bounded at 12 bytes (OutOfRange past that), so a name that ends just before an unmapped page does not fault.
- **§12 corrections:** CloseHandle is SVC `0x16`, not `0x26` (Break); `HLE_RESULT_NOT_IMPLEMENTED`, `NOT_FOUND` and `ALREADY_EXISTS` corrected against libnx `result.h`, and OUT_OF_SESSIONS, OUT_OF_RANGE and CONNECTION_CLOSED added (deviation note after §12's HLE result type). §3's `Result` enum gains `RESULT_ALREADY_EXISTS`, used by `sm_register_service`.
- **Tests:** `tests/ipc_fixtures.h` holds libnx's request bytes for RegisterClient, GetServiceHandle, Close and TIPC RegisterClient, traced by hand from libnx's builders with every byte libnx leaves unwritten filled with `0xAA`, plus libnx's response-reading logic, both written without `ipc.h`'s constants. `tests/ipc_test.c` (parse/write/dispatch/session table, including a section that ends exactly at the end of the buffer), `tests/sm_test.c`, and `tests/svc_ipc_test.c` (the SVC path through `emulator_load_program`, including 40 load/unload cycles and a TLS write-back fault), asserting guest-visible Results against literal values derived from libnx.

### Changelog v3.28 → v3.29 (summary)

- **§4 rewritten: the core is wasm32, and guest RAM is the application pool.** v3.28 called memory64 "mandatory for Switch 1" because guest RAM was sized at the console's full 4 GB. A retail title only gets the application pool (3285 MiB in the 4 GB arrangement); the rest of the console's memory belongs to the OS and applets, which Voland's HLE replaces. Guest RAM is now that pool plus a 48 MiB HLE carve-out, leaving ≈709 MiB of a 65535-page wasm32 memory for the host, budgeted per subsystem. Gains: Safari, which has not shipped memory64, can run Voland; engines elide bounds checks with guard regions; the boot allocation drops from 5.25 to 4 GiB; emdawnwebgpu runs in its mainstream configuration. memory64 stays the named Switch 2 path, not a second build. Also corrected: shared memories don't detach on grow (the fixed-size rationale is restated), and the "hot structures below 4GB" mitigation is gone. It was never implemented: `layout.c` carves guest RAM first, and the vmm L2 arena is a separate allocation.
- **Ripple edits for wasm32:** §10 requirement 7 (shared wasm32 memory); region functions are `(i32 ctx) → i64` (requirement 5, §11); §10's feature baseline; §11's V8 verification note (re-checked on wasm32 with the new Phase 1 task); §13 gate 1 (pointers above 2 GiB instead of memory64 glue); §15 fallback wording; §16 boot (no `address` key, Number page counts); §17 Xbox numbers; §24 flags (no `-m64`, `INITIAL_MEMORY=4294901760`), the absent-flags table, and WASM_JIT.md J17's table-index question settled; §28 rows; WASM_JIT.md updated to match.
- **§7: virtual cores.** One global run queue livelocks when a high-priority thread spins on a lower-priority thread that would run on another core. The scheduler now models the npdm's cores, one run queue each, with ideal core plus affinity mask, run in fixed-order rounds. `Guest_Thread` gains `ideal_core`, `affinity_mask`, `current_core` and a CREATED state; `scheduler_run_slice` is the driver's entry point.
- **§7: virtual time and pacing defined.** Time advances per round, not as a sum of every thread's budget (which ran guest time up to 3× fast). The counter formula WASM_JIT.md J7.7 cites now exists: `cycles × 8 / 425` ticks, `cycles × 50 / 51` ns. Idle skipping, the wall-clock throttle (at most one frame ahead), slow-host behavior and deterministic mode are specified. The cycles-per-instruction ratio is an open question for Phase 2.
- **§6: CPU worker driver.** v3.28's blocking `Atomics.wait` with a 100ms timeout delivered no messages: a timeout ends the wait, not the task. The worker now runs ~4ms slices, yields through `MessageChannel`, and idles in `Atomics.waitAsync` on a wake word in a new control region. Frame backpressure becomes a guest-thread wait in the buffer queue, and the GPU stores the publish value it read into consume (an increment re-presented a frame after every skip).
- **§13 gate 3: two modules in one memory.** Separately linked Emscripten modules put their static data, stack and heap at the same addresses; the renderer either becomes relocatable inside a layout-reserved range or runs as an Emscripten pthread of the core program. §13's claim that the Playwright matrix asserts WebGPU-in-worker per engine is corrected: it runs Chromium only.
- **§18: input gains motion and touch, and a new output region** carries rumble and player LEDs back to the main thread. §12's hid writer fills and drains them.
- **§15:** persistent storage requested before the first save write; game files reach the CPU Worker as `File[]`, read through `FileReaderSync`; the save-state contract (plain-data service state, versioned, caches rebuilt) binds now, ahead of Phase 7.
- **§16:** `load-game` carries `File[]`; one instance per origin through a Web Lock; a browser-requirements table, its versions recorded from vendor notes and unverified until the e2e matrix asserts them.
- **§17/§28: no native JIT on ARM64.** The JIT column becomes "CPU execution"; the iOS entitlement section is replaced (the PWA is the fast iOS path); the `dynamic-codesigning` risk row becomes an iOS Safari memory row.
- **Contradictions fixed:** §8's header comment (check events, not block boundaries); §5's "Tier 1 does the full two-load walk every access" (tier 1 has a one-entry TLB, §10 requirement 2); §7/§12 `tpidrro_el0` (armed once at creation, not per switch); §24's string options (`CACHE STRING`, not `option()`) and `GPU_BACKEND` (no `metal|d3d12`); §24's export list synced with `CMakeLists.txt`; `PTHREAD_POOL_SIZE=8` dropped, since the core creates no threads; §3's `Result` enum synced with `result.h`; §2 (`svc_memory.{h,c}`, `emulator.{h,c}`, `result.h`, planned docs marked); §23's packed attribute (the struct is naturally 24 bytes); §27 renamed "Reference Material", leaving §26 with the reference-implementations table.
- **§5 proposal, not adopted:** 32-bit PTEs holding guest-physical frames, for header review.
- **§25:** new Phase 1 task for the wasm32 memory model; the Phase 1 input item, Phase 2 scheduler, Phase 3 renderer spike, Phase 6 saves, Phase 7 save states and Phase 8 iOS items updated.
- **Docs only.** No code or header changes. Until the Phase 1 wasm32 task lands, the tree still builds wasm64 (§24 pending note), and `cpu.h`'s comment changes with the WASM_JIT.md J15 header review.

### Changelog v3.27 → v3.28 (summary)

- **§10 rewritten, "Ballistic Integration Plan" → "JIT Backends".** The web JIT is now Voland's own ARM64→WASM translator, `wasm_jit` (Phase 5), specified in the new **[`docs/WASM_JIT.md`](WASM_JIT.md)**. Ballistic is demoted to an optional desktop x86 backend, consumed unmodified. The reason, from Ballistic's repository as of October 2026: its working tier-1 x86 compiler translates ARM64 directly, lowering inside its x86 assembler with no IR on the executing path; the tier-2/IR code was removed upstream on 2026-06-19; there is no WASM work; and the Discord design-input channel no longer reaches the maintainer. v3.27 waited for an IR to stabilize, and that IR gates nothing that exists. Forking is rejected, with reasons, in §10. This folds in an unmerged October draft of the same decision. That draft deferred the specification to Phase 5; this version writes it, and names the shared predecoded record format as the IR.
- **The IR is the predecoded interpreter's record format** (§10, WASM_JIT.md J3). One generated A64 decoder (Phase 2) produces 16-byte records with static per-form metadata (registers and flags read and written, memory access, block-ending kind). The predecoded interpreter executes them; `wasm_jit` lowers regions of them to WASM. There is no SSA or micro-op layer: the browser's WASM tiers already do the generic optimizations, and the ARM-aware ones (guest registers in locals, lazy NZCV, a per-region TLB) need only the per-instruction facts. §25 Phase 2's interpreter line now carries the decoder requirement.
- **Requirements 1–7**, filed against Ballistic in v3.27, become `wasm_jit`'s own, refined. Region functions have the type `(i64 ctx) → i64`, taking the thread's `A64_State`, rather than `() → i64`. Host constants are relocated at module assembly. Modules are batched. **Requirement 8 is new: position-independent code.** §11's GVA-free content-hash cache key was only correct if translated code embeds no absolute guest addresses, which v3.27 assumed without requiring.
- **§7: deterministic preemption.** Budget check events are taken backward direct branches and indirect branches, not block entries. Cycles count retired instructions. The interpreter and the JIT therefore preempt at identical points regardless of what is compiled when, which is what makes §3's interpreter-vs-JIT differentials exact. The exclusive-monitor starvation guard's layer 1 becomes "check events are skipped while the monitor is open", replacing "regions never split an exclusive pair", which compare-and-swap loops break. Layer 2's cap now has one definition for both backends. YIELD, WFE and WFI end the thread's slice.
- **§5: self-modifying code** is handled by a vmm mutation observer (mapping changes) and guest `IC IVAU` + ISB (physical-page granularity, so CodeMemory aliases work), not by write-protecting translated pages. `QueryMemory` would expose a JIT-cleared W bit (§3), and Horizon's W^X makes write-protection unnecessary. A `VMM_PTE_WRITE_WATCH` fallback is specified but not built. §7's scheduler no longer treats FAULT as a possible SMC path.
- **§11:** regions are single functions (`loop` + `br_table`, forward edges as `br`) with multiple entries (BL return sites), formed only for hot code, specialized on FPCR mode bits, and batched up to 16 per module. One function per block linked by calls overflows the WASM stack on guest loops; tail calls are rejected inside regions and reserved for tier-2 linking between regions. The table is grown once at boot and every slot holds a callable trampoline (a call to an empty slot traps). The core↔JS hand-off is pull-based. The PTC stores region function bodies; its key gains entry offsets, FP mode and the engine-feature bitset. The end-to-end flow diagram is redrawn without the compiler-worker module cache. The shape (shared memory64 and table imports, cross-instance `call_indirect` and `return_call_indirect`) was verified on V8.
- **§10 "Engine features beyond baseline WASM":** branch hinting is adopted in tier 1; wide arithmetic is feature-detected and joins the cache key; relaxed SIMD is excluded for exactly-defined ops; tail calls are reserved for tier 2; JSPI is not needed; the JIT interface proposal is a watch item. **"Carried forward from the 2026 WASM backend draft"** reuses the maintainer's own tier-1 design (three layers, emission contract, all-`i64` locals, padded LEB, branch-free division, layered tests), with a table of the decisions superseded by Voland's contracts. **"Ideas inherited from Ballistic"** lists them under hard rule 2, with the rejected ones.
- **§16:** a CSP note (any future `script-src` needs `'wasm-unsafe-eval'`), and new CPU↔compiler message types (batch bytes in, Module out; no cache key). **§24:** `CPU_BACKEND=wasm_jit` (web only); `-sALLOW_TABLE_GROWTH=1` recorded as pending with `wasm_jit`, not added. **§15:** PTC metadata comments.
- **Ripple edits:** §1 overview and recompiler dependency; §2 tree (`docs/WASM_JIT.md` replaces the never-written `WASM_BACKEND.md`; `core/cpu/a64/`; `backends/wasm_jit/`); §3 differential-run wording; §6 compiler-worker node; §8 backend diagram, register-file comment and externs; §9; §17 differential wording; §25 Phase 2 and Phase 5 tasks (predecoded interpreter on all platforms, `wasm_jit` tier 1 and the PTC first cut on the web, ballistic-x86 optional); §26 contributor pointer and reference table; §27 Ballistic entry; §28 risk rows. CLAUDE.md rule 10 (the maintainer lifted the homegrown-emitter ban) and rule 2, CONTRIBUTING.md and README were updated to match.
- **§1.6: the CPU's Cryptographic Extension is not decryption code** (WASM_JIT.md J17 question 1, decided by the maintainer before merge). The A57's AES, SHA and PMULL instructions are implemented as plain guest semantics, in one file shared by every backend, starting with the Phase 2 interpreter. CONTRIBUTING.md and CLAUDE.md list hits under `core/cpu/` that name or implement the four AES forms as a standing exception to the `aes`/`decrypt` tripwire.
- **Docs only.** No code or header changes. `cpu.h`, `vmm.h` and the new `core/cpu/a64/` and `wasm_jit` headers are proposed in WASM_JIT.md J15 and go through header review when their phase opens. The remaining open questions for the maintainer are listed in WASM_JIT.md J17.

### Changelog v3.26 → v3.27 (summary)

- **§25 Phase 1 "Memory HLE" closed** (SetHeapSize, MapMemory, QueryMemory - the checkbox's own title - plus UnmapMemory, MapMemory's inverse, named alongside the other three in §12's priority list). New `core/hle/kernel/svc_memory.{h,c}`, header-reviewed before implementation. `HLE_Context` (`hle.h`) gains `vmm`/`process`/`pages` pointers - the same "environment bundle" shape `Thread_Env` already used for thread creation - so the four handlers stay plain functions over data they don't own; `hle_context_init` and `process_teardown` (now also releasing the heap and unwinding live borrows) both gained a parameter, a small, mechanical ripple into `emulator.c` and three test files.
- **Register ABI verified against libnx's `svc.s`/`svc.h`** (the public SDK every title links, not another emulator's implementation) rather than assumed from C parameter order, which the dispatch table's own comment does NOT hold for these four - two have an out-pointer first C parameter that the kernel never actually sees. Correction found this way: **SetHeapSize's requested size arrives in X1, not X0** - libnx's raw stub leaves X0 untouched by the syscall itself, only using it locally afterward to store the kernel's returned heap-base register into the caller's out-pointer. QueryMemory: X0 is the *guest* address the kernel writes the `MemoryInfo` struct into, X2 is the query address, X1 is dead the same way SetHeapSize's X0 is.
- **MapMemory/UnmapMemory semantics corroborated against real usage**, not just the kernel's stated capability: switchbrew/libnx document that the source range is reprotected to `Perm_None` (mirror, not move) and that a partial unmap is kernel-legal, but libnx's actual `thread.c` - the only real-world caller (`threadCreate`/`threadClose`, backing a thread's stack-in-heap trick) - always maps and unmaps the *exact same* `(dst, src, size)` triple it stored. Voland's UnmapMemory requires that exact match; stated as a deviation in `svc_memory.h` rather than implemented against the kernel's full generality, since nothing exercises it.
- **`vmm_guest_to_host` + `layout_get()->guest_ram_base`, not a new vmm accessor**, recovers the guest-physical address MapMemory needs to alias and SetHeapSize's shrink needs to release - vmm's PTE format deliberately erases `guest_pa` into a host offset at map time (§5), and adding a reverse accessor for one caller was rejected in favor of reusing the sanctioned "get a host pointer, borrow-scoped" API already used everywhere else.
- **`page_allocator.{h,c}` gained release** (`page_allocator_free`, a small freelist): the first real caller of the release path its own header already anticipated. First-fit allocation, checking the freelist before bumping; a free adjacent to the bump cursor retracts it directly rather than entering the freelist (so a shrink-then-regrow of the same tail costs nothing); coalescing elsewhere is deliberately minimal - the cursor and at most one existing neighbor, not a general merge - stated as sized to Phase 1's one shrinking consumer, not a general-purpose allocator.
- **A dispatch-wide borrow scope was tried first and rejected during testing**, not shipped: bracketing all of `hle_on_svc` in one `vmm_borrow_scope_begin/end` pair (as `vmm.h`'s own comment on the pattern suggested) immediately hit `vmm.c`'s debug borrow cap (`VMM_DEBUG_MAX_BORROWS` = 64) - SetHeapSize's shrink path can call `vmm_guest_to_host` once per released page, hundreds of times in one dispatch, and the cap exists to catch a *leaking* handler, not to size a loop. Fixed by scoping each `vmm_guest_to_host` call individually instead of dispatch-wide: a fast path tries the whole range as one physical run first (the common case - one grow is one `page_allocator_allocate` run in one `vmm_map` call), falling back to one page at a time, each in its own scope, only when the backing is fragmented.
- **QueryMemory's `MemoryInfo.type`/`attr` fidelity is deliberately partial, stated in `svc_memory.h`**: Horizon's real `MemoryType` has ~30 values; Voland reports only the five address-space-region buckets (code/heap/stack/TLS/unmapped) reachable by a title before the SVCs that create the other kinds (transfer memory, IPC buffers, module code, ...) exist - a closure argument over Phase 1, not an unexamined gap, using Horizon's own numeric encoding for the values it does model (`HLE_MEMTYPE_HEAP=0x05`, `HLE_MEMTYPE_MAPPED_MEMORY=0x0B`, etc., from libnx's enum) so a title decoding them raw is not lied to. `attr` (e.g. `MemAttr_IsBorrowed`) is always 0 - the observable behavior (inaccessible) already comes through `perm` exactly.
- **`HLE_RESULT_OUT_OF_MEMORY` corrected** from `0x1A01` (module 13, no matching `KernelError_*` - a Phase 0 placeholder never actually returned to a guest register until now) to `0xD001` (`KernelError_OutOfMemory` = 104), verified against libnx's `result.h`. Three constants added for the same reason, same source: `HLE_RESULT_INVALID_SIZE` (0xCA01, 101), `HLE_RESULT_INVALID_MEMORY_STATE` (0xD401, 106, aka `InvalidCurrentMemory`), `HLE_RESULT_INVALID_MEMORY_RANGE` (0xDC01, 110).
- **Unrelated fix surfaced by a `-Werror` pass:** a stray `/*` inside a `romfs.c` doc comment (pre-existing, predates this change) tripped `-Wcomment` under GCC `-Werror`; reworded, no behavior change.
- Tests: new `tests/svc_memory_test.c` (SVC-path style, like `thread_test.c` - a real `process_bootstrap()` over a synthesized one-module ExeFS, `hle_on_svc` driven directly, state asserted through the CPU backend and vmm) covering heap grow/shrink/regrow with granule-alignment and region-capacity rejection, MapMemory/UnmapMemory's happy path plus every rejection path plus borrow-table exhaustion plus exact-match enforcement, QueryMemory across every modeled region, and a scenario that deliberately forces `page_allocator`'s freelist path (not just cursor retraction) by interleaving an unrelated allocation the way Phase 2's `CreateThread` eventually will. `tests/page_allocator_test.c` extended with release/coalesce/split/exhaustion coverage. Mechanical call-site updates in `emulator.c`, `process_test.c`, `thread_test.c`, `smoke_phase0.c` for the two changed signatures and two SVC ids those tests used as "anything unimplemented" stand-ins that are no longer unimplemented (0x01 → 0x02).
- **Verified:** MSVC (VS 2026 Build Tools, `cl` via `Launch-VsDevShell.ps1`) and GCC 16.2.1 (WSL), 16/16 ctest on both; zero diagnostics at MSVC `/W4 /WX` and GCC `-Werror` (the romfs.c fix above was needed to get there). Mutation-checked: disabling the shrink-vs-live-borrow guard aborts on an internal vmm invariant (attempting to read a page still reprotected to `VMM_PERM_NONE`) rather than corrupting state silently; disabling UnmapMemory's exact-match check aborts inside `vmm_unmap` the same way; disabling `page_allocator`'s cursor-retraction branch is caught directly by `page_allocator_test`'s `used_bytes` assertion. All three reverted and reverified clean afterward.

### Changelog v3.25 → v3.26 (summary)

- **§25 Phase 1 "TLS allocation + tpidrro_el0 plumbing" closed.** Two `core/hle/kernel/` units, headers reviewed before implementation. **`tls.{h,c}`**: the per-process TLS page allocator §12 names - `TLS_BLOCK_BYTES` (0x200) blocks, eight per `VMM_PAGE_SIZE` page, pages mapped RW through vmm on demand from the process's `tls_io` region (page *n* at `base + n·PAGE`), each block zeroed on allocation through a vmm borrow, freed blocks returned to their page's bitmap, lowest-page/lowest-block selection so the address sequence is deterministic, fixed cap `TLS_MAX_PAGES` = 64 (512 threads, no `malloc`), `tls_free` rejects anything that is not the base of a live block. **`thread.{h,c}`**: `Guest_Thread` = owned `CPU_State` + TLS block + entry/stack/priority/core; `thread_create` allocates the block, creates the state via the backend with the HLE SVC/undefined handlers installed, arms X0/SP/PC/PSTATE and writes `tpidrro_el0` **once** through `set_sys_reg` - under green threading (§7) "set on every context switch" reduces to "each state carries its own", since the scheduler switches by running a different state. `Process` now owns a `TLS_Allocator` (`tls` replaces the ad-hoc `tls_page_gva`/`tls_blocks_used` pair; `PROCESS_TLS_*` constants moved to `tls.h`); the main thread's block is its first allocation and rollback/teardown go through `tls_allocator_teardown`. Tests: `tests/tls_test.c` (init validation, mapping on first use only, in-page fill then second page, mid-page free reuse before a higher page, lower-page-wins, rejected frees, zeroing over a deliberately dirtied physical page, freed-not-zeroed, region-full / page-cap / physical-exhaustion each with the allocator unchanged, teardown unmaps every page), `tests/thread_test.c` (register file and `tpidrro_el0` asserted through the backend interface, distinct states/blocks per thread, SVC path through the thread's state, range/alignment/NULL rejections, TLS exhaustion leaking no state, destroy-then-reuse), `process_test` extended (main-thread block is `tls.mapped[0]` with `blocks_in_use == 1`, a post-bootstrap allocation lands at `+0x200`, rollback when pages run out exactly at the TLS page). Verified: GCC 16.2.1 (WSL) 15/15 ctest, zero new diagnostics; mutation-checked (no block zeroing → `tls_test` + `process_test` fail; no `tpidrro_el0` write → `thread_test` fails).
- **Scope stated, not stubbed:** §7's scheduler fields of `Guest_Thread` (`run_state`, `wake_at_ns`, `waiting_on`, run-queue links), the CreateThread SVC, the handle-table entry, and folding the main thread into a `Guest_Thread` all arrive with the Phase 2 scheduler. The main thread stays armed into the emulator's single `CPU_State` by `process_enter_main_thread`.
- **Deviation stated:** TLS pages grow upward from `tls_io.base` and nothing else is placed in that region yet; the region allocator that interleaves transfer memory with TLS pages lands with transfer memory (§12), and `tls_free`/`tls_is_allocated` already locate pages by table lookup rather than arithmetic so that change does not reach them.

### Changelog v3.24 → v3.25 (summary)

- **§12 process bootstrap implemented (closes the §25 Phase 1 loader checkbox and "load executable sections through vmm mappings").** `core/hle/kernel/` gains three units, each header-reviewed before implementation. **`page_allocator.{h,c}`**: guest *physical* page allocator over the layout's guest RAM - `vmm_map` needs a `guest_pa` and nothing handed them out; bump-only (nothing in bootstrap frees; a freelist lands with the memory HLE). **`address_space.{h,c}`**: the Horizon 39-bit carve-up (`code` at 128MB, then `alias` 64GB / `heap` 6GB / `stack` 2GB / `tls_io` 64GB back to back) as one struct - the "single source of truth" GetInfo will answer from; caller-seeded ASLR shifts the code base by 2MB granules, seed 0 = deterministic. **`process.{h,c}`**: steps 2-4 - opens the ExeFS NSOs in Horizon order (`rtld, main, subsdk0-9, sdk`; `main` mandatory), maps each image RW from freshly allocated pages, decompresses segments *straight into borrowed guest pages* inside a `vmm_borrow_scope` (the "section-copy pass" §5 provides for; no pointer arithmetic into guest RAM outside vmm), zeroes .bss, reprotects .text RX / .rodata R / .data+.bss RW, maps the npdm-sized main-thread stack behind an unmapped guard page and one TLS page, and `process_enter_main_thread` writes the Horizon entry ABI through the backend: X0 = 0, X1 = main thread handle, SP = stack top, PC = rtld's (or main's) .text base, `tpidrro_el0` = TLS block. Every failure unwinds its own mappings. `emulator_load_program(emu, nca, aslr_seed)` / `emulator_unload_program` run the whole path (NCA → ExeFS → npdm → bootstrap → armed `cpu_state`) with a per-call loader arena; the §1.6 encrypted-input message surfaces through it unchanged. `cpu.h` gains `CPU_SYSREG_ENCODE` (MRS/MSR field encoding) and `CPU_SYSREG_TPIDRRO_EL0`; the noop backend now stores that one register so the plumbing is observable. Tests: `tests/page_allocator_test.c`, `tests/address_space_test.c` (exact no-ASLR bases, invariants under seeds, fit limits), `tests/process_test.c` (four-module ExeFS; permissions asserted via `vmm_query`, bytes via `vmm_read_block`, zeroing over deliberately dirtied physical pages, entry ABI via the backend, ASLR, rollback on page exhaustion, missing `main`, corrupt NSO, 36-bit npdm, teardown-then-rebootstrap), `loader_smoke` extended through `emulator_load_program`. Verified: MSVC 19.51 13/13 ctest, zero diagnostics at `/W4 /WX`; GCC 16.2.1 (WSL) `-Werror` 13/13; mutation-checked (no text reprotect, no rollback, no image zeroing, no stack zeroing, X1 unset, wrong entry module) - tests fail on each.
- **Bootstrap hardening from the post-landing test campaign** (disk-backed synthetic NCA through `emulator_load_program`, 30k mutation-fuzz iterations under ASan/UBSan with a full address-space walk after every rejected load, edge probes): two fixes. (1) `entry_point` was the image base; it is now the first module's `.text` base - identical for retail NSOs (`.text` at offset 0) but the image base is RW when `nso_open`'s permitted non-zero `.text` offset is used. (2) The main-thread stack is validated against `Address_Space.stack` before mapping (`INVALID_ARGUMENT`, "does not fit the stack region"); previously a region-sized stack spilled one page into `tls_io` and was rejected only because the TLS page happened to collide. Both have `process_test` cases. Observed and left as designed: a 0-byte *compressed* empty segment is rejected (LZ4 needs one token byte; real compressors emit it), and payload corruption that still decodes to the declared length loads silently (no hash verification, §12 loader note).
- **§12 bootstrap deviations, stated:** (1) *region order under ASLR is fixed* (code, alias, heap, stack, tls_io); Horizon also shuffles the order. The guest learns bases only via GetInfo, so it cannot observe the difference, and a fixed order keeps a seed reproducible. (2) *Execute-only .text (NSO flag bit 6, firmware 20.0.0+) is mapped RX, not X*: the guest cannot tell without a fault it never takes, and X-only would forbid the interpreter's own fetches. (3) *36-bit and 32-bit address spaces* return `NOT_IMPLEMENTED` (every modern title is 39-bit). (4) The *main thread handle* is the constant `PROCESS_MAIN_THREAD_HANDLE` (0x8000: Horizon's `(linear_id << 15) | index` for the first entry); the Phase 2 handle table must issue exactly that entry to the main thread. (5) The bootstrap rewinds the shared scratch arena to an entry mark between segments by writing `used_bytes` directly (the ExeFS directory lives in the same arena, so `arena_reset` is off limits); a `arena_mark/arena_rewind` pair in `arena.h` is the tidy form and should land when a second caller needs it. (6) Tripwire hits, justified: `page_allocator.c` reads `guest_ram_size` for bounds only; `process.c` offsets a pointer *borrowed from vmm* within its scope.

### Changelog v3.23 → v3.24 (summary)

- **§12 NSO loader implemented (second part of the §25 Phase 1 loader checkbox; process bootstrap remains).** `core/hle/loader/nso.{h,c}`: header parse (`nso_open`) over a `byte_source`, per-segment decompression (`nso_read_segment`) into a caller buffer, and `nso_module_id_hex` for the §19 buildId form. The descriptor exposes the three segments (file/memory offset, file/memory size, compressed and hash flags), bss, the page-rounded `image_size` the bootstrap must reserve, the module id/name, the `.rodata` sub-sections (api_info/dynstr/dynsym), and the 20.0.0+ execute-only-text flag. Loading into guest memory, base-address choice and permissions are deliberately NOT here — they are the next checkbox ("through vmm mappings") and nso.h has no vmm dependency. Validation per §19 (memory safety, not authenticity): magic/version, segment file ranges, a 512MB size cap, raw-segment size equality, page-aligned and ascending non-overlapping segments, sub-sections inside `.rodata`; per-segment SHA-256 hashes are carried as flags and not verified (§12 loader note). The 22.0.0+ zstd ("zbic") flag is refused with `NOT_IMPLEMENTED` rather than mis-decoded as LZ4. **LZ4 vendored** as `core/third_party/lz4/` (upstream v1.10.0 `lz4.{c,h}` + LICENSE), built with `LZ4_STATIC_LINKING_ONLY_DISABLE_MEMORY_ALLOCATION` + `LZ4_HEAPMODE=0` so no allocator is linked; `-Wmissing-prototypes` relaxed for that one file (upstream defines one internal helper without a prototype). §2 and §26 updated to name the directory and the "one library" wording. Tests: `tests/nso_test.c` over `fixture_build_nso()` images (layout restated; segments compressed with the vendored compressor as the reference encoder) covering all compressed/raw flag mixes, round trips, twelve header rejections, read-side errors (arena exhaustion, malformed stream, declared/decoded length mismatch); `tests/loader_smoke.c` now composes NCA → ExeFS → NSO → decompressed `.text` and raw `.data`. Verified: MSVC 19.51 Debug 10/10 ctest, zero diagnostics at `/W4 /WX` including `lz4.c`; GCC 16.2.1 (WSL) `-Werror` 10/10; mutation-checked (magic check, decoded-length check, overlap check) — tests fail on each.
- **Noted, not fixed (pre-existing):** `core/hle/loader/romfs.c:277` trips GCC `-Wcomment` (`/*` inside a comment). Harmless; the project does not build with `-Werror` by default.

### Changelog v3.22 → v3.23 (summary)

- **§12 decrypted-NCA parsing implemented (first half of the §25 Phase 1 loader checkbox; NSO loader + process bootstrap remain).** `core/hle/loader/` gains `nca_parse`, `exefs` (PFS0), `romfs`, and `npdm` per §2, plus **`byte_source.{h,c}`** (new in §2): a synchronous read-callback + bounded-slice abstraction every parser consumes, because on web the image is a browser `File` read piecewise via `blob.slice()` (§15), never a core-owned buffer. Per §1.6: no cipher, no key material, no key derivation; the parser never addresses the header's key area (`0x300`), RightsId, KeyGeneration, or signatures, and the FsHeader encryption-type byte is carried as a raw diagnostic value only. `RESULT_ENCRYPTED_INPUT` added to `result.h`; detection is structural in two stages (header magic; per-section `PFS0` / RomFS-header probe via `nca_probe_section()`) and the message names `docs/DUMP.md`. No hash or signature verification (rationale in §12 loader note); bounds enforced everywhere for memory safety (§19). Patch/sparse/compressed section layouts parse at header level and report `NOT_IMPLEMENTED` on access. Tests: `tests/{byte_source,exefs,romfs,npdm,nca_parse}_test.c` over synthesized images from `tests/loader_fixtures.c` (layout restated independently of the parsers), plus `tests/loader_smoke.c` composing NCA → ExeFS → npdm and NCA → RomFS → file. Verified: MSVC 19.51 Debug, 9/9 ctest, zero diagnostics at `/W4 /WX`; mutation-checked (RomFS hash rotation, NCA magic check) — tests fail on either.
- **§2:** `docs/DUMPING.md` corrected to `docs/DUMP.md`. **`docs/DUMP.md` rewritten** to match §1.6: keys and NSP/XCI go to hactool on the user's PC (new decrypt-to-NCA step), Voland receives decrypted NCA only, no firmware step; the two loader error messages are documented in troubleshooting. README's keys wording brought in line.

### Changelog v3.21 → v3.22 (summary)

- **§5 softmmu implemented; §25 Phase 0 closed, Phase 1 opened.** `core/common/vmm.{h,c}` replaces the Phase 0 opaque placeholder with the full two-level page-table design as specified: 39-bit VA, 4KB pages, 8192-entry L1 in the layout's fixed region, 16384-entry L2s carved on demand from a vmm-owned 32MB arena (256 tables, freelist-recycled), PTE = host offset | RWX. Checked `Error` API (map/unmap/reprotect/query, read/write 8–64, block copies, `guest_to_host`) and `static inline` walk/read/write helpers over the raw L1 pointer (`vmm_page_table_l1()`) share one implementation. All mutations are validate-then-commit. `emulator_create` now creates the vmm after the layout and passes it to the CPU backend instead of `NULL`. Tests: `tests/vmm_test.c` (lifecycle, validation, physical-backing round trips, mirrors, fault kinds, reprotect, unmap/holes, cross-page all-or-nothing, scattered block copies, `guest_to_host` contiguity, run merging across L2 boundaries, L2 exhaustion + recycling, inline≡checked, borrow scopes); `smoke_phase0` gains a vmm round trip. Verified: MSVC 19.51 Debug and GCC 16.2.1 Debug + Release, 3/3 ctest, zero warnings under the project's strict flag set.
- **§5 deviations, stated:** (1) *borrow tracking* — the v3.17 wording "handler exit asserts no borrows remain" was unimplementable (borrows have no release call, so nothing can remain); the contract is now explicit `vmm_borrow_scope_begin/end` bracketing each handler, with scope end *releasing* all borrows, `guest_to_host` outside a scope asserting, and mutations overlapping a live borrow asserting — same protection, one sentence corrected. (2) `Result` gains `RESULT_MEMORY_FAULT` (translation fault; detail in `vmm_last_fault()`) and `RESULT_NOT_CONTIGUOUS` (`guest_to_host` over scattered physical pages — callers fall back to block copies); HLE needs both to be distinguishable from `RESULT_INVALID_ARGUMENT` to pick the right Horizon result. (3) `VMM_PERM_NONE` mappings are legal and distinct from unmapped, giving `QueryMemory` its reserved/guard-page state for free from the PTE format.
- **Noted, not fixed (separate issue):** under Emscripten, `layout.c` carves guest RAM from the arena *before* the small regions, so the L1 table lands above 4GB — §4 wants page tables in the low 4GB for engine fast paths. Order of carving should flip on the web path.

### Changelog v3.20 → v3.21 (summary)

- **§24 Emscripten flag list modernized; web build now warning-free on emcc 6.0.9.** The deferred item from v3.20 is closed: `-sMEMORY64=1` → `-m64`, `-sUSE_PTHREADS=1` → `-pthread`, `-sWASM_BIGINT=1` dropped (default, and mandatory under wasm64), `-sMAXIMUM_MEMORY` dropped (meaningless with growth disabled — `INITIAL_MEMORY` is the maximum). §24 gains a table of deliberately-absent flags so none are reintroduced. Behavior-preserving: verified by a full `web` preset build (0 warnings, was 4) and by inspecting the emitted glue, which still creates the memory with `address:"i64"` and `shared:true`. `-sSHARED_MEMORY=1` is retained for explicitness although `-pthread` implies it. No change to memory sizing, exports, or the §4/§16 invariants. Minimum Emscripten raised from 3.1.60 to 6.0.9 in `global.json`/CONTRIBUTING/README, and `CMakeLists.txt` now refuses older SDKs at configure time (`EMSCRIPTEN_VERSION` check).

### Changelog v3.19 → v3.20 (summary)

- **§25 MSVC build break fixed, verified against a real toolchain:** `core/common/log.h` no longer applies `__attribute__((format(printf, 2, 3)))` unconditionally; it goes through a new `SWITCH_PRINTF_FORMAT(format_index, first_arg_index)` macro guarded on `__GNUC__`/`__clang__` and empty elsewhere. `native-noop` now configures, builds all 12 translation units, and passes `ctest` (2/2) under MSVC 19.51 / VS Build Tools 2026; GCC 16.2.1 and Emscripten 6.0.9 re-verified with no regression, and a deliberate mismatched-format probe confirms `-Wformat` checking still fires under GCC through the macro. The §25 "Known issue" paragraph is replaced by a standing compiler-portability rule for `core/`. Not changed in this revision: the §24 Emscripten flag list still uses `-sUSE_PTHREADS`, `-sMEMORY64`, and `-sWASM_BIGINT` spellings that emcc 6.0.9 reports as deprecated (modern equivalents `-pthread`, `-m64`, and dropping `WASM_BIGINT`), plus a `MAXIMUM_MEMORY`-without-growth notice; these are warnings only and are deferred to a separate §24 revision.

### Changelog v3.18 → v3.19 (summary)

- **§16 bug fix, verified against shipping Chromium:** the Required HTTP headers COOP value corrected from `same-origin-allow-popups` back to strict `same-origin`. Tested directly (not assumed): `same-origin-allow-popups` + `require-corp` never yields `crossOriginIsolated`, regardless of COEP; only strict `same-origin` does. The `-allow-popups` variant was chosen in an earlier revision on the theory that it bought both cross-origin isolation and OAuth-popup opener retention — it does neither jointly, and this document's own §15/§16 OAuth callback design (`BroadcastChannel` + PKCE state nonce, not `window.opener`) never actually needed the opener-retention property in the first place. `platform/web/vite.config.ts`, `platform/web/sw.ts`, and `platform/web/src/main.ts` corrected to match. `npm run e2e` (Playwright, headless Chromium) now asserts `crossOriginIsolated === true` directly against a real build so this class of regression fails CI instead of silently shipping.

### Changelog v3.17 → v3.18 (summary)

- **§7: per-core workers repriced as an architecture fork** — full demolition list of single-thread-by-construction invariants (vmm walks vs unmap as the hardest: quiesce/RCU, not locks); **hybrid named**: execution workers + one kernel worker, HLE stays single-threaded, page-table mutation quiesced at existing block-entry yield points.
- **§11: block-cache single-writer invariant documented** (enforced by synchronous-WASM event-loop construction, not code); funcref-table single-worker sentence connected to its Phase 8 contradiction.
- **§23: trace buffer fixed present-tense** — multi-writer today (CPU C + GPU TS); write index specified as `fetch_add` slot reservation.
- **§12: hid sampling-number protocol mandated from day one** — decorative under green threading, load-bearing under the fork; retrofit is the worst option.

### Changelog v3.16 → v3.17 (summary)

- **§5: `vmm_guest_to_host` borrow semantics** — handler-scoped, never stored (green threading protects only within a handler; storage outlives the guarantee and Phase 8 voids it); debug-build borrow tracking asserts on overlapping map/unmap and at handler exit; GPU ring exempted by design (physical ranges, hardware-DMA semantics).
- **§7: exclusive-monitor starvation guard** — exclusive pairs never split across blocks (JIT structurally cannot preempt the window), interpreter yields at monitor-clear safe points with a cap, scheduler grace window after consecutive STLXR failures.
- **§13: emdawnwebgpu gate sharpened** — the audit class is 32-bit truncation in generated glue (`>>>0`, `|0`, HEAPU32) corrupting >4GB offsets, not Number precision; data-pointer paths named.
- **§14: dynamic rate control** — worklet PI controller on ring-fill error (±1%, setpoint half-capacity) absorbs DAC/virtual-clock drift; underrun-silence demoted to backstop; native drainers bound by the same conformance contract.
- **§20: bundled one-command cert utility** for raw-LAN-IP companion self-hosters.

### Changelog v3.15 → v3.16 (summary)

- **§3 (new): the core/platform boundary principle** — defer mechanism, never policy; guest platform-invisibility as the test; conformance contracts at every deferral boundary; pre-rejected leaks (SIMD semantics, platform timing, OS auto-backup of saves); falsifiability via per-platform differential/golden CI.
- **§5: native fastmem named as the intersection-targeting cost** and gated as an escape hatch (profiling-gated, Phase 8+, bifurcates JIT memory lowering) alongside Tier 2 Vulkan and per-core workers.

### Changelog v3.14 → v3.15 (summary)

- **§13: Tier 1 unified across web too** — one C renderer against standard `webgpu.h`, compiled natively (Dawn/wgpu-native) and to WASM via **emdawnwebgpu** (Emscripten's `-sUSE_WEBGPU` rejected as unmaintained), shipped as a second module in the GPU Worker importing the shared memory. Eliminates the TS/C dual-renderer drift v3.13 implicitly created. Old "no webgpu.h on web" rule narrowed to its true content: no WebGPU bindings in the CPU Worker's core module. Two Phase 3 spike gates: emdawnwebgpu × memory64 × shared-memory import (hard gate, TS drainer as clean fallback), and measured per-call marshalling with render-bundle/batching mitigations designed in.

### Changelog v3.13 → v3.14 (summary)

- **§17 (new): UI strategy — share logic, not pixels.** The 4-codebases/10-targets arithmetic vs cross-platform toolkits (RN, Flutter, bespoke) stated as the canonical redirect; duplication attacked via schema-driven settings, consent-flow state machines with per-UI conformance tests, and core-owned models. Compose Multiplatform recorded as the sole defensible Phase 8 consolidation option (retires Qt for a bundled JVM).

### Changelog v3.12 → v3.13 (summary)

- **§13: renderer matrix collapsed to two tiers** — Tier 1 `GPU_BACKEND_WEBGPU_NATIVE` (Dawn/wgpu-native) on every native platform, reusing the web build's command-stream logic and its compute-shader fallbacks for WebGPU's Maxwell gaps; Tier 2 hand-written Vulkan as a measured performance backend (Win/Linux/Android; MoltenVK only if profiling demands). Hand-written Metal and D3D12 deleted; decompiler outputs reduced to WGSL (primary) + SPIR-V (Tier 2); msl/hlsl backends removed from the tree.
- **§17: Qt affirmed over WinUI 3 + GTK** — UI codebase count is a security variable (consent-flow reimplementation); all UIs render consent screens from normative `docs/CONSENT_FLOWS.md`.
- **§17 (new): voland-cli** — Qt-free CLI as the first desktop artifact, mandated by the Phase 3 headless golden-image/differential test harness; `run`/`verify-dump`/`ptc-precompile`/`cache`/`save-export`; Phase 8 Qt GUI is a frontend over the CI-hardened core; launcher-frontend integration point.

### Changelog v3.11 → v3.12 (summary)

- **§16 (new): kiosk build** — build-time flagged, self-host-only artifact for creators embedding previews of their own homebrew: pinned auto-boot title, consent surfaces compiled out (which is what makes operator-scoped embedding safe), static `kiosk.json` configuration, saves per kiosk origin. **NRO-only loader** — the structural line keeping a hosted-title player homebrew-only rather than a piracy-portal frontend. No postMessage in this build either: the no-window-messaging rule is unconditional; the use case is declarative. **Embedder COI burden documented** (top-level COOP+COEP + `allow="cross-origin-isolated"` delegation; standalone-page flow recommended over iframing); IntersectionObserver self-pause closes the pause-API objection; link parameters unrecognized in kiosk.

### Changelog v3.10 → v3.11 (summary)

- **§16: no window messaging API** — no postMessage configuration surface, ever (URL params already serve legitimate senders; the channel's only additions are attacker-shaped). COOP's opener-severance documented as load-bearing; **`frame-ancestors 'none'` added** (closes embedding — both the message channel and consent-prompt clickjacking, which the §19/§20 consent architecture cannot survive). Structural rule: zero window/document `message` listeners; OAuth popup callback via BroadcastChannel + PKCE state nonce.

### Changelog v3.9 → v3.10 (summary)

- **§16 (new): link parameters** — exactly two (`?add-repo=`, `?join=`), prefill-never-perform, references-not-payloads, external-source labeling, never over active gameplay; all consent-bearing surfaces (servers, overrides, CA, bridges, sync) explicitly not URL-addressable.

### Changelog v3.8 → v3.9 (summary)

- **§19 rule 6 / §20: bridge destination approval specified** — default-deny per host; routed set = manifest scope ∩ approved set; approval unit is the (title, game-server, bridge) triple auto-computing the exact endpoint intersection (large bridges never produce large prompts); records live in the existing per-title override sets; manual per-host approval as the advanced path; **domain grouping display-only — group-level approval toggles prohibited** (wildcard consent in a costume).

### Changelog v3.7 → v3.8 (summary)

- **§19/§20: third-party bridges listable** — `bridge` capability added to server directory entries (additive within schemaVersion 2): repo-listed relays that make native-only community servers web-reachable, under the TURN precedent. Mandatory destination scoping (`bridgeFor`, exact hosts, no wildcards, client-enforced — open proxies refused at parse time); automatic composition with in-scope `game-server` entries; dual-operator consent naming both parties; plaintext visibility stated honestly (TLS guest traffic transits as ciphertext, plain-socket protocols are bridge-readable). Voland operates and recommends no relay.

### Changelog v3.6 → v3.7 (summary)

- **§19 (new): server directory entries (manifest schemaVersion 2)** — repos may advertise `signalling`/`turn`/`game-server` infrastructure as **zero-trust directory listings**: no repo-trust laundering, no auto-connect, capabilities verified by handshake where one exists and labeled unverified otherwise, and a hard rule that save-sync backends never populate from repos. First-use disclosures specified per capability; CA bytes hash-verified before the consent prompt renders; static TURN credentials made inexpressible (ephemeral vending via companion API only).
- **§20 hook upgraded:** sfdnsres overrides become **per-title sets** (provenance-tracked, runtime-scoped, one-toggle revert) with an explicit consent flow; CA trust confirmed guest-`ssl:`-only. **Web transport reality stated:** raw TCP/UDP game servers are browser-unreachable; `bsd:` gains a third transport backend (server-terminated WS/WebTransport bridge); entries declare `transports` and web clients filter — native-only entries display as such, never as silent failures. **Fail-closed egress added as the load-bearing rule:** internet-capable `bsd:` backends reachable only for destinations in the active entry's overrides — default-deny, no fall-through to real Nintendo hosts, CA exercise confined to entry-named hosts by construction. **Re-consent on change:** endpoint/override/CA edits in a repo update deactivate the entry and re-prompt with a diff. `nifm` honest-connectivity rule extended to active server entries (§12).
- **§25:** Phase 9 entry.

### Changelog v3.5 → v3.6 (summary)

- **§19 (new): mod repositories (add-a-repo model).** URL + `repository.json` manifest, SHA-256-verified install/update, `sourceRepo`/`targetGameVersions` provenance; `cheats` type and **mandatory `buildId` matching for exefs-patch/cheats entries** (build ID from §12 bootstrap is authoritative; version strings are display-only). Three hard rules: Voland ships zero repos and no CORS proxy (§1.6 — distributing/curating Nintendo-derived mod content); **guest-side content only, host-side plugin code categorically excluded** (no page-context sandbox; would expose OPFS saves + §15 cloud OAuth tokens); repos must be CORS-enabled. §1.5 non-goal + Phase 7 entry added.

### Changelog v3.4 → v3.5 (summary)

- **§20 community-server hook: title-specific UGC category added** — design/creator IDs, dream addresses, level codes: real-code interop impossible by construction (Nintendo-DB keys); Voland-namespace variants blocked by the per-game-protocol non-goal and the no-save-crypto-in-repo line; save sync + LDN + the DNS hook cover the coverable parts. Canonical redirect target for recurring proposals.

- **§20 surface 3 corrected and split:** "internet play falls out for free" replaced with the honest taxonomy — distant *local-wireless* play (RyuLDN pattern, works via existing relay), **LAN mode** (new: pluggable `bsd:` transport — OS sockets natively, WebRTC tunnel + UDP-broadcast fan-out on web), and Nintendo's online stack (stubbed, plus the explicit **hard rule: Voland never connects to Nintendo's real servers**, zero endpoints shipped).
- **§20 (new): community-server hook** — `sfdnsres` host-override table + user-imported CAs, empty by default; per-game server support remains a non-goal.
- **§12/§18/§25:** controller applet added to the web-native stub tier (a blocking library applet — couch multiplayer can't start player 2 without it); npad style negotiation specified in the hid writer; LAN-mode transport at Phase 9.
- **§1.5 non-goal wording fixed** to match (no NSO-modes overpromise).

### Changelog v3.3 → v3.4 (summary)

- **§1.6 (new): operator-vs-data rule** — user-hosted/third-party services on user-owned data are permitted; anything serving Nintendo-derived data is banned regardless of host. Pre-answers user-hosted bcat mirrors and cache-sharing servers (non-goals updated to match).
- **§15 (new): save backup & sync** — provider-agnostic `SaveSyncBackend` (list/pull/push + monotonic revision, conflict = keep both); Google Drive (`drive.file`/appdata) and OneDrive (`approot`) as the zero-infrastructure primary path; PKCE client-ID realities documented (self-hosters register their own); optional E2E passphrase encryption; pushes hook the save-sync worker's write-quiesce point. olsc IPC stays stubbed forever — the feature lives here.
- **§20: signalling-server contradiction resolved** — signalling is a function of the new **user-hosted companion server** (`companion/`: Node.js + SQLite; signalling/room codes, companion sync backend, TURN pairing, reserved presence channel; no Voland instance, no default URL, no telemetry). Web-platform template requirements mandated: CORP/CORS under COEP, TLS-or-localhost, Private Network Access preflight. Protocol versioned in `docs/COMPANION_API.md`.
- **§2/§25:** `companion/` and `platform/web/src/sync/` in the tree; sync framework + first providers at Phase 7 (ahead of the Phase 9 companion server, on purpose); companion server v1 at Phase 9.
- **§20 reframed to three multiplayer surfaces:** same-console (hid multi-npad, Phase 4), local wireless LDN (WebRTC), internet play (LDN-over-WebRTC + remote room code — not a new subsystem). §12 hid writer gains the explicit N-independent-npad obligation. §28 non-goal added: NPLN/Pia/NSO online-stack emulation.

### Changelog v3.2 → v3.3 (summary)

- **§13 (new): NVDEC/VIC video decode** — syncpoint-signalling stub mandated at Phase 4 (cutscene titles deadlock otherwise); real decode via WebCodecs `VideoDecoder` in the GPU Worker, riding the existing command + completion rings; platform-independent C bitstream reconstruction (`nvdec_bitstream.{h,c}`); block-linear write-back; VIC HLE; native backends per the drainer pattern; explicit no-FFmpeg-WASM fallback policy.
- **§12 (new): stub upgrade map** — three tiers: web-native implementations (swkbd overlay, offline web applet in a sandboxed iframe, set:sys locale, caps/grc capture, psm battery), correctness-bearing (apm, nifm, mii, account), and deliberately-stubbed-with-reasons (prepo, bcat, olsc/npns).
- **§12 revision:** Mii database changed from "stub empty" (v3.2) to a synthesized procedural default DB — empty databases break Mii-consuming titles.
- **§25:** Phase 4 gains the NVDEC stub; Phase 6 gains real video decode + the first stub-upgrade tier.

### Changelog v3.1 → v3.2 (summary)

- **§12 bug fix:** SVC dispatch corrected to the Horizon ABI — syscall ID is the SVC **immediate** (`swi`), not X8; per-SVC register ABI (args W0–W7/X0–X7, Result in W0) stated; handlers use the §8 register-file struct.
- **§12 (new): the call surface specified** — per-thread 0x200-byte TLS with the IPC command buffer in its first 0x100 bytes and `tpidrro_el0` set on context switch; HIPC parsing (handle + buffer descriptors, all buffer access via `vmm_guest_to_host`); CMIF (SFCI/SFCO, command IDs) with **domains** designed in from day one; C service-object pattern (interface struct + sorted command table); per-process handle table with generation counters and pseudo-handles.
- **§12 (new): process bootstrap** — NSO (LZ4) + NRO loaders added to the tree (LZ4 becomes core's single vendored dependency); npdm-driven address-space setup; GetInfo region queries answered from vmm's layout; main-thread entry ABI (X0=0, X1=main thread handle).
- **§12/§13/§25: vi: + buffer queue (nvnflinger) added** — the present path games actually use; omitted entirely from v2–v3.1, without which Phase 3/4 could not display a frame. nvdrv row expanded to its real ioctl surface.
- **§4/§6/§13 (new): GPU completion ring** — the missing GPU→CPU direction; syncpoint/fence completions and the vsync event flow through it into kernel wait objects.
- **§12/§18/§25: hid: respecified as a shared-memory service** — the deliverable is the HID shared-memory writer (input region → guest-visible npad rings), not per-request reads.
- **§12 (new): SVC table gains condition variables (0x1C/0x1D), events, shared/transfer memory;** Result encoding macro documented.
- **§12 (new): firmware-free policy** (synthesized fonts/tzdb, stubbed Mii DB) and **unimplemented-surface policy** (never silent success; explicit `_stub` allowlist; unknown-command trace events feed the compatibility DB).

### Changelog v3.0 → v3.1 (summary)

- **§2/§6/§11:** compiler moved from SharedWorker to a dedicated worker — `WebAssembly.Module` structured-clone is restricted to the agent cluster, and SharedWorkers are a separate cluster; cross-tab sharing exists only at the byte level (OPFS). Save-sync SharedWorker annotated async-OPFS-only (`createSyncAccessHandle` is dedicated-worker-only).
- **§10/§11:** region modules import the core module's shared `funcref` table (second permitted non-function import); dispatcher `call_indirect` is in-wasm with zero JS on the hot path; block cache stores table indices; synchronous `new WebAssembly.Instance` noted.
- **§8:** `CPU_Register_File` struct + `get_register_file` — HLE reads registers directly instead of paying an indirect call per register per SVC.
- **§5:** vmm gains `static inline` walk helpers for the interpreter (checked `Error` API stays for HLE); 1-entry interpreter TLB noted.
- **§14/§16:** audio corrected to the Switch-native 48kHz end to end; native backends unified as ring drainers, `submit_frames` deleted.
- **§4/§28:** memory64 status updated to cross-browser (Wasm 3.0); ~16GB per-memory cap recorded as a hard Switch 2 constraint; multi-memory documented as the gated escape hatch.
- **§13/§28:** WebGPU-in-worker verified on Chromium, Firefox, and Safari 26 (transferred OffscreenCanvas + device + render pass in a DedicatedWorker); kept as a per-engine CI regression guard. C `GPU_BACKEND_WEBGPU` explicitly declared nonexistent — the web GPU backend is the TS ring-drainer.
- **§15:** FSA pickers documented as a permanent Chromium-only standards split; per-session `<input type=file>` fallback specified as a requirement for Firefox/Safari, which can now otherwise run Voland.
- **§16:** stale browser guidance in the WebGPU fatal-error string replaced with post-Baseline reality.

### Changelog v2 → v3 (summary)

- **§4 (new):** guest RAM moved inside a single shared, memory64, fixed-size `WebAssembly.Memory`; standalone SABs eliminated; memory64 reclassified as a Switch 1 requirement.
- **§5 (new):** softmmu with two-level page tables promoted to Phase 1; all guest addresses virtual; HLE accesses memory via vmm, never the CPU backend.
- **§7 (new) + §8:** bounded `run(state, budget) → exit_reason`; green-threaded guest scheduler; per-thread `CPU_State`; exclusive monitors via context-switch clearing; virtual time. `run_until`, `halt`, register index 31 semantics fixed.
- **§10–11:** region-granularity modules with funcref-table chaining; no function imports (v2's §4/§7b contradiction resolved); exit-code ABI instead of traps; caches keyed by code hash, not GVA; OPFS stores bytes — per-session compile cost stated plainly.
- **§13:** uber-shader strategy deleted as infeasible for Maxwell; async compile with stall/skip + persistent pipeline cache; PTX→SASS terminology fixed; frame interpolation removed (no Maxwell motion vectors exist); GPU command ring specified; decompilation placed in the GPU Worker.
- **§14:** Audio Worker deleted; worklet reads the ring directly; ring specified in frames; underrun policy defined.
- **§6, §18:** frame handoff double-buffered and pipelined (`waitAsync` on the GPU side); input moved from per-rAF postMessage to a seqlock region; postMessage restricted to lifecycle.
- **§16:** boot sequence rebuilt around the single memory + layout handshake; SW COOP/COEP first-visit reload specified; hidden-tab auto-pause policy written down.
- **§17:** Xbox demoted to exploratory. dynarmic dropped everywhere; core is now C-only with no exceptions.
- **§23:** MV3 main-world injection requirement documented for the trace extension.
