# RPS Architecture

> **Audience:** Developers, contributors, and AI agents working on the RPS codebase. This document explains the full system design — its two major domains, how they interact, and the rationale for every major design decision.

---

## 1. Executive Summary

**RPS** is a cross-platform audio infrastructure system built on a **multi-process architecture** for unconditional stability. It consists of **two distinct domains** that share a common foundation of crash-isolated processes, shared memory audio transport, and a gRPC control plane:

### Domain A: Plugin Scanning Infrastructure

A robust, parallel plugin scanning system that discovers and catalogs audio plugins (VST2, VST3, CLAP, AAX, AU, LV2, LADSPA) across Windows, macOS, and Linux. Each plugin is scanned in a disposable worker process — a crash in one plugin never affects any other. Results are stored in a SQLite database. This was the original purpose of RPS and remains a fully functional, standalone subsystem.

### Domain B: Audio Engine & Plugin Hosting

A **graph-based, out-of-process audio engine** capable of hosting multiple plugins in arbitrary DAG topologies with complex channel routing, parallel wavefront execution, and CPU topology-aware scheduling. Currently supports **VST3** and **CLAP** plugins. This is the system's primary growth direction — the foundation for DAW-class audio processing. It includes:

- **Single-plugin hosting** with native GUI embedding (SDL3 + ImGui sidebar)
- **Multi-plugin graph processing** with typed nodes (Input, Output, Plugin, Mixer, Gain, Router, Downmix, Send, Receive)
- **Zero-allocation real-time audio path** with pre-computed O(1) buffer lookups
- **Parallel wavefront executor** with generation-counter thread pool synchronization
- **CPU topology awareness** — hybrid P-core/E-core detection, thread affinity, and MMCSS/QoS integration

### Three Pillars

Both domains are built on the same principles:

1. **Crash Isolation** — Third-party plugin code runs in disposable worker processes. If a plugin crashes, only the worker dies. The server, the database, and all other plugins survive.
2. **Performance** — Lock-free shared memory audio transport, parallel wavefront graph execution, and CPU topology-aware thread scheduling deliver professional-grade latency and throughput.
3. **Developer Accessibility** — A gRPC API exposes every feature to any programming language. No C++ knowledge is needed to drive RPS.

The architecture is built around a core insight: **plugin code cannot be trusted**. Plugins crash during initialization, hang during iLok license checks, write to stdout, corrupt memory, and deadlock during cleanup. RPS treats every plugin interaction as a potentially hostile operation and structures the entire system to contain failures.

---

## 2. Design Philosophy

### 2.1 Multi-Process by Default

Most DAWs and plugin hosts load plugins as in-process dynamic libraries (`.dll`, `.so`, `.dylib`). This is fast but fragile — a single bad plugin can crash the entire application.

RPS makes a deliberate trade-off: **processes over threads**. Every plugin interaction that touches third-party code happens in a separate worker process. The cost is IPC overhead; the benefit is unconditional stability. This trade-off is justified because:

- Plugin loading and scanning are inherently I/O-bound (disk reads, network license checks).
- Audio processing uses shared memory, eliminating most of the IPC overhead for the latency-critical path.
- Modern OS schedulers can distribute processes across cores better than in-process thread pools when the workload involves independent, long-running tasks.

### 2.2 Control Plane vs. Data Plane

RPS strictly separates its communication channels:

| Plane | Technology | Used For | Latency |
|-------|-----------|----------|---------|
| **Control** | gRPC (TCP + UDS), Protobuf over pipes/MQs | Commands, events, metadata, state | ~1 ms |
| **Data** | Shared memory (`SharedAudioRing`) | Audio sample data | ~μs |

This separation means the audio path never touches the network stack, serialization, or memory allocation. The control plane can tolerate higher latency because it carries infrequent messages (parameter changes, preset loads, graph reconfiguration).

### 2.3 Zero Trust in Plugin Code

Every boundary where third-party plugin code runs is defended:

- **Process isolation**: Plugins run in worker processes. Crashes are caught and logged, not propagated.
- **SEH wrapping (Windows)**: Plugin `loadPlugin()`, `setupAudioProcessing()`, and `processAudioBlock()` calls are individually wrapped in Structured Exception Handlers. A crash in one call logs the exception and falls through gracefully.
- **Watchdog timers**: Scanner workers that stop sending progress heartbeats are killed after a configurable timeout.
- **UI suppression**: Scanner workers on Windows run in a Job Object with `JOB_OBJECT_UILIMIT_HANDLES`, silently blocking `MessageBox()` calls from plugins that would otherwise hang the process.
- **Stdout protection**: Plugin host workers redirect stdout → stderr before loading any plugin code, preserving the IPC pipe from pollution.

### 2.4 Technology Constraints

| Constraint | Rationale |
|-----------|-----------|
| **C++23** | Required for `std::format`, `std::expected`, `std::ranges`, `std::barrier`, `std::move_only_function`. C++ is the industry standard for audio programming. |
| **Minimal dependencies** | Only STL, Boost, SQLite, gRPC/Protobuf, spdlog, SDL3, Dear ImGui. No JUCE, no nlohmann/json, no framework lock-in. |
| **Static third-party dependencies** | vcpkg static libraries and the Windows static CRT reduce deployment dependencies. Native OS libraries and frameworks remain required. |
| **Phased delivery** | Each phase produces working, verifiable code with tests. No big-bang integrations. |

### 2.5 Two Domains, One Foundation

While scanning and the audio engine serve different use cases, they share the same process model, IPC primitives, and infrastructure libraries. This is intentional: code that solves crash isolation for scanning directly benefits the audio engine, and vice versa. The gRPC API exposes both domains through a single server process.

---

## 3. High-Level Architecture

