# RPS — Engineering Backlog & TODO

This document tracks active engineering follow-ups, known architectural limitations, and completed milestones. RPS is an active work in progress.

---

## Active Engineering Backlog

### 1. Lock-Free Dependency-Driven `GraphExecutor` Scheduling
- **Area:** `libs/rps-coordinator/src/GraphExecutor.cpp`
- **Context:** `GraphExecutor` currently dispatches topological wavefronts using a `std::mutex` and two `std::condition_variable` barriers per wavefront. At small buffer sizes (64–128 samples), kernel futex/condvar wakeups add measurable scheduling jitter (~9–18 µs p50, ~14–35 µs p99 across a 4-wavefront graph) and hold fast branches at wavefront barriers until the slowest node in the same level finishes.
- **Planned Improvement:** Replace level barriers with per-node atomic remaining-predecessor counters (`std::atomic<uint32_t>`) and bounded spin-then-park worker synchronization so downstream nodes become runnable immediately when their direct inputs complete.

### 2. MIDI, Note Events & Sample-Accurate Parameter Automation
- **Area:** `libs/rps-coordinator/`, `libs/rps-audio/`, `apps/rps-pluginhost/`
- **Context:** Graph ports and `SharedAudioRing` currently transport audio samples only. VST3 hosts supply a static 120 BPM 4/4 `ProcessContext`, CLAP hosts pass an empty input event list, and parameter edits arrive asynchronously over the control pipe at block boundaries.
- **Planned Improvement:** Introduce typed event ports in `Graph`, pre-allocated sample-stamped event frames in `SharedAudioRing` (note on/off, MIDI CC/sysex, parameter ramps, and live host transport state), and event-stream delay compensation in `PdcInserter` so delayed audio branches delay their event streams identically.

### 3. Platform Real-Time Audio Scheduling Improvements
- **Area:** `libs/rps-core/src/CpuTopology.cpp`, `libs/rps-coordinator/src/GraphWorkerMain.cpp`
- **Context:**
  - **macOS:** Worker audio threads currently request `QOS_CLASS_USER_INTERACTIVE` without joining the CoreAudio device `os_workgroup_t`, which leaves multi-process chains susceptible to scheduler tail spikes on Apple Silicon under deeper worker hop counts.
  - **Linux:** P-core detection relies on a `cpufreq` `>= 90%` max-frequency heuristic, and `pthread_setschedparam(SCHED_FIFO, 80)` requires user `rtprio` limits (`ulimit -r` / PAM `/etc/security/limits.conf`) or RTKit integration.
- **Planned Improvement:** Propagate/join CoreAudio `os_workgroup` across slice workers on macOS, add RTKit portal support + explicit fallback diagnostics when `SCHED_FIFO` is denied on Linux, and refine Linux hybrid-core topology detection (`cpus_capacity` / cluster topology).

### 4. Optional Authentication & TLS for Remote `rps-server` Connections
- **Area:** `apps/rps-server/`
- **Context:** `rps-server` now defaults to `127.0.0.1` + local Unix Domain Socket, but opt-in remote TCP (`--bind`) still uses `grpc::InsecureServerCredentials()`. Because hosting RPCs load native plugin binaries on the host machine, remote TCP is only safe on isolated, trusted networks.
- **Planned Improvement:** Add opt-in mTLS / token authentication and optional plugin-directory allowlisting for remote server deployments.

### 5. Additional Hosting Formats & Network Audio Transport
- **Area:** `apps/rps-pluginhost/`, `libs/rps-audio/`
- **Planned Improvement:**
  - Extend `rps-pluginhost` hosting beyond VST3 and CLAP (e.g., AudioUnit hosting on macOS, LV2 on Linux, native Wayland viewport embedding where supported by plugins).
  - Add an optional low-overhead UDP audio transport alongside `StreamAudio` for LAN experimentation.

---

## Completed Milestones

- **AudioUnit (`AuScanner`) Hardening & Hardware Qualification:** Fixed `cfNameString` ownership (`kAudioUnitParameterFlag_HasCFNameString` / `CFNameRelease`), MacRoman & numeric/hex FourCC parsing, dynamic in-process `AudioComponentRegister()` for unregistered `.component` paths, multi-component `.component` and AUv3 `.appex` catalog expansion (`au_plugins`), exhaustive Global/Input/Output bus parameter extraction, and 48 kHz `kAudioUnitProperty_Latency` probing; verified on Apple Silicon macOS hardware.
- **Server Loopback Default & Fail-Fast Worker SEH:** Changed `rps-server` default TCP bind from `0.0.0.0` to `127.0.0.1` (with `--bind` override and non-loopback security warnings) and updated Windows SEH handlers in `rps-pluginhost` audio/load paths to log crash details and terminate the worker process immediately rather than continuing with potentially corrupted process state.
- **Internal Protobuf IPC:** Replaced legacy JSON IPC with `scanner.proto` over `Boost.Interprocess` message queues (scanner path) and length-prefixed `host.proto` over stdin/stdout pipes with stdout→stderr redirection (host path).
- **Out-of-Process Graph Engine & Workbench:** Implemented single- and multi-slice out-of-process graph execution (`rps-coordinator`), shared-memory SPSC audio rings (`rps-audio`), automatic PDC (`PdcInserter` / `DelayNode`), 64-bit multi-edge fan-in summing, live topology mutation and click-free bypass/delta monitoring, `SaveGraph`/`LoadGraph` persistence, slice crash monitoring/recovery (`WatchGraphEvents`, `RestartGraphSlice`), and the Python TUI + PySide6 developer workbench.
