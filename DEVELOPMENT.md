# RPS Developer Guide

Welcome to the **RPS** project! This guide covers the implementation details, design choices, and internal workings of both major domains — plugin scanning and the audio engine — serving as an onboarding manual for new developers. For the high-level system design and rationale, see [ARCHITECTURE.md](ARCHITECTURE.md).

---

## 1. Core Architecture

RPS is a cross-platform audio infrastructure system with a strict **multi-process architecture**. Audio plugins are dynamically loaded libraries (`.dll`, `.so`, `.dylib`) that execute arbitrary, third-party C/C++ code. They crash, hang, deadlock, and corrupt memory. RPS isolates all plugin code in disposable worker processes so that failures never propagate to the server or other plugins.

The system has two major domains:

### Domain A: Plugin Scanning

1. **`rps-engine`** (The Core Scan Library)
   - A reusable static library (`libs/rps-engine/`) containing all scan orchestration logic: plugin discovery, process pool management, watchdog timers, retry logic, incremental caching, and SQLite persistence.
   - Exposes `ScanEngine::runScan(ScanConfig, ScanObserver*)` — a single entry point for any consumer.

2. **`rps-server`** (The gRPC Server)
   - A long-lived daemon that exposes both scanning and audio engine functionality via a gRPC streaming API.
   - Implements `GrpcScanObserver` to serialize scan events into protobuf messages streamed to clients.
   - Manages `GuiSessionManager` for plugin hosting and graph coordination.
   - Logs to console and file via `spdlog`.
   - Can be driven from any language (Python, C++, Java, etc.).

3. **`rps-standalone`** (Standalone CLI)
   - A thin CLI wrapper (~100 lines) around `rps-engine`. No server needed.

4. **`vstscannermaster`** (VST3 Scanner Master)
   - Drop-in replacement for Steinberg's `vstscannermaster.exe`.
   - Accepts the same CLI arguments (`-prefPath`, `-licenceLevel`, `-hostName`, `-progress`, `-rescan`, `-timeout`).
   - Uses `rps-engine` for crash-isolated VST3 scanning, then reads the SQLite DB and writes Steinberg-compatible XML cache files (`vst3plugins.xml`, `vst3blocklist.xml`, `vst3allowlist.xml`).

5. **`rps-pluginscanner`** (The Scanner Worker)
   - A disposable, isolated process.
   - It connects to the engine via IPC (Boost.Interprocess message queues with Protobuf serialization), receives a `ScanCommand`, and loads a single target plugin into its own memory space.
   - It extracts the necessary metadata (name, parameters, inputs/outputs) and reports it back via `ScanProgressEvent` and `ScanResultEvent` messages.

### Domain B: Audio Engine & Plugin Hosting

6. **`rps-pluginhost`** (The Plugin Host Worker)
   - An isolated process that loads and hosts plugins. Operates in two modes:
   - **Single-plugin GUI mode** (`rps-pluginhost --format vst3|clap`): Loads a plugin, creates an SDL3 window, embeds the plugin's native editor with an ImGui preset sidebar. Communicates via Protobuf over stdin/stdout pipes.
   - **Graph mode**: Hosts multiple plugins in an arbitrary DAG-based audio processing graph with wavefront-parallel execution. Communicates via shared memory (`SharedAudioRing`).

7. **`rps-coordinator`** (Graph Audio Engine Core)
   - `libs/rps-coordinator/`: The graph model (`Graph`, `Node`, `Edge`), parallel wavefront executor (`GraphExecutor`), and graph worker main loop (`GraphWorkerMain`).
   - Supports 10 node types: Input, Output, Plugin, Mixer, Gain, ChannelRouter, Downmix, Send, Receive, SidechainInput.
   - `GraphExecutor`: Computes wavefronts (nodes grouped by topological depth) and dispatches them in parallel using a generation-counter thread pool. Zero allocations on the audio thread.
   - `CpuTopology` (in `rps-core`): Cross-platform CPU topology discovery (P-cores / E-cores), thread affinity pinning, and real-time priority (MMCSS on Windows, QoS on macOS, SCHED_FIFO on Linux).

8. **`rps-audio`** (Shared Memory Audio Transport)
   - `libs/rps-audio/`: SPSC lock-free ring buffer over shared memory with OS-level signaling (Windows events / POSIX semaphores).

---

## 2. Technology Stack & Constraints

We adhere to a set of strict constraints to ensure maximum compatibility, adoption, and reliability in the audio industry:

- **Language**: Strictly **Modern C++23**. (C++ is the undisputed standard in audio programming).
- **Build System**: **CMake** (v3.22+; v3.22.4+ on macOS).
- **Compilers**: The project must build cleanly with **Clang**, **GCC**, and **MSVC**.
- **Allowed Dependencies**:
  - The C++ Standard Template Library (STL).
  - **Boost 1.90** (specifically `Boost.Process`, `Boost.Interprocess`, `Boost.JSON` (scanner only, for VST3 moduleinfo.json parsing), `Boost.Program_options`, `Boost.Filesystem`, `Boost.UUID`).
  - **SQLite3** (for the final output database).
  - **gRPC / Protobuf** (for the `rps-server` API layer).
  - **spdlog** (structured logging across all processes — server, scanner, pluginhost — controlled via environment variables).
  - Plugin SDK Headers (VST3, CLAP, LV2, AU, AAX, and optionally VST2.4).
  - **SDL3** (for plugin GUI hosting windows).
  - **Dear ImGui** (for the preset browser sidebar UI).
  - No other third-party frameworks (e.g., JUCE, nlohmann/json) are permitted in the core engine.

### 2.1 Dependency Management

RPS resolves Boost, gRPC, Protobuf, spdlog, SQLite, SDL3, and ImGui through **vcpkg** using static-library triplets. Operating-system libraries and frameworks remain external requirements; Linux GUI/audio prerequisites are listed in the README. Autotools-based dependency builds also require Autoconf Archive and libltdl development files (`libltdl-dev` on Ubuntu/Debian).