```mermaid
graph TB
    subgraph Clients ["External Clients"]
        PY["Python TUI / GUI"]
        CPP["C++ Client"]
        ANY["Any gRPC Client"]
    end

    subgraph Server ["rps-server process"]
        GRPC["gRPC Service<br/>(TCP + UDS)"]

        subgraph DomainA ["Domain A: Scanning"]
            ENGINE["ScanEngine<br/>(rps-engine)"]
            POOL["ProcessPool"]
        end

        subgraph DomainB ["Domain B: Audio Engine"]
            GSM["GuiSessionManager"]
            COORD["Coordinator<br/>(rps-coordinator)"]
        end
    end

    subgraph ScanWorkers ["Scanner Workers"]
        SCAN1["rps-pluginscanner<br/>(Worker 1)"]
        SCAN2["rps-pluginscanner<br/>(Worker N)"]
    end

    subgraph HostWorkers ["Plugin Host Workers"]
        HOST_VST["rps-pluginhost<br/>(VST3)"]
        HOST_CLAP["rps-pluginhost<br/>(CLAP)"]
        HOST_GRAPH["rps-pluginhost<br/>(Graph Mode)"]
    end

    DB[(SQLite DB)]

    PY & CPP & ANY -->|gRPC| GRPC
    GRPC --> ENGINE
    GRPC --> GSM
    GRPC --> COORD
    ENGINE --> POOL
    POOL -->|"Boost.Interprocess MQ<br/>(Protobuf)"| SCAN1 & SCAN2
    GSM -->|"stdin/stdout Pipes<br/>(Protobuf)"| HOST_VST & HOST_CLAP
    COORD -->|"SharedAudioRing<br/>(shared memory)"| HOST_GRAPH
    ENGINE --> DB
    HOST_VST & HOST_CLAP -.->|"SharedAudioRing"| GRPC
```

The two domains and their subsystems:

| Domain | Subsystem | Purpose | Key Components |
|--------|-----------|---------|----------------|
| **A: Scanning** | Plugin Scanning | Discover and catalog plugins across all formats | `rps-engine`, `ProcessPool`, `rps-pluginscanner`, SQLite |
| **B: Audio** | Single-Plugin Hosting | Load one plugin, show its GUI, process audio | `rps-gui`, `rps-pluginhost`, `SharedAudioRing` |
| **B: Audio** | Graph Audio Engine | Multi-plugin processing with arbitrary DAG routing | `rps-coordinator`, `GraphExecutor`, `rps-pluginhost` (graph mode) |

---

## 4. Repository Layout

```
rps/
├── apps/
│   ├── rps-server/            # gRPC server daemon
│   ├── rps-standalone/        # CLI scanner (no server needed)
│   ├── rps-pluginscanner/     # Isolated scanner worker
│   ├── rps-pluginhost/        # Plugin host worker (VST3, CLAP, graph mode)
│   └── rps-vstscannermaster/  # Steinberg-compatible VST3 cache generator
├── libs/
│   ├── rps-core/              # Format traits, registry, filesystem discovery, logging
│   ├── rps-ipc/               # IPC transport (MQ + pipe connections)
│   ├── rps-engine/            # Scan orchestration, ProcessPool, SQLite
│   ├── rps-proto/             # Generated Protobuf/gRPC stubs
│   ├── rps-gui/               # Shared GUI hosting (IPluginGuiHost, SdlWindow)
│   ├── rps-audio/             # Shared memory audio transport (SharedAudioRing)
│   └── rps-coordinator/       # Graph model, executor, graph worker, serialization
├── proto/
│   ├── rps.proto              # gRPC service + client messages
│   ├── scanner.proto          # Scanner IPC messages
│   └── host.proto             # Plugin host IPC messages
├── examples/
│   ├── python/                # Python TUI & PySide6 GUI clients
│   └── cpp/                   # C++ gRPC client with ANSI TUI
└── plans/                     # Architecture and implementation plans
```

### Library Dependency Graph

```mermaid
graph TD
    COORD["rps-coordinator"] --> AUDIO["rps-audio"]
    COORD --> GUI["rps-gui"]
    COORD --> CORE["rps-core"]
    ENGINE["rps-engine"] --> IPC["rps-ipc"]
    ENGINE --> CORE
    ENGINE --> PROTO["rps-proto"]
    GUI --> CORE
    IPC --> PROTO
    AUDIO --> CORE
    SERVER["rps-server (app)"] --> ENGINE
    SERVER --> COORD
    SERVER --> GUI
    SERVER --> PROTO
    PLUGINHOST["rps-pluginhost (app)"] --> COORD
    PLUGINHOST --> GUI
    PLUGINHOST --> AUDIO
    SCANNER["rps-pluginscanner (app)"] --> IPC
    SCANNER --> CORE
```

Key dependency principles:
- **`rps-core`** is at the bottom — no dependencies beyond STL and Boost.
- **`rps-audio`** (shared memory) and **`rps-ipc`** (message queues/pipes) have no mutual dependency.
- **`rps-coordinator`** depends on `rps-audio` for shared memory audio transport but not on `rps-engine` or `rps-ipc`.
- **`rps-server`** is the top-level integrator that links everything together.

---

## 5. Process Architecture & IPC

RPS uses four distinct IPC mechanisms, each chosen for a specific communication pattern:

### 5.1 Scanner Path: Boost.Interprocess Message Queues

```
rps-server          rps-pluginscanner
┌──────────┐        ┌──────────────┐
│ProcessPool│──MQ──►│ main.cpp     │
│          │◄──MQ──│ Vst3Scanner  │
│          │        │ ClapScanner  │
└──────────┘        └──────────────┘
     │                    │
     └── stderr capture ──┘
```

- Each worker gets two named message queues (TX and RX) identified by a UUID.
- Messages are Protobuf-serialized `ScanCommand` (engine → worker) and `ScannerEvent` (worker → engine).
- **Why MQs, not pipes?** Scanner workers are crash-prone. Using MQs keeps the IPC channel independent from the process's stdout/stderr, allowing stderr to be captured separately for crash diagnostics. If a plugin writes to stdout (many do), MQ-based IPC is unaffected.

### 5.2 Plugin Host Path: stdin/stdout Pipes

```
rps-server              rps-pluginhost
┌───────────────┐       ┌──────────────────┐
│GuiSessionMgr │──pipe─►│ stdin (commands)  │
│               │◄─pipe─│ stdout* (events)  │
└───────────────┘       │ stderr (logs)     │
                        └──────────────────┘
*original fd, after dup2 redirect
```

- Wire format: `[4-byte uint32_t length, LE][N-byte Protobuf payload]`.
- At startup, the host saves the original stdout fd, then redirects stdout → stderr via `dup2`. The saved fd is used for IPC. Any plugin stdout goes harmlessly to stderr/logs.
- **Why pipes, not MQs?** Plugin hosts are interactive, long-lived processes (not crash-and-restart like scanners). Pipes are simpler — no named shared resources to clean up, no UUID coordination.

