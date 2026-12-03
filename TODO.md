# RPS - TODO List

This document tracks identified architectural improvements and known bugs across the project, ordered by priority.

## 🔴 Critical Priority (Bugs & Stability)

### ~~1. Fix `EXC_BAD_ACCESS` (Double-Free) in AudioUnit Scanner~~ ✅ DONE
- **File:** `apps/rps-pluginscanner/src/scanners/AuScanner.mm`
- **Status:** Fixed. `AuScanner.mm` now checks `kAudioUnitParameterFlag_HasCFNameString` before reading `cfNameString`, only calls `CFRelease` when `kAudioUnitParameterFlag_CFNameRelease` is set, and falls back to `paramInfo.name`.

## 🟠 High Priority (Architecture & Performance)

### ~~2. Replace Internal IPC Mechanism (JSON/Named Queues -> Protobuf)~~ ✅ DONE
- **Status:** Completed. All internal IPC now uses Protobuf serialization.
  - **Scanner path** (`ProcessPool` ↔ `rps-pluginscanner`): Protobuf over Boost.Interprocess message queues (`proto/scanner.proto`). MQ retained for crash diagnostics and stdout/stderr independence.
  - **Pluginhost path** (`GuiSessionManager` ↔ `rps-pluginhost-*`): Length-prefixed Protobuf over stdin/stdout pipes (`proto/host.proto`, `StdioPipeConnection`). Plugin stdout redirected to stderr to protect the IPC stream.
- **Removed:** `Messages.cpp` (JSON serialization), `Boost::json` dependency from `rps-ipc` and `rps-engine`. `Messages.hpp` retained as data-only structs.

## 🟡 Medium Priority (Enhancements)

### ~~3. Exhaustive AudioUnit Parameter Extraction~~ ✅ DONE (pending macOS hardware qualification)
- **File:** `apps/rps-pluginscanner/src/scanners/AuScanner.mm`, `libs/rps-core/include/rps/core/AuMetadataUtils.hpp`
- **Status:** Implemented. `AuScanner.mm` now queries `kAudioUnitScope_Global`, `kAudioUnitScope_Input` (buses `0..min(inBuses, 64)-1`), and `kAudioUnitScope_Output` (buses `0..min(outBuses, 64)-1`) with `ParameterInfo(scope, paramID)`, deduplication, safety caps, `@try/@catch` isolation, and scoped parameter formatting (`[Input]`, `[Input N]`, `[Output]`, `[Output N]`).

### ~~4. Dynamic AudioUnit Registration for Arbitrary Paths~~ ✅ DONE (pending macOS hardware qualification)
- **File:** `apps/rps-pluginscanner/src/scanners/AuScanner.mm`
- **Status:** Implemented. When `AudioComponentFindNext()` misses an unregistered `.component` bundle outside system directories, `AuScanner` resolves `factoryFunction` via `CFBundleGetFunctionPointerForName` / `dlopen`+`dlsym` and calls `AudioComponentRegister()` strictly in-process inside the short-lived `rps-pluginscanner` worker.

### ~~5. FourCC Parsing Fallback in AU `Info.plist`~~ ✅ DONE (cross-platform tested; pending macOS hardware qualification)
- **File:** `libs/rps-core/include/rps/core/AuMetadataUtils.hpp`, `apps/rps-pluginscanner/src/scanners/AuScanner.mm`
- **Status:** Implemented. Fixed signed-`char` MacRoman sign-extension bug, added `NSNumber` / base-10 / `0x`-hex FourCC fallback (`parseAuFourCC` / `formatAuFourCC`), added multi-component `.component` & AUv3 `.appex` expansion into `au_plugins` (`ListPlugins` & `loadPluginsForLatencyProbe`), `SupportedNumChannels` I/O fallback, and `AuScanner::probeLatency()` (48 kHz `kAudioUnitProperty_Latency`).

## 🔵 Epic / Long-Term Vision

### 6. Expand to Out-of-Process Plugin Engine (RPE)
- **Description:** Evolve the scanner into a full execution engine. The core GUI hosting infrastructure is already in place — `rps-pluginhost` (`--format vst3|clap`) remotely instantiates plugins, embeds native GUIs in SDL3 windows with ImGui preset sidebars, streams parameter changes, manages presets, and saves/restores state via gRPC. The Python TUI (`rps_client`) and PySide6 Workbench (`rps_client_gui`) provide interactive clients.
- **Remaining Work:**
  - **Audio Data Plane:** ~~Add real-time audio buffer streaming.~~ ✅ Shared memory ring buffer implemented (`rps-audio` library). gRPC audio streaming via `StreamAudio` bidi RPC also implemented (server proxies to shared memory ring). Real-time playback available via both shared memory (`play-audio`) and gRPC (`play-audio-grpc`) paths. **Remaining:** fast UDP socket for low-latency remote/network streaming.
  - **Plugin Chains & Graphs:** ~~Support hosting entire effects chains within isolated worker processes.~~ ✅ Completed: single-slice and multi-slice out-of-process graph execution (`rps-coordinator`), automatic PDC (`DelayNode`/`PdcInserter`), multi-edge 64-bit fan-in summing, live topology editing (`InsertNodeOnEdge`, heal-delete, wire re-patching), click-free live bypass & session-only Delta (`wet − dry`) monitoring, live `DelayNode`/`MixerNode` editing, per-node GUI/state/preset/parameter control, `SaveGraph`/`LoadGraph` persistence, and slice health monitoring (`WatchGraphEvents`, `RestartGraphSlice`, opt-in crash auto-restart with exponential backoff).
  - **Network Streaming:** Enable remote plugin hosting over the network (audio via UDP, control via gRPC).
  - **macOS/Linux GUI Hosting:** Extend the SDL3-based GUI hosting to macOS (Cocoa embedding) and Linux (X11/Wayland embedding).

