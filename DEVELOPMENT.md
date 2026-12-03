# RPS Developer Guide

This guide covers build prerequisites, repository layout, internal implementation details, testing, and packaging conventions for contributors working on **RPS**.

- For usage and quickstart instructions, see [README.md](README.md).
- For system architecture, multi-process timing benchmarks, and design trade-offs, see [ARCHITECTURE.md](ARCHITECTURE.md).
- For the complete CLI, environment-variable, SQLite schema, node, and 48-RPC gRPC reference, see [docs/REFERENCE.md](docs/REFERENCE.md).

---

## 1. Technology Stack & Constraints

- **Language:** Modern **C++23** across all libraries and executables (Objective-C++23 enabled only on macOS for AudioUnit support).
- **Build System:** **CMake** (3.22+; 3.22.4+ on macOS) + **Ninja** (recommended).
- **Compilers:** Tested in CI across **MSVC**, **`clang-cl`**, **AppleClang**, and **Clang / libc++ 18** (with GCC also supported on Linux). Warnings are treated as errors via the internal `rps_warnings` interface target.
- **Core Dependencies (managed via vcpkg manifest mode in `vcpkg.json`):**
  - **Boost 1.90** (`Process`, `Interprocess`, `JSON`, `Program_options`, `Filesystem`, `UUID`, `DLL`)
  - **SQLite3** (compiled with `"features": ["fts5"]` for full-text search)
  - **gRPC & Protobuf** (`rps-server` API + internal worker IPC serialization)
  - **spdlog** (environment-controlled structured logging)
  - **SDL3 & Dear ImGui** (plugin editor windowing, preset sidebar, and toolbar UI)
  - Vendored/fetched open plugin SDK headers (VST3, CLAP, LV2, LADSPA; system AudioToolbox/AudioUnit on macOS; optional user-supplied VST2.4 SDK)
- **Dependency Policy:** Keep the C++ core free of heavyweight application frameworks (such as JUCE or Qt). Interactive developer tools live out-of-process in `examples/python/` using gRPC.

### 1.1 Triplets & Platform Build Notes

RPS links vcpkg dependencies statically so worker executables remain self-contained alongside `rps-server` and `rps-standalone`:

- **Windows x64:** MSVC (`cl.exe`) uses `x64-windows-static`; `clang-cl` uses the custom `x64-windows-static-clang` overlay triplet (`cmake/triplets/`). Both use the static MSVC CRT (`/MT`). GNU/MinGW-targeted Clang is intentionally rejected at configure time because it is ABI-incompatible with MSVC triplets.
- **Windows ARM64:** MSVC uses `arm64-windows-static` from an ARM64 Visual Studio developer environment.
- **macOS (`arm64` / `x64`):** AppleClang uses `arm64-osx-release` or `x64-osx-release`.
- **Linux (`x64` / `arm64`):** Uses `x64-linux` or `arm64-linux` static triplets. System X11/Wayland/ALSA/PulseAudio/PipeWire headers and Autotools helpers (`autoconf-archive`, `libltdl-dev` on Debian/Ubuntu) are installed from OS packages.

Compiler compatibility helpers in root `CMakeLists.txt`:
- Boost is resolved in CMake config mode (`Boost CONFIG`), preserving compatibility from CMake 3.22 through newer CMake 3.30+ `CMP0167` policies.
- Clang warning suppressions for third-party VST3 SDK sources check flag existence via `CheckCXXCompilerFlag` before adding `-Wno-*`, keeping builds clean across Clang versions.
- SQLite targets standardize on `SQLite3::SQLite3` with a backward-compatible alias on CMake `< 4.3`.

### 1.2 Optional VST2.4 Support

VST2 scanning is disabled by default (`-DRPS_ENABLE_VST2=OFF`) because Steinberg's VST2.4 SDK is proprietary and cannot be redistributed. Keep the SDK outside the repository and pass its path at configure time:

```bash
cmake -G Ninja -B build -DRPS_ENABLE_VST2=ON -DRPS_VST2_SDK_PATH=/path/to/vstsdk2.4
```