### 5.3 Audio Data Path: SharedAudioRing

```
Producer (server/client)      Consumer (pluginhost)
┌────────────────────┐        ┌────────────────────┐
│  writeInputBlock() │───SM──►│  readInputBlock()  │
│  readOutputBlock() │◄──SM───│  writeOutputBlock() │
└────────────────────┘        └────────────────────┘
     SM = shared memory segment
     Signaling: OS events (Windows) / semaphores (POSIX)
```

- **SPSC (Single Producer, Single Consumer) lock-free ring buffer** over named shared memory.
- Cache-line-aligned atomic read/write indices prevent false sharing.
- OS-level signaling (Windows events / POSIX semaphores) for efficient wake-ups — no polling, no spin-waits, no `sleep_for`.
- Header contains audio format metadata (sample rate, block size, channels) and extension points for transport state.
- **Why shared memory?** Zero-copy, sub-microsecond latency. Audio data (hundreds of KB per second) must never touch the network stack or serialization layer.

### 5.4 gRPC Control Plane

- **Dual transport**: TCP (`0.0.0.0:{port}`) and Unix Domain Sockets (`{temp}/rps-server-{port}.sock`) simultaneously.
- Local clients (Python spawning the server) connect via UDS, bypassing the TCP/IP stack.
- Remote clients connect via TCP as usual.
- Streaming RPCs (`StartScan`, `OpenPluginGui`) push events to clients in real time.
- **Why gRPC?** Language-agnostic (Python, C++, Java, Go, Rust clients work out of the box), built-in streaming, code generation, and a mature ecosystem. The alternative (custom TCP protocol) would require maintaining client libraries in every language.

---

## 6. Plugin Scanning Subsystem

### 6.1 Flow

```
Client → StartScan RPC → ScanEngine.runScan()
                              │
                    ┌─────────▼─────────┐
                    │    ProcessPool     │
                    │  (N worker slots)  │
                    └──┬──┬──┬──┬──┬──┬─┘
                       │  │  │  │  │  │
            ┌──────────▼──▼──▼──▼──▼──▼──────────┐
            │     rps-pluginscanner (workers)      │
            │  Vst3Scanner | ClapScanner | ...     │
            └──────────────────────────────────────┘
                              │
                    ┌─────────▼─────────┐
                    │   ScanObserver     │
                    │  (Console / gRPC)  │
                    └─────────┬─────────┘
                              │
                    ┌─────────▼─────────┐
                    │  DatabaseManager   │
                    │     (SQLite)       │
                    └───────────────────┘
```

All executables (`rps-standalone`, `rps-server`, `vstscannermaster`) and example clients share a single SQLite database resolved via `rps::core::resolveDatabasePath()` with strict precedence: `--db` CLI override > `RPS_DB_PATH` environment variable > platform default (`%LOCALAPPDATA%\tphzz\rps\rps-plugins.db` on Windows, `~/Library/Application Support/tphzz/rps/rps-plugins.db` on macOS, `$XDG_DATA_HOME/tphzz/rps/rps-plugins.db` or `~/.local/share/tphzz/rps/rps-plugins.db` on Linux). `DatabaseManager` automatically creates missing parent directories and enables WAL mode with a 5-second `busy_timeout`.

### 6.2 Crash Isolation & Watchdog

1. Engine spawns a worker via `boost::process` with the target plugin path.
2. On Windows, the worker is assigned to a Job Object that blocks `MessageBox()` calls.
3. The worker calls `SetErrorMode()` to suppress OS crash dialogs.
4. The engine monitors a `lastResponseTime` timestamp, reset on every `ProgressEvent`.
5. If the worker dies: engine logs the exit code, records the failure, moves to the next plugin.
6. If the worker is silent beyond the timeout: engine kills it, records a timeout, and retries (up to N attempts).
7. After exhausting retries, the plugin is added to `plugins_blocked` and skipped on future incremental scans.

### 6.3 Scanner Process Lifecycle

Plugins frequently hang during cleanup (`DLL_PROCESS_DETACH` on Windows, `dlclose` on POSIX). RPS handles this:

- **Scanner side**: Uses `TerminateProcess(GetCurrentProcess(), 0)` on Windows to skip `DLL_PROCESS_DETACH`. Uses `_exit(0)` on POSIX.
- **Engine side**: After receiving the scan result, immediately calls `terminate()` on the child process. No grace period.

### 6.4 Incremental Scanning & Latency Probing

- **`incremental`** (default): Loads caches from `plugins`, `plugins_skipped`, and `plugins_blocked` tables, compares file modification time (`mtime`), prunes stale entries, and dispatches only new or changed plugins. Format-aware: scanning `--formats vst3` never touches AAX or CLAP data.
- **`scan-latencies` / `scan-latencies-all`**: Probes default audio latency at 48 kHz in crash-isolated `rps-pluginscanner` workers for already-scanned VST3, CLAP, and macOS AU plugins (unknown-only vs. all), expanding every individual audio class/component inside multi-plugin bundles (`vst3_classes` / `clap_plugins` / `au_plugins`) and passing `plugin_uid` via `ScanCommand` (`--plugin-uid`). VST3/CLAP workers activate audio buses and run one silent 512-sample block to catch lazy latency computation; AU workers initialize the AudioUnit at 48 kHz and query `kAudioUnitProperty_Latency`. Per-UID latency is updated without touching plugin metadata or `plugins_blocked` / `plugins_skipped`.
- **Runtime latency learning**: Whenever `rps-server` hosts a plugin in Single-Plugin Host (`AudioReady` via `SharedAudioRing::publishLatency()`) or an active Graph (`GetGraphDetail`), the observed latency and sample rate are persisted back to SQLite keyed by `(path, plugin_uid)` and preserved across subsequent metadata scans.

### 6.5 Database Design

SQLite with **WAL journal mode** and **explicit transactions**. Without explicit transactions, a plugin with 2000+ parameters takes 30–50 seconds to persist. With them: under 50ms. The `plugins` table remains strictly 1-row-per-file (`path UNIQUE`) so incremental mtime caching and `vstscannermaster` XML export stay unchanged, while multi-plugin bundles expand via `vst3_classes`, `clap_plugins`, and `au_plugins` at query time (`ListPlugins`).

