# RPS Technical Reference

This document provides the complete command-line, environment-variable, SQLite schema, graph node, and gRPC API reference for **RPS**.

For high-level usage and quickstart instructions, see [README.md](../README.md). For system design and measured performance characteristics, see [ARCHITECTURE.md](../ARCHITECTURE.md). For build and contributor internals, see [DEVELOPMENT.md](../DEVELOPMENT.md).

---

## Table of Contents

1. [CLI Reference](#1-cli-reference)
   - [`rps-standalone`](#11-rps-standalone)
   - [`rps-server`](#12-rps-server)
   - [Scan Modes](#13-scan-modes)
2. [Configuration & Environment Variables](#2-configuration--environment-variables)
   - [Database Path Resolution](#21-database-path-resolution)
   - [Logging Environment Variables](#22-logging-environment-variables)
3. [SQLite Database Schema](#3-sqlite-database-schema)
   - [Tables](#31-tables)
   - [Full-Text Search (`plugins_fts`)](#32-full-text-search-plugins_fts)
   - [Indexes](#33-indexes)
4. [Graph Node Catalog](#4-graph-node-catalog)
5. [gRPC API Reference (`rps.v1.RpsService`)](#5-grpc-api-reference-rpsv1rpsservice)
   - [Scanning & Server Lifecycle](#51-scanning--server-lifecycle)
   - [Single-Plugin Hosting & Audio Streaming](#52-single-plugin-hosting--audio-streaming)
   - [Graph Lifecycle & Chain Convenience](#53-graph-lifecycle--chain-convenience)
   - [Graph Inspection, Per-Node Control & Persistence](#54-graph-inspection-per-node-control--persistence)
   - [Live Graph Mutation, DSP Controls & Slice Recovery](#55-live-graph-mutation-dsp-controls--slice-recovery)

---

## 1. CLI Reference

### 1.1 `rps-standalone`

Command-line plugin scanner that runs `rps-engine` directly without starting the gRPC server.

| Flag | Short | Default | Description |
|---|---|---|---|
| `--help` | `-h` | — | Print usage help and exit |
| `--scan-dir <dir>...` | `-d` | OS standard paths | Directories to recursively scan for plugins (accepts multiple paths) |
| `--scan <file>` | `-s` | — | Scan a single plugin file or bundle path |
| `--scanner-bin <path>` | `-b` | `rps-pluginscanner[.exe]` | Path to the worker scanner executable |
| `--timeout <ms>` | `-t` | `120000` | Per-plugin watchdog timeout in milliseconds (`0` disables timeout) |
| `--jobs <N>` | `-j` | `6` | Number of parallel worker processes (`0` is clamped to `1`) |
| `--formats <list>` | `-f` | `all` | Comma-separated format list (e.g., `vst3,clap,au`) or `all` (note: `vst2` requires explicit `--formats vst2` when compiled with `-DRPS_ENABLE_VST2=ON`) |
| `--filter <substr>` | — | — | Only scan plugin filenames containing `<substr>` |
| `--limit <N>` | `-l` | `0` | Stop after `<N>` plugins (`0` = unlimited) |
| `--verbose` | `-v` | off | Print worker and plugin diagnostic output during scanning |
| `--retries <N>` | `-r` | `3` | Retry count for crashed or failed plugins before marking blocked (`0` = no retries) |
| `--db <path>` | — | Platform user data dir | Output SQLite database file path (overrides `RPS_DB_PATH`) |
| `--mode <mode>` | `-m` | `incremental` | Scan mode: `incremental`, `full`, `scan-latencies`, or `scan-latencies-all` |

Exit code is `0` when all scanned plugins succeed or are skipped cleanly, and `1` if any plugin fails, crashes, or times out (or if CLI arguments are invalid).

### 1.2 `rps-server`

Long-lived gRPC daemon exposing both plugin scanning and the out-of-process plugin/graph host.

| Flag | Short | Default | Description |
|---|---|---|---|
| `--help` | `-h` | — | Print usage help and exit |
| `--bind <addr>` | — | `127.0.0.1` | TCP listen address (`127.0.0.1`, `::1`, `0.0.0.0`, or specific interface IP) |
| `--port <port>` | `-p` | `50051` | TCP listen port (also suffixes the local Unix Domain Socket name) |
| `--db <path>` | — | Platform user data dir | SQLite database file path (overrides `RPS_DB_PATH`) |
| `--scanner-bin <path>` | `-b` | `rps-pluginscanner[.exe]` | Path to the worker scanner executable |

**Transport & Security Note:**
- By default, `rps-server` listens only on loopback (`127.0.0.1:<port>`) plus a local Unix Domain Socket (`<temp_dir>/rps-server-<port>.sock` on Linux, macOS, and Windows 10+).
- `rps-server` uses unauthenticated, unencrypted gRPC (`InsecureServerCredentials`), and its hosting RPCs load native plugin binaries on the server host. Binding to a non-loopback address (`--bind 0.0.0.0` or a LAN IP) prints a startup warning and should only be used on isolated, trusted networks.

### 1.3 Scan Modes

| Mode | Behavior |
|---|---|
| `incremental` | Default. Compares filesystem `mtime` against `plugins`, `plugins_skipped`, and `plugins_blocked` for the selected format(s). Scans only new or modified plugins and prunes entries whose files were removed from disk. Preserves previously measured per-UID latencies when a plugin's metadata is rescanned. |
| `full` | Clears existing rows for the requested format(s) across `plugins`, `plugins_skipped`, and `plugins_blocked` (leaving other formats untouched) and rescans all discovered candidates from scratch. |
| `scan-latencies` | Instantiates already-cataloged **VST3**, **CLAP**, and **macOS AudioUnit (AU)** plugins (including individual classes/components in multi-plugin bundles) whose `latency_samples` is currently `-1` (unknown), activates audio processing at **48 kHz** inside `rps-pluginscanner`, and records the reported latency in samples. |
| `scan-latencies-all` | Same 48 kHz isolated probe as `scan-latencies`, but re-measures all cataloged VST3, CLAP, and AU entries regardless of whether a latency value was already recorded. |

---

## 2. Configuration & Environment Variables

### 2.1 Database Path Resolution

Both `rps-standalone` and `rps-server` resolve the SQLite database path in strict precedence order:

1. Explicit `--db <path>` command-line flag.
2. `RPS_DB_PATH` environment variable (when non-empty).
3. Platform user data directory default:
   - **Windows:** `%LOCALAPPDATA%\tphzz\rps\rps-plugins.db`
   - **macOS:** `$HOME/Library/Application Support/tphzz/rps/rps-plugins.db`
   - **Linux:** `$XDG_DATA_HOME/tphzz/rps/rps-plugins.db` (if `XDG_DATA_HOME` is set and absolute), otherwise `$HOME/.local/share/tphzz/rps/rps-plugins.db`

Parent directories are created automatically when opening the database.

### 2.2 Logging Environment Variables

Structured logging (`spdlog`) is configured via environment variables rather than CLI flags so worker child processes inherit settings cleanly across process boundaries. By default, file logging is disabled (`off`).

| Variable | Values | Default | Applies To |
|---|---|---|---|
| `RPS_SERVER_LOGGING` | `true` / `false` | `false` | `rps-server` (`rps-server.log`) |
| `RPS_SERVER_LOGLEVEL` | `trace`, `debug`, `info`, `warn`, `error` | `info` | `rps-server` |
| `RPS_PLUGINSCANNER_LOGGING` | `true` / `false` | `false` | `rps-pluginscanner` (`rps-pluginscanner.worker_<N>.log`) |
| `RPS_PLUGINSCANNER_LOGLEVEL` | `trace`, `debug`, `info`, `warn`, `error` | `info` | `rps-pluginscanner` |
| `RPS_PLUGINHOST_LOGGING` | `true` / `false` | `false` | `rps-pluginhost` (`rps-pluginhost.<format>.<name>.log`) |
| `RPS_PLUGINHOST_LOGLEVEL` | `trace`, `debug`, `info`, `warn`, `error` | `info` | `rps-pluginhost` |
| `RPS_LOG_DIR` | Directory path | Current working directory | Directory where enabled `.log` files are written (`rps-server` exports its resolved directory to child workers) |

---

## 3. SQLite Database Schema

Connections enable `PRAGMA journal_mode = WAL;`, `PRAGMA foreign_keys = ON;`, and a 5,000 ms `sqlite3_busy_timeout`. All batch writes run inside explicit `BEGIN TRANSACTION` / `COMMIT` blocks.

### 3.1 Tables

#### `plugins` — Primary Plugin Catalog (1 row per scanned bundle/binary)

| Column | Type | Default | Description |
|---|---|---|---|
| `id` | `INTEGER PRIMARY KEY AUTOINCREMENT` | — | Internal row ID |
| `format` | `TEXT` | — | Format identifier (`vst3`, `clap`, `au`, `lv2`, `ladspa`, `aax`, `vst2`) |
| `path` | `TEXT UNIQUE NOT NULL` | — | Canonical filesystem path to bundle or binary |
| `name` | `TEXT` | — | Primary plugin display name |
| `uid` | `TEXT` | — | Format-specific unique identifier (VST3 CID, CLAP ID, AU FourCC triad, LV2 URI, etc.) |
| `vendor` | `TEXT` | — | Manufacturer / vendor name |
| `version` | `TEXT` | — | Version string |
| `description` | `TEXT` | — | Optional description |
| `url` | `TEXT` | — | Vendor or plugin URL |
| `category` | `TEXT` | — | Category string (e.g., `Fx`, `Instrument`) |
| `num_inputs` | `INTEGER` | `0` | Primary input channel count |
| `num_outputs` | `INTEGER` | `0` | Primary output channel count |
| `status` | `TEXT NOT NULL` | — | Scan status (`SUCCESS`, `FAIL`, `CRASH`, `TIMEOUT`) |
| `error_message` | `TEXT` | — | Diagnostic message when `status != 'SUCCESS'` |
| `scan_time_ms` | `INTEGER` | `0` | Worker scan duration in milliseconds |
| `file_mtime` | `TEXT` | — | Cached filesystem modification timestamp for incremental scans |
| `file_hash` | `TEXT` | — | Optional file hash |
| `factory_email` | `TEXT` | — | Module factory contact email (VST3) |
| `factory_flags` | `INTEGER` | `0` | Module factory flags (VST3) |
| `architecture` | `TEXT` | — | Binary architecture string (e.g., `x86_64`, `arm64`, `universal`) |
| `latency_samples` | `INTEGER` | `-1` | Reported latency in samples (`-1` = unknown/unprobed, `0` = zero latency, `>0` = samples) |
| `latency_sample_rate` | `INTEGER` | `0` | Sample rate in Hz at which `latency_samples` was measured (e.g., `48000`) |
| `last_scanned` | `TIMESTAMP` | `CURRENT_TIMESTAMP` | UTC timestamp of last scan |

#### `parameters` — Discovered Parameters (`1:N` with `plugins`, `ON DELETE CASCADE`)

| Column | Type | Description |
|---|---|---|
| `id` | `INTEGER PRIMARY KEY AUTOINCREMENT` | Row ID |
| `plugin_id` | `INTEGER NOT NULL` | Foreign key to `plugins(id)` |
| `param_index` | `INTEGER NOT NULL` | Parameter index / ID |
| `name` | `TEXT NOT NULL` | Parameter display name (scoped for multi-bus AU parameters) |
| `default_value` | `REAL` | Default value reported during scan |

#### `vst3_classes` — Multi-Class VST3 Entries (`1:N` with `plugins`, `ON DELETE CASCADE`)

Stores every `Audio Module Class` exposed by a `.vst3` bundle (such as multi-plugin shell bundles):
`id`, `plugin_id`, `class_index`, `name`, `uid`, `category`, `class_category`, `cardinality`, `class_flags`, `sub_categories`, `sdk_version`, `vendor`, `version`, `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate`.

#### `vst3_compat_uids` — VST3 Replacement / Compatibility UIDs (`1:N` with `vst3_classes`, `ON DELETE CASCADE`)

Maps migrated VST3 class UIDs: `id`, `class_id`, `new_uid`, `old_uid`.

#### `clap_plugins` — Multi-Plugin CLAP Bundle Entries (`1:N` with `plugins`, `ON DELETE CASCADE`)

Stores every descriptor inside a `.clap` binary:
`id`, `plugin_id`, `plugin_index`, `name`, `uid`, `vendor`, `version`, `description`, `url`, `category`, `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate`.

#### `au_plugins` — macOS AudioUnit Component Entries (`1:N` with `plugins`, `ON DELETE CASCADE`)

Stores every AudioUnit component inside `.component` bundles and AUv3 `.appex` extensions:
`id`, `plugin_id`, `component_index`, `name`, `uid`, `vendor`, `version`, `category`, `description`, `au_type`, `au_subtype`, `au_manufacturer`, `au_type_num`, `au_subtype_num`, `au_manufacturer_num`, `au_flags`, `num_inputs`, `num_outputs`, `latency_samples`, `latency_sample_rate`, `scan_method`, `registration_mode`.

#### `aax_plugins` — Pro Tools AAX Variant Entries (`1:N` with `plugins`, `ON DELETE CASCADE`)

Stores parsed Pro Tools `.plugincache.txt` variant triads and stem formats:
`id`, `plugin_id`, `plugin_index`, `manufacturer_id`, `manufacturer_id_num`, `product_id`, `product_id_num`, `aax_plugin_id`, `aax_plugin_id_num`, `effect_id`, `plugin_type`, `stem_format_input`, `stem_format_output`, `stem_format_sidechain`.

#### `plugins_skipped` — Non-Scannable Bundles

Tracks bundles that lack a loadable binary for the current host or return a `SKIP:` diagnostic so incremental scans do not respawn workers for them until `file_mtime` changes:
`id`, `path` (`UNIQUE`), `format`, `reason`, `file_mtime`, `last_scanned`.

#### `plugins_blocked` — Quarantined Failing / Hanging Plugins

Tracks plugins that exhausted all retries or timed out during scanning. Skipped on subsequent `incremental` scans until `file_mtime` changes or `--mode full` is run:
`id`, `path` (`UNIQUE`), `format`, `reason`, `file_mtime`, `last_scanned`.

### 3.2 Full-Text Search (`plugins_fts`)

`plugins_fts` is an external-content SQLite **FTS5** virtual table backed by `plugins` (`content='plugins'`, `content_rowid='id'`, tokenizer `unicode61 remove_diacritics 2`) indexing `name`, `vendor`, `category`, and `format` for rows with `status = 'SUCCESS'`. Insert, update, and delete triggers keep it synchronized automatically:

```sql
SELECT p.id, p.format, p.vendor, p.name, p.latency_samples
FROM plugins p
JOIN plugins_fts ON plugins_fts.rowid = p.id
WHERE plugins_fts MATCH 'fab* comp*'
ORDER BY rank;
```

### 3.3 Indexes

- **`plugins`**: `idx_plugins_status_format_name(status, format, name)`, `idx_plugins_format(format)`, `idx_plugins_name_nocase(name COLLATE NOCASE)`, `idx_plugins_vendor(vendor COLLATE NOCASE)`, `idx_plugins_uid(uid)`, `idx_plugins_latency(latency_samples)`
- **Child foreign-key & UID lookup indexes**: `idx_parameters_plugin_id(plugin_id)`, `idx_aax_plugins_plugin_id(plugin_id)`, `idx_vst3_classes_plugin_id(plugin_id)`, `idx_vst3_classes_plugin_uid(plugin_id, uid COLLATE NOCASE)`, `idx_vst3_compat_class_id(class_id)`, `idx_clap_plugins_plugin_id(plugin_id)`, `idx_clap_plugins_plugin_uid(plugin_id, uid COLLATE NOCASE)`, `idx_au_plugins_plugin_id(plugin_id)`, `idx_au_plugins_plugin_uid(plugin_id, uid COLLATE NOCASE)`
- **Incremental cache indexes**: `idx_plugins_skipped_format(format)`, `idx_plugins_blocked_format(format)`

---

## 4. Graph Node Catalog

`rps-coordinator` supports **11** typed audio graph nodes (`GraphNodeMsg.type`):

| Wire `type` | C++ `NodeType` | Ports | Description |
|---|---|---|---|
| `input` | `Input` | 0 in, 1 out | Reads external audio from a named `SharedAudioRing` segment into the graph |
| `output` | `Output` | 1 in, 0 out | Writes processed graph audio out to a named `SharedAudioRing` segment |
| `plugin` | `Plugin` | 1+ in, 1+ out | Hosts a VST3 or CLAP plugin instance (optional `plugin_uid` for multi-plugin bundles; supports main + sidechain buses, click-free live bypass with dry latency alignment, and session-only wet-minus-dry delta monitoring) |
| `mixer` | `Mixer` | $N$ in, 1 out | Explicit multi-input summing node with per-input linear gain trims and 64-bit `double` accumulation (note: any audio input port also supports implicit 64-bit fan-in summing when multiple edges connect to it) |
| `gain` | `Gain` | 1 in, 1 out | Per-channel linear gain, mute, and click-free bypass |
| `delay` | `Delay` | 1 in, 1 out | Pre-allocated circular-buffer sample delay (`delay_samples`); used both explicitly and as synthetic `__pdc_*` nodes inserted automatically by `PdcInserter` |
| `channel_router` | `ChannelRouter` | 1 in, 1 out | Arbitrary channel remapping/reordering (`output[i] = input[routing[i]]`) |
| `downmix` | `Downmix` | 1 in, 1 out | Speaker-layout-aware fold-down using ITU-R BS.775-3 coefficients (e.g., 7.1 / 5.1 to stereo or mono) |
| `send` | `Send` | 1 in, 0 out | Writes a block to a cross-process `SharedAudioRing` bridge (inserted automatically by `GraphSlicer`) |
| `receive` | `Receive` | 0 in, 1 out | Reads a block from a cross-process `SharedAudioRing` bridge (inserted automatically by `GraphSlicer`) |
| `sidechain_input` | `SidechainInput` | 0 in, 1 out | Reads external sidechain audio from a named `SharedAudioRing` segment |

---

## 5. gRPC API Reference (`rps.v1.RpsService`)

Defined in [`proto/rps.proto`](../proto/rps.proto). `RpsService` exposes **48 RPCs** across five functional groups.

### 5.1 Scanning & Server Lifecycle (5 RPCs)

| RPC | Pattern | Request → Response | Description |
|---|---|---|---|
| `StartScan` | Server stream | `StartScanRequest` → `stream ScanEvent` | Start a scan (`incremental` or `full`) and stream worker progress, retries, logs, and completion summary (`ALREADY_EXISTS` if a scan is already active) |
| `StopScan` | Unary | `StopScanRequest` → `StopScanResponse` | Stop an active scan and terminate running scanner workers |
| `GetStatus` | Unary | `GetStatusRequest` → `GetStatusResponse` | Query server state (`IDLE` / `SCANNING`), uptime, and active SQLite `db_path` |
| `Shutdown` | Unary | `ShutdownRequest` → `ShutdownResponse` | Stop any active scan and shut down the gRPC server |
| `ListPlugins` | Unary | `ListPluginsRequest` → `ListPluginsResponse` | List cataloged plugins (optionally filtered by format), expanding multi-class VST3, multi-plugin CLAP, and multi-component AU entries |

### 5.2 Single-Plugin Hosting & Audio Streaming (10 RPCs)

| RPC | Pattern | Request → Response | Description |
|---|---|---|---|
| `OpenPluginGui` | Server stream | `OpenPluginGuiRequest` → `stream PluginEvent` | Spawn an isolated `rps-pluginhost` session for a VST3 or CLAP plugin, optionally opening an SDL3 editor window, shared-memory audio ring, and/or SDL3 audio playback device |
| `ClosePluginGui` | Unary | `ClosePluginGuiRequest` → `ClosePluginGuiResponse` | Close the native editor window while keeping the underlying plugin session alive |
| `ShowPluginGui` | Unary | `ShowPluginGuiRequest` → `ShowPluginGuiResponse` | Re-open the native editor window for a running headless session |
| `SetPluginGuiAlwaysOnTop` | Unary | `SetPluginGuiAlwaysOnTopRequest` → `SetPluginGuiAlwaysOnTopResponse` | Toggle OS always-on-top window floating state |
| `ClosePluginSession` | Unary | `ClosePluginSessionRequest` → `ClosePluginSessionResponse` | Terminate the single-plugin `rps-pluginhost` worker process and release resources |
| `GetPluginState` | Unary | `GetPluginStateRequest` → `GetPluginStateResponse` | Capture opaque binary state from a hosted plugin |
| `SetPluginState` | Unary | `SetPluginStateRequest` → `SetPluginStateResponse` | Restore opaque binary state into a hosted plugin |
| `LoadPreset` | Unary | `LoadPresetRequest` → `LoadPresetResponse` | Load a discovered preset by `preset_id` |
| `StreamAudio` | Bidi stream | `stream AudioInputBlock` → `stream AudioOutputBlock` | Stream interleaved `float32` audio blocks over gRPC into either a single-plugin session (`plugin_path`) or an active graph (`graph_id`), proxying through the server's shared memory rings |
| `ListAudioDevices` | Unary | `ListAudioDevicesRequest` → `ListAudioDevicesResponse` | Enumerate available audio playback devices (e.g., `sdl3` backend) |

### 5.3 Graph Lifecycle & Chain Convenience (11 RPCs)

| RPC | Pattern | Request → Response | Description |
|---|---|---|---|
| `CreateGraph` | Unary | `CreateGraphRequest` → `CreateGraphResponse` | Create a new graph with configured `sample_rate`, `block_size`, and optional `name` |
| `DestroyGraph` | Unary | `DestroyGraphRequest` → `DestroyGraphResponse` | Deactivate (if running) and destroy a graph |
| `AddNode` | Unary | `AddNodeRequest` → `AddNodeResponse` | Add a typed node (`GraphNodeMsg`) to an inactive or active graph |
| `ConnectNodes` | Unary | `ConnectNodesRequest` → `ConnectNodesResponse` | Connect `(source_node_id, source_port)` → `(dest_node_id, dest_port)` (optional `replace_existing` for atomic wire re-patching) |
| `ValidateGraph` | Unary | `ValidateGraphRequest` → `ValidateGraphResponse` | Run topological, port-layout, and cycle checks without activating |
| `ActivateGraph` | Unary | `ActivateGraphRequest` → `ActivateGraphResponse` | Slice the graph (`performance`, `default`, or `crash_isolation`), spawn `rps-pluginhost` slice workers, compute PDC, and begin audio processing (supports opt-in `auto_restart_on_crash`) |
| `DeactivateGraph` | Unary | `DeactivateGraphRequest` → `DeactivateGraphResponse` | Stop slice workers and return the graph to `inactive` state |
| `GetGraphInfo` | Unary | `GetGraphInfoRequest` → `GetGraphInfoResponse` | Return summary counts (`node_count`, `edge_count`, `slice_count`, `state`, `strategy`) |
| `ListGraphs` | Unary | `ListGraphsRequest` → `ListGraphsResponse` | List summaries for all graphs managed by the server |
| `CreateChain` | Unary | `CreateChainRequest` → `CreateChainResponse` | Convenience helper: build `input → plugin_0 → ... → output` and optionally activate immediately |
| `DestroyChain` | Unary | `DestroyChainRequest` → `DestroyChainResponse` | Alias for `DestroyGraph` |

### 5.4 Graph Inspection, Per-Node Control & Persistence (13 RPCs)

| RPC | Pattern | Request → Response | Description |
|---|---|---|---|
| `GetGraphDetail` | Unary | `GetGraphDetailRequest` → `GetGraphDetailResponse` | Return full topology plus live per-node/edge latencies, synthetic PDC nodes, cross-slice bridges, and worker slice PIDs/states (supports `preview_strategy` while inactive) |
| `RemoveNode` | Unary | `RemoveNodeRequest` → `RemoveNodeResponse` | Remove a node and incident edges (optional `heal_bypass` bridges incoming/outgoing edges automatically; works on active graphs) |
| `DisconnectNodes` | Unary | `DisconnectNodesRequest` → `DisconnectNodesResponse` | Remove an edge by `edge_id` (works on inactive and active graphs) |
| `OpenGraphNodeGui` | Server stream | `OpenGraphNodeGuiRequest` → `stream PluginEvent` | Open the native plugin GUI for a `plugin` node inside its worker slice and stream parameter/preset/window events |
| `CloseGraphNodeGui` | Unary | `CloseGraphNodeGuiRequest` → `CloseGraphNodeGuiResponse` | Close an open plugin GUI for a graph node without stopping audio |
| `SetGraphNodeGuiAlwaysOnTop` | Unary | `SetGraphNodeGuiAlwaysOnTopRequest` → `SetGraphNodeGuiAlwaysOnTopResponse` | Toggle always-on-top window state for an open graph node GUI |
| `GetGraphNodeState` | Unary | `GetGraphNodeStateRequest` → `GetPluginStateResponse` | Capture binary plugin state from a specific node in an active graph |
| `SetGraphNodeState` | Unary | `SetGraphNodeStateRequest` → `SetPluginStateResponse` | Restore binary plugin state to a specific node in an active graph |
| `LoadGraphNodePreset` | Unary | `LoadGraphNodePresetRequest` → `LoadPresetResponse` | Load a preset by ID on a specific node in an active graph |
| `GetGraphNodeParameters` | Unary | `GetGraphNodeParametersRequest` → `ParameterList` | Query full parameter list and current values for a graph node |
| `GetGraphNodePresets` | Unary | `GetGraphNodePresetsRequest` → `PresetList` | Query discovered presets for a graph node |
| `SaveGraph` | Unary | `SaveGraphRequest` → `SaveGraphResponse` | Serialize graph topology, node configs, and base64-encoded live plugin state blobs to JSON (and optional `file_path`) |
| `LoadGraph` | Unary | `LoadGraphRequest` → `LoadGraphResponse` | Reconstruct a graph from saved JSON or `file_path`, optionally activating and restoring all plugin states |

### 5.5 Live Graph Mutation, DSP Controls & Slice Recovery (9 RPCs)

| RPC | Pattern | Request → Response | Description |
|---|---|---|---|
| `SwapGraphLive` | Unary | `SwapGraphLiveRequest` → `SwapGraphLiveResponse` | Prepare an updated serialized graph off-RT and atomically swap at a block boundary with a 64-sample linear crossfade |
| `SetNodeGain` | Unary | `SetNodeGainRequest` → `SetNodeGainResponse` | Update linear gain, mute, or bypass on a `gain` node |
| `SetNodeBypass` | Unary | `SetNodeBypassRequest` → `SetNodeBypassResponse` | Toggle click-free live bypass (with dry latency compensation on `plugin` nodes) |
| `SetNodeDelta` | Unary | `SetNodeDeltaRequest` → `SetNodeDeltaResponse` | Toggle session-only wet-minus-dry (`wet − dry`) difference monitoring on a `plugin` node |
| `SetNodeDelay` | Unary | `SetNodeDelayRequest` → `SetNodeDelayResponse` | Update sample delay on a user `delay` node |
| `SetNodeMixerGains` | Unary | `SetNodeMixerGainsRequest` → `SetNodeMixerGainsResponse` | Update per-input linear gains on a `mixer` node |
| `InsertNodeOnEdge` | Unary | `InsertNodeOnEdgeRequest` → `InsertNodeOnEdgeResponse` | Splice a new node inline onto an existing edge `A → B` (`A → N → B`) in one atomic step |
| `WatchGraphEvents` | Server stream | `WatchGraphEventsRequest` → `stream GraphEvent` | Stream slice crash, backoff restart, state-restore, permanent-failure, and deactivation events |
| `RestartGraphSlice` | Unary | `RestartGraphSliceRequest` → `RestartGraphSliceResponse` | Manually respawn a crashed worker slice and restore cached plugin states |