At runtime, VST2 has `isExplicitOnly() == true`: `--formats all` intentionally skips VST2 so legacy `.dll` folders are never scanned unless the user explicitly passes `--formats vst2`.

---

## 2. Repository & Module Guide

### 2.1 Libraries (`libs/`)

- **`libs/rps-core/`**: Format traits and filesystem discovery, database path resolution (`AppPaths`), cross-platform AudioUnit metadata helpers (`AuMetadataUtils`: MacRoman-safe FourCC parsing with numeric/hex fallbacks, scoped parameter naming), environment-driven `spdlog` initialization (`LoggingInit`), and CPU core/priority helpers (`CpuTopology`).
- **`libs/rps-proto/`**: Protobuf and gRPC code generation for `proto/rps.proto` (public gRPC API), `proto/scanner.proto` (scanner worker IPC), and `proto/host.proto` (plugin/graph host worker IPC).
- **`libs/rps-ipc/`**:
  - `MessageQueueConnection`: `Boost.Interprocess` named message queues carrying serialized `scanner.proto` messages.
  - `StdioPipeConnection`: Length-prefixed (`uint32_t` little-endian + payload) `host.proto` frames over OS pipes (`PeekNamedPipe`/`ReadFile` on Windows, `poll`/`read` on POSIX).