- **Windows x64**: MSVC (`cl.exe`) uses `x64-windows-static`; clang-cl uses the `x64-windows-static-clang` overlay triplet. Both use Ninja and static CRT linkage. The custom Clang triplet is x64-only.
- **Windows ARM64**: `arm64-windows-static` requires an ARM64 Visual Studio developer environment.
- **macOS**: Apple Clang uses `arm64-osx-release` or `x64-osx-release`. Only Apple builds enable Objective-C++, with C++23 required for both languages.
- **Linux**: GCC or Clang uses `x64-linux` or `arm64-linux` (static libraries).

Because all dependencies are managed via `vcpkg.json` (Manifest Mode), the CMake configure step will automatically download and build the exact requested versions of Boost (1.90.0) and other libraries before compiling RPS.

Boost is found in CMake config mode, avoiding an unconditional dependency on the CMake 3.30 `CMP0167` policy while retaining the project's CMake 3.22 minimum. The `3.22...3.25` version range preserves policy behavior through CMake 3.25 when available. macOS requires at least 3.22.4, which added AppleClang C++23 flag support. MSVC-style warning and linker options are selected by compiler frontend rather than assuming that every compiler targeting Windows accepts the same command-line syntax.

Clang warning suppressions for VST3 SDK code and headers use `CheckCXXCompilerFlag` to test the positive diagnostic option before enabling its `-Wno-` form. This keeps strict warnings compatible with Clang 18 and newer compilers. Source-level Clang diagnostic pragmas use `__has_warning` before suppressing a warning group.

SQLite consumers use `SQLite3::SQLite3`; configuration supplies an alias on CMake versions older than 4.3. This keeps the 3.22 minimum while avoiding the deprecated target name on newer CMake releases.

The existing `RPS_BUILD_COORDINATOR_TESTS` option defaults to `ON` and builds/registers five CTest suites: `rps-coordinator-tests` (120s timeout), `rps-audio-tests`, `rps-ipc-tests`, `rps-engine-tests`, and `rps-gui-tests` (60s timeout each). Use `ctest --test-dir <build-dir> -C Release --output-on-failure --no-tests=error`; disable the option to omit all test executables and registrations. Export compile commands when configuring Ninja builds for clang-tidy checks.

Parallel wave completion uses a worker count guarded by the same mutex as the completion wait. Every worker acknowledges each generation after leaving its task loop, including workers that claimed no task. This prevents missed notifications and reuse of state while workers still access the preceding wave. The regression suite exercises consecutive 8/8/4/4-node waves over changing input blocks with 1, 2, and 8 workers. The runner flushes a `[RUN]` line before each test so timeout logs identify the active test.

### 2.2 Optional: VST2.4 SDK

VST2 scanning is gated behind a **compile-time CMake option** (`RPS_ENABLE_VST2`, default OFF) because the VST2.4 SDK is proprietary and cannot be redistributed.

Keep the proprietary SDK outside the source checkout and pass its location through `RPS_VST2_SDK_PATH`. The key header is `pluginterfaces/vst2.x/aeffect.h`. The legacy default search location is retained for compatibility, but the SDK must not be distributed with the project.

```bash
# Enable VST2 with custom SDK path:
cmake -G Ninja -DRPS_ENABLE_VST2=ON -DRPS_VST2_SDK_PATH=/path/to/vstsdk2.4 -B build
```

When OFF, no VST2 code is compiled or linked. The compile definition `RPS_VST2_ENABLED` controls `#ifdef` guards in `Vst2Scanner.hpp`, `Vst2Scanner.cpp`, and `main.cpp`.

At runtime, VST2 is **excluded from `--formats all`** via the `isExplicitOnly()` trait. Users must explicitly pass `--formats vst2` to scan VST2 plugins. This prevents accidentally scanning thousands of unrelated `.dll` files in legacy VST2 directories.

---

## 3. Current Implementation Status (Phases 1-7)

We have successfully completed **Phase 1 (IPC Foundation)**, **Phase 2 (Process Pool & Orchestration)**, **Phase 3 (Format Scanners)**, **Phase 4 (Incremental Scanning & Database Optimization)**, **Phase 5 (AAX Scanner & Robustness)**, **Phase 6 (gRPC Server & Python TUI Client)**, and **Phase 7 (Shared Memory Audio Processing)**. The full stack — from IPC to gRPC streaming to a rich Python TUI with audio processing — is working end-to-end and tested against thousands of real-world plugins.

### 3.1 Project Structure

#### Libraries
- `libs/rps-core/`: Format traits, registry, filesystem discovery logic, shared database path resolution (`AppPaths.hpp/.cpp`: `--db` > `RPS_DB_PATH` > platform user data dir), pure-C++ cross-platform AudioUnit metadata utilities (`AuMetadataUtils.hpp`: MacRoman-safe FourCC parsing with numeric/hex fallbacks, version & category mapping, scoped parameter naming), logging (`initLogging`), and CPU topology discovery (`CpuTopology.hpp/.cpp`).
- `libs/rps-ipc/`: Shared IPC transport layer (engine ↔ scanner/host). Provides two transport implementations:
  - `Connection.hpp/.cpp` (`MessageQueueConnection`): Boost.Interprocess message queues with Protobuf serialization. Used by the scanner path.
  - `StdioPipeConnection.hpp/.cpp`: Length-prefixed Protobuf over stdin/stdout pipes. Used by the pluginhost path.
  - `Messages.hpp`: Shared C++ data structs (`ScanResult`, `ParameterInfo`) used internally by the engine.
- `libs/rps-engine/`: **The reusable scan engine library** (namespace `rps::engine`). Contains all orchestration logic extracted from the original CLI app:
  - `ScanEngine.hpp/.cpp`: Top-level `ScanEngine` class with `runScan(ScanConfig, ScanObserver*)`. Thread-safe (one scan at a time).
  - `ScanConfig`: Struct encapsulating all scan parameters (formats, mode, jobs, timeout, etc.).
  - `ProcessPool.hpp/.cpp`: Worker process lifecycle, IPC message loop, retry logic, watchdog.
  - `ScanObserver.hpp`: Abstract observer interface for scan progress events.
  - `ConsoleScanObserver.hpp/.cpp`: Console-based observer for CLI use.
  - `db/DatabaseManager.hpp/.cpp`: SQLite database layer — schema (including per-file and per-class/component `latency_samples` / `latency_sample_rate` on `plugins`, `vst3_classes`, `clap_plugins`, and `au_plugins`), upserts (preserving known per-UID latencies across metadata rescans), runtime latency updates, per-class/component latency-probe target queries, incremental cache, skipped/blocked management.
