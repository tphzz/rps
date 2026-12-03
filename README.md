# RPS

**RPS** is an open-source, cross-platform C++23 toolkit for out-of-process audio plugin scanning and experimental out-of-process plugin/graph audio hosting.

Third-party audio plugins are native shared libraries that execute arbitrary code: they can segfault during initialization, block on license dialogs, write to `stdout`, or hang during `dlclose` / `DLL_PROCESS_DETACH`. RPS runs plugin code inside disposable worker processes (`rps-pluginscanner` and `rps-pluginhost`) so a crashing plugin terminates its worker rather than taking down your host application or scan run.

> **Project Status:** RPS is an **active work in progress**. The multi-format plugin scanner and SQLite catalog are tested across Windows, macOS, and Linux; the out-of-process VST3/CLAP audio graph engine and developer workbench are functional for audio routing, plugin GUI hosting, and experimentation, with several real-time and DAW features (such as MIDI/event routing, sample-accurate automation, and macOS audio workgroups) still on the roadmap.

---

## Who Is RPS For?

- **Audio tool, host, and DAW developers** who want crash-isolated plugin discovery or a reference C++23 implementation of shared-memory multi-process plugin hosting.
- **Studio / catalog tooling authors** who want a queryable SQLite database (with FTS5 search and 48 kHz latency measurements) of installed plugins on Windows, macOS, and Linux.
- **Developers in Python, C++, or other gRPC-supported languages** who want to inspect, open, and route audio through VST3 and CLAP plugins out-of-process.

---

## What Works Today & Current Limitations

| Capability | Current Status |
|---|---|
| **Plugin Scanning (`rps-standalone`, `rps-server`)** | **7 formats:** VST3, CLAP, macOS AudioUnit (`.component` + AUv3 `.appex`), LV2, LADSPA, Pro Tools AAX (via `.plugincache.txt`), and compile-time optional VST2.4. Supports parallel worker pools, watchdogs, incremental `mtime` caching, multi-plugin bundle expansion, FTS5 search, and isolated 48 kHz latency probing for VST3, CLAP, and AU. |
| **Plugin & Graph Hosting (`rps-pluginhost`)** | **VST3 and CLAP** (64-bit). Supports single-plugin hosting and directed acyclic audio graphs (`performance`, `default`, and `crash_isolation` slicing), automatic Plugin Delay Compensation (PDC), 64-bit multi-edge summing, live topology edits, click-free bypass, session-only wet-minus-dry delta monitoring, state save/restore, and native editor embedding (Win32 `HWND`, macOS Cocoa `NSWindow`, Linux X11). |
| **Audio-Only Signal Graph** | Graphs currently transport **audio only**. MIDI/note events, sample-accurate parameter automation, and live tempo/transport sync are not implemented yet (VST3 receives a static 120 BPM 4/4 context; CLAP receives an empty event list). |
| **Crash Isolation vs. Stall Isolation** | Worker crashes (`SIGSEGV`, fatal Windows SEH access violations) terminate only the worker process and can optionally auto-restart with cached state. However, a plugin that deadlocks or stalls inside its audio callback will cause audio dropouts until the buffer wait times out or the slice is restarted. |
| **Local-First Control Plane** | `rps-server` binds to `127.0.0.1:50051` plus a local Unix Domain Socket by default and uses unauthenticated gRPC. Non-loopback `--bind` is opt-in for isolated, trusted networks only. |

---

## Quickstart (Prebuilt Binaries)

Portable archives are published for **Windows (`x64`, `arm64`)**, **macOS (`arm64`, `x86_64`)**, and **Linux (`x64`, `arm64`)**. Keep all executables from the archive in the same directory so `rps-standalone` and `rps-server` can locate `rps-pluginscanner` and `rps-pluginhost` beside themselves.

### 1. Scan Installed Plugins to SQLite

```bash
# Scan standard OS plugin folders (incremental mode; skips unchanged files on repeat runs)
./rps-standalone

# Scan only VST3 and CLAP with 8 parallel workers into an explicit SQLite file
./rps-standalone --formats vst3,clap --jobs 8 --db ./plugins.db

# Measure 48 kHz processing latency for cataloged VST3, CLAP, and macOS AU plugins
./rps-standalone --mode scan-latencies --db ./plugins.db
```

*(On Windows, run `rps-standalone.exe`.)*

### 2. Query the Catalog with `sqlite3` (or Any SQLite Client)

