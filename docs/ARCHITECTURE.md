# RPS Architecture

This document describes the system design, inter-process communication (IPC) choices, multi-process audio timing model, measured benchmark numbers, and known engineering trade-offs of **RPS**.

- For usage and build instructions, see [README.md](../README.md).
- For the exhaustive CLI, SQLite schema, node, and gRPC API catalog, see [REFERENCE.md](REFERENCE.md).
- For build configuration, directory details, and testing workflows, see [DEVELOPMENT.md](DEVELOPMENT.md).

*(All diagrams in this document are rendered offline from `docs/diagrams/*.mmd` into `docs/diagrams/*.png` via `scripts/generate_diagrams.py`.)*

---

## 1. Design Premise & Process Boundaries

Audio plugins are native shared libraries (`.vst3`, `.clap`, `.component`, `.lv2`, `.so`, `.dll`, `.dylib`) loaded into a host's address space. In practice, third-party plugins occasionally dereference null pointers during scan initialization, pop modal license dialogs, write debug text to `stdout`, corrupt heap state, or deadlock inside `DllMain` / `dlclose` teardown.

RPS treats every third-party plugin binary as untrusted with respect to stability and isolates plugin execution in worker child processes:

![System Architecture](diagrams/system-architecture.png)

| Process | Lifetime | Role |
|---|---|---|
| **`rps-standalone`** | Per CLI scan | Runs `rps-engine` directly in-process and spawns `rps-pluginscanner` workers without starting gRPC. |
| **`rps-server`** | Long-lived local daemon | Exposes scanning, single-plugin hosting, and graph hosting (`Coordinator`) over gRPC (`127.0.0.1:50051` + local Unix Domain Socket by default). Never loads plugin binaries into its own address space. |
| **`rps-pluginscanner`** | Disposable (1 plugin per process) | Loads one target plugin (or probes 48 kHz latency for one class/component), sends metadata over a message queue, and terminates immediately (`TerminateProcess` on Windows, `_exit(0)` on POSIX) to bypass `DLL_PROCESS_DETACH` / `dlclose` hangs. |
| **`rps-pluginhost`** | Session-lived or slice-lived | Hosts **VST3** and **CLAP** plugins either in single-plugin mode (`GuiWorkerMain`) or multi-plugin graph slice mode (`GraphWorkerMain`), pairing an SDL3/ImGui main thread with a real-time audio worker thread. |

---

## 2. Why Four Distinct IPC Mechanisms?

Different paths in RPS have different failure modes and latency requirements, so no single transport is used everywhere:

| Path | Transport | Why This Transport Instead of the Others? |
|---|---|---|
| **Client ↔ `rps-server`** | **gRPC** over Unix Domain Socket (local default) or loopback TCP (`127.0.0.1:50051`) | Language-agnostic typed streaming (`ScanEvent`, `PluginEvent`, `GraphEvent`) for Python, C++, or external tooling. UDS avoids TCP loopback overhead for local clients. Not used for real-time audio except via opt-in `StreamAudio` network proxying. |
| **`ProcessPool` ↔ `rps-pluginscanner`** | **`Boost.Interprocess` message queues** + `scanner.proto` | Plugins routinely call `printf` or write to `stdout` during load. Keeping scan IPC in named kernel/shared-memory message queues leaves `stdout` and `stderr` completely free for crash diagnostics and prevents stray plugin output from corrupting protobuf framing. |
| **`rps-server` ↔ `rps-pluginhost` control** | **Length-prefixed `host.proto` over `stdin`/`stdout` pipes** (`StdioPipeConnection`) | Host workers are long-lived, bidirectional, and immediately detect parent/child death via pipe EOF without leaving orphaned named queues behind. Before any plugin loads, `rps-pluginhost` duplicates original `stdout` for IPC and redirects `fd 1` → `stderr` via `_dup2`/`dup2` so plugin `stdout` writes cannot corrupt the pipe. |
| **`Coordinator` ↔ `rps-pluginhost` audio** | **Lock-free SPSC shared memory** (`SharedAudioRing`) + OS events/semaphores | Zero-copy, zero-allocation block handoff (`windows_shared_memory` pagefile sections on Windows; POSIX `shm_open` + `mmap` via `shared_memory_object` on macOS and Linux) with explicit cache-line-aligned atomic read/write indices (`alignas(64)`). |

---

## 3. Multi-Process Timing, Latency & Crash Semantics

### 3.1 Same-Block Lockstep vs. Pipeline Buffering