- `libs/rps-gui/`: **Shared GUI hosting library** used by both plugin host processes:
  - `IPluginGuiHost.hpp`: Abstract interface for format-specific GUI hosts (open, event loop, main-thread task posting, params, state, presets, audio processing).
  - `SdlWindow.hpp/.cpp` & `ToolbarLayout.hpp`: SDL3 window management with Dear ImGui integration. Implements the collapsible preset browser sidebar (search filter, multi-column sortable table), "Stationary Content" window expansion pattern, 4-tier responsive single-row toolbar (`Full`/`Compact`/`IconOnly`/`Overflow`) with procedural `ImDrawList` vector symbols and airspace-safe floating tooltips/popups (`ImGuiViewportFlags_NoAutoMerge`), thread-safe `postMainThreadTask()` marshaling for live graph swaps while GUIs are open, and child HWND positioning to solve the Windows Airspace Problem.
  - `GuiWorkerMain.hpp/.cpp`: Common IPC event loop for host worker processes. Spawns a dedicated real-time audio thread (AVRT Pro Audio priority on Windows) when `--audio-shm` is present.
- `libs/rps-audio/`: **Shared memory audio transport library**:
  - `SharedAudioRing.hpp/.cpp`: SPSC (Single Producer, Single Consumer) lock-free ring buffer over shared memory. Uses `boost::interprocess::windows_shared_memory` on Windows (pagefile-backed named kernel sections) and `boost::interprocess::shared_memory_object` on POSIX. Header contains audio format config, cache-line-aligned atomic positions, and extension points for future DAW features (sidechain, sends, transport state). OS-level signaling (Windows events / POSIX semaphores) for efficient wake-ups.
- `libs/rps-coordinator/`: **Graph-based audio engine**:
  - `Graph.hpp/.cpp`: Graph model with typed nodes, edges, ports, channel layouts, topological sort, wavefront computation, and multi-mode validation (`ValidationMode::Strict`, `Live`, `LiveSlice`) supporting dormant/unwired nodes during live editing.
  - `GraphExecutor.hpp/.cpp`: Parallel wavefront executor with generation-counter thread pool. Zero-allocation hot path via pre-computed O(1) buffer lookups.
  - `Coordinator.hpp/.cpp`, `GraphSlicer.hpp/.cpp`, & `ProcessSlice.hpp/.cpp`: Graph lifecycle manager, deterministic multi-process slicer with stable slice keys and bridge SHM reuse, and per-slice protobuf control plane with unexpected-exit crash detection. Supports `Performance`, `Default` (`sliceHint`-grouped), and `CrashIsolation` (one process per `PluginNode`) strategies, rejecting cyclic slice assignments before spawn. Supports full live topology & DSP editing (`addNode`, `removeNode(healBypass)`, `connectNodes(replaceExisting)`, `disconnectNodes`, `insertNodeOnEdge`, `setNodeBypass`, `setNodeDelta`, `setNodeDelay`, `setNodeMixerGains`, `swapActiveGraph`) across single-slice and multi-slice active graphs, plus slice health streaming (`subscribeGraphEvents`), manual slice restart (`restartSlice`), and opt-in exponential-backoff crash auto-restart (`SliceRecoveryPolicy`) with cached plugin state restoration.
  - `GraphWorkerMain.hpp/.cpp`: Graph mode entry point for `rps-pluginhost`. Loads plugins with SEH protection, runs `PdcInserter` for automatic parallel-branch delay compensation, runs the zero-allocation multi-endpoint audio loop on a dedicated P-core RT thread (with atomic block-boundary crossfaded live swaps, dormant slice idling, deadlock-free read/write wait loops, and retired ring handle cleanup), and marshals live swaps onto the E-core main thread when native plugin GUIs are open.
  - `LatencyCalculator.hpp/.cpp` & `PdcInserter.hpp/.cpp`: Per-output cumulative latency tracking and automatic circular-buffer `DelayNode` insertion for phase-aligned mixing.

#### Applications
- `apps/rps-standalone/`: Standalone CLI wrapper. A thin `main.cpp` (~100 lines) that parses CLI args into `ScanConfig` and calls `ScanEngine::runScan()`.
- `apps/rps-pluginscanner/`: The worker application. Loads the plugin natively. Supports `--probe-latency`, `--latency-sample-rate`, and `--plugin-uid` for crash-isolated 48 kHz latency probing on VST3, CLAP, and macOS AU plugins (including individual sub-plugins/components inside multi-plugin bundles).
  - `src/scanners/Vst3Scanner.cpp`: VST3 scanning via `moduleinfo.json` or native COM/module loading, plus 48 kHz `IAudioProcessor` latency probing targeting a specific class CID (`pluginUid`) when provided.
  - `src/scanners/ClapScanner.cpp`: CLAP scanning via the CLAP C API (capturing all descriptors in multi-plugin `.clap` bundles into `clap_p{i}_*` extraData), plus 48 kHz `CLAP_EXT_LATENCY` probing targeting a specific `desc->id` (`pluginUid`).
  - `src/scanners/AuScanner.mm`: macOS AudioUnit scanner supporting multi-component `.component` bundles and AUv3 `.appex` extensions, MacRoman-safe & numeric/hex FourCC parsing (`AuMetadataUtils.hpp`), dynamic in-process `AudioComponentRegister()` for unregistered paths, `SupportedNumChannels` I/O fallback, exhaustive Global/Input/Output bus parameter extraction, and 48 kHz `kAudioUnitProperty_Latency` probing (`probeLatency`).
  - `src/scanners/Vst2Scanner.cpp`: VST2 scanning (compile-time opt-in).
  - `src/scanners/AaxScanner.cpp`: AAX scanning via Pro Tools cache file parsing.