| Table | Purpose |
|-------|---------|
| `plugins` | Main scan results (one row per plugin file, including `version`, `category`, `latency_samples`, and `latency_sample_rate`) |
| `parameters` | Plugin parameters (1:N) |
| `aax_plugins` | AAX-specific variant data |
| `vst3_classes` | VST3 multi-class entries (including per-class `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate`) |
| `vst3_compat_uids` | VST3 compatibility UIDs |
| `clap_plugins` | CLAP multi-plugin bundle entries (including per-plugin `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate`) |
| `au_plugins` | macOS AudioUnit multi-component entries (`.component` & AUv3 `.appex`: `component_index`, `name`, `uid`, `vendor`, `version`, `category`, FourCC string/numeric codes, `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate`, `scan_method`, `registration_mode`) |
| `plugins_skipped` | Non-scannable plugins (empty bundles, etc.) |
| `plugins_blocked` | Plugins that exhausted retries |

---

## 7. Plugin Hosting Subsystem (Single-Plugin)

### 7.1 Architecture

The unified host worker selects a plugin format at startup:

| Process | Format | Key File |
|---------|--------|----------|
| `rps-pluginhost --format vst3` | VST3 | `Vst3GuiHost.cpp` |
| `rps-pluginhost --format clap` | CLAP | `ClapGuiHost.cpp` |

Both implement the shared `IPluginGuiHost` interface from `libs/rps-gui/`:

```cpp
class IPluginGuiHost {
    virtual void loadPlugin(const fs::path& path, const std::string& pluginUid = "") = 0;
    virtual std::optional<AudioBusLayout> setupAudioProcessing(
        uint32_t sampleRate, uint32_t blockSize, uint32_t channels) = 0;
    virtual void processAudioBlock(
        const float* in, float* out,
        uint32_t inCh, uint32_t outCh, uint32_t blockSize) = 0;
    virtual void teardownAudioProcessing() = 0;
    // ... GUI, presets, state, parameters
};
```

Multi-plugin bundles (such as Waves WaveShell VST3 shells or multi-plugin CLAP binaries) are addressed by passing an optional `plugin_uid` alongside `plugin_path` across single-plugin RPCs (`--plugin-uid` in `rps-pluginhost`, keyed by `path#uid` in `GuiSessionManager`) and graph nodes (`PluginNodeConfig::pluginUid`, serialized as `"pluginUid"` in graph JSON). When `plugin_uid` is empty, hosts fall back to the first audio processor class / descriptor for full backward compatibility.

### 7.2 GUI Shell

`SdlWindow` creates an SDL3 window and embeds the plugin's native editor view. An ImGui sidebar provides:
- Searchable multi-column preset browser.
- Parameter display.
- State save/restore controls.

The sidebar uses the **"Stationary Content" pattern** — the plugin editor remains stationary while the sidebar expands/collapses, avoiding the Windows Airspace Problem with child HWND positioning. The fixed-height `28 px` top toolbar uses a pure C++23 4-tier responsive layout (`ToolbarLayout.hpp`: `Full` → `Compact` → `IconOnly` → `Overflow`) with procedural `ImDrawList` vector symbols (Presets panel, Delta `Δ`, IEC power Bypass `⏻`, 3-bar Output Levels, and Overflow `⋯`) so narrow plugins retain exact native dimensions without button overlap, while hover tooltips and the extreme-narrow overflow popup float above native child windows via `ImGuiViewportFlags_NoAutoMerge | ImGuiViewportFlags_TopMost`. `SdlWindow` also exposes `raise()` (foreground activation when opening/showing a window) and thread-safe `setAlwaysOnTop(bool)` (dispatched onto the SDL main thread via `SDL_SetWindowAlwaysOnTop` for cross-platform DAW-style floating).

### 7.3 Audio Processing Path

When audio is enabled (`--audio-shm`):
1. `GuiWorkerMain` spawns a dedicated real-time audio thread.
2. On Windows, the thread is elevated to **AVRT Pro Audio** priority.
3. The audio thread reads from `SharedAudioRing`, deinterleaves, calls `processAudioBlock()`, interleaves, and writes back.
4. Total roundtrip: shared memory read → plugin processing → shared memory write.

---

## 8. Graph-Based Audio Engine

The graph engine extends RPS from a single-plugin host to a **multi-plugin audio processing system** with arbitrary routing. This is the foundation for DAW-class audio processing.

### 8.1 Graph Model

A graph is a validated DAG (Directed Acyclic Graph) of typed audio processing nodes:

| Node Type | In Ports | Out Ports | Description |
|-----------|----------|-----------|-------------|
| `InputNode` | 0 | 1 | Entry point. Receives audio from external source. |
| `OutputNode` | 1 | 0 | Exit point. Delivers processed audio to client. |
| `PluginNode` | 1 | 1 | Wraps an `IPluginGuiHost`. Processes through a plugin. |
| `MixerNode` | K | 1 | Sums K inputs with per-input gain. 64-bit accumulation. |
| `GainNode` | 1 | 1 | Per-channel gain, mute, bypass. |
| `ChannelRouterNode` | 1 | 1 | Reorders/extracts specific channels. |
| `DownmixNode` | 1 | 1 | Speaker-layout-aware fold-down (e.g., 7.1.4 → stereo). |
| `SendNode` | 1 | 0 | Writes audio to shared memory (inter-process bridging). |
| `ReceiveNode` | 0 | 1 | Reads audio from shared memory. |
| `SidechainInputNode` | 0 | 1 | External sidechain audio input. |

Each node has typed ports with `ChannelLayout` (format + channel count). Edges connect output ports to input ports. The graph validator checks:
- Acyclic structure (no cycles)
- All required ports connected
- Channel format compatibility on edges
- At least one InputNode and one OutputNode

### 8.2 GraphExecutor

The executor processes a validated graph one audio block at a time:

```mermaid
graph LR
    subgraph Prepare ["prepare() — runs once"]
        TOPO["Topological<br/>Sort"] --> WAVE["Compute<br/>Wavefronts"]
        WAVE --> ALLOC["Allocate<br/>Port Buffers"]
        ALLOC --> LOOKUP["Build O(1)<br/>Lookup Tables"]
        LOOKUP --> POOL["Create Thread<br/>Pool (if parallel)"]
    end

    subgraph ProcessBlock ["processBlock() — runs per block"]
        CLEAR["Clear Port<br/>Buffers"] --> DISPATCH

        subgraph DISPATCH ["Wavefront Dispatch"]
            W0["Wavefront 0<br/>(depth 0)"]
            W1["Wavefront 1<br/>(depth 1)"]
            W2["Wavefront 2<br/>(depth 2)"]
            W0 --> |barrier| W1 --> |barrier| W2
        end

        DISPATCH --> OUTPUT["Copy to<br/>Output Buffers"]
    end

    Prepare --> ProcessBlock
```

**Wavefront parallelism**: Nodes at the same topological depth have no data dependencies and can execute in parallel on different cores. Example:

```
InputNode → PluginA ─┐
                      ├─→ MixerNode → OutputNode
InputNode → PluginB ─┘
```

`PluginA` and `PluginB` are at depth 1 — they run in parallel. `MixerNode` is at depth 2 — it waits until both are done.

**Two execution modes** (auto-detected in `prepare()`):

| Mode | Condition | Overhead |
|------|-----------|----------|
| **Serial** | All wavefronts have exactly 1 node | Zero — simple `for` loop |
| **Parallel** | Any wavefront has >1 node | Thread pool + generation-counter sync |

**Thread pool design**:
- Fixed-size pool created in `prepare()`, joined in destructor.
- **Generation-counter pattern**: Workers wait on a condition variable. When a new wavefront is dispatched, the generation counter increments. Workers wake, grab tasks via atomic `fetch_add`, and process nodes. Each worker acknowledges the generation after leaving its task loop; the last worker signals `doneCV` while holding the pool mutex. The main thread waits for all workers before advancing.
- **Main thread participates** in work-stealing — no idle core during dispatch.
- Single-node wavefronts bypass the pool entirely and run on the calling thread.
- Default thread count: `min(hardware_concurrency / 2, 8)`. Phase 6 refines this to P-core count.

### 8.3 Zero-Allocation Hot Path

The `processBlock()` method and all `process*Node()` methods perform **zero heap allocations**:

| What | How |
|------|-----|
| Port buffers | Pre-allocated `AudioBuffer`s in `prepare()`, stored in `m_portBuffers` |
| Output buffer lookup | `m_nodeOutputBuffer`: nodeId → `AudioBuffer*` pointer, built in `prepare()` |
| Input buffer lookup | `m_inputBufferLookup`: (nodeId, portIndex) → `AudioBuffer*`, built from edges in `prepare()` |
| Plugin scratch buffers | Pre-allocated interleaved `std::vector<float>` per plugin node in `GraphWorkerMain`, reused every block |
| I/O maps | `std::unordered_map<string, AudioBuffer>` for inputs/outputs, created once before the audio loop |

No `std::string` formatting, no `std::format`, no `std::vector` resize, no `new`/`malloc` on the audio thread. All string-keyed lookups are resolved to direct pointer dereferences in `prepare()`.

### 8.4 GraphWorkerMain

`GraphWorkerMain` is the entry point when `rps-pluginhost` runs in graph mode:

1. Parse graph JSON from `--graph` or `--graph-file`.
2. Validate the graph.
3. Load all `PluginNode` plugins (with SEH crash protection per plugin on Windows).
4. Pre-allocate all scratch buffers (Phase 4 hardening).
5. Populate graph node latencies from loaded plugins and compute cumulative latencies via `LatencyCalculator` (publishing max output latency to `SharedAudioRing`).
6. Prepare the `GraphExecutor` (computes wavefronts, creates thread pool if needed).
7. Open all unique `SharedAudioRing`s referenced by the slice's `InputNode`, `OutputNode`, `SendNode`, `ReceiveNode`, and `SidechainInputNode` endpoints (falling back to `--audio-shm` for `InputNode`/`OutputNode` when no explicit node `shmName` is set).
8. Enter the zero-allocation audio loop:
   - Read interleaved input blocks in lockstep from all `Input`/`Receive`/`SidechainInput` rings and deinterleave into pre-allocated buffers.
   - Call `executor.processBlock()`.
   - Interleave and publish to all `Output` rings (`writeOutputBlock`) and inter-slice `Send` bridge rings (`writeInputBlock`).

### 8.5 Latency Calculation

`LatencyCalculator` traverses the graph and sums plugin-reported latencies along each path from input to output. The maximum path latency per output is reported. This is used by Phase 9 (PDC) to insert compensating delay nodes.

---

## 9. Real-Time Audio Path Design

### 9.1 The Golden Rule

> **No allocation on the audio thread. Ever.**

This rule exists because:
- `malloc()`/`new` takes a global lock. On a multi-threaded executor, this serializes all threads.
- Heap allocation latency is unbounded — it can trigger OS virtual memory operations.
- On heterogeneous CPUs, efficiency cores run at lower clock speeds. Any allocator stall that's "fine" on a P-core becomes a glitch on an E-core.

### 9.2 How It's Enforced

- **Structural**: All buffers, circular delay lines, and lookup tables are built in `prepare()` (outside the audio loop). The `process*Node()` methods only copy, add, multiply, and index pre-allocated memory.
- **API contract**: `processOutputNode` throws if the output buffer wasn't pre-allocated. Callers must be correct — no silent fallback allocations.
- **Automated CI verification**: `rps-coordinator-tests` overrides global `operator new`/`new[]` with a `ScopedNoAlloc` guard (`tests/AllocationGuard.hpp`) around `GraphExecutor::processBlock()` to verify zero heap allocations across all node types in both serial and parallel execution modes.

### 9.3 64-Bit Summing & Multi-Edge Fan-In

Both `MixerNode` and **implicit multi-edge fan-in on any audio input port** accumulate in `double` (64-bit) and output as `float` (32-bit), preventing floating-point precision loss when summing parallel chains or many inputs:
- Any audio input port (`Output`, `Plugin`, `Gain`, `Delay`, `ChannelRouter`, `Downmix`, `Mixer`) may accept multiple incoming edges from distinct `(sourceNodeId, sourcePort)` sources (only exact duplicate `(src:p → dst:p)` edges are rejected).
- `GraphExecutor::prepare()` keeps single-wire ports on a zero-copy direct pointer fast path (`sources.size() == 1`) and pre-allocates a per-port `sumBuffer` only when `sources.size() >= 2`, summing all incoming buffers in a single 64-bit pass with zero RT heap allocations.
- `PdcInserter` automatically aligns asymmetric parallel fan-in branches (both intra-slice and cross-slice) and extends existing `__pdc_*` nodes in place during multi-output alignment so parallel signals always sum phase-accurately.

