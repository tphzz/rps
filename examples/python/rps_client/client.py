"""gRPC client wrapper for the RPS service."""

from collections.abc import Iterator

import grpc

from rps_client.proto import rps_pb2, rps_pb2_grpc


class RpsClient:
    """Thin wrapper around the generated gRPC stub."""

    def __init__(self, address: str = "localhost:50051"):
        self.address = address
        self._channel: grpc.Channel | None = None
        self._stub: rps_pb2_grpc.RpsServiceStub | None = None

    def connect(self) -> None:
        self._channel = grpc.insecure_channel(self.address)
        self._stub = rps_pb2_grpc.RpsServiceStub(self._channel)

    def close(self) -> None:
        if self._channel:
            self._channel.close()
            self._channel = None
            self._stub = None

    def start_scan(
        self,
        scan_dirs: list[str] | None = None,
        single_plugin: str = "",
        mode: str = "incremental",
        formats: str = "all",
        filter_str: str = "",
        limit: int = 0,
        jobs: int = 6,
        retries: int = 3,
        timeout_ms: int = 120000,
        verbose: bool = False,
    ) -> Iterator[rps_pb2.ScanEvent]:
        """Start a scan and return an iterator of ScanEvent messages."""
        request = rps_pb2.StartScanRequest(
            scan_dirs=scan_dirs or [],
            single_plugin=single_plugin,
            mode=mode,
            formats=formats,
            filter=filter_str,
            limit=limit,
            jobs=jobs,
            retries=retries,
            timeout_ms=timeout_ms,
            verbose=verbose,
        )
        return self._stub.StartScan(request)

    def get_status(self) -> rps_pb2.GetStatusResponse:
        return self._stub.GetStatus(rps_pb2.GetStatusRequest())

    def stop_scan(self) -> rps_pb2.StopScanResponse:
        return self._stub.StopScan(rps_pb2.StopScanRequest())

    def shutdown(self) -> None:
        try:
            self._stub.Shutdown(rps_pb2.ShutdownRequest(), timeout=3)
        except grpc.RpcError:
            pass  # Server may close connection before responding

    def list_plugins(self, format_filter: str = "") -> list:
        """List all successfully scanned plugins from the database."""
        response = self._stub.ListPlugins(
            rps_pb2.ListPluginsRequest(format_filter=format_filter)
        )
        return list(response.plugins)

    def open_plugin_gui(
        self, plugin_path: str, fmt: str, plugin_uid: str = ""
    ) -> Iterator:
        """Open a plugin's native GUI. Returns an iterator of PluginEvent."""
        request = rps_pb2.OpenPluginGuiRequest(
            plugin_path=plugin_path,
            format=fmt,
            plugin_uid=plugin_uid,
        )
        return self._stub.OpenPluginGui(request)

    def open_plugin_gui_with_audio(
        self, plugin_path: str, fmt: str,
        sample_rate: int = 48000, block_size: int = 128, num_channels: int = 2,
        audio_device: str = "", plugin_uid: str = "",
    ) -> Iterator:
        """Open a plugin's native GUI with audio processing enabled.

        Returns an iterator of PluginEvent, including an AudioReady event
        with shared memory details for sending audio.
        """
        request = rps_pb2.OpenPluginGuiRequest(
            plugin_path=plugin_path,
            format=fmt,
            enable_audio=True,
            sample_rate=sample_rate,
            block_size=block_size,
            num_channels=num_channels,
            audio_device=audio_device,
            plugin_uid=plugin_uid,
        )
        return self._stub.OpenPluginGui(request)

    def close_plugin_gui(
        self, plugin_path: str, plugin_uid: str = ""
    ) -> rps_pb2.ClosePluginGuiResponse:
        """Close a currently open plugin GUI window (session stays alive)."""
        return self._stub.ClosePluginGui(
            rps_pb2.ClosePluginGuiRequest(plugin_path=plugin_path, plugin_uid=plugin_uid)
        )

    def show_plugin_gui(
        self, plugin_path: str, plugin_uid: str = ""
    ) -> rps_pb2.ShowPluginGuiResponse:
        """Show the GUI window for a headless plugin session."""
        return self._stub.ShowPluginGui(
            rps_pb2.ShowPluginGuiRequest(plugin_path=plugin_path, plugin_uid=plugin_uid)
        )

    def set_plugin_gui_always_on_top(
        self, plugin_path: str, always_on_top: bool, plugin_uid: str = ""
    ) -> rps_pb2.SetPluginGuiAlwaysOnTopResponse:
        """Toggle OS always-on-top floating state for an open plugin GUI window."""
        return self._stub.SetPluginGuiAlwaysOnTop(
            rps_pb2.SetPluginGuiAlwaysOnTopRequest(
                plugin_path=plugin_path,
                always_on_top=always_on_top,
                plugin_uid=plugin_uid,
            )
        )

    def close_plugin_session(
        self, plugin_path: str, plugin_uid: str = ""
    ) -> rps_pb2.ClosePluginSessionResponse:
        """Close the entire plugin session (terminates the host process)."""
        return self._stub.ClosePluginSession(
            rps_pb2.ClosePluginSessionRequest(plugin_path=plugin_path, plugin_uid=plugin_uid)
        )

    def get_plugin_state(
        self, plugin_path: str, plugin_uid: str = ""
    ) -> rps_pb2.GetPluginStateResponse:
        """Get the complete state of a running plugin as an opaque binary blob."""
        return self._stub.GetPluginState(
            rps_pb2.GetPluginStateRequest(plugin_path=plugin_path, plugin_uid=plugin_uid)
        )

    def set_plugin_state(
        self, plugin_path: str, state_data: bytes, plugin_uid: str = ""
    ) -> rps_pb2.SetPluginStateResponse:
        """Restore plugin state from a previously saved binary blob."""
        return self._stub.SetPluginState(
            rps_pb2.SetPluginStateRequest(
                plugin_path=plugin_path, state_data=state_data, plugin_uid=plugin_uid
            )
        )

    def load_preset(
        self, plugin_path: str, preset_id: str, plugin_uid: str = ""
    ) -> rps_pb2.LoadPresetResponse:
        """Load a preset by its id on a running plugin GUI."""
        return self._stub.LoadPreset(
            rps_pb2.LoadPresetRequest(
                plugin_path=plugin_path, preset_id=preset_id, plugin_uid=plugin_uid
            )
        )

    def stream_audio(
        self, plugin_path: str, input_blocks: Iterator, plugin_uid: str = ""
    ):
        """Open a bidirectional audio stream through a hosted plugin.

        Args:
            plugin_path: The plugin path (must have an active audio GUI session).
            input_blocks: Iterator of raw audio block bytes (interleaved float32).
            plugin_uid: Optional sub-plugin UID for multi-plugin bundles.

        Returns:
            Iterator of AudioOutputBlock messages from the server.
        """
        def _generate():
            for seq, block_bytes in enumerate(input_blocks):
                yield rps_pb2.AudioInputBlock(
                    plugin_path=plugin_path if seq == 0 else "",
                    plugin_uid=plugin_uid if seq == 0 else "",
                    audio_data=block_bytes,
                    sequence=seq,
                )

        return self._stub.StreamAudio(_generate())

    def stream_graph_audio(self, graph_id: str, input_blocks: Iterator,
                           audio_device: str = ""):
        """Open a bidirectional audio stream through a graph.

        Args:
            graph_id: The graph ID (must be active with an executor).
            input_blocks: Iterator of raw audio block bytes (interleaved float32).
            audio_device: Audio device backend for server-side playback (e.g. 'sdl3').

        Returns:
            Iterator of AudioOutputBlock messages from the server.
        """
        def _generate():
            for seq, block_bytes in enumerate(input_blocks):
                msg = rps_pb2.AudioInputBlock(
                    graph_id=graph_id if seq == 0 else "",
                    audio_data=block_bytes,
                    sequence=seq,
                )
                if seq == 0 and audio_device:
                    msg.audio_device = audio_device
                yield msg

        return self._stub.StreamAudio(_generate())

    def list_audio_devices(self, backend: str = ""):
        """List available audio device backends and their devices."""
        resp = self._stub.ListAudioDevices(
            rps_pb2.ListAudioDevicesRequest(backend=backend)
        )
        return resp.devices

    # -- Graph lifecycle (Phase 8) --

    def create_graph(
        self, sample_rate: int = 48000, block_size: int = 128, name: str = "",
    ) -> rps_pb2.CreateGraphResponse:
        """Create a new audio processing graph. Returns response with graph_id."""
        return self._stub.CreateGraph(
            rps_pb2.CreateGraphRequest(
                sample_rate=sample_rate, block_size=block_size, name=name,
            )
        )

    def destroy_graph(self, graph_id: str) -> rps_pb2.DestroyGraphResponse:
        """Destroy a graph and free all resources."""
        return self._stub.DestroyGraph(
            rps_pb2.DestroyGraphRequest(graph_id=graph_id)
        )

    def add_node(
        self, graph_id: str, node_id: str, node_type: str, **kwargs,
    ) -> rps_pb2.AddNodeResponse:
        """Add a typed node to a graph.

        Args:
            graph_id: The graph to add the node to.
            node_id: Unique node identifier.
            node_type: "input", "output", "plugin", "gain", "mixer".
            **kwargs: Type-specific fields (plugin_path, plugin_format,
                      gain_value, etc.) passed directly to GraphNodeMsg.
        """
        node_msg = rps_pb2.GraphNodeMsg(id=node_id, type=node_type, **kwargs)
        return self._stub.AddNode(
            rps_pb2.AddNodeRequest(graph_id=graph_id, node=node_msg)
        )

    def connect_nodes(
        self, graph_id: str,
        source_node_id: str, source_port: int,
        dest_node_id: str, dest_port: int,
        replace_existing: bool = False,
    ) -> rps_pb2.ConnectNodesResponse:
        """Connect two nodes in a graph (inactive or live active)."""
        return self._stub.ConnectNodes(
            rps_pb2.ConnectNodesRequest(
                graph_id=graph_id,
                source_node_id=source_node_id, source_port=source_port,
                dest_node_id=dest_node_id, dest_port=dest_port,
                replace_existing=replace_existing,
            )
        )

    def validate_graph(self, graph_id: str) -> rps_pb2.ValidateGraphResponse:
        """Validate a graph without activating it."""
        return self._stub.ValidateGraph(
            rps_pb2.ValidateGraphRequest(graph_id=graph_id)
        )

    def activate_graph(
        self,
        graph_id: str,
        strategy: str = "performance",
        auto_restart_on_crash: bool = False,
        max_restarts: int = 0,
    ) -> rps_pb2.ActivateGraphResponse:
        """Activate a graph for audio processing."""
        return self._stub.ActivateGraph(
            rps_pb2.ActivateGraphRequest(
                graph_id=graph_id,
                strategy=strategy,
                auto_restart_on_crash=auto_restart_on_crash,
                max_restarts=max_restarts,
            )
        )

    def deactivate_graph(self, graph_id: str) -> rps_pb2.DeactivateGraphResponse:
        """Deactivate a running graph."""
        return self._stub.DeactivateGraph(
            rps_pb2.DeactivateGraphRequest(graph_id=graph_id)
        )

    def get_graph_info(self, graph_id: str) -> rps_pb2.GetGraphInfoResponse:
        """Get summary info about a graph."""
        return self._stub.GetGraphInfo(
            rps_pb2.GetGraphInfoRequest(graph_id=graph_id)
        )

    def list_graphs(self) -> list:
        """List summary info for all graphs managed by the server."""
        resp = self._stub.ListGraphs(rps_pb2.ListGraphsRequest())
        return list(resp.graphs)

    # -- Chain convenience (Phase 8) --

    def create_chain(
        self,
        plugins: list[dict],
        sample_rate: int = 48000,
        block_size: int = 128,
        num_channels: int = 2,
        name: str = "",
        auto_activate: bool = True,
    ) -> rps_pb2.CreateChainResponse:
        """Create a linear plugin chain.

        Args:
            plugins: List of dicts with 'plugin_path' and 'format' keys.
            sample_rate: Sample rate (default 48000).
            block_size: Block size (default 128).
            num_channels: Channel count (default 2).
            name: Optional user-friendly graph name.
            auto_activate: Whether to activate the chain immediately (default True).

        Returns:
            CreateChainResponse with graph_id and success status.
        """
        entries = [
            rps_pb2.ChainPluginEntry(
                plugin_path=p["plugin_path"],
                format=p["format"],
                plugin_uid=p.get("plugin_uid", ""),
            )
            for p in plugins
        ]
        return self._stub.CreateChain(
            rps_pb2.CreateChainRequest(
                plugins=entries,
                sample_rate=sample_rate,
                block_size=block_size,
                num_channels=num_channels,
                name=name,
                auto_activate=auto_activate,
            )
        )

    # -- Graph detail & mutation (Phase 11) --

    def get_graph_detail(self, graph_id: str, preview_strategy: str = ""):
        """Get detailed graph content: nodes, edges, latencies, PDC, slices, and bridges."""
        return self._stub.GetGraphDetail(
            rps_pb2.GetGraphDetailRequest(
                graph_id=graph_id, preview_strategy=preview_strategy,
            )
        )

    def remove_node(self, graph_id: str, node_id: str, heal_bypass: bool = False):
        """Remove a node and its connected edges (optionally healing pass-through wires)."""
        return self._stub.RemoveNode(
            rps_pb2.RemoveNodeRequest(
                graph_id=graph_id, node_id=node_id, heal_bypass=heal_bypass,
            )
        )

    def insert_node_on_edge(
        self,
        graph_id: str,
        node_id: str,
        node_type: str,
        edge_id: str,
        node_input_port: int = 0,
        node_output_port: int = 0,
        **kwargs,
    ) -> rps_pb2.InsertNodeOnEdgeResponse:
        """Atomically splice a node inline onto an existing edge (A -> B becomes A -> node -> B)."""
        node_msg = rps_pb2.GraphNodeMsg(id=node_id, type=node_type, **kwargs)
        return self._stub.InsertNodeOnEdge(
            rps_pb2.InsertNodeOnEdgeRequest(
                graph_id=graph_id,
                node=node_msg,
                edge_id=edge_id,
                node_input_port=node_input_port,
                node_output_port=node_output_port,
            )
        )

    def disconnect_nodes(self, graph_id: str, edge_id: str):
        """Remove an edge (disconnect two nodes)."""
        return self._stub.DisconnectNodes(
            rps_pb2.DisconnectNodesRequest(graph_id=graph_id, edge_id=edge_id)
        )

    def destroy_chain(self, graph_id: str) -> rps_pb2.DestroyChainResponse:
        """Destroy a chain (alias for destroy_graph)."""
        return self._stub.DestroyChain(
            rps_pb2.DestroyChainRequest(graph_id=graph_id)
        )

    # -- Per-node graph control & session persistence (Phases 10 & 11D) --

    def open_graph_node_gui(self, graph_id: str, node_id: str):
        """Stream PluginEvent messages while a graph node GUI is open."""
        return self._stub.OpenGraphNodeGui(
            rps_pb2.OpenGraphNodeGuiRequest(graph_id=graph_id, node_id=node_id)
        )

    def close_graph_node_gui(self, graph_id: str, node_id: str):
        """Request closing a graph node's plugin GUI."""
        return self._stub.CloseGraphNodeGui(
            rps_pb2.CloseGraphNodeGuiRequest(graph_id=graph_id, node_id=node_id)
        )

    def set_graph_node_gui_always_on_top(
        self, graph_id: str, node_id: str, always_on_top: bool
    ) -> rps_pb2.SetGraphNodeGuiAlwaysOnTopResponse:
        """Toggle OS always-on-top floating state for an open graph node plugin GUI window."""
        return self._stub.SetGraphNodeGuiAlwaysOnTop(
            rps_pb2.SetGraphNodeGuiAlwaysOnTopRequest(
                graph_id=graph_id, node_id=node_id, always_on_top=always_on_top
            )
        )

    def get_graph_node_state(self, graph_id: str, node_id: str):
        """Get opaque plugin state blob for a plugin node in an active graph."""
        return self._stub.GetGraphNodeState(
            rps_pb2.GetGraphNodeStateRequest(graph_id=graph_id, node_id=node_id)
        )

    def set_graph_node_state(self, graph_id: str, node_id: str, state_data: bytes):
        """Restore opaque plugin state blob for a plugin node in an active graph."""
        return self._stub.SetGraphNodeState(
            rps_pb2.SetGraphNodeStateRequest(
                graph_id=graph_id, node_id=node_id, state_data=state_data
            )
        )

    def load_graph_node_preset(self, graph_id: str, node_id: str, preset_id: str):
        """Load a preset on a plugin node inside an active graph."""
        return self._stub.LoadGraphNodePreset(
            rps_pb2.LoadGraphNodePresetRequest(
                graph_id=graph_id, node_id=node_id, preset_id=preset_id
            )
        )

    def get_graph_node_parameters(self, graph_id: str, node_id: str):
        """List parameters for a plugin node in an active graph."""
        return self._stub.GetGraphNodeParameters(
            rps_pb2.GetGraphNodeParametersRequest(graph_id=graph_id, node_id=node_id)
        )

    def get_graph_node_presets(self, graph_id: str, node_id: str):
        """List presets for a plugin node in an active graph."""
        return self._stub.GetGraphNodePresets(
            rps_pb2.GetGraphNodePresetsRequest(graph_id=graph_id, node_id=node_id)
        )

    def save_graph(self, graph_id: str, file_path: str = ""):
        """Save graph topology + live plugin states to portable JSON (and optional file)."""
        return self._stub.SaveGraph(
            rps_pb2.SaveGraphRequest(graph_id=graph_id, file_path=file_path)
        )

    def load_graph(
        self,
        graph_json: str = "",
        file_path: str = "",
        activate: bool = True,
        strategy: str = "",
    ):
        """Load graph topology + plugin states from JSON string or file."""
        return self._stub.LoadGraph(
            rps_pb2.LoadGraphRequest(
                graph_json=graph_json,
                file_path=file_path,
                activate=activate,
                strategy=strategy,
            )
        )

    def swap_graph_live(self, graph_id: str, graph_json: str):
        """Atomically hot-swap an active graph's topology off the audio thread."""
        return self._stub.SwapGraphLive(
            rps_pb2.SwapGraphLiveRequest(graph_id=graph_id, graph_json=graph_json)
        )

    def set_node_gain(
        self,
        graph_id: str,
        node_id: str,
        gain: float,
        mute: bool = False,
        bypass: bool = False,
    ):
        """Update a GainNode's gain/mute/bypass live (hot-swapping if graph is active)."""
        return self._stub.SetNodeGain(
            rps_pb2.SetNodeGainRequest(
                graph_id=graph_id,
                node_id=node_id,
                gain=gain,
                mute=mute,
                bypass=bypass,
            )
        )

    def set_node_bypass(
        self,
        graph_id: str,
        node_id: str,
        bypassed: bool,
    ) -> rps_pb2.SetNodeBypassResponse:
        """Toggle lock-free live bypass on a processing node (plugin, gain, delay, router)."""
        return self._stub.SetNodeBypass(
            rps_pb2.SetNodeBypassRequest(
                graph_id=graph_id,
                node_id=node_id,
                bypassed=bypassed,
            )
        )

    def set_node_delta(
        self,
        graph_id: str,
        node_id: str,
        delta: bool,
    ) -> rps_pb2.SetNodeDeltaResponse:
        """Toggle session-only lock-free Delta (wet minus dry) monitoring on a PluginNode."""
        return self._stub.SetNodeDelta(
            rps_pb2.SetNodeDeltaRequest(
                graph_id=graph_id,
                node_id=node_id,
                delta=delta,
            )
        )

    def set_node_delay(
        self,
        graph_id: str,
        node_id: str,
        delay_samples: int,
    ) -> rps_pb2.SetNodeDelayResponse:
        """Update a user DelayNode's delay in samples (recomputes PDC live if active)."""
        return self._stub.SetNodeDelay(
            rps_pb2.SetNodeDelayRequest(
                graph_id=graph_id,
                node_id=node_id,
                delay_samples=delay_samples,
            )
        )

    def set_node_mixer_gains(
        self,
        graph_id: str,
        node_id: str,
        input_gains: list[float],
    ) -> rps_pb2.SetNodeMixerGainsResponse:
        """Update a MixerNode's per-input linear gain weights (hot-swapping if active)."""
        return self._stub.SetNodeMixerGains(
            rps_pb2.SetNodeMixerGainsRequest(
                graph_id=graph_id,
                node_id=node_id,
                input_gains=input_gains,
            )
        )

    def watch_graph_events(self, graph_id: str):
        """Stream GraphEvent slice health and crash-recovery lifecycle events."""
        return self._stub.WatchGraphEvents(
            rps_pb2.WatchGraphEventsRequest(graph_id=graph_id)
        )

    def restart_graph_slice(
        self,
        graph_id: str,
        slice_id: str,
    ) -> rps_pb2.RestartGraphSliceResponse:
        """Manually restart a specific worker slice (crashed or running)."""
        return self._stub.RestartGraphSlice(
            rps_pb2.RestartGraphSliceRequest(
                graph_id=graph_id,
                slice_id=slice_id,
            )
        )

    def __enter__(self):
        self.connect()
        return self

    def __exit__(self, *exc):
        self.close()
