# RPS Python TUI & PySide6 Developer GUI Clients

This directory provides two Python clients for the RPS gRPC server:
- **`rps_client`** — Rich terminal TUI/CLI client (`uv run python -m rps_client`).
- **`rps_client_gui`** — PySide6 visual developer workbench (`uv run python -m rps_client_gui`) with full `rps_client` parity plus an interactive visual node graph displaying live latencies, PDC delay compensations, cross-slice SHM bridges, and process-slice diagnostics.

## Setup

```bash
cd examples/python

# Install dependencies and create .venv from uv.lock
uv sync

# Generate gRPC stubs (generates and patches imports)
uv run python generate_proto.py
```

Notes:
- This project uses `uv` as the package/environment manager.
- Recommended Python version is `3.13` (see `.python-version`).

## Usage

The client auto-spawns and kills `rps-server` unless `--server` is provided.
On Windows, auto-spawned server processes are attached to a Job Object so they are reliably cleaned up when the Python client exits.
Set `RPS_DEBUG_PROCESS_LIFECYCLE=1` to print spawn/attach/stop lifecycle logs.

### Scan (auto-managed server)

```bash
# Incremental scan of all formats (default)
uv run python -m rps_client scan

# Full scan, specific formats, limited
uv run python -m rps_client scan --mode full --formats vst3,clap --limit 50

# Single plugin scan
uv run python -m rps_client scan --scan /path/to/plugin.vst3

# Custom scan directories
uv run python -m rps_client scan --scan-dir /path/to/plugins --jobs 8

# Verbose debug output
uv run python -m rps_client scan --verbose
```

### Connect to an existing server

```bash
uv run python -m rps_client --server localhost:50051 scan --formats vst3
uv run python -m rps_client --server localhost:50051 status
uv run python -m rps_client --server localhost:50051 shutdown
```

### Options

```
uv run python -m rps_client --help
uv run python -m rps_client scan --help
```

| Option | Description |
|---|---|
| `--server HOST:PORT` | Connect to existing server (skip auto-spawn) |
| `--server-bin PATH` | Path to `rps-server` binary |
| `--port PORT` | Server port (default: 50051) |
| `--db PATH` | Database file (overrides `RPS_DB_PATH` and platform default) |

### Scan options

| Option | Description |
|---|---|
| `--formats`, `-f` | Comma-separated formats or `all` (default: `all`) |
| `--mode`, `-m` | `full`, `incremental`, `scan-latencies`, or `scan-latencies-all` (default: `incremental`) |
| `--jobs`, `-j` | Parallel workers (default: 6) |
| `--retries`, `-r` | Max retries per plugin (default: 3) |
| `--timeout`, `-t` | Per-plugin timeout in ms (default: 120000) |
| `--limit`, `-l` | Max plugins to scan, 0 = unlimited |
| `--filter` | Filename substring filter |
| `--scan` | Single plugin file to scan |
| `--scan-dir` | Directories to scan (repeatable) |
| `--verbose`, `-v` | Enable debug logging |

## PySide6 Developer GUI (`rps_client_gui`)

Launch the visual developer workbench (auto-spawns `rps-server` unless `--server` is given):

```bash
cd examples/python
uv sync
uv run rps-client-gui          # or: uv run python -m rps_client_gui

# Connect to an already-running server or override DB/audio defaults
uv run rps-client-gui --server localhost:50051
uv run rps-client-gui --db custom.db -sr 48000 -bs 128 -ad sdl3
```

