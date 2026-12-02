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

### 3. Exhaustive AudioUnit Parameter Extraction
- **File:** `apps/rps-pluginscanner/src/scanners/AuScanner.mm`
- **Description:** The AU scanner currently only queries `kAudioUnitScope_Global` for parameters. Many plugins (especially multi-bus effects and synths) register automatable parameters under `kAudioUnitScope_Input` or `kAudioUnitScope_Output`.
- **Action:** Iterate over input/output scopes and their respective buses to ensure all plugin parameters are captured.

### 4. Dynamic AudioUnit Registration for Arbitrary Paths
- **File:** `apps/rps-pluginscanner/src/scanners/AuScanner.mm`
- **Description:** `AudioComponentFindNext` only searches for components that have already been registered by macOS (typically residing in `/Library/Audio/Plug-Ins/Components`). If a user attempts to scan an unregistered `.component` bundle located elsewhere (e.g., `~/Downloads/`), the instantiation will fail.
- **Action:** If `AudioComponentFindNext` fails, dynamically register the bundle for the duration of the process using `AudioComponentRegister()` before attempting to find it again.

### 5. FourCC Parsing Fallback in AU `Info.plist`
- **File:** `apps/rps-pluginscanner/src/scanners/AuScanner.mm`
- **Description:** The `fourccToUInt32` lambda expects the string representation of a type/subtype to be exactly 4 characters long. Some legacy or poorly-formed plugins provide these codes as raw base-10 integers in the `Info.plist`. In these cases, the string conversion yields a numeric string (e.g., `"1096107074"`), which fails the length check.
- **Action:** Add a fallback mechanism to check if the string can be parsed as a raw integer (e.g., `[str longLongValue]`) if the length is not 4.

## 🔵 Epic / Long-Term Vision

### 6. Expand to Out-of-Process Plugin Engine (RPE)
- **Description:** Evolve the scanner into a full execution engine. The core GUI hosting infrastructure is already in place — `rps-pluginhost-vst3` and `rps-pluginhost-clap` can remotely instantiate plugins, embed native GUIs in SDL3 windows with ImGui preset sidebars, stream parameter changes, manage presets, and save/restore state via gRPC. The Python TUI (`open-gui` command) provides an interactive client with fuzzy plugin selection.
- **Remaining Work:**
  - **Audio Data Plane:** ~~Add real-time audio buffer streaming.~~ ✅ Shared memory ring buffer implemented (`rps-audio` library). gRPC audio streaming via `StreamAudio` bidi RPC also implemented (server proxies to shared memory ring). Real-time playback available via both shared memory (`play-audio`) and gRPC (`play-audio-grpc`) paths. **Remaining:** fast UDP socket for low-latency remote/network streaming.
  - **Plugin Chains & Graphs:** ~~Support hosting entire effects chains within isolated worker processes.~~ ✅ Completed: single-slice and multi-slice out-of-process graph execution (`rps-coordinator`), automatic PDC (`DelayNode`/`PdcInserter`), per-node GUI/state/preset/parameter control, `SaveGraph`/`LoadGraph` persistence, and off-RT live graph hot-swapping.
  - **Network Streaming:** Enable remote plugin hosting over the network (audio via UDP, control via gRPC).
  - **macOS/Linux GUI Hosting:** Extend the SDL3-based GUI hosting to macOS (Cocoa embedding) and Linux (X11/Wayland embedding).