---

## 10. Parallel Execution & CPU Topology

### 10.1 Wavefront Parallelism

Traditional DAW audio engines process plugins serially. If a graph has 8 independent effect chains merging at a mixer, a serial engine wastes 7/8 of available CPU time.

RPS computes **wavefronts** — groups of nodes at the same topological depth — and dispatches each wavefront to a thread pool. This is the most impactful optimization for multi-core utilization:

| Graph Shape | Serial Usage | Parallel Usage |
|-------------|-------------|----------------|
| 2 parallel chains | 50% | ~100% |
| 8 parallel chains | 12.5% | ~100% |
| Pure serial chain | 100% | 100% (serial fallback, zero overhead) |

### 10.2 Thread Pool Design

The thread pool uses a **generation-counter pattern** instead of `std::barrier`:

1. Workers loop: wait on `m_startCV` for `m_generation > localGen`.
2. Under `m_poolMutex`, the main thread resets the task index and finished-worker count, stores wavefront info, and increments the generation; it then notifies all workers.
3. Workers and main thread both grab tasks via `m_nextTask.fetch_add()`.
4. Every worker increments `m_finishedWorkers` under `m_poolMutex` after leaving its task loop, including workers that claimed no task. The last worker signals `m_doneCV`.
5. Main thread waits on `m_doneCV` until every worker has acknowledged the generation, then advances to the next wavefront. The count and wait predicate share a mutex, preventing missed wakeups. Waiting for workers to leave the loop also prevents reuse of wave state or block buffers while the preceding generation still accesses them.

This pattern was chosen over `std::barrier` because:
- It allows the main thread to participate in work-stealing (no idle core).
- Single-node wavefronts bypass the pool entirely (zero overhead for serial sections).
- No unnecessary wake-ups — workers only wake when there's actual work.

### 10.3 CPU Topology Awareness

Modern CPUs have heterogeneous cores. The `CpuTopology` module (`rps-core`) provides cross-platform discovery, thread affinity, and priority management:

| Platform | Discovery API | P/E Classification | Thread Affinity | Audio Priority |
|----------|--------------|---------------------|-----------------|----------------|
| **Windows** | `GetSystemCpuSetInformation()` | `EfficiencyClass` field | `SetThreadAffinityMask` | MMCSS `Pro Audio` |
| **macOS** | `sysctl("hw.nperflevels")` | Perf-level count | No-op (uses QoS instead) | `QOS_CLASS_USER_INTERACTIVE` |
| **Linux** | `/sys/devices/system/cpu/cpuN/cpufreq/cpuinfo_max_freq` | 90% threshold heuristic | `pthread_setaffinity_np` | `SCHED_FIFO` priority 80 |
| **Other** | `hardware_concurrency()` | All Unknown | No-op | No-op |

Integration with the audio engine:
- **`GraphExecutor::prepare()`** discovers the topology and uses P-core count (minus 1 for the main thread) to size the thread pool on hybrid CPUs. Falls back to `min(hw/2, 8)` on homogeneous systems.
- **`GraphExecutor::workerLoop()`** pins each worker thread to P-cores and sets real-time priority at startup.
- **Thread pool sizing**: On a 8P+8E Intel CPU, the pool gets 7 workers — all pinned to P-cores, leaving E-cores for background work and the OS.

---

## 11. Multi-Process Slicing & Coordination

### 11.1 Why Slice?

A single `rps-pluginhost` process can host an entire subgraph (`Performance` strategy). When stronger fault isolation or explicit process boundaries are required, RPS splits a graph across multiple worker processes:

| Strategy | Behavior |
|----------|----------|
| **`Performance`** | Entire graph runs in a single crash-isolated `rps-pluginhost` process (minimal IPC hops). |
| **`Default`** | Groups `PluginNode`s by their `sliceHint` (defaulting to a shared main slice when unset). |
| **`CrashIsolation`** | Places every `PluginNode` in its own dedicated `rps-pluginhost` process. |

### 11.2 Architecture

The **Coordinator** library (linked into `rps-server`) orchestrates slicing end-to-end:

1. Client submits a complete graph via gRPC (`CreateGraph`, `AddNode`, `ConnectNodes`, `ActivateGraph`).
2. `GraphSlicer` partitions nodes in deterministic topological order, placing non-plugin nodes to keep the resulting slice graph strictly acyclic, and inserts `SendNode`/`ReceiveNode` pairs at cross-slice edges with compact, activation-scoped SHM names (staying within POSIX `sem_open` name limits). Cyclic user `sliceHint` assignments are detected via `SliceResult::hasSliceCycle()` and rejected before spawning workers.
3. `Coordinator` creates one external I/O `SharedAudioRing` (stamped onto `InputNode`s and `OutputNode`s across slices) plus one unidirectional `SharedAudioRing` per inter-slice `ShmBridge`.
4. Each subgraph becomes a `ProcessSlice` — a spawned `rps-pluginhost --graph-file ... --slice-id ...` worker process whose `stderr` is drained into `spdlog` and a bounded diagnostic buffer.
5. `RpsServiceImpl::StreamAudio` writes external input blocks to the external ring's input half and reads processed output blocks from its output half transparently for both single-slice and multi-slice graphs, surfacing per-slice crash diagnostics if any worker exits unexpectedly.

This is transparent to the client — they see a unified graph. Slicing is an internal orchestration concern.

---

## 12. Advanced Graph Engine Capabilities (Phases 8–11)

### 12.1 Plugin Delay Compensation (Phase 9)