```bash
sqlite3 ./plugins.db \
  "SELECT format, vendor, name, num_inputs, num_outputs, latency_samples
   FROM plugins
   WHERE status = 'SUCCESS'
   ORDER BY vendor, name
   LIMIT 20;"
```

### 3. Run the Developer Workbench or Python CLI (Optional)

From a source checkout with [`uv`](https://docs.astral.sh/uv/) installed (the Python clients automatically start and manage a local `rps-server` over Unix Domain Sockets when one is not already running):

```bash
cd examples/python
uv sync

# Launch the PySide6 visual graph workbench, plugin browser, and scanner UI
uv run python -m rps_client_gui

# Or open a plugin editor from the terminal with real-time SDL3 audio playback
uv run python -m rps_client open-gui --format vst3 --audio --audio-device sdl3 -bs 256
```

---

## Core CLI & Server Overview

Full flag tables, all 48 gRPC RPCs, and the complete 9-table SQLite schema are documented in **[docs/REFERENCE.md](docs/REFERENCE.md)**.

### `rps-standalone` Common Options

```text
  -h [ --help ]                    Produce help message
  -d [ --scan-dir ] arg            Directories to recursively scan for plugins
  -s [ --scan ] arg                Single file or bundle to scan
  -b [ --scanner-bin ] arg         Path to rps-pluginscanner binary
  -t [ --timeout ] arg (=120000)   Per-plugin timeout in ms (0 = no timeout)
  -j [ --jobs ] arg (=6)           Number of parallel scanner workers
  -f [ --formats ] arg (=all)      Comma-separated formats (e.g. vst3,clap,au) or 'all'
      --filter arg                 Substring filter on plugin filename
  -l [ --limit ] arg (=0)          Maximum plugins to scan (0 = unlimited)
  -v [ --verbose ]                 Print worker/plugin debug output
  -r [ --retries ] arg (=3)        Retries before marking a failing plugin blocked
      --db arg                     SQLite database path (overrides RPS_DB_PATH)
  -m [ --mode ] arg (=incremental) 'incremental', 'full', 'scan-latencies', or 'scan-latencies-all'
```

**Default plugin search paths** (64-bit plugins only; VST2 is excluded from `--formats all` and requires explicit `--formats vst2` on VST2-enabled builds):
- **Windows:** `C:\Program Files\Common Files\{VST3,CLAP,Avid\Audio\Plug-Ins}`, `C:\Program Files\{Steinberg\VstPlugins,VstPlugins}`
- **macOS:** `/Library/Audio/Plug-Ins/{VST3,CLAP,Components,VST}` (plus `~/Library/Audio/Plug-Ins/...`), `/Library/Application Support/Avid/Audio/Plug-Ins`
- **Linux:** `/usr/{lib,local/lib}/{vst3,clap,lv2,vst}`, `/usr/{lib,lib64,local/lib,local/lib64}/ladspa`, `~/.{vst3,clap,lv2,vst,ladspa}`

**Database path precedence:** `--db <path>` → `RPS_DB_PATH` env var → platform user data directory (`%LOCALAPPDATA%\tphzz\rps\rps-plugins.db` on Windows, `~/Library/Application Support/tphzz/rps/rps-plugins.db` on macOS, `$XDG_DATA_HOME/tphzz/rps/rps-plugins.db` or `~/.local/share/tphzz/rps/rps-plugins.db` on Linux).

### `rps-server`

```text
  -h [ --help ]                    Produce help message
      --bind arg (=127.0.0.1)      TCP bind address (127.0.0.1 default; non-loopback logs warning)
  -p [ --port ] arg (=50051)       gRPC listen port
      --db arg                     SQLite database path (overrides RPS_DB_PATH)
  -b [ --scanner-bin ] arg         Path to rps-pluginscanner binary
```

Logging across `rps-server`, `rps-pluginscanner`, and `rps-pluginhost` is configured through environment variables (`RPS_<COMPONENT>_LOGGING=true` and `RPS_<COMPONENT>_LOGLEVEL=debug|info|warn|error`, plus optional `RPS_LOG_DIR`):

```bash
# Example: run rps-server with debug logging enabled
RPS_SERVER_LOGGING=true RPS_SERVER_LOGLEVEL=debug ./rps-server --port 50051 --db ./plugins.db
```

---

## Building from Source

### Prerequisites

| Tool | Minimum Version | Notes |
|---|---|---|
| **CMake** | 3.22 (3.22.4+ macOS; 4.2+ for VS 2026 generator) | Ninja generator recommended on all platforms |
| **C++ Compiler** | C++23 capable | MSVC or `clang-cl` (Windows), AppleClang (macOS), GCC or Clang 18+ (Linux) |
| **Ninja** | 1.11+ | Fast parallel build backend |
| **vcpkg** | Manifest baseline in `vcpkg.json` | Builds static Boost, gRPC, Protobuf, SQLite3 (FTS5), spdlog, SDL3, and ImGui |
| **Git** | 2.x | Clone repository and SDK submodules |

### 1. Clone Repository & Bootstrap vcpkg

```bash
git clone https://github.com/tphzz/rps.git
cd rps
git submodule update --init --recursive
```

If you do not already have a `vcpkg` checkout containing the baseline commit pinned in `vcpkg.json`:

```bash
git clone https://github.com/microsoft/vcpkg.git /path/to/vcpkg
cd /path/to/vcpkg
git checkout 62159a45e18f3a9ac0548628dcaf74fcb60c6ff9
./bootstrap-vcpkg.sh   # or bootstrap-vcpkg.bat on Windows
```

### 2. Configure & Build

#### Windows x64 (MSVC — Developer PowerShell for Visual Studio)

```powershell
cmake -S . -B build-vc -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static `
  -DRPS_MSVC_STATIC_RUNTIME=ON -DRPS_ENABLE_VST2=OFF -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build-vc --config Release
```

*(For `clang-cl` on Windows x64, pass `-DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DVCPKG_TARGET_TRIPLET=x64-windows-static-clang -DVCPKG_OVERLAY_TRIPLETS=triplets`. For Windows ARM64, use `-DVCPKG_TARGET_TRIPLET=arm64-windows-static` in an ARM64 VS Developer PowerShell.)*

#### macOS (`arm64` Apple Silicon / `x86_64` Intel)

```bash
cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_TOOLCHAIN_FILE=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DVCPKG_TARGET_TRIPLET=arm64-osx-release
cmake --build build --config Release
```

*(Use `-DCMAKE_OSX_ARCHITECTURES=x86_64 -DVCPKG_TARGET_TRIPLET=x64-osx-release` for Intel builds.)*

#### Linux (Ubuntu / Debian / Fedora)

Install system windowing, audio, and autotools build headers first:

```bash
# Ubuntu / Debian
sudo apt install build-essential cmake ninja-build pkg-config curl zip unzip tar \
  autoconf autoconf-archive automake libtool libltdl-dev \
  libx11-dev libxft-dev libxext-dev libwayland-dev wayland-protocols \
  libxkbcommon-dev libegl1-mesa-dev libibus-1.0-dev libasound2-dev

# Configure & build (use x64-linux or arm64-linux)
cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DVCPKG_TARGET_TRIPLET=x64-linux
cmake --build build --config Release
```

### 3. Run Automated Tests

```bash
ctest --test-dir build -C Release --output-on-failure --no-tests=error
```

*(Optional proprietary VST2.4 scanning can be enabled locally via `-DRPS_ENABLE_VST2=ON -DRPS_VST2_SDK_PATH=/path/to/vstsdk2.4`; the VST2 SDK is never distributed with RPS.)*

---

## Binary Distribution Notes

- **Archive layout:** Keep the executables in the extracted archive together in the same directory; `rps-standalone` and `rps-server` resolve `rps-pluginscanner` and `rps-pluginhost` relative to their own executable directory. Apple Silicon macOS archives also include `_x86_64` worker companions for scanning/hosting Intel plugins under Rosetta 2.
- **Windows installers:** Support per-user installation with an optional `PATH` entry.
- **Linux archives:** Record `build_os` (e.g., Ubuntu 22.04 vs. 24.04) in `build-info.json`; match the archive to a compatible system `glibc` baseline and ensure OS X11/ALSA/Wayland runtime libraries are installed.
- **Provenance:** Every release archive includes third-party license notices and `build-info.json` with the source commit, build flags, and payload hashes.

---

## Documentation

- **[ARCHITECTURE.md](ARCHITECTURE.md)** — System architecture, IPC rationale, multi-process audio timing & measured latency benchmarks, graph execution model, and known design trade-offs.
- **[docs/REFERENCE.md](docs/REFERENCE.md)** — Complete CLI flags, environment variables, 9-table SQLite schema, 11 graph node types, and all 48 gRPC RPCs.
- **[DEVELOPMENT.md](DEVELOPMENT.md)** — Build internals, vcpkg triplets, module walkthrough, testing, benchmarks, and diagram generation.
- **[TODO.md](TODO.md)** — Active engineering backlog and completed milestones.

## License

MIT License