When `GraphSlicer` partitions an active graph across $K$ `rps-pluginhost` worker processes (`SendNode` → `SharedAudioRing` → `ReceiveNode`), RPS executes all $K$ slices in **synchronous lockstep within the same audio block deadline**, rather than pipelining each slice one block behind:

![Multi-Process Timing](diagrams/multiprocess-timing.png)

- **Zero extra pipeline latency:** Splitting a chain across $1, 2, \dots, K$ worker processes adds **0 samples** of algorithmic/buffering latency. Total graph latency equals only the plugins' own reported lookahead plus automatic Plugin Delay Compensation (`PdcInserter`).
- **Shared block deadline:** Because every cross-slice hop (`writeBlock` + OS event/semaphore wakeup + `waitForInput`) happens sequentially along the critical path of block $N$, all $K + 1$ ring crossings must complete inside one audio buffer period ($T_{\text{block}} = \text{blockSize} / f_s$, e.g. `1,333.3 µs` at 64 samples / 48 kHz).
- **Crash isolation is not stall isolation:**
  - If a plugin **crashes** (`SIGSEGV`, `SIGABRT`, or a Windows SEH access violation), the worker terminates immediately. Downstream `waitForInput` calls time out cleanly rather than deadlocking forever, `Coordinator` emits `SliceCrashedEvent` on `WatchGraphEvents`, and—when `auto_restart_on_crash` is enabled—respawns the slice with exponential backoff and restores cached plugin state blobs.
  - If a plugin **stalls or spins** on its audio thread without exiting, real-time deadlines are missed and audio glitches/dropouts occur for as long as the worker remains stuck (bounded per wait iteration by `SharedAudioRing`'s timeout loop rather than hanging the server).
- **Fail-fast Windows SEH policy:** `rps-pluginhost` wraps plugin load, audio setup, and `processBlock` calls in Windows SEH `__try/__except` blocks strictly to log structured fault details (exception code, faulting instruction, read/write target address) and flush `spdlog`/`stderr` before calling `TerminateProcess`. Execution never continues inside a worker after an access violation, because heap or plugin state may already be corrupted.

### 3.2 Measured Multi-Process & Executor Overhead

Measured using `rps-audio-hop-bench` (`libs/rps-coordinator/tests/AudioHopBenchmark.cpp`) at **48 kHz stereo**, running 200 warmup blocks followed by **2,000 timed blocks** with unity-gain pass-through nodes so pure scheduling, barrier, and `SharedAudioRing` IPC costs are isolated from third-party DSP load.

#### Windows 11 x64 — AMD Ryzen 7 5800X (8C/16T), MMCSS `Pro Audio`

| Topology | BS = 64 (`1,333.3 µs` budget) p50 / p99 / max | BS = 128 (`2,666.7 µs` budget) p50 / p99 / max | BS = 256 (`5,333.3 µs` budget) p50 / p99 / max | Deadline Misses |
|---|---|---|---|---|
| In-process (1 serial node, 0 pool waves) | `0.1` / `0.2` / `0.3 µs` | `0.2` / `0.3` / `23.0 µs` | `0.2` / `0.3` / `4.8 µs` | `0 / 2000` |
| In-process (8 parallel branches, 4 waves) | `11.4` / `22.9` / `128.6 µs` | `14.4` / `27.1` / `148.9 µs` | `17.7` / `35.0` / `285.4 µs` | `0 / 2000` |
| 1 worker (`Performance`, 2 ring hops) | `6.3` / `15.5` / `182.9 µs` | `5.3` / `13.5` / `106.3 µs` | `6.1` / `14.1` / `94.5 µs` | `0 / 2000` |
| 2 workers (serial chain, 3 ring hops) | `8.2` / `18.6` / `98.1 µs` | `8.3` / `19.0` / `34.8 µs` | `9.4` / `22.3` / `105.0 µs` | `0 / 2000` |
| 4 workers (serial chain, 5 ring hops) | `15.0` / `34.2` / `115.8 µs` | `15.8` / `37.7` / `100.0 µs` | `16.5` / `34.3` / `55.6 µs` | `0 / 2000` |
| 8 workers (`CrashIsolation`, 9 ring hops) | `27.1` / `61.6` / `193.3 µs` | `28.5` / `58.9` / `133.6 µs` | `32.7` / `71.2` / `163.8 µs` | `0 / 2000` |

#### macOS ARM64 — Apple M4 (10-core), `QOS_CLASS_USER_INTERACTIVE` (no `os_workgroup`)

| Topology | BS = 64 (`1,333.3 µs` budget) p50 / p99 / max | BS = 128 (`2,666.7 µs` budget) p50 / p99 / max | BS = 256 (`5,333.3 µs` budget) p50 / p99 / max | Deadline Misses (64 / 128 / 256) |
|---|---|---|---|---|
| In-process (1 serial node, 0 pool waves) | `0.3` / `0.3` / `0.4 µs` | `0.1` / `0.2` / `0.2 µs` | `0.2` / `0.3` / `0.3 µs` | `0` / `0` / `0` |
| In-process (8 parallel branches, 4 waves) | `15.2` / `30.2` / `184.5 µs` | `9.3` / `13.6` / `17.2 µs` | `12.0` / `16.4` / `39.5 µs` | `0` / `0` / `0` |
| 1 worker (`Performance`, 2 ring hops) | `1.2` / `1.8` / `2.6 µs` | `1.4` / `1.7` / `3.2 µs` | `1.7` / `2.3` / `10.1 µs` | `0` / `0` / `0` |
| 2 workers (serial chain, 3 ring hops) | `2.4` / `3.1` / `8.1 µs` | `2.8` / `3.4` / `4.7 µs` | `3.2` / `4.1` / `7.8 µs` | `0` / `0` / `0` |
| 4 workers (serial chain, 5 ring hops) | `12.7` / `72.1` / `546.7 µs` | `14.8` / `93.7` / `4,626.4 µs` | `11.9` / `19.5` / `22.7 µs` | `0` / `1` / `0` |
| 8 workers (`CrashIsolation`, 9 ring hops) | `57.6` / `83.5` / `329.9 µs` | `61.0` / `748.9` / `20,884.8 µs` | `64.4` / `95.0` / `206.2 µs` | `0` / `15` / `0` |

**Takeaways from the measurements:**
1. **Single-worker (`Performance`) isolation is inexpensive:** 2 shared-memory hops cost `~1.2–1.7 µs` p50 on Apple M4 and `~5.3–6.3 µs` p50 on Ryzen 7 5800X (`~1.2%` of a 64-sample budget at p99).
2. **Each additional serial process hop adds `~3–7 µs` p50**, which remains comfortable for 1–4 slices (`Default` vendor/hint grouping), whereas deep serial `CrashIsolation` chains multiply wakeup jitter across every process in the chain.
3. **macOS multi-process chains need CoreAudio `os_workgroup`:** Without joining an `os_workgroup_t`, `QOS_CLASS_USER_INTERACTIVE` alone exhibits occasional scheduler tail spikes at 4–8 chained processes (up to `20.9 ms` max at 8 workers). Use `Performance` or coarse `Default` slicing for low-latency playback until `os_workgroup` propagation is added.

---

## 4. Scanner Subsystem (`rps-engine` & `rps-pluginscanner`)

- **Format discovery (`rps-core`):** Trait-based recursive scanner supporting **VST3**, **CLAP**, **AU** (macOS `.component` and AUv3 `.appex`), **LV2**, **LADSPA**, **AAX** (parsed from Pro Tools `.plugincache.txt` files without triggering iLok runtime traps), and compile-time optional **VST2.4** (`isExplicitOnly() == true`).
- **Fast metadata paths & fallbacks:**
  - *VST3:* Parses `Contents/Resources/moduleinfo.json` when available without executing plugin code, falling back to `GetPluginFactory` + `IComponent` bus inspection and recording all classes in `vst3_classes` + `vst3_compat_uids`.
  - *CLAP:* Queries `clap_plugin_entry` → `clap_plugin_factory` descriptors and `audio_ports` across multi-plugin `.clap` binaries (`clap_plugins`).
  - *macOS AU:* Queries `AudioComponent` + `AudioUnitInitialize` across Global/Input/Output scopes, dynamically registering standalone `.component` bundles in-process via `AudioComponentRegister()` when outside system folders, with `Info.plist` (`AudioComponents`) fallback and MacRoman/numeric/hex FourCC decoding (`au_plugins`).
- **Watchdog, retries & quarantine:** `ProcessPool` tracks per-worker `ScanProgressEvent` heartbeats, suppresses Win32 modal error dialogs via Windows Job Objects (`JOB_OBJECT_UILIMIT_HANDLES`), retries transient crashes/timeouts (`--retries`, default 3), and records persistent failures in `plugins_blocked` (and non-loadable bundles in `plugins_skipped`) keyed by `file_mtime` so incremental scans finish quickly.
- **48 kHz isolated latency probing:** `--mode scan-latencies` (and `scan-latencies-all`) spawns `rps-pluginscanner --probe-latency` per cataloged VST3 class, CLAP plugin ID, or AU component, processes a silent 512-sample block at 48 kHz so lazily computed lookahead settles, and updates `latency_samples` without risking blocklisting on probe failure.

---

## 5. Audio Graph Engine (`rps-coordinator`, `rps-audio`, `rps-gui`)

### 5.1 Graph Model, Slicing, PDC & Live Swap

`Graph` is a validated directed acyclic graph of **11** node types (`Input`, `Output`, `Plugin`, `Mixer`, `Gain`, `Delay`, `ChannelRouter`, `Downmix`, `Send`, `Receive`, `SidechainInput`; see [REFERENCE.md §4](REFERENCE.md#4-graph-node-catalog)).

- **Multi-edge fan-in & BS.775-3 downmixing:** Single-wire input ports pass upstream buffer pointers with zero copies; ports with multiple incoming edges accumulate into a pre-allocated 64-bit `double` mix buffer before converting back to `float`. `DownmixNode` folds surround layouts (e.g. 7.1 / 5.1 → stereo) using ITU-R BS.775-3 coefficients.
- **Automatic Plugin Delay Compensation (`LatencyCalculator` + `PdcInserter`):** Before execution, RPS computes cumulative sample latency per port and inserts synthetic circular-buffer `DelayNode`s (`__pdc_*`) on shorter parallel paths—including across multi-slice `SharedAudioRing` bridges (`header->latencySamples`) and on runtime plugin latency changes (VST3 `kLatencyChanged` / CLAP `host_latency.changed()`).
- **Slicing strategies (`GraphSlicer`):**
  - `Performance`: All nodes in a single `rps-pluginhost` worker process (minimum IPC hops).
  - `Default`: Groups nodes sharing a `sliceHint` (or single-slice when hints are omitted) while validating that cross-slice edges form a DAG (rejecting cyclic process dependencies before spawn).
  - `CrashIsolation`: Every `PluginNode` runs in its own `rps-pluginhost` process bridged by `SendNode`/`ReceiveNode` `SharedAudioRing` pairs.
- **Zero-allocation RT hot path & live mutations:** `GraphExecutor::prepare()` pre-allocates all channel buffers, routing tables, dry bypass delay lines, and crossfade buffers off the audio thread (`ScopedNoAlloc` overrides global `operator new` in `rps-coordinator-tests` to fail tests on any heap allocation inside `processBlock()`). Topology edits (`AddNode`, `RemoveNode`, `ConnectNodes`, `DisconnectNodes`, `InsertNodeOnEdge`, `SwapGraphLive`) build a replacement execution plan on a background thread and swap it atomically at a block boundary with a 64-sample linear crossfade, retiring old plans off-RT.

### 5.2 Wavefront Execution & GUI Hosting

![Executor Wavefronts](diagrams/executor-wavefronts.png)

- **Wavefront dispatch:** Nodes at topological depth $d$ depend only on depths $< d$. Single-node wavefronts run inline on the audio caller thread; multi-node wavefronts wake worker threads in `GraphExecutor`'s pre-spawned pool to process independent parallel branches concurrently.
- **GUI & main-thread marshaling (`rps-gui`):** `rps-pluginhost` runs an SDL3 + Dear ImGui UI loop on the process main thread (hosting embedded Win32 `HWND`, macOS Cocoa `NSWindow`, or Linux X11 container windows alongside a collapsible preset browser and responsive Bypass / session-only Delta / Always-on-Top toolbar). When native plugin editors are open during a live graph swap, teardown and instantiation are marshaled onto the main thread via `SdlWindow::postMainThreadTask()`.

---

## 6. Known Design Trade-Offs & Current Limitations

RPS is still evolving. The following architectural limitations are important to understand before embedding or extending it:

1. **Wavefront Barrier Synchronization (`GraphExecutor.cpp`):**
   - Multi-node wavefronts currently synchronize worker threads with a `std::mutex` and two `std::condition_variable`s (`m_waveMutex`, `m_waveStartCv`, `m_waveDoneCv`). While `processBlock()` performs zero heap allocations, mutex/condvar signaling still invokes kernel futex/wait primitives (`~9–18 µs` p50, `~14–35 µs` p99 across 4 waves in the benchmarks above) and carries theoretical priority-inversion risk compared to lock-free atomic scheduling.
   - Level-based wavefront barriers also wait for the slowest node in wave $W$ before starting any node in wave $W + 1$, even when an unrelated parallel branch is already ready. Replacing wavefront barriers with per-node atomic dependency counters and bounded spin-then-wait synchronization is planned future work.

2. **Audio-Only Graph & Transport (No MIDI or Sample-Accurate Automation Yet):**
   - `Graph` ports and `SharedAudioRing` frames carry planar/interleaved `float` audio only.
   - `Vst3GuiHost` supplies a hard-coded 120 BPM, 4/4 `ProcessContext`, `ClapGuiHost` passes an empty input event list, and parameter edits arrive over `StdioPipeConnection` at block granularity.
   - Supporting instruments, note/MIDI routing, and sample-accurate parameter ramps will require extending `Graph` with event ports, adding pre-allocated sample-stamped event rings to `SharedAudioRing`, and delaying event streams alongside audio in `PdcInserter`.

3. **Platform Real-Time Thread Scheduling Gaps (`CpuTopology.cpp`):**
   - **Windows:** Uses MMCSS `AvSetMmThreadCharacteristicsW(L"Pro Audio")` + `THREAD_PRIORITY_TIME_CRITICAL` and `GetSystemCpuSetInformation` efficiency-class inspection.
   - **macOS:** Uses `pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)` and `hw.perflevel0.physicalcpu` P-core counts, **not** CoreAudio `os_workgroup_t` real-time constraints—explaining the multi-millisecond tail spikes seen at 4–8 chained processes on Apple Silicon.
   - **Linux:** Identifies P-cores via a `cpufreq` `>= 90%` of global max frequency heuristic (which can misclassify thermally throttled or non-standard hybrid topologies) and calls `pthread_setschedparam(SCHED_FIFO, 80)`, which silently falls back to normal CFS scheduling unless user `rtprio` limits (`ulimit -r` / PAM) are configured.

4. **Unauthenticated gRPC Control Plane:**
   - Because `rps-server` loads native plugin paths supplied by gRPC clients, exposing it to untrusted networks would allow remote native code execution. `rps-server` therefore binds to `127.0.0.1` + local Unix Domain Socket by default and logs a prominent security warning if `--bind` is pointed at a non-loopback interface. Native TLS and token authentication are not implemented yet.

---

## 7. Repository Layout & Library Dependencies

![Library Dependencies](diagrams/library-dependencies.png)

```text
rps/
├── CMakeLists.txt              # Root CMake configuration (C++23, compiler flags, CTest)
├── vcpkg.json                  # Manifest-mode dependency versions
├── proto/                      # Protobuf definitions (rps.proto, scanner.proto, host.proto)
├── docs/
│   ├── ARCHITECTURE.md         # System architecture, timing benchmarks & design trade-offs
│   ├── DEVELOPMENT.md          # Build internals, triplets, module guide & testing
│   ├── REFERENCE.md            # Exhaustive CLI, env var, SQLite, node & 48-RPC reference
│   └── diagrams/               # Mermaid sources (*.mmd) and offline-rendered PNGs (*.png)
├── scripts/
│   ├── generate_diagrams.py    # Offline Mermaid-to-PNG generator (mmdc)
│   └── build_mac_dual.sh       # macOS arm64 + x86_64 Rosetta dual-architecture build helper
├── libs/
│   ├── rps-core/               # Format traits, discovery, DB paths, AU utils, logging, CpuTopology
│   ├── rps-proto/              # Generated Protobuf & gRPC C++ libraries
│   ├── rps-ipc/                # Boost.Interprocess message queues & StdioPipeConnection
│   ├── rps-engine/             # ScanEngine, ProcessPool, watchdogs & SQLite DatabaseManager
│   ├── rps-audio/              # Lock-free SPSC SharedAudioRing
│   ├── rps-gui/                # SDL3 windowing, native HWND/Cocoa/X11 embedding & ImGui toolbar/sidebar
│   └── rps-coordinator/        # Graph model, slicer, PDC, GraphExecutor, Coordinator & hop benchmark
├── apps/
│   ├── rps-standalone/         # Standalone CLI scanner
│   ├── rps-server/             # gRPC daemon (scanning + hosting + graph coordinator)
│   ├── rps-pluginscanner/      # Disposable per-plugin scanner & latency probe worker
│   └── rps-pluginhost/         # Isolated VST3 & CLAP GUI / graph slice worker
└── examples/
    ├── python/                 # uv-managed Python CLI/TUI (rps_client) & PySide6 workbench (rps_client_gui)
    └── cpp/                    # C++ gRPC example client
```