Plugins such as linear-phase EQs and look-ahead limiters introduce processing latency. `PdcInserter` runs automatically after plugin latencies are queried (and re-runs whenever a plugin or upstream slice changes latency at runtime):
1. Traverses the validated DAG in deterministic topological order (`computeWavefronts()`).
2. At any multi-input convergence node (e.g. `MixerNode`), splices a zero-allocation circular-buffer `DelayNode` onto every shorter branch so all parallel signals arrive phase-aligned.
3. Aligns multiple independent `OutputNode`s to match the slowest output (`alignOutputs = true`) while leaving `SendNode`s un-equalized so each bridge carries its exact branch latency.
4. **Cross-slice PDC**: Each slice publishes exact cumulative per-endpoint latencies via lock-free generation-stamped `SharedAudioRing::publishLatency()` on its `SendNode` and `OutputNode` rings; downstream slices read `ReceiveNode` bridge latencies before preparing their PDC plan.
5. **Runtime latency-change re-compensation**: `Vst3GuiHost` (`kLatencyChanged`) and `ClapGuiHost` (`clap_host_latency::changed()`), plus live polling of plugin and upstream bridge latencies, trigger off-RT PDC recomputation and atomic block-boundary hot-swap with a 64-sample linear crossfade.
6. **Live graph telemetry & preview**: `GraphWorkerMain` snapshots per-node own/cumulative latencies, inserted `__pdc_*` delay mappings, and endpoint latencies off the RT thread and serves them via `GetSliceMetricsCommand`. `Coordinator::getGraphTelemetry()` aggregates live slice metrics (with slice PIDs and SHM bridge latencies) for active graphs, or computes non-mutating `GraphSlicer` + `PdcInserter` previews for inactive graphs, exposed over gRPC via `ListGraphs` and the enriched `GetGraphDetail` response (and visualized in the PySide6 `rps_client_gui` workbench).
7. `GraphExecutor` also implements speaker-layout-aware ITU-R BS.775-3 downmix matrices (`processDownmixNode`) with 64-bit accumulation.

### 12.2 Control Plane, Per-Node GUI & Session Persistence (Phases 10 & 11D)

Each `ProcessSlice` attaches a bidirectional `StdioPipeConnection` control channel (`--control-pipe`, using `node_id` and `request_id` routing in `host.proto`) alongside the shared-memory audio data plane:
- **Thread separation**: `GraphWorkerMain` runs the real-time audio loop on a dedicated P-core thread while keeping the main thread (pinned to E-cores) available for control commands and native SDL3/plugin GUI event loops.
- **Per-node RPCs**: `OpenGraphNodeGui`, `CloseGraphNodeGui`, `SetGraphNodeGuiAlwaysOnTop`, `SetNodeBypass`, `SetNodeDelta`, `SetNodeDelay`, `SetNodeMixerGains`, `GetGraphNodeState`, `SetGraphNodeState`, `LoadGraphNodePreset`, `GetGraphNodeParameters`, and `GetGraphNodePresets` route transparently to the slice owning `node_id` across both single-slice and multi-slice graphs. `CreateChainRequest` also accepts an optional `auto_activate` flag (defaults to `true` when omitted) so clients can create an inactive linear chain before activating.
- **Latency-Compensated Live Node Bypass & Session-Only Delta Monitoring**: `GraphNode::bypassed` (persisted in graph JSON and synced with `GainNodeConfig::bypass`) is supported on 1-in/1-out equal-channel processing nodes (`Plugin`, `Gain`, user `Delay`, and `ChannelRouter`, excluding synthetic `__pdc_*` nodes). `GraphNode::delta` (strictly session-only, never serialized to JSON) is supported on equal-channel `PluginNode`s and is mutually exclusive with Bypass. `GraphExecutor::prepare()` pre-allocates per-node `BypassState` structures (atomic `targetBypassed` and `targetDelta`, pre-allocated `latencySamples`-sized circular dry delay rings for `PluginNode`s, dry scratch, and silence flush buffers). Toggling bypass (`SetNodeBypass`) or delta (`SetNodeDelta` → `out = wet − dry_delayed`) flips atomics directly on the owning slice with **zero graph swap, zero heap allocation, and a 64-sample linear crossfade**, keeping dry delay rings phase-locked with parallel PDC branches and synchronizing two-way between the Workbench UI, `SliceNodeMetric.{bypassed,delta}`, and open native SDL3 plugin toolbars (`SdlWindow::setBypassState` / `setDeltaState`).
- **Slice Health Monitoring & Crash Auto-Restart**: `ProcessSlice` detects unexpected child exits via its stderr drainer thread (strictly suppressed on intentional `terminate()`) and notifies a dedicated `Coordinator` watchdog thread. Clients subscribe to real-time `SliceCrashed`, `SliceRestarting`, `SliceRestarted`, `SliceFailedPermanently`, and `GraphDeactivated` events via `WatchGraphEvents`, can trigger manual restarts via `RestartGraphSlice`, and can opt into automatic exponential-backoff crash recovery (`SliceRecoveryPolicy` via `ActivateGraphRequest.auto_restart_on_crash` / `max_restarts`, default `false`). Restarts preserve untouched sibling slices, respect SPSC ring ownership, restore cached plugin state blobs plus live bypass/delta flags, and cap crash loops cleanly.
- **Session persistence**: `SaveGraph` / `LoadGraph` serialize a portable JSON envelope containing graph metadata, strategy, full topology (preserving edge IDs), node/bypass/PDC configs (excluding session-only `delta`), and base64-encoded opaque plugin state blobs queried live from active worker slices.

### 12.3 Live Graph Topology Editing (Single-Slice & Multi-Slice)

Active graphs can be edited live across **all** slicing strategies (`Performance`, `Default`, and `CrashIsolation`) without deactivating audio, losing untouched plugin states, or closing unrelated open plugin GUIs:

- **Validation Modes (`Graph::validate(ValidationMode)`)**: `ValidationMode::Strict` (default for offline validation) requires every non-source input port to be wired; `ValidationMode::Live` permits dormant/unwired nodes while still rejecting cycles, invalid ports, exact duplicate edges, and channel mismatches (distinct sources may fan in to sum on the same input port); `ValidationMode::LiveSlice` permits dormant isolated plugin worker slices with zero I/O endpoints until wired.
- **Granular & Compound Mutations**: `AddNode`, `RemoveNode` (with optional `heal_bypass` to bridge pass-through wires atomically), `ConnectNodes` (with optional `replace_existing` for one-step wire re-patching), `DisconnectNodes`, `InsertNodeOnEdge` (atomic inline wire splice `A → node → B`), `SetNodeGain`, and `SwapGraphLive` all work seamlessly on both inactive and active graphs, serialized per-graph via a dedicated `mutationMutex`.
- **Multi-Slice Live Orchestration (`GraphSlicer` + `Coordinator::swapActiveGraph`)**:
  1. `GraphSlicer` assigns deterministic stable slice ownership keys (`"main"`, `"plugin:<id>"` / `"io"`, `"hint:<h>"`), co-locates disconnected `OutputNode`s with `InputNode` so silent output blocks keep clocking cleanly, reuses unchanged logical `ShmBridge` segments across live edits, and allocates monotonic generation-safe names for new bridges within macOS's 31-character `PSEMNAMLEN` limit.
  2. Newly added slices are pre-launched off-RT (as dormant plugin-preloading workers if taking over external I/O) and new bridge rings are pre-allocated before touching running workers — rolling back cleanly on any validation, slicing, or plugin load error.
  3. **SPSC External I/O Handoff**: Whenever `InputNode` or `OutputNode` ownership shifts between slices (including mutual `Input ↔ Output` swaps), the departing owner detaches or terminates off `ioShmName` strictly before the new owner attaches.
  4. Remaining modified slices receive `SwapGraphCommand` concurrently; the RT audio thread checks `hasPendingPlan` in both read and write wait loops to prevent cross-slice bridge deadlocks, swaps atomically at a block boundary with a 64-sample linear crossfade, and closes unreferenced retired bridge rings once `swapGeneration` catches up.
- **Main-Thread Safe GUI Swaps**: While a native plugin GUI event loop blocks a worker's main thread, `GraphWorkerMain` marshals surviving-node swaps onto the main thread via `SdlWindow::postMainThreadTask()` (COM STA / Cocoa / X11 safe). If a live edit removes or replaces the node whose GUI is currently open, the worker calls `requestClose()`, awaits `destroyGui()` on the main thread, and executes the deferred swap afterward with zero use-after-free.

---

## Appendix A: Technology Stack

| Component | Technology | Version |
|-----------|-----------|---------|
| Language | C++ | 23 |
| Build system | CMake | 3.22+ (3.22.4+ on macOS) |
| Package manager | vcpkg | Manifest mode |
| IPC (scanner) | Boost.Interprocess | 1.90 |
| IPC (host) | stdin/stdout pipes | — |
| IPC (audio) | Shared memory (SPSC ring) | Custom |
| Control plane | gRPC + Protobuf | Latest via vcpkg |
| Database | SQLite3 | WAL mode |
| Logging | spdlog | Env-var controlled |
| GUI framework | SDL3 + Dear ImGui | Latest |
| Process management | Boost.Process | 1.90 |
| JSON parsing | Boost.JSON | 1.90 |
| CLI parsing | Boost.Program_options | 1.90 |

## Appendix B: Platform-Specific Notes

### Build and validation

- CMake 3.22+ discovers Boost through its config package; the declared `3.22...3.25` range enables policy behavior through 3.25 when available. macOS requires CMake 3.22.4+ for AppleClang C++23 flag support. Objective-C++ is enabled only on macOS; both C++ and Objective-C++ require C++23 without compiler extensions.
- Windows x64 builds use MSVC with `x64-windows-static`, or clang-cl with the x64-only `x64-windows-static-clang` overlay. Windows ARM64 uses `arm64-windows-static` with a matching developer environment. Compiler-driver syntax and target ABI are checked separately.
- macOS ARM64/Intel use `arm64-osx-release`/`x64-osx-release`; Linux x64/ARM64 use `x64-linux`/`arm64-linux`. Linux requires native X11 development libraries for plugin embedding, plus the SDL3 Wayland, IBus, and ALSA prerequisites described in the README. Autotools-based dependencies also require Autoconf Archive and libltdl development files.
- Clang warning suppressions for VST3 SDK headers are enabled only when the compiler supports the corresponding diagnostic, using capability checks in CMake and `__has_warning` for source pragmas.
- The coordinator suite is built by default and registered with CTest. `RPS_BUILD_COORDINATOR_TESTS=OFF` omits its executable and registration; no external test framework is required.
- Server builds refresh required scanner/host companions even without a server relink. Copies to example directories and optional Rosetta companion copies remain best-effort.
- VST2 remains an opt-in scanner feature. Its proprietary SDK must stay outside the source checkout and is supplied through `RPS_VST2_SDK_PATH`.

### Windows
- **SEH wrapping** for all plugin code boundaries (load, setup, process, teardown).
- **Job Objects** with `JOB_OBJECT_UILIMIT_HANDLES` to suppress plugin `MessageBox()` calls.
- **AVRT Pro Audio** thread priority for real-time audio (`AvSetMmThreadCharacteristicsW`).
- **Named kernel sections** (`windows_shared_memory`) for shared memory — no filesystem backing.
- **`TerminateProcess`** instead of `_exit()` to skip `DLL_PROCESS_DETACH` hangs.

### macOS
- **QoS hints** instead of direct core affinity (macOS doesn't support hard pinning).
- **`THREAD_AFFINITY_POLICY`** as a scheduler hint, not a hard constraint.
- **`sysctl`** for core topology discovery (`hw.perflevel0.physicalcpu`, etc.).
- **POSIX shared memory** (`/dev/shm`) via `boost::interprocess::shared_memory_object`.
- AU and VST2 formats via CoreAudio and dynamic library loading.

### Linux
- **`pthread_setaffinity_np`** for hard core pinning.
- **`/sys/devices/system/cpu/`** for CPU topology discovery.
- **POSIX shared memory** and semaphores for audio transport.
- LV2 and LADSPA format support via native APIs.
- `_exit(0)` for fast scanner process termination.

### Distribution boundary

A binary distribution keeps the server, standalone scanner frontend, isolated
scanner, unified plugin host, VST scanner replacement, and C++ example client together.
Worker executables remain independent processes and are located beside their callers.
Apple Silicon distributions add separate Intel scanner/host executables for Rosetta.

Packages contain executable payloads, required non-system runtimes, license notices,
and a build manifest. They exclude proprietary SDK sources and headers. macOS
hardened-runtime signatures grant the library-validation exception specifically to
plugin-loading workers, preserving the process boundary around third-party code.
Windows installers select the native payload and install per-user; packaging does
not change IPC protocols, graph execution, or real-time audio behavior.

Linux package manifests include the build distribution/version as `build_os`.
Bundling C++ runtimes preserves the package's dependency closure while native
system-library compatibility follows the recorded build baseline.