- `apps/rps-server/`: **gRPC server** exposing the scan engine and GUI hosting to any language.
  - `src/RpsServiceImpl.cpp`: Implements the `RpsService` gRPC service (StartScan, StopScan, GetStatus, Shutdown, OpenPluginGui, ClosePluginGui, ListPlugins, GetPluginState, SetPluginState, LoadPreset, plus Graph RPCs), including deduplicated runtime persistence of latencies observed from Single-Plugin Host (`AudioReady`) and active Graphs (`GetGraphDetail`).
  - `src/GrpcScanObserver.cpp`: Implements `ScanObserver`, serializes events into protobuf `ScanEvent` messages and writes them to a `grpc::ServerWriter`.
  - `src/GuiSessionManager.cpp`: Manages active plugin GUI sessions. Spawns `rps-pluginhost` with the selected format and stdin/stdout pipes, establishes IPC via `StdioPipeConnection`, creates shared memory audio ring buffers when audio is requested, and relays events (including `AudioReady`) between the gRPC stream and the host worker.
  - Uses `spdlog` for dual-sink logging (stdout + file).

- `apps/rps-pluginhost/`: **Unified VST3/CLAP host worker** process.
  - `src/vst3/Vst3GuiHost.cpp`: Implements `IPluginGuiHost` for VST3 plugins. Handles COM module loading, `IComponent`/`IEditController` setup, `IPlugView` embedding in the SDL3 window, parameter discovery, preset discovery (via `IUnitInfo` and `.vstpreset` file scanning), preset loading, and **audio processing** (multi-bus negotiation with sidechain support via `activateBus`/`setBusArrangements`, de-interleaving/re-interleaving, `IAudioProcessor` calls with proper `ProcessContext` transport state, `ParameterChanges`, and `ConnectionProxy` message forwarding between component and controller for FabFilter-style real-time metering).
  - `src/clap/ClapGuiHost.cpp`: Implements `IPluginGuiHost` for CLAP plugins. Handles CLAP plugin loading, GUI embedding, parameter discovery, preset discovery/loading via the CLAP preset-load extension, host extension stubs (`clap.params`, `clap.latency`, `clap.state`) to prevent crashes in plugins that cache extension pointers, and **audio processing** (multi-port audio with sidechain support, activation, processing via `clap_plugin.process()`).

#### Proto
- `proto/rps.proto`: gRPC service and message definitions. `ScanEvent` is a `oneof` union mirroring all `ScanObserver` callbacks 1:1. `PluginEvent` is a `oneof` union for GUI hosting events (gui_opened, gui_closed, parameter_list, parameter_updates, preset_list, preset_loaded, audio_ready, gui_error). `OpenPluginGuiRequest` includes optional audio parameters (`enable_audio`, `sample_rate`, `block_size`, `num_channels`). `StreamAudio` is a bidirectional streaming RPC that proxies `AudioInputBlock`/`AudioOutputBlock` messages through the server’s shared memory ring for network-transparent audio processing.