- **`libs/rps-engine/`**: Reusable scan orchestration (`ScanEngine`, `ProcessPool`, `ScanObserver`, `ConsoleScanObserver`, and `db::DatabaseManager`). Only one scan runs per `ScanEngine` instance (`m_scanning` atomic guard).
- **`libs/rps-audio/`**: `SharedAudioRing` — single-producer/single-consumer lock-free shared-memory ring buffer (`windows_shared_memory` on Windows, `shared_memory_object` on POSIX) with cache-line-aligned atomics and OS event/semaphore wakeups.
- **`libs/rps-gui/`**: `IPluginGuiHost`, `SdlWindow`, `ToolbarLayout`, and `GuiWorkerMain`. Manages native child window embedding (Win32 `HWND`, macOS Cocoa `NSWindow`, Linux X11 container sub-window), collapsible Dear ImGui preset browser, responsive toolbar (Presets, Bypass, session-only Delta, Always-on-Top), and main-thread task marshaling (`postMainThreadTask`).
- **`libs/rps-coordinator/`**: Directed acyclic audio graph (`Graph`, **11** `NodeType` variants including `Delay` and `Send`/`Receive`), `LatencyCalculator`, `PdcInserter`, `GraphSlicer` (`Performance`, `Default`, `CrashIsolation`), `GraphExecutor`, `GraphSerializer`, `ProcessSlice`, `Coordinator`, and `GraphWorkerMain` (see [docs/REFERENCE.md §4](docs/REFERENCE.md#4-graph-node-catalog)).

### 2.2 Applications (`apps/`)

- **`apps/rps-standalone/`**: Thin CLI wrapper around `rps::engine::ScanEngine`.
- **`apps/rps-server/`**: gRPC server (`RpsServiceImpl`, `GrpcScanObserver`, `GuiSessionManager`). Listens on `127.0.0.1:50051` + local Unix Domain Socket (`<temp_dir>/rps-server-<port>.sock`) by default, with `--bind` for explicit interface selection. The `rps-server-worker-deps` CMake target copies `rps-pluginscanner` and `rps-pluginhost` beside `rps-server` on every build.
- **`apps/rps-pluginscanner/`**: Disposable per-plugin worker supporting VST3 (`moduleinfo.json` fast path + COM fallback), CLAP, macOS AU (`AuScanner.mm` + `Info.plist` fallback), LV2, LADSPA, AAX (`.plugincache.txt` parser), optional VST2, and 48 kHz isolated latency probing (`--probe-latency`, `--plugin-uid`).
- **`apps/rps-pluginhost/`**: Out-of-process VST3 and CLAP host worker supporting single-plugin mode (`GuiWorkerMain`) and multi-plugin graph slice mode (`--mode graph`, `GraphWorkerMain`). On Windows, linked with an 8 MiB stack reservation to match DAW main/audio thread expectations for stack-heavy plugins.
- **`apps/rps-vstscannermaster/`**: Experimental Steinberg `vstscannermaster` XML-cache prototype; currently incomplete/non-functional in Cubase and not part of the supported user-facing CLI.

### 2.3 Example Clients & Scripts

- **`examples/python/rps_client/`**: Terminal CLI/TUI client (`rich` + `InquirerPy` + `click`) for scanning, single-plugin GUI hosting, WAV streaming, and interactive `chain` graph management.
- **`examples/python/rps_client_gui/`**: PySide6 developer workbench providing a visual node-graph editor, live PDC/slice/bridge inspector, single-plugin host panel, and scan monitor.
- **`examples/cpp/`**: Minimal C++ gRPC client example.
- **`scripts/generate_diagrams.py`**: Offline Mermaid diagram generator (`mmdc`) that renders `docs/diagrams/*.mmd` into committed `docs/diagrams/*.svg` assets.

---

## 3. Key Implementation Mechanics

### 3.1 Worker Crash Handling & Fast Scanner Teardown

- **Scanner teardown:** Many plugins hang or crash inside `DLL_PROCESS_DETACH` / `dlclose` destructors after metadata has already been read. Once `rps-pluginscanner` flushes its `ScanResultEvent`, it exits immediately (`TerminateProcess(GetCurrentProcess(), 0)` on Windows, `_exit(0)` on POSIX), and `ProcessPool` terminates the child handle and closes pipes without waiting for destructor teardown.
- **Windows dialog suppression:** `ProcessPool` places scanner children in a Windows Job Object with `JOB_OBJECT_UILIMIT_HANDLES` and `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, and workers call `SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX)` so license popups and WER crash dialogs cannot stall unattended scans.
- **Host SEH fail-fast policy:** On Windows, `rps-pluginhost` wraps plugin load, setup, and `processBlock` calls in SEH `__try/__except` solely to format diagnostics (exception code, faulting address, read/write access violation details) and flush logs before calling `TerminateProcess`. Continuing audio execution inside a process after an access violation is deliberately avoided; `Coordinator` detects the slice exit and either notifies listeners (`WatchGraphEvents`) or respawns the slice cleanly when `auto_restart_on_crash` is enabled. (Only best-effort plugin release during orderly shutdown swallows teardown faults while exiting.)

### 3.2 Stdout Protection on Pipe-Driven Host Workers

`rps-pluginhost` uses `stdin`/`stdout` for binary `StdioPipeConnection` frames. Before loading any plugin binary, `main()` duplicates the original `stdout` descriptor for the IPC channel and redirects process `stdout` (`fd 1`) onto `stderr` (`fd 2`) via `_dup2` / `dup2`. Any `printf` or `std::cout` noise emitted by third-party plugins is routed to `stderr` diagnostics instead of corrupting the length-prefixed Protobuf stream.

### 3.3 SQLite Performance & FTS5 Queries

Schema details, all 9 tables, and all 17 indexes are documented in [docs/REFERENCE.md §3](docs/REFERENCE.md#3-sqlite-database-schema). Key contributor rules when modifying `DatabaseManager`:

1. **Always wrap multi-statement writes in `ScopedTransaction`** (`BEGIN TRANSACTION` / `COMMIT`). Persisting a plugin with 2,000+ parameters takes <50 ms in a single transaction versus 30+ seconds of per-row `fsync`s in autocommit mode.
2. **Index every foreign key column.** SQLite does not auto-index `FOREIGN KEY` columns; unindexed child tables cause full-table scans on `ON DELETE CASCADE`.
3. **Preserve per-UID latencies on metadata rescans.** `upsertPlugin()` carries forward known `latency_samples` / `latency_sample_rate` values across incremental rescans when the binary has not been re-probed.
4. **FTS5 search queries** join `plugins_fts` against `plugins.id`:
   ```sql
   SELECT p.* FROM plugins p
   JOIN plugins_fts ON plugins_fts.rowid = p.id
   WHERE plugins_fts MATCH 'vendor:fabfilter comp*'
   ORDER BY rank;
   ```

### 3.4 Python Client & Chain REPL Development

Always run Python tools inside `examples/python/` via **`uv`**:

```bash
cd examples/python
uv sync

# Regenerate Python protobuf/gRPC stubs after editing proto/rps.proto
uv run python generate_proto.py

# Launch interactive chain REPL with SDL3 audio playback
uv run python -m rps_client chain --audio --sample-rate 48000 --audio-device sdl3 -bs 128

# Launch PySide6 visual graph workbench
uv run python -m rps_client_gui
```

Note that topology edits (`AddNode`, `RemoveNode`, `ConnectNodes`, `DisconnectNodes`, `InsertNodeOnEdge`, `SwapGraphLive`) work on **both** inactive and active graphs; deactivating first is optional.

---

## 4. Testing, Benchmarks & Quality Checks

### 4.1 C++ Unit & Integration Tests

When `RPS_BUILD_COORDINATOR_TESTS=ON` (default), CMake builds and registers five CTest suites:
- `rps-coordinator-tests` (120 s timeout — includes `ScopedNoAlloc` real-time allocation traps, wavefront concurrency tests, PDC, slicer, live swap, and crash recovery tests)
- `rps-audio-tests` (60 s timeout — `SharedAudioRing` SPSC transport and signaling)
- `rps-ipc-tests` (60 s timeout — message queue and stdio pipe framing)
- `rps-engine-tests` (60 s timeout — SQLite schema, migrations, AU FourCC/plist utilities, latency preservation)
- `rps-gui-tests` (60 s timeout — responsive toolbar layout tiers)

Run all suites:

```bash
ctest --test-dir build -C Release --output-on-failure --no-tests=error
```

### 4.2 Multi-Process Audio Hop Benchmark

`RPS_BUILD_COORDINATOR_TESTS=ON` also compiles `rps-audio-hop-bench` (`libs/rps-coordinator/tests/AudioHopBenchmark.cpp`), which is intentionally **not** registered as a pass/fail CTest gate because OS scheduler jitter varies on shared CI VMs. Run it on idle hardware to measure in-process wavefront overhead and 1–8 worker process `SharedAudioRing` round-trip latency across 64/128/256-sample blocks:

```bash
./build/libs/rps-coordinator/rps-audio-hop-bench 2000
```

### 4.3 Static Analysis & Linting

- **C++ (`clang-tidy`):** Export compile commands (`-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` with Ninja) and run:
  ```bash
  clang-tidy -p build apps/rps-server/src/main.cpp
  ```
- **Python (`ruff` & unit tests):**
  ```bash
  uvx ruff check scripts/generate_diagrams.py examples/python
  cd examples/python
  QT_QPA_PLATFORM=offscreen uv run python -m unittest discover -s tests -v
  ```

### 4.4 Offline Architecture Diagrams

Architecture diagrams live as Mermaid sources in `docs/diagrams/*.mmd` alongside committed SVGs rendered offline via `@mermaid-js/mermaid-cli` (`mmdc`, discovered locally or via `npx`):

```bash
# Re-render all docs/diagrams/*.mmd -> *.svg
python scripts/generate_diagrams.py

# Verify committed SVGs are present and non-empty
python scripts/generate_diagrams.py --check
```

---

## 5. Distribution Validation

Release packaging stages the application executables alongside their required worker binaries (`rps-pluginscanner`, `rps-pluginhost`) and license notices:

- **Validation checks** verify binary architecture, dynamic library dependencies, the Windows host's 8 MiB stack reservation, CTest suite execution, and `--help` invocation on each staged executable.
- **Archive manifests** record the exact public commit hash, build OS baseline (`build_os`, distinguishing Ubuntu 22.04 and 24.04 glibc baselines), and build flags without mutating source version strings.
- **macOS signing** applies the library-validation entitlement exception required for worker processes to load unsigned or third-party-signed audio plugins, preserving universal/Rosetta fallback worker architectures where present.
- **Windows installer checks** validate per-user installation, optional `PATH` registration, and clean `PATH` restoration on uninstall. Automated package smoke checks complement—but do not replace—manual qualification with real commercial plugins and audio interfaces.