### Workspaces
- **Graph Workbench**: Drag-and-drop DSP/I/O nodes (`Input`, `Output`, `Gain`, `Mixer`, `Delay`, `ChannelRouter`, `Downmix`, `SidechainInput`) and scanned VST3/CLAP plugins (including individual sub-plugins inside multi-class shells such as Waves WaveShells, identified by `(path, uid)`) onto a zoomable/pannable node canvas (with Format, Category, autocomplete Developer dropdown, and Latency tracking-preset filters, version/latency display, and an **Export XLSX…** button in the Scanned Plugins palette to export the filtered list to Excel `.xlsx` or `.csv` with all 31 SQLite metadata + latency columns). Supports **live DAW-style topology editing on active graphs** across all slicing strategies (`performance`, `default`, `crash_isolation`) without stopping audio playback: drop any pass-through node/plugin directly onto a highlighted wire to splice it inline (`InsertNodeOnEdge`), press `Del` to heal wires across deleted nodes (`heal_bypass=True`) or `Shift+Del` to delete without healing, drag multiple wires into any input port to **sum parallel plugins/branches in 64-bit precision** with automatic PDC alignment (no `Mixer` node required; hold `Shift` while dropping onto an occupied input port to replace existing wires via `replace_existing=True`), add dormant (`UNWIRED`) nodes to wire later, toggle **latency-compensated click-free live bypass** (`SetNodeBypass`) and **session-only Delta (`Δ` = wet − dry) monitoring** (`SetNodeDelta`, mutually exclusive with bypass) directly from the on-node power button (`⏻`), the `B` hotkey, the Inspector, or an open native SDL3 plugin window toolbar (two-way synced), live-edit `GainNode`s (`SetNodeGain`), `DelayNode`s (`SetNodeDelay`, with live PDC re-compensation), and `MixerNode` per-input gains (`SetNodeMixerGains`), create inactive or immediately-activated linear chains via **Quick Chain…** (`CreateChainRequest.auto_activate`), monitor live slice health via `WatchGraphEvents` with an opt-in **Auto-Restart** toggle and manual **Restart Slice** recovery (`RestartGraphSlice`), reconfigure graph sample rate and block size in-place (`SR` / `BS` → `Apply SR/BS`), open per-node native plugin GUIs, inspect/load presets & parameters, save/load graph JSON (preserving bypass states; delta remains session-only), run real-time/offline audio with peak meters, and verify phase alignment with **Measure PDC Impulse**.
  - **Node overlays**: Own latency (`smp` + `ms`), cumulative output latency (`Σ smp`), slice index (`S0`, `S1`, …), multi-edge summing port indicators (`Σ2`, `Σ3`, … with double-ring socket halo), dormant `UNWIRED` indicator on active unwired nodes, inline power/bypass button (`⏻`) with dimmed dashed bypassed card styling and `[BYPASSED]` subtitle tag, amber `[Δ]` delta monitoring indicator, and inline `GUI` toggle.
  - **Edge overlays**: Amber midpoint PDC compensation badges (`PDC +N smp (+X.XX ms)`), dashed cyan cross-slice SHM bridge wires (`SHM • N smp`), and a toggle (`Expand __pdc_* Nodes`) to inspect synthetic PDC `DelayNode` cards inline.
  - **Slice frames**: Translucent grouping frames showing slice PID, `RUNNING`/`CRASHED`/`PREVIEW` status, restart count, one-click **Restart Slice**, and worker `stderr` diagnostics.
- **Single-Plugin Host**: Headless/GUI plugin hosting (including per-UID selection for multi-class VST3/CLAP bundles) with Format, Category, autocomplete Developer, and Latency selector filters (showing plugin version and latency), editable `SR`/`BS`/`Ch` presets and in-place `Apply SR/BS/Ch` session reconfiguration (preserving plugin state), live parameters, presets, state save/load, latency/SHM telemetry, and both Shared Memory (`AudioRing`) and gRPC (`StreamAudio`) playback/offline processing.
- **Audio Harness (Live & Offline WAV Resampling)**: Reads 8/16/24/32-bit PCM, 32/64-bit IEEE float, and `WAVE_FORMAT_EXTENSIBLE` WAV files; automatically adapts channels and resamples via `libsoxr` (`soxr.ResampleStream` live during playback/looping and `soxr.resample` offline) to match the active graph/plugin target sample rate; exports offline processed or standalone converted WAVs (`Resample WAV…`) in selectable `16-bit PCM`, `24-bit PCM`, `32-bit PCM`, or `32-bit Float`.
- **Scanner & Plugin Library**: Full scanner controls (including `scan-latencies` / `scan-latencies-all` modes and a dedicated **Probe Latencies (48 kHz)** button), live per-worker progress bars, worker log/failure output, and searchable catalog filtered by Format, Category, autocomplete Developer, and Latency (with numeric-sortable Latency and Version columns), an **Export XLSX…** button (exports filtered & sorted catalog rows to `.xlsx` or `.csv` with all SQLite metadata + measured latency), plus one-click *Add to Graph* / *Open in Single-Plugin Host*.

### Running Offscreen GUI & Live Telemetry Tests

```bash
cd examples/python
QT_QPA_PLATFORM=offscreen uv run python -m unittest discover -s tests -v
```