#### Example Clients
- `examples/python/rps_client/`: Rich terminal TUI/CLI client (`scan`, `status`, `shutdown`, `pluginhost`, `save-state`, `load-state`, `chain`).
- `examples/python/rps_client_gui/`: PySide6 visual developer GUI workbench with interactive `QGraphicsScene` node graph, live latency/PDC/slice overlays (backed by `GetSliceMetricsCommand`, `Coordinator::getGraphTelemetry()`, `ListGraphs`, and enriched `GetGraphDetail`), single-plugin host, and scanner UI.
- `examples/python/`: Python TUI client using `rich` for per-worker progress bars. Features an interactive `open-gui` command with an `InquirerPy` fuzzy plugin selector (arrow keys, Page-Up/Down for 20-entry jumps, cursor position memory between sessions). Supports audio processing via `open-gui --audio` with two paths: `send-audio <file.wav>` (local shared memory) and `send-audio-grpc <file.wav>` (bidirectional gRPC streaming). Real-time audio device playback via `--audio-device sdl3` with four commands: `play-audio` / `play-audio-looped` (shared memory path, minimal latency) and `play-audio-grpc` / `play-audio-looped-grpc` (gRPC path, network-transparent — server proxies audio to the shared memory ring and plays through the server's audio device). Spawns/kills `rps-server` as a subprocess.
- `examples/cpp/`: C++ gRPC client with ANSI terminal TUI. Same features as the Python client: auto-spawns server, per-worker progress bars, streaming results.

### 3.2 The IPC Protocol

RPS uses **Protobuf** for all internal IPC serialization. The protocol definitions are split across two `.proto` files:

#### Scanner IPC (`proto/scanner.proto`)
Used between the scan engine (`ProcessPool`) and `rps-pluginscanner`:
- `ScanCommand`: Sent by Engine → Scanner. Contains the path to the plugin and the target format.
- `ScannerEvent`: Sent by Scanner → Engine. A `oneof` union containing:
  - `ScanResultEvent`: On success — rich DAW-ready metadata: Name, Vendor, Version, UID, Description, URL, Categories, Parameter lists, and an `extra_data` map for format-specific metadata (e.g., AAX variant triad IDs).
  - `ScanProgressEvent`: Percentage and status strings (e.g., "Instantiating Plugin"). Crucial for resetting the engine's watchdog timer.
  - `ScanErrorEvent`: On caught, non-fatal errors. Errors prefixed with `SKIP:` are treated as non-scannable plugins (stored in `plugins_skipped`).

#### Pluginhost IPC (`proto/host.proto`)
Used between `rps-server` and the unified GUI host worker (`rps-pluginhost`):
- `HostCommand`: Commands from server → host (open GUI, close GUI, get params, load preset, save/restore state, etc.).
- `HostEvent`: Events from host → server (GUI opened/closed, parameter updates, preset lists, audio ready, errors).

Protobuf messages are converted to/from internal C++ structs (`rps::ipc::ScanResult`, `rps::ipc::ParameterInfo`) at the IPC boundary. The rest of the codebase (DatabaseManager, ScanObserver, etc.) uses the C++ structs directly.

### 3.3 The IPC Transport Layer
Located in `libs/rps-ipc/`.

RPS uses two transport mechanisms, chosen to best fit each communication pattern:

#### Scanner Path: Boost.Interprocess Message Queues
The scanner path (`ProcessPool` ↔ `rps-pluginscanner`) uses **Boost.Interprocess** `message_queue`:
- Each worker is assigned a unique UUID by the engine at startup. The engine spawns two queues per worker (one for TX, one for RX) named using that UUID.
- The scanner receives this UUID via command-line arguments and connects to the existing queues.
- **Rationale**: Message queues are well-suited for the scanner's crash-prone workflow. Stdout/stderr from the scanner process are captured separately for crash diagnostics, and the MQ transport keeps the IPC channel independent of the process's standard I/O streams.

#### Pluginhost Path: stdin/stdout Pipes
The pluginhost path (`GuiSessionManager` ↔ `rps-pluginhost`) uses **length-prefixed Protobuf over stdin/stdout pipes** (`StdioPipeConnection`):
- Wire format: `[4-byte uint32_t length, little-endian][N-byte serialized protobuf payload]`.
- The server spawns the host process with `boost::process` pipe redirection (`bp::std_in < cmdPipe`, `bp::std_out > evtPipe`).
- **Plugin stdout protection**: At startup, before any plugin code runs, the host process saves the original stdout fd, then redirects stdout → stderr via `_dup2(2, 1)` (Windows) / `dup2(STDERR_FILENO, STDOUT_FILENO)` (POSIX). The saved original stdout fd is used for the IPC pipe. Any plugin stdout output goes harmlessly to stderr/logs.
- OS-native handles are used directly for I/O with reliable timeout support (`PeekNamedPipe`/`ReadFile`/`WriteFile` on Windows, `poll`/`read`/`write` on POSIX).
- **Rationale**: Pipes are simpler, eliminate named shared memory, and enable proper capture of plugin stdout without corrupting the IPC stream. No `--ipc-id` argument is needed.

### 3.4 Crash Isolation, Watchdog Logic, and UI Suppression
The core feature of RPS is fully implemented in `ProcessPool.cpp` and `scanner/main.cpp`:

1. The engine uses `boost::process` to spawn the scanner and passes the IPC UUID (for the scanner path) or uses pipe redirection (for the pluginhost path).
2. **UI Suppression (Windows)**: The engine assigns the scanner child process to a Windows Job Object with `JOB_OBJECT_UILIMIT_HANDLES`. This silently blocks the plugin from creating Win32 `MessageBox` dialogs (which commonly happen during license/mutex failures) that would otherwise block the scanner indefinitely. The scanner itself also calls `SetErrorMode` to suppress OS-level crash dialogs.
3. The engine enters a polling loop. Every time it receives a `ProgressEvent`, it updates a `lastResponseTime` timestamp.
4. If the process dies (e.g., a **Segmentation Fault** / `0xC0000005`), the engine catches it gracefully, logs the exit code, and moves on.
5. If the process is still running but the time since `lastResponseTime` exceeds a defined `--timeout`, the engine assumes the plugin is **hung/deadlocked**, calls `scannerProc.terminate()`, and gracefully moves on.

### 3.5 Scanner Process Lifecycle
After extracting metadata, the scanner process must exit as fast as possible. Plugin DLLs frequently hang during cleanup (`DLL_PROCESS_DETACH` on Windows, `dlclose` callbacks on Linux/macOS). RPS handles this with a two-sided approach:

- **Scanner side**: On Windows, the scanner calls `TerminateProcess(GetCurrentProcess(), 0)` instead of `_exit(0)` to skip `DLL_PROCESS_DETACH` handlers entirely. On other platforms, `_exit(0)` suffices.
- **Engine side**: After receiving the scan result via IPC, the engine immediately calls `terminate()` on the child process (no grace period) and explicitly closes the stderr pipe to unblock the drainer thread. This eliminates any post-scan delay.

### 3.6 Database Performance
SQLite writes are wrapped in explicit `BEGIN TRANSACTION / COMMIT` blocks. Without this, each parameter INSERT is an implicit transaction with its own `fsync` -- a plugin with 2000+ parameters would take 30-50 seconds to persist. With explicit transactions, the same operation completes in under 50ms.

The database uses **WAL (Write-Ahead Logging)** journal mode, enabled at schema initialization. WAL allows concurrent reads while writes are in progress.

### 3.7 Incremental Scanning
RPS supports two scan modes via the `--mode` CLI flag:

- **`incremental`** (default): Loads caches from three tables (`plugins`, `plugins_skipped`, `plugins_blocked`) filtered by the requested formats. For each discovered plugin file, it compares the file's modification time (`last_write_time`) against the cached value. Only plugins that are new or changed are dispatched for scanning. Plugins that no longer exist on disk are automatically pruned from all tables.

- **`full`**: Clears database entries for the requested format(s) only across all tables, then rescans everything. A `--mode full --formats vst2` will clear only VST2 entries, leaving CLAP/VST3 data intact.

All cache loading and stale-entry removal is **format-aware**: scanning `--formats vst3` will never touch AAX or CLAP data in the database. The `format` column in each table enables this isolation.

### 3.8 Skipped & Blocked Plugin Persistence

Plugins that cannot be scanned (e.g., empty VST3 bundles, no loadable binary for the current platform) return a `SKIP:` prefixed error from the scanner. These are stored in the `plugins_skipped` table with their `file_mtime`. On subsequent incremental scans, they are recognized and not dispatched to a worker process — avoiding unnecessary process spawns.

Plugins that exhaust all retry attempts (default: 3) or time out are stored in the `plugins_blocked` table. These are also skipped on subsequent incremental scans. If the plugin file is updated (mtime changes), it is automatically unblocked and re-scanned.

Both tables are cleared when running `--mode full` for the relevant formats.

### 3.9 AAX Scanner

AAX plugins are iLok-protected and cannot be loaded directly. Instead, `AaxScanner` parses Pro Tools' plugin cache files (`*.plugincache.txt`), which are generated by Pro Tools itself during its own plugin scan.

Cache file search paths:
- **Windows**: `C:\Users\Public\Pro Tools\AAXPlugInCache`, `%APPDATA%\Avid\Pro Tools`
- **macOS**: `/Users/Shared/Pro Tools/AAXPluginCache`, `~/Library/Preferences/Avid/Pro Tools`

The cache files use a tab-indented text format containing multiple plugin variants per file (different I/O configs, Native vs DSP, etc.). The scanner:
1. Parses all variants into `AaxPluginVariant` structs.
2. Picks the "best" variant for the main `ScanResult` (Native/PlugInType=3 preferred, stereo preferred).
3. Packs **all** variant data into `ScanResult.extraData` as key-value pairs (e.g., `aax_v0_manufacturer_id`, `aax_v0_product_id_num`, etc.).
4. The engine unpacks `extraData` into the `aax_plugins` table (1:N relationship with `plugins`).

FourCC codes containing non-ASCII bytes (invalid UTF-8) are sanitized to hex representation (e.g., `0xD2C0AAA5`) to keep JSON serialization safe. The numeric IDs are stored separately and are what PTSL (Pro Tools Scripting) needs.

### 3.10 Database Tables

| Table | Purpose |
|---|---|
| `plugins` | Main plugin data: one row per successfully scanned or failed plugin |
| `parameters` | Plugin parameters (1:N with `plugins`) |
| `aax_plugins` | AAX variant-specific triad IDs and stem formats (1:N with `plugins`) |
| `vst3_classes` | VST3 multi-class entries per plugin (1:N with `plugins`): `class_index`, `name`, `uid`, `category`, `vendor`, `version`, `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate` |
| `vst3_compat_uids` | VST3 compatibility UIDs for class migration (1:N with `vst3_classes`) |
| `clap_plugins` | CLAP multi-plugin bundle entries (1:N with `plugins`): `plugin_index`, `name`, `uid`, `vendor`, `version`, `category`, `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate` |
| `au_plugins` | macOS AudioUnit multi-component entries (1:N with `plugins`): `component_index`, `name`, `uid`, `vendor`, `version`, `category`, `au_type`/`au_subtype`/`au_manufacturer` (string & numeric), `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate`, `scan_method`, `registration_mode` |
| `plugins_skipped` | Non-scannable plugins (empty bundles, no binary) — checked during incremental scan |
| `plugins_blocked` | Plugins that exhausted retries or timed out — checked during incremental scan |
| `plugins_fts` | FTS5 virtual table for full-text search over `name`, `vendor`, `category`, `format` (see §3.10b) |

All mutating database operations are wrapped in explicit `BEGIN TRANSACTION / COMMIT` blocks for both atomicity and performance.

### 3.10a Database Indexes

SQLite does **not** auto-create indexes for `FOREIGN KEY` columns (unlike PostgreSQL). Without explicit indexes, every `DELETE FROM parameters WHERE plugin_id = ?` does a full table scan. All indexes are created with `CREATE INDEX IF NOT EXISTS` for safe incremental migration.

| Index | Table | Columns | Purpose |
|---|---|---|---|
| `idx_plugins_status_format_name` | `plugins` | `(status, format, name)` | **Covering index** for `ListPlugins` gRPC query — serves `WHERE status='SUCCESS' AND format=? ORDER BY name` as an index-only scan |
| `idx_plugins_format` | `plugins` | `(format)` | Cache loading and format-filtered deletes: `WHERE format IN (...)` |
| `idx_plugins_name_nocase` | `plugins` | `(name COLLATE NOCASE)` | Case-insensitive name search / autocomplete |
| `idx_plugins_vendor` | `plugins` | `(vendor COLLATE NOCASE)` | Vendor-based filtering |
| `idx_plugins_uid` | `plugins` | `(uid)` | Direct UID lookups for hosting / graph references |
| `idx_parameters_plugin_id` | `parameters` | `(plugin_id)` | FK join — cascading deletes |
| `idx_aax_plugins_plugin_id` | `aax_plugins` | `(plugin_id)` | FK join — cascading deletes |
| `idx_vst3_classes_plugin_id` | `vst3_classes` | `(plugin_id)` | FK join — cascading deletes |
| `idx_vst3_classes_plugin_uid` | `vst3_classes` | `(plugin_id, uid COLLATE NOCASE)` | Per-class latency update & multi-class lookup |
| `idx_vst3_compat_class_id` | `vst3_compat_uids` | `(class_id)` | FK join — nested subselect delete |
| `idx_clap_plugins_plugin_id` | `clap_plugins` | `(plugin_id)` | FK join — cascading deletes |
| `idx_clap_plugins_plugin_uid` | `clap_plugins` | `(plugin_id, uid COLLATE NOCASE)` | Per-plugin latency update & multi-plugin CLAP lookup |
| `idx_au_plugins_plugin_id` | `au_plugins` | `(plugin_id)` | FK join — cascading deletes |
| `idx_au_plugins_plugin_uid` | `au_plugins` | `(plugin_id, uid COLLATE NOCASE)` | Per-component latency update & multi-component AU lookup |
| `idx_plugins_skipped_format` | `plugins_skipped` | `(format)` | Incremental cache loading |
| `idx_plugins_blocked_format` | `plugins_blocked` | `(format)` | Incremental cache loading |

### 3.10b Full-Text Search (FTS5)

The `plugins_fts` virtual table enables fast fuzzy and autocomplete search over plugin names, vendors, and categories using SQLite's **FTS5** extension. FTS5 is compiled into the SQLite amalgamation via vcpkg (`"features": ["fts5"]`), so it works with static linking on all platforms.

**Configuration:**
- External content table backed by `plugins` (`content='plugins'`, `content_rowid='id'`) — no data duplication.
- Tokenizer: `unicode61 remove_diacritics 2` — handles accented characters (e.g., "Révérence" matches "reverence").
- Indexed columns: `name`, `vendor`, `category`, `format`.

**Automatic sync:** Three triggers (`plugins_fts_insert`, `plugins_fts_update`, `plugins_fts_delete`) keep the FTS index in sync with the `plugins` table. Only plugins with `status = 'SUCCESS'` are indexed. The FTS index is rebuilt on every `initializeSchema()` call to handle migration from pre-FTS databases.

**Query examples:**
```sql
-- Prefix search (autocomplete): "pro" → "Pro-Q 3", "ProChannel", "Pro-C 2"
SELECT p.* FROM plugins p
  JOIN plugins_fts ON plugins_fts.rowid = p.id
  WHERE plugins_fts MATCH 'pro*'
  ORDER BY rank;

-- Multi-term search: "fab comp" → FabFilter Pro-C 2
SELECT p.* FROM plugins p
  JOIN plugins_fts ON plugins_fts.rowid = p.id
  WHERE plugins_fts MATCH 'fab* comp*'
  ORDER BY rank;

-- Column-specific search: vendor only
SELECT p.* FROM plugins p
  JOIN plugins_fts ON plugins_fts.rowid = p.id
  WHERE plugins_fts MATCH 'vendor:fabfilter'
  ORDER BY rank;

-- Combined with format filter
SELECT p.* FROM plugins p
  JOIN plugins_fts ON plugins_fts.rowid = p.id
  WHERE plugins_fts MATCH 'reverb*' AND p.format = 'vst3'
  ORDER BY rank;
```

### 3.11 Build Robustness & Static Linking
Windows builds use MSVC or clang-cl with the MSVC ABI, static vcpkg libraries, and the static MSVC CRT. A GNU/MinGW-targeting Clang cannot use Windows MSVC-ABI triplets; configuration rejects that combination for x64 and ARM64. Native operating-system libraries remain required on all platforms.

`rps-server-worker-deps` refreshes the scanner and unified plugin host beside the server on every server build, independently of whether the server relinks. These are required copies and errors fail the build. Example-directory copies use `try_copy.cmake` and warn if a running process locks the destination. Optional Rosetta worker copies remain best-effort when present.

### 3.12 Logging System

All RPS processes use a unified logging system based on **spdlog**, controlled entirely via **environment variables** (`RPS_{PREFIX}_LOGGING` and `RPS_{PREFIX}_LOGLEVEL`). No CLI flags are used for logging.

The shared helper `rps::core::initLogging()` in `libs/rps-core/src/LoggingInit.cpp`:
- Reads `RPS_{PREFIX}_LOGGING` and `RPS_{PREFIX}_LOGLEVEL` from the environment.
- Reads `RPS_LOG_DIR` to determine where log files are created (falls back to CWD).
- When enabled: creates spdlog with stderr + file sinks at the requested level.
- When disabled (default): sets spdlog level to `off` (all calls become near-zero-cost no-ops).
- `flush_on(info)`: all info-level and above messages are flushed immediately (critical for short-lived processes like the scanner).
- `flush_every(3s)`: debug/trace messages are flushed periodically.

Log file location:
- **`rps-server`** sets `RPS_LOG_DIR` to its own CWD at startup (via `_putenv_s`/`setenv`). This is inherited by child processes (scanner, pluginhost), which run in temp directories but write their logs alongside the server.

Log file naming:
- **`rps-server`**: `rps-server.log`
- **`rps-pluginscanner`**: `rps-pluginscanner.worker_{N}.log` (worker ID passed via `--worker-id` from ProcessPool).
- **`rps-pluginhost`**: `rps-pluginhost.{format}.{plugin_name}.log` (constructed from CLI args).

The scanner's `g_verbose` global (used by individual scanner implementations like `Vst3Scanner.cpp` etc.) is driven by the effective spdlog level: `g_verbose = true` when the level is `debug` or `trace`.

---

### 3.13 gRPC Server Architecture

The `rps-server` application exposes the `rps::engine::ScanEngine` via a gRPC service defined in `proto/rps.proto`. The key insight is that the existing `ScanObserver` abstract interface is a natural event bus — `GrpcScanObserver` implements it and serializes each callback into a protobuf `ScanEvent` message written to the gRPC response stream.

Architecture:
```
Client (Python/C++/etc.)  ──gRPC──▶  RpsServiceImpl  ──▶  ScanEngine  ──▶  ProcessPool  ──IPC──▶  rps-pluginscanner
         ◀── stream ScanEvent ──          GrpcScanObserver
```

- **One scan at a time**: `ScanEngine::m_scanning` atomic flag. Returns `ALREADY_EXISTS` gRPC status if busy.
- **Logging**: `spdlog` with stderr + file sinks, controlled via `RPS_SERVER_LOGGING` / `RPS_SERVER_LOGLEVEL` environment variables (see §3.12).
- **Shutdown**: `Shutdown` RPC triggers `grpc::Server::Shutdown()` asynchronously (after returning the response). Signal handlers (SIGINT/SIGTERM) also trigger graceful shutdown.
- **Lifecycle**: Designed to be spawned and killed by a parent application. The Python example client demonstrates this pattern.
- **Dual Transport (TCP + UDS)**: The server listens on both TCP (`0.0.0.0:{port}`) and Unix Domain Sockets (`{temp_dir}/rps-server-{port}.sock`) simultaneously. Local clients (managed mode) connect via UDS for lower-overhead IPC, bypassing the TCP/IP stack entirely. Remote clients connect via TCP as before. UDS is supported cross-platform (Linux, macOS, Windows 10+). Stale socket files are automatically removed on startup.

---

### 3.14 Python TUI Client

The example Python client (`examples/python/`) demonstrates the full gRPC workflow:

1. **`ServerManager`**: Spawns `rps-server` as a subprocess, waits for it to accept connections, auto-adds MSYS2 DLL directories to subprocess PATH on Windows. Gracefully shuts down via the `Shutdown` RPC on exit.
2. **`RpsClient`**: Thin gRPC stub wrapper for `StartScan`, `StopScan`, `GetStatus`, `Shutdown`.
3. **`ScanDisplay` TUI**: Uses the `rich` library with a custom `__rich_console__` renderable to avoid flicker. Shows:
   - Overall progress bar with spinner, percentage, elapsed time, and live counters.
   - Per-worker status table with individual progress bars.
   - Scrolling log of recent scan results (success/fail/crash/timeout/skip).
4. **`open-gui` Command**: Interactive plugin GUI browser driven via gRPC:
   - Fuzzy plugin selector using `InquirerPy` with arrow-key navigation, Page-Up/Page-Down (20-entry jumps), and cursor position memory between sessions.
   - Non-blocking command loop using `msvcrt.kbhit()` (Windows) / `select.select()` (Unix) so the CLI detects GUI closure within 200ms without requiring an Enter press.
   - Live parameter display, preset browsing/loading, state save/restore commands.
   - **`--audio` flag**: When enabled, opens the plugin with a shared memory ring buffer. Two audio processing paths:
     - `send-audio <file.wav>`: Writes blocks directly to the SPSC ring buffer (minimal latency, local only).
     - `send-audio-grpc <file.wav>`: Streams blocks via the `StreamAudio` bidirectional gRPC RPC (network-transparent, adds gRPC roundtrip latency). The server proxies audio to/from the same ring buffer.
   - Both paths collect processed output and write it to `<name>_processed.wav`.
   - `rps_audio.py`: Pure-Python shared memory client using `ctypes` kernel32 APIs (Windows) or `/dev/shm` (POSIX) to access the lock-free ring buffer. No external dependencies.
   - Re-selection loop: after closing a plugin GUI, the user returns to the selector to open another.
5. **`generate_proto.py`**: Generates Python gRPC stubs and patches the broken absolute import (`import rps_pb2`) to a relative import (`from . import rps_pb2`).

Dependencies: `grpcio`, `grpcio-tools`, `rich`, `click`, `InquirerPy` (see `examples/python/pyproject.toml`).

#### Chain Manager Example Flow

The `chain` command provides an interactive REPL for multi-plugin graph processing:

```bash
# Launch with audio enabled (SDL3 device, 48kHz, 128-sample blocks)
uv run python -m rps_client chain --audio --sample-rate 48000 --audio-device sdl3 -bs 128
```

```
chain> create --name "foo" "C:\Program Files\Common Files\VST3\AIR Channel Strip.vst3" "C:\Program Files\Common Files\CLAP\TAL-DAC.clap\TAL-DAC.clap"
✓ Chain created: graph_0 ("foo")

chain> info foo
     Graph: graph_0 ("foo")
     State: active | Nodes: 4 | Edges: 3 | Slices: 1

chain> detail foo
     Nodes: chain_in → plugin_0 → plugin_1 → chain_out
     Edges: chain_in:0 → plugin_0:0, plugin_0:0 → plugin_1:0, plugin_1:0 → chain_out:0

chain> deactivate foo
✓ Graph deactivated (required before topology changes)

chain> connect foo plugin_0:0 plugin_1:0
✓ Edge created

chain> disconnect foo e_1
✓ Edge removed

chain> remove-node foo plugin_1
✓ Node removed

chain> activate foo
✓ Graph activated

chain> destroy foo
✓ Graph destroyed
```

Audio commands (require `--audio` flag):
- `play-audio <id|name> <file.wav>` — real-time playback through the graph
- `play-audio-looped <id|name> <file.wav>` — looped playback
- `send-audio <id|name> <file.wav>` — offline process → `<name>_processed.wav`
- `stop-audio` — stop playback

---

## 4. Graph Engine Status & Next Steps

Phases 1–11 of the graph-based out-of-process audio engine are implemented and covered by CTest (`rps-coordinator-tests`, `rps-audio-tests`, `rps-ipc-tests`, `rps-engine-tests`):

1. **Multi-Process Graph Slicing (Phase 7)**: Deterministic `GraphSlicer` (`Performance`, `Default`, `CrashIsolation`), `SendNode`/`ReceiveNode` `SharedAudioRing` bridges, cycle detection, and per-slice `stderr` diagnostics.
2. **Live Dynamic Mutation (Phase 8 Live)**: Off-RT preparation and atomic block-boundary graph swap (`SwapGraphLive`, `SetNodeGain`, `InsertNodeOnEdge`, `AddNode`/`RemoveNode`/`ConnectNodes`/`DisconnectNodes` on active graphs) with 64-sample linear crossfade and off-RT plan/plugin retirement, plus lock-free zero-allocation live node bypass (`SetNodeBypass` → `SetNodeBypassCommand` → `GraphExecutor::setNodeBypass`) with latency-compensated dry delay rings for `PluginNode`s and two-way native SDL3 toolbar synchronization.
3. **Plugin Delay Compensation & DSP Fidelity (Phase 9)**: Automatic `PdcInserter` + zero-allocation circular-buffer `DelayNode` with multi-output alignment, native multi-edge fan-in (implicit 64-bit `double` summing on any audio input port with zero-copy fast path for single-wire ports and automatic PDC on parallel branches), cross-slice latency propagation over `SharedAudioRing` headers, runtime latency-change re-compensation (VST3 `kLatencyChanged` / CLAP `host_latency.changed()`), ITU-R BS.775-3 speaker-layout-aware downmix matrices, and `ScopedNoAlloc` RT allocation traps in CTest.
4. **Session Persistence (Phase 10)**: `SaveGraph` / `LoadGraph` gRPC RPCs serializing complete graph topology, edge IDs, strategy, and base64-encoded live plugin state blobs.
5. **Per-Node Control & GUI (Phase 11)**: Bidirectional `StdioPipeConnection` control plane per `ProcessSlice` powering `OpenGraphNodeGui`, `CloseGraphNodeGui`, `GetGraphNodeState`, `SetGraphNodeState`, `LoadGraphNodePreset`, `GetGraphNodeParameters`, and `GetGraphNodePresets`.

Remaining long-term goals:
- **Remote Low-Latency Audio**: Optional UDP transport alongside gRPC `StreamAudio` for LAN/remote hosting.
- **Authentication**: Optional TLS/token auth for remote gRPC connections.
- **Additional Plugin Hosting Formats**: Extend `rps-pluginhost` beyond VST3/CLAP (e.g., AU on macOS, LV2 on Linux).

## Distribution validation

Binary packaging stages all six application executables, including the unified
plugin host, with their required worker companions and applicable license notices.
Validation checks executable architecture, runtime dependencies, the Windows host's
8 MiB stack reservation, coordinator CTest results, and executable help commands.
Debug configurations use Debug-capable dependency triplets.

Archive manifests identify the exact public source commit and selected build flags.
Package versions use semantic version tags or version branches when available;
other branch previews use the CMake project version with branch/commit identity.
This package naming policy does not modify application APIs or source version fields.
macOS worker signatures include the library-validation exception needed to load
third-party plugins. Intel fallback workers retain their architecture and signatures.

Installing Windows packages is per-user. Installer validation uses a temporary
installation, checks native payload selection, tests the optional PATH entry, and
uninstalls while preserving pre-existing user PATH values. Package smoke checks do
not replace real plugin GUI, audio-device, or notarization qualification.

Linux distribution packaging supports Ubuntu 22.04 and 24.04 build environments
with Clang/libc++ 18. The package's `build_os` field records its distribution
baseline; dependency caches distinguish these OS versions. A successful build on
Ubuntu 24.04 establishes that build baseline, rather than compatibility with older
glibc releases.
