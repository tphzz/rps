"""Visual Node Graph & Chain Workbench tab with live latency, PDC, and slice overlays."""

from __future__ import annotations

import array
import json
import logging
import os
import threading

import grpc
from PySide6.QtCore import QMimeData, QObject, QPointF, Qt, QTimer, Signal
from PySide6.QtGui import QDrag
from PySide6.QtWidgets import (
    QCheckBox,
    QComboBox,
    QDialog,
    QFileDialog,
    QFrame,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QListWidget,
    QListWidgetItem,
    QPushButton,
    QSplitter,
    QVBoxLayout,
    QWidget,
)

from rps_client.proto import rps_pb2
from rps_client_gui.backend import RpsBackend, allow_foreground_window
from rps_client_gui.graph.canvas_scene import GraphScene
from rps_client_gui.graph.canvas_view import MIME_RPS_NODE, GraphView
from rps_client_gui.graph.dialogs import (
    AddDspNodeDialog,
    CreateGraphDialog,
    QuickChainDialog,
)
from rps_client_gui.models import (
    PLUGIN_CATEGORY_FILTERS,
    PLUGIN_LATENCY_FILTERS,
    GraphDetailModel,
    GraphSummary,
    NodeModel,
    PluginEntry,
    format_latency,
    format_plugin_latency,
    format_plugin_version,
    plugin_matches_category,
    plugin_matches_latency,
)
from rps_client_gui.theme import mono_font
from rps_client_gui.widgets.audio_bar import AudioHarnessWidget
from rps_client_gui.widgets.export_dialog import export_plugins_dialog
from rps_client_gui.widgets.inspector_dock import InspectorWidget
from rps_client_gui.widgets.vendor_filter_combo import VendorFilterCombo

logger = logging.getLogger(__name__)

DSP_NODE_PALETTE = [
    ("input", "Input (Audio Source)"),
    ("output", "Output (Audio Sink)"),
    ("gain", "Gain / Mute / Bypass"),
    ("mixer", "Mixer (Multi-Input Sum)"),
    ("delay", "Delay (Explicit Samples / PDC Test)"),
    ("channel_router", "Channel Router"),
    ("downmix", "Downmix (ITU-R BS.775-3)"),
    ("sidechain_input", "Sidechain Input"),
]


class _DraggablePaletteList(QListWidget):
    """QListWidget that initiates QDrag carrying MIME_RPS_NODE JSON payloads."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setDragEnabled(True)

    def startDrag(self, supportedActions) -> None:
        item = self.currentItem()
        if not item:
            return
        payload = item.data(Qt.ItemDataRole.UserRole)
        if not isinstance(payload, dict):
            return
        mime = QMimeData()
        mime.setData(MIME_RPS_NODE, json.dumps(payload).encode("utf-8"))
        drag = QDrag(self)
        drag.setMimeData(mime)
        drag.exec(Qt.DropAction.CopyAction)


class _NodeGuiSignals(QObject):
    gui_opened = Signal(str, str, int, int)
    gui_closed = Signal(str, str)
    gui_error = Signal(str, str, str)
    params_received = Signal(str, list)
    param_updates_received = Signal(str, list)
    presets_received = Signal(str, list)
    preset_loaded = Signal(str, str)


class _GraphHealthSignals(QObject):
    slice_crashed = Signal(str, str, int, int, str, list)
    slice_restarting = Signal(str, str, int, int, int, int)
    slice_restarted = Signal(str, str, int, int, int)
    slice_failed_permanently = Signal(str, str, int, str)
    graph_deactivated = Signal(str)


class GraphWorkbenchTab(QWidget):
    """Main developer node-graph workbench tab."""

    plugin_gui_opened = Signal()

    def __init__(self, backend: RpsBackend, parent: QWidget | None = None):
        super().__init__(parent)
        self.backend = backend
        self._plugins: list[PluginEntry] = []
        self._filtered_plugins: list[PluginEntry] = []
        self._graphs: list[GraphSummary] = []
        self._current_graph_id: str | None = None
        self._current_detail: GraphDetailModel | None = None
        self._open_gui_nodes: set[str] = set()
        self._open_gui_titles: dict[str, str] = {}
        self._node_always_on_top: dict[str, bool] = {}
        self._node_counter = 1
        self._poll_in_flight = False
        self._pending_bypass_ops = 0
        self._preserve_positions_once: dict[str, tuple[float, float]] | None = None
        self._health_stream_gid: str | None = None
        self._health_stream_call = None

        self._gui_signals = _NodeGuiSignals(self)
        self._gui_signals.gui_opened.connect(self._on_node_gui_opened)
        self._gui_signals.gui_closed.connect(self._on_node_gui_closed)
        self._gui_signals.gui_error.connect(self._on_node_gui_error)
        self._gui_signals.params_received.connect(self._on_node_params_received)
        self._gui_signals.param_updates_received.connect(self._on_node_param_updates)
        self._gui_signals.presets_received.connect(self._on_node_presets_received)
        self._gui_signals.preset_loaded.connect(self._on_node_preset_loaded)

        self._health_signals = _GraphHealthSignals(self)
        self._health_signals.slice_crashed.connect(self._on_slice_crashed)
        self._health_signals.slice_restarting.connect(self._on_slice_restarting)
        self._health_signals.slice_restarted.connect(self._on_slice_restarted)
        self._health_signals.slice_failed_permanently.connect(self._on_slice_failed_permanently)
        self._health_signals.graph_deactivated.connect(self._on_graph_health_deactivated)

        self._poll_timer = QTimer(self)
        self._poll_timer.setInterval(1200)
        self._poll_timer.timeout.connect(self._poll_live_telemetry)

        self._build_ui()

        backend.plugins_updated.connect(self._on_plugins_updated)
        backend.graphs_updated.connect(self._on_graphs_updated)
        backend.audio_devices_updated.connect(self.audio_bar.set_audio_devices)

    def _build_ui(self) -> None:
        root = QVBoxLayout(self)
        root.setContentsMargins(6, 6, 6, 6)
        root.setSpacing(6)

        # --- Row 1: Graph management & lifecycle toolbar ---
        bar1 = QHBoxLayout()
        bar1.setSpacing(6)

        bar1.addWidget(QLabel("Graph:"))
        self.graph_combo = QComboBox()
        self.graph_combo.setMinimumWidth(210)
        self.graph_combo.currentIndexChanged.connect(self._on_graph_combo_changed)
        bar1.addWidget(self.graph_combo)

        new_btn = QPushButton("+ Empty")
        new_btn.clicked.connect(self._create_empty_graph)
        bar1.addWidget(new_btn)

        chain_btn = QPushButton("+ Quick Chain…")
        chain_btn.setProperty("accent", "primary")
        chain_btn.clicked.connect(self._create_quick_chain)
        bar1.addWidget(chain_btn)

        load_btn = QPushButton("Load JSON…")
        load_btn.clicked.connect(self._load_graph_json)
        bar1.addWidget(load_btn)

        save_btn = QPushButton("Save JSON…")
        save_btn.clicked.connect(self._save_graph_json)
        bar1.addWidget(save_btn)

        destroy_btn = QPushButton("Destroy")
        destroy_btn.setProperty("accent", "danger")
        destroy_btn.clicked.connect(self._destroy_current_graph)
        bar1.addWidget(destroy_btn)

        sep = QFrame()
        sep.setFrameShape(QFrame.Shape.VLine)
        bar1.addWidget(sep)

        bar1.addWidget(QLabel("Strategy:"))
        self.strategy_combo = QComboBox()
        self.strategy_combo.addItems(["performance", "default", "crash_isolation"])
        self.strategy_combo.currentTextChanged.connect(self._on_strategy_preview_changed)
        bar1.addWidget(self.strategy_combo)

        self.auto_restart_cb = QCheckBox("Auto-Restart")
        self.auto_restart_cb.setChecked(False)
        self.auto_restart_cb.setToolTip(
            "Opt-in crash recovery: automatically restart crashed worker slices with exponential backoff"
        )
        bar1.addWidget(self.auto_restart_cb)

        sep2 = QFrame()
        sep2.setFrameShape(QFrame.Shape.VLine)
        bar1.addWidget(sep2)

        bar1.addWidget(QLabel("SR:"))
        self.graph_sr_combo = QComboBox()
        self.graph_sr_combo.setEditable(True)
        self.graph_sr_combo.setMinimumWidth(82)
        for sr_opt in (44100, 48000, 88200, 96000, 192000):
            self.graph_sr_combo.addItem(str(sr_opt))
        self.graph_sr_combo.setCurrentText(str(self.backend.config.sample_rate))
        self.graph_sr_combo.currentTextChanged.connect(lambda _: self._on_audio_cfg_ui_changed())
        bar1.addWidget(self.graph_sr_combo)

        bar1.addWidget(QLabel("BS:"))
        self.graph_bs_combo = QComboBox()
        self.graph_bs_combo.setEditable(True)
        self.graph_bs_combo.setMinimumWidth(68)
        for bs_opt in (32, 64, 128, 256, 512, 1024, 2048):
            self.graph_bs_combo.addItem(str(bs_opt))
        self.graph_bs_combo.setCurrentText(str(self.backend.config.block_size))
        bar1.addWidget(self.graph_bs_combo)

        self.apply_audio_cfg_btn = QPushButton("Apply SR/BS")
        self.apply_audio_cfg_btn.setToolTip(
            "Reconfigure current graph sample rate & block size (preserves topology, layout, and plugin state)"
        )
        self.apply_audio_cfg_btn.clicked.connect(self._apply_graph_audio_config)
        bar1.addWidget(self.apply_audio_cfg_btn)

        val_btn = QPushButton("Validate")
        val_btn.clicked.connect(self._validate_current_graph)
        bar1.addWidget(val_btn)

        self.activate_btn = QPushButton("Activate")
        self.activate_btn.setProperty("accent", "success")
        self.activate_btn.clicked.connect(self._toggle_activate)
        bar1.addWidget(self.activate_btn)

        bar1.addStretch()
        root.addLayout(bar1)

        # --- Row 2: Live Latency / PDC Telemetry Strip + View Toggles ---
        bar2 = QHBoxLayout()
        bar2.setSpacing(8)

        self.telemetry_banner = QLabel("No graph selected — create a graph or Quick Chain to start.")
        self.telemetry_banner.setFont(mono_font(8.8))
        self.telemetry_banner.setStyleSheet(
            "padding: 4px 10px; background: #202530; border: 1px solid #343A46; "
            "border-radius: 4px; color: #FDE68A;"
        )
        bar2.addWidget(self.telemetry_banner, stretch=1)

        self.expanded_pdc_cb = QCheckBox("Expand __pdc_* Nodes")
        self.expanded_pdc_cb.setToolTip("Show synthetic PDC DelayNode cards inline instead of edge badges")
        self.expanded_pdc_cb.toggled.connect(lambda c: self.scene.set_show_expanded_pdc(c))
        bar2.addWidget(self.expanded_pdc_cb)

        self.slices_cb = QCheckBox("Show Slices")
        self.slices_cb.setChecked(True)
        self.slices_cb.toggled.connect(lambda c: self.scene.set_show_slices(c))
        bar2.addWidget(self.slices_cb)

        self.autopoll_cb = QCheckBox("Live Poll")
        self.autopoll_cb.setChecked(True)
        self.autopoll_cb.setToolTip("Poll GetGraphDetail periodically while active to catch runtime PDC updates")
        bar2.addWidget(self.autopoll_cb)

        refresh_btn = QPushButton("Refresh")
        refresh_btn.clicked.connect(self.refresh_current_graph)
        bar2.addWidget(refresh_btn)

        layout_btn = QPushButton("Auto-Layout")
        layout_btn.clicked.connect(self._auto_layout_and_fit)
        bar2.addWidget(layout_btn)

        fit_btn = QPushButton("Fit (F)")
        fit_btn.clicked.connect(lambda: self.view.fit_graph())
        bar2.addWidget(fit_btn)

        root.addLayout(bar2)

        # Validation error banner (hidden unless errors exist)
        self.val_banner = QLabel("")
        self.val_banner.setVisible(False)
        self.val_banner.setWordWrap(True)
        self.val_banner.setStyleSheet(
            "padding: 5px 10px; background: #450A0A; border: 1px solid #EF4444; "
            "border-radius: 4px; color: #FECACA;"
        )
        root.addWidget(self.val_banner)

        # --- Center 3-column splitter: Palette | Node Canvas | Inspector ---
        splitter = QSplitter(Qt.Orientation.Horizontal)

        # Left Palette
        palette_panel = QWidget()
        pal_layout = QVBoxLayout(palette_panel)
        pal_layout.setContentsMargins(2, 2, 2, 2)
        pal_layout.setSpacing(6)

        pal_layout.addWidget(QLabel("DSP / I/O Nodes (drag or double-click):"))
        self.dsp_palette = _DraggablePaletteList()
        self.dsp_palette.setMaximumHeight(200)
        for ntype, label in DSP_NODE_PALETTE:
            it = QListWidgetItem(label)
            it.setData(Qt.ItemDataRole.UserRole, {"kind": "dsp", "node_type": ntype})
            self.dsp_palette.addItem(it)
        self.dsp_palette.itemDoubleClicked.connect(self._on_dsp_double_click)
        pal_layout.addWidget(self.dsp_palette)

        pal_hdr = QHBoxLayout()
        pal_hdr.addWidget(QLabel("Scanned Plugins (drag or double-click):"))
        pal_hdr.addStretch()
        self.pal_export_btn = QPushButton("Export XLSX…")
        self.pal_export_btn.setToolTip(
            "Export the currently filtered Scanned Plugins list to Excel (.xlsx) or CSV with all SQLite metadata and measured latency"
        )
        self.pal_export_btn.clicked.connect(self._export_filtered_palette)
        pal_hdr.addWidget(self.pal_export_btn)
        pal_layout.addLayout(pal_hdr)
        self.pal_search = QLineEdit()
        self.pal_search.setPlaceholderText("Filter name, developer, version…")
        self.pal_search.textChanged.connect(self._render_plugin_palette)
        pal_layout.addWidget(self.pal_search)

        pf_row = QHBoxLayout()
        self.pal_fmt = QComboBox()
        self.pal_fmt.addItems(["All", "vst3", "clap"])
        self.pal_fmt.currentTextChanged.connect(self._render_plugin_palette)
        pf_row.addWidget(self.pal_fmt)
        self.pal_cat = QComboBox()
        for key, label in PLUGIN_CATEGORY_FILTERS:
            self.pal_cat.addItem(label, key)
        self.pal_cat.currentIndexChanged.connect(self._render_plugin_palette)
        pf_row.addWidget(self.pal_cat, stretch=1)
        pal_layout.addLayout(pf_row)

        pf_row2 = QHBoxLayout()
        self.pal_vendor = VendorFilterCombo(min_contents_length=10)
        self.pal_vendor.vendorChanged.connect(self._render_plugin_palette)
        pf_row2.addWidget(self.pal_vendor, stretch=1)
        self.pal_latency = QComboBox()
        for key, label in PLUGIN_LATENCY_FILTERS:
            self.pal_latency.addItem(label, key)
        self.pal_latency.currentIndexChanged.connect(self._render_plugin_palette)
        pf_row2.addWidget(self.pal_latency, stretch=1)
        pal_layout.addLayout(pf_row2)

        self.plugin_palette = _DraggablePaletteList()
        self.plugin_palette.itemDoubleClicked.connect(self._on_plugin_double_click)
        pal_layout.addWidget(self.plugin_palette, stretch=1)

        splitter.addWidget(palette_panel)

        # Center Canvas
        self.scene = GraphScene(self)
        self.view = GraphView(self.scene, self)
        self.view.palette_item_dropped.connect(self._on_palette_dropped)
        self.scene.connection_requested.connect(self._on_connection_requested)
        self.scene.delete_requested.connect(self._on_delete_requested)
        self.scene.node_gui_toggled.connect(self._on_toggle_node_gui)
        self.scene.node_bypass_toggled.connect(self._set_node_bypass)
        splitter.addWidget(self.view)

        # Right Inspector
        self.inspector = InspectorWidget(self)
        self.scene.node_selected.connect(self._on_scene_node_selected)
        self.scene.edge_selected.connect(self.inspector.inspect_edge)
        self.scene.slice_selected.connect(self.inspector.inspect_slice)

        self.inspector.open_gui_clicked.connect(self._open_node_gui)
        self.inspector.close_gui_clicked.connect(self._close_node_gui)
        self.inspector.save_node_state_clicked.connect(self._save_node_state)
        self.inspector.load_node_state_clicked.connect(self._load_node_state)
        self.inspector.refresh_params_clicked.connect(self._fetch_node_params)
        self.inspector.refresh_presets_clicked.connect(self._fetch_node_presets)
        self.inspector.load_preset_clicked.connect(self._load_node_preset)
        self.inspector.gain_changed.connect(self._set_node_gain)
        self.inspector.node_bypass_toggled.connect(self._set_node_bypass)
        self.inspector.node_delta_toggled.connect(self._set_node_delta)
        self.inspector.delay_changed.connect(self._set_node_delay)
        self.inspector.mixer_gains_changed.connect(self._set_node_mixer_gains)
        self.inspector.restart_slice_clicked.connect(self._restart_graph_slice)
        self.inspector.remove_node_clicked.connect(lambda nid: self._on_delete_requested([nid], [], True))
        self.inspector.disconnect_edge_clicked.connect(lambda eid: self._on_delete_requested([], [eid], False))

        splitter.addWidget(self.inspector)
        splitter.setSizes([240, 740, 340])
        root.addWidget(splitter, stretch=1)

        # --- Bottom Graph Audio Harness ---
        self.audio_bar = AudioHarnessWidget(
            allow_shm=False,
            show_impulse_btn=True,
            default_device=self.backend.config.audio_device,
            parent=self,
        )
        self.audio_bar.set_target_provider(self._audio_target)
        self.audio_bar.set_config_provider(self._audio_config)
        self.audio_bar.log_signal.connect(self.backend.log_message.emit)
        self.audio_bar.impulse_verify_requested.connect(self._measure_pdc_impulse)
        root.addWidget(self.audio_bar)

    def shutdown_cleanup(self) -> None:
        self._poll_timer.stop()
        self._stop_health_watcher()
        self.audio_bar.stop()

    def add_plugin_from_catalog(self, plugin: PluginEntry) -> None:
        """Called from ScannerTab 'Add to Graph' action."""
        if not self._current_graph_id:
            self.backend.log_message.emit("warn", "Create or select a graph first before adding a plugin.")
            return
        self._add_plugin_node(plugin, None)

    def _on_audio_cfg_ui_changed(self) -> None:
        if hasattr(self, "audio_bar"):
            self.audio_bar.refresh_format_info()

    def _parsed_toolbar_sr_bs(self) -> tuple[int, int]:
        try:
            sr = max(8000, int(self.graph_sr_combo.currentText().strip()))
        except ValueError:
            sr = self.backend.config.sample_rate
        try:
            bs = max(16, int(self.graph_bs_combo.currentText().strip()))
        except ValueError:
            bs = self.backend.config.block_size
        return sr, bs

    def _audio_config(self) -> tuple[int, int]:
        d = self._current_detail
        if d is not None:
            ch = self.backend.config.channels
            for n in d.nodes:
                if n.node_type == "input" and n.output_channels > 0:
                    ch = n.output_channels
                    break
            return d.sample_rate, ch
        sr, _ = self._parsed_toolbar_sr_bs()
        return sr, self.backend.config.channels

    def _apply_graph_audio_config(self) -> None:
        try:
            new_sr = max(8000, int(self.graph_sr_combo.currentText().strip()))
            new_bs = max(16, int(self.graph_bs_combo.currentText().strip()))
        except ValueError:
            self.backend.log_message.emit("err", "Sample rate and block size must be valid integers.")
            return

        self.backend.config.sample_rate = new_sr
        self.backend.config.block_size = new_bs

        if not self.backend.client or not self._current_detail:
            self.audio_bar.refresh_format_info()
            self.backend.log_message.emit(
                "info", f"Updated default audio config to {new_sr} Hz / {new_bs} smp."
            )
            return

        d = self._current_detail
        if d.sample_rate == new_sr and d.block_size == new_bs:
            self.audio_bar.refresh_format_info()
            return

        self.audio_bar.stop()
        self._poll_timer.stop()
        self._stop_health_watcher()
        old_gid = d.graph_id
        was_active = d.state == "active"
        strategy = d.strategy or self.strategy_combo.currentText()
        saved_positions = dict(self.scene._saved_positions)

        def _work():
            assert self.backend.client is not None
            save_resp = self.backend.client.save_graph(old_gid)
            if not save_resp.success:
                raise RuntimeError(f"SaveGraph failed: {save_resp.error}")
            env = json.loads(save_resp.graph_json)
            graph_obj = env.get("graph", env)
            graph_obj["sampleRate"] = new_sr
            graph_obj["blockSize"] = new_bs
            patched_json = json.dumps(env)
            load_resp = self.backend.client.load_graph(
                graph_json=patched_json,
                activate=was_active,
                strategy=strategy,
            )
            if not load_resp.success:
                raise RuntimeError(f"LoadGraph failed: {load_resp.error}")
            self.backend.client.destroy_graph(old_gid)
            return load_resp

        def _done(resp) -> None:
            self._current_graph_id = resp.graph_id
            self._current_detail = None
            self._clear_open_gui_tracking()
            self._preserve_positions_once = saved_positions
            self.backend.log_message.emit(
                "ok",
                f"Reconfigured graph '{resp.graph_id}' to {new_sr} Hz / {new_bs} smp"
                + (
                    f" (reactivated, {resp.restored_plugin_states} plugin states restored)"
                    if was_active
                    else ""
                ),
            )
            self.backend.refresh_graphs()

        self.backend.run_async(_work, _done)

    def _audio_target(self) -> dict | None:
        if not self.backend.client or not self._current_detail or self._current_detail.state != "active":
            return None
        d = self._current_detail
        # Determine channel count from first input/output node (default 2)
        ch = self.backend.config.channels
        for n in d.nodes:
            if n.node_type == "input" and n.output_channels > 0:
                ch = n.output_channels
                break
        return {
            "mode": "graph",
            "client": self.backend.client,
            "graph_id": d.graph_id,
            "sample_rate": d.sample_rate,
            "block_size": d.block_size,
            "num_channels": ch,
        }

    # --- Palette & Graph list syncing ---

    def _on_plugins_updated(self, plugins: list[PluginEntry]) -> None:
        self._plugins = [p for p in plugins if p.format.lower() in ("vst3", "clap")]
        self.pal_vendor.populate_vendors(self._plugins)
        self._render_plugin_palette()
        if self._current_detail is not None and self._enrich_detail_plugin_names(self._current_detail):
            self.scene.load_graph(self._current_detail, reset_positions=False)
            self.inspector.set_graph(self._current_detail)

    def _export_filtered_palette(self) -> None:
        export_plugins_dialog(
            self,
            self._filtered_plugins,
            suggested_filename="rps_plugins_filtered.xlsx",
            on_log=self.backend.log_message.emit,
        )

    def _enrich_detail_plugin_names(self, detail: GraphDetailModel) -> bool:
        """Populate friendly plugin names on graph nodes (essential for multi-class WaveShells)."""
        if not self._plugins:
            return False
        by_key = {p.identity_key: p.name for p in self._plugins}
        by_path: dict[str, str] = {}
        for p in self._plugins:
            by_path.setdefault(p.path, p.name)
        changed = False
        for node in detail.nodes:
            if node.node_type != "plugin" or not node.plugin_path:
                continue
            resolved = ""
            if node.plugin_uid:
                resolved = by_key.get((node.plugin_path, node.plugin_uid.lower()), "")
            if not resolved:
                resolved = by_path.get(node.plugin_path, "")
            if resolved and node.plugin_name != resolved:
                node.plugin_name = resolved
                changed = True
        return changed

    def _render_plugin_palette(self) -> None:
        q = self.pal_search.text().strip().lower()
        fmt_f = self.pal_fmt.currentText()
        cat_f = str(self.pal_cat.currentData() or "all")
        lat_f = str(self.pal_latency.currentData() or "all")
        self.plugin_palette.clear()
        filtered: list[PluginEntry] = []
        for p in self._plugins:
            if fmt_f != "All" and p.format.lower() != fmt_f.lower():
                continue
            if not plugin_matches_category(p.category, cat_f):
                continue
            if not self.pal_vendor.matches(p.vendor):
                continue
            if not plugin_matches_latency(p.latency_samples, lat_f, p.latency_sample_rate):
                continue
            if (
                q
                and q not in p.name.lower()
                and q not in p.vendor.lower()
                and q not in p.version.lower()
                and q not in p.category.lower()
                and q not in p.path.lower()
            ):
                continue
            filtered.append(p)
            ver = format_plugin_version(p.version)
            ver_part = f" {ver}" if ver else ""
            lat_part = (
                f" [{format_plugin_latency(p.latency_samples, p.latency_sample_rate, compact=True)}]"
                if p.latency_samples >= 0
                else ""
            )
            it = QListWidgetItem(f"[{p.format.upper()}] {p.name}{ver_part}{lat_part}")
            tip = f"{p.name}{ver_part} ({p.vendor})"
            if p.category:
                tip += f"\nCategory: {p.category}"
            tip += f"\nLatency: {format_plugin_latency(p.latency_samples, p.latency_sample_rate)}"
            if p.uid:
                tip += f"\nUID: {p.uid}"
            tip += f"\n{p.path}"
            it.setToolTip(tip)
            it.setData(
                Qt.ItemDataRole.UserRole,
                {
                    "kind": "plugin",
                    "plugin_path": p.path,
                    "format": p.format,
                    "name": p.name,
                    "plugin_uid": p.uid,
                },
            )
            self.plugin_palette.addItem(it)
        self._filtered_plugins = filtered

    def _on_graphs_updated(self, graphs: list[GraphSummary]) -> None:
        self._graphs = list(graphs)
        prev_id = self._current_graph_id
        self.graph_combo.blockSignals(True)
        self.graph_combo.clear()
        selected_idx = -1
        for i, g in enumerate(self._graphs):
            self.graph_combo.addItem(g.display_label(), g.graph_id)
            if g.graph_id == prev_id:
                selected_idx = i
        if selected_idx < 0 and self._graphs:
            selected_idx = 0
        if selected_idx >= 0:
            self.graph_combo.setCurrentIndex(selected_idx)
            self._current_graph_id = self._graphs[selected_idx].graph_id
        else:
            self._current_graph_id = None
            self._current_detail = None
            self.scene.clear_graph()
            self.inspector.set_graph(None)
            self._update_banner(None)
        self.graph_combo.blockSignals(False)
        if self._current_graph_id:
            self.refresh_current_graph(fit_if_new=(self._current_graph_id != prev_id))

    def _on_graph_combo_changed(self, idx: int) -> None:
        if idx < 0:
            return
        gid = self.graph_combo.itemData(idx)
        if gid != self._current_graph_id:
            self._stop_health_watcher()
            self._current_graph_id = gid
            self._clear_open_gui_tracking()
            self.val_banner.setVisible(False)
            self.scene.set_validation_errors({})
            self.refresh_current_graph(fit_if_new=True)

    def _on_strategy_preview_changed(self, _text: str) -> None:
        if self._current_detail and self._current_detail.state == "inactive":
            self.refresh_current_graph()

    def refresh_current_graph(self, fit_if_new: bool = False) -> None:
        if not self._current_graph_id or not self.backend.is_connected:
            return
        gid = self._current_graph_id
        preview = self.strategy_combo.currentText()

        def _done(detail: GraphDetailModel) -> None:
            if detail.graph_id != self._current_graph_id:
                return
            self._enrich_detail_plugin_names(detail)
            is_new = self._current_detail is None or self._current_detail.graph_id != detail.graph_id
            self._current_detail = detail
            self.scene.set_open_gui_nodes(self._open_gui_nodes)
            if self._preserve_positions_once is not None:
                self.scene._saved_positions = self._preserve_positions_once
                self._preserve_positions_once = None
                self.scene.load_graph(detail, reset_positions=False)
                is_new = False
            else:
                self.scene.load_graph(detail, reset_positions=is_new)
            self.inspector.set_graph(detail)
            self._update_banner(detail)
            self.graph_sr_combo.blockSignals(True)
            self.graph_sr_combo.setCurrentText(str(detail.sample_rate))
            self.graph_sr_combo.blockSignals(False)
            self.graph_bs_combo.blockSignals(True)
            self.graph_bs_combo.setCurrentText(str(detail.block_size))
            self.graph_bs_combo.blockSignals(False)
            self.audio_bar.refresh_format_info()
            if detail.state == "active":
                self.activate_btn.setText("Deactivate")
                self.activate_btn.setProperty("accent", "warn")
                self.strategy_combo.blockSignals(True)
                self.strategy_combo.setCurrentText(detail.strategy)
                self.strategy_combo.blockSignals(False)
                if not self._poll_timer.isActive():
                    self._poll_timer.start()
                self._start_health_watcher(detail.graph_id)
            else:
                self.activate_btn.setText("Activate")
                self.activate_btn.setProperty("accent", "success")
                self._poll_timer.stop()
                self._stop_health_watcher()
            self.activate_btn.style().unpolish(self.activate_btn)
            self.activate_btn.style().polish(self.activate_btn)
            if fit_if_new or is_new:
                self.view.fit_graph()
            self._sync_learned_latencies(detail)

        self.backend.fetch_graph_detail(gid, preview_strategy=preview, on_done=_done)

    def _sync_learned_latencies(self, detail: GraphDetailModel) -> None:
        if detail.state != "active" or not self._plugins:
            return
        by_key = {p.identity_key: p for p in self._plugins}
        by_path: dict[str, PluginEntry] = {}
        for p in self._plugins:
            by_path.setdefault(p.path, p)
        changed = False
        for node in detail.nodes:
            if node.node_type != "plugin" or not node.plugin_path:
                continue
            entry = (
                by_key.get((node.plugin_path, node.plugin_uid.lower()))
                if node.plugin_uid
                else by_path.get(node.plugin_path)
            )
            if entry is not None and (
                entry.latency_samples != node.latency_samples
                or entry.latency_sample_rate != detail.sample_rate
            ):
                entry.latency_samples = node.latency_samples
                entry.latency_sample_rate = detail.sample_rate
                changed = True
        if changed:
            self._render_plugin_palette()
            self.backend.refresh_plugins()

    @staticmethod
    def _telemetry_signature(d: GraphDetailModel | None) -> tuple | None:
        if d is None:
            return None
        return (
            d.graph_id,
            d.state,
            d.strategy,
            d.sample_rate,
            d.block_size,
            d.telemetry_generation,
            d.total_output_latency_samples,
            tuple((s.slice_index, s.state, s.pid, s.restart_count, s.recent_stderr) for s in d.slices),
            tuple(
                (
                    n.node_id,
                    n.latency_samples,
                    n.cumulative_latency_samples,
                    n.slice_index,
                    n.bypassed,
                    n.delta,
                    n.gain_bypass,
                    n.delay_samples,
                    tuple(n.mixer_input_gains),
                )
                for n in d.nodes
            ),
            tuple(
                (e.edge_id, e.source_node_id, e.dest_node_id, e.pdc_delay_samples, e.bridge_latency_samples)
                for e in d.edges
            ),
        )

    def _poll_live_telemetry(self) -> None:
        if (
            not self.autopoll_cb.isChecked()
            or self._poll_in_flight
            or not self._current_graph_id
            or not self._current_detail
            or self._current_detail.state != "active"
            or not self.backend.is_connected
        ):
            return
        self._poll_in_flight = True
        gid = self._current_graph_id

        def _done(detail: GraphDetailModel) -> None:
            self._poll_in_flight = False
            if detail.graph_id != self._current_graph_id or self._pending_bypass_ops > 0:
                return
            if self._telemetry_signature(detail) == self._telemetry_signature(self._current_detail):
                return
            self._enrich_detail_plugin_names(detail)
            self._current_detail = detail
            self.scene.set_open_gui_nodes(self._open_gui_nodes)
            self.scene.load_graph(detail, reset_positions=False)
            self.inspector.set_graph(detail)
            self._update_banner(detail)
            self._sync_learned_latencies(detail)

        def _err(_msg: str) -> None:
            self._poll_in_flight = False

        self.backend.fetch_graph_detail(gid, on_done=_done, on_error=_err)

    def _update_banner(self, d: GraphDetailModel | None) -> None:
        if d is None:
            self.telemetry_banner.setText("No graph selected — create a graph or Quick Chain to start.")
            return
        lat_str = format_latency(d.total_output_latency_samples, d.sample_rate)
        n_crashed = sum(1 for s in d.slices if s.state == "crashed")
        crash_part = f"  |  CRASHED SLICES: {n_crashed}" if n_crashed else ""
        self.telemetry_banner.setText(
            f"[{d.state.upper()}]  Total Output Latency: {lat_str}  |  "
            f"PDC Nodes: {len(d.pdc_nodes)}  |  Slices: {len(d.slices)} ({d.strategy})  |  "
            f"Bridges: {len(d.bridges)}  |  {d.sample_rate}Hz / {d.block_size}smp  |  "
            f"Gen #{d.telemetry_generation}{crash_part}"
        )

    def _auto_layout_and_fit(self) -> None:
        self.scene.auto_layout()
        self.view.fit_graph()

    # --- Graph lifecycle actions ---

    def _create_empty_graph(self) -> None:
        if not self.backend.client:
            return
        dlg = CreateGraphDialog(
            default_sr=self.backend.config.sample_rate,
            default_bs=self.backend.config.block_size,
            parent=self,
        )
        if dlg.exec() != QDialog.DialogCode.Accepted:
            return
        name, sr, bs, scaffold = dlg.values()

        def _work() -> str:
            c = self.backend.client
            assert c is not None
            resp = c.create_graph(sample_rate=sr, block_size=bs, name=name)
            gid = resp.graph_id
            if scaffold:
                stereo = rps_pb2.ChannelLayoutMsg(format="stereo", channel_count=2)
                c.add_node(gid, "in", "input", io_layout=stereo)
                c.add_node(gid, "out", "output", io_layout=stereo)
            return gid

        def _done(gid: str) -> None:
            self._current_graph_id = gid
            self.backend.log_message.emit("ok", f"Created graph '{gid}' ({sr}Hz, bs={bs})")
            self.backend.refresh_graphs()

        self.backend.run_async(_work, _done)

    def _create_quick_chain(self) -> None:
        if not self.backend.client:
            return
        dlg = QuickChainDialog(
            self._plugins,
            default_sr=self.backend.config.sample_rate,
            default_bs=self.backend.config.block_size,
            default_ch=self.backend.config.channels,
            parent=self,
        )
        if dlg.exec() != QDialog.DialogCode.Accepted:
            return
        payload = dlg.result_payload()
        if not payload["plugins"]:
            return

        def _work():
            c = self.backend.client
            assert c is not None
            return c.create_chain(**payload)

        def _done(resp) -> None:
            if resp.success:
                self._current_graph_id = resp.graph_id
                self.backend.log_message.emit("ok", f"Created chain '{resp.graph_id}' ({len(payload['plugins'])} plugins)")
                self.backend.refresh_graphs()
            else:
                self.backend.log_message.emit("err", f"CreateChain failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _load_graph_json(self) -> None:
        if not self.backend.client:
            return
        path, _ = QFileDialog.getOpenFileName(self, "Load RPS Graph JSON", "", "JSON Files (*.json);;All Files (*)")
        if not path:
            return
        strat = self.strategy_combo.currentText()

        def _work():
            assert self.backend.client is not None
            return self.backend.client.load_graph(file_path=path, activate=True, strategy=strat)

        def _done(resp) -> None:
            if resp.success:
                self._current_graph_id = resp.graph_id
                self.backend.log_message.emit(
                    "ok",
                    f"Loaded graph '{resp.graph_id}' ({resp.slice_count} slices, "
                    f"{resp.restored_plugin_states} plugin states restored)",
                )
                self.backend.refresh_graphs()
            else:
                self.backend.log_message.emit("err", f"LoadGraph failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _save_graph_json(self) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        default_name = f"{self._current_detail.name or self._current_graph_id}.json" if self._current_detail else "graph.json"
        path, _ = QFileDialog.getSaveFileName(self, "Save RPS Graph JSON", default_name, "JSON Files (*.json)")
        if not path:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.save_graph(gid, file_path=path)

        def _done(resp) -> None:
            if resp.success:
                self.backend.log_message.emit(
                    "ok", f"Saved graph '{gid}' ({resp.saved_plugin_states} plugin states) → {path}"
                )
            else:
                self.backend.log_message.emit("err", f"SaveGraph failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _destroy_current_graph(self) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        self.audio_bar.stop()
        self._stop_health_watcher()
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.destroy_graph(gid)

        def _done(_resp) -> None:
            self._clear_open_gui_tracking()
            self._current_graph_id = None
            self._current_detail = None
            self.backend.log_message.emit("warn", f"Destroyed graph '{gid}'")
            self.backend.refresh_graphs()

        self.backend.run_async(_work, _done)

    def _validate_current_graph(self) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.validate_graph(gid)

        def _done(resp) -> None:
            if resp.valid:
                self.val_banner.setVisible(False)
                self.scene.set_validation_errors({})
                self.backend.log_message.emit("ok", f"Graph '{gid}' passed validation.")
            else:
                errs = list(resp.errors)
                self.val_banner.setText("Validation failed: " + " | ".join(errs))
                self.val_banner.setVisible(True)
                self.backend.log_message.emit("err", f"Validation errors: {'; '.join(errs)}")

        self.backend.run_async(_work, _done)

    def _toggle_activate(self) -> None:
        if not self.backend.client or not self._current_graph_id or not self._current_detail:
            return
        gid = self._current_graph_id
        if self._current_detail.state == "active":
            self.audio_bar.stop()
            self._stop_health_watcher()

            def _deact():
                assert self.backend.client is not None
                self.backend.client.deactivate_graph(gid)

            def _done_deact(_):
                self._clear_open_gui_tracking()
                self.backend.log_message.emit("info", f"Deactivated graph '{gid}'")
                self.backend.refresh_graphs()

            self.backend.run_async(_deact, _done_deact)
        else:
            strat = self.strategy_combo.currentText()
            auto_restart = self.auto_restart_cb.isChecked()

            def _act():
                assert self.backend.client is not None
                return self.backend.client.activate_graph(
                    gid, strategy=strat, auto_restart_on_crash=auto_restart
                )

            def _done_act(resp):
                if resp.success:
                    self.val_banner.setVisible(False)
                    self.scene.set_validation_errors({})
                    self.backend.log_message.emit(
                        "ok", f"Activated graph '{gid}' ({strat}, {resp.slice_count} slice(s))"
                    )
                    self.backend.refresh_graphs()
                else:
                    self.val_banner.setText(f"Activate failed: {resp.error}")
                    self.val_banner.setVisible(True)
                    self.backend.log_message.emit("err", f"ActivateGraph failed: {resp.error}")

            self.backend.run_async(_act, _done_act)

    # --- Graph topology editing (drag-drop, wire, delete) ---

    def _next_node_id(self, prefix: str) -> str:
        existing = set(self._current_detail.node_map().keys()) if self._current_detail else set()
        clean = "".join(c if c.isalnum() or c == "_" else "_" for c in prefix).strip("_").lower() or "node"
        while True:
            cand = f"{clean}_{self._node_counter}"
            self._node_counter += 1
            if cand not in existing:
                return cand

    def _ensure_editable(self) -> bool:
        if not self._current_graph_id or not self._current_detail:
            self.backend.log_message.emit("warn", "Create or select a graph first.")
            return False
        return True

    def _show_live_edit_error(self, msg: str) -> None:
        is_active = bool(self._current_detail and self._current_detail.state == "active")
        prefix = "Live edit rejected (audio uninterrupted): " if is_active else "Edit failed: "
        self.val_banner.setText(prefix + msg)
        self.val_banner.setVisible(True)
        self.backend.log_message.emit("err", prefix + msg)

    def _on_dsp_double_click(self, item: QListWidgetItem) -> None:
        payload = item.data(Qt.ItemDataRole.UserRole)
        if isinstance(payload, dict):
            self._on_palette_dropped(payload, None, "")

    def _on_plugin_double_click(self, item: QListWidgetItem) -> None:
        payload = item.data(Qt.ItemDataRole.UserRole)
        if isinstance(payload, dict):
            self._on_palette_dropped(payload, None, "")

    def _on_palette_dropped(
        self, payload: dict, scene_pos: QPointF | None, target_edge_id: str = ""
    ) -> None:
        if not self._ensure_editable():
            return
        if payload.get("kind") == "plugin":
            entry = PluginEntry(
                id=0,
                format=payload["format"],
                path=payload["plugin_path"],
                name=payload.get("name", os.path.basename(payload["plugin_path"])),
                uid=payload.get("plugin_uid", ""),
                vendor="",
                version="",
                category="",
                num_inputs=2,
                num_outputs=2,
            )
            self._add_plugin_node(entry, scene_pos, target_edge_id=target_edge_id)
        elif payload.get("kind") == "dsp":
            ntype = payload["node_type"]
            dlg = AddDspNodeDialog(ntype, self._next_node_id(ntype), parent=self)
            if dlg.exec() != QDialog.DialogCode.Accepted:
                return
            node_id, kwargs = dlg.build_add_node_kwargs()
            if not node_id:
                return
            gid = self._current_graph_id
            assert gid is not None
            if scene_pos is not None:
                self.scene.record_drop_position(node_id, scene_pos)

            def _work():
                assert self.backend.client is not None
                if target_edge_id:
                    resp = self.backend.client.insert_node_on_edge(
                        gid, node_id, ntype, target_edge_id, **kwargs
                    )
                    if not resp.success:
                        raise RuntimeError(resp.error or f"InsertNodeOnEdge failed for '{node_id}'")
                    return resp
                return self.backend.client.add_node(gid, node_id, ntype, **kwargs)

            def _done(_):
                self.val_banner.setVisible(False)
                if target_edge_id:
                    self.backend.log_message.emit(
                        "ok", f"Spliced {ntype} node '{node_id}' onto edge '{target_edge_id}'"
                    )
                else:
                    self.backend.log_message.emit("ok", f"Added {ntype} node '{node_id}'")
                self.refresh_current_graph()

            self.backend.run_async(_work, _done, on_error=self._show_live_edit_error)

    def _add_plugin_node(
        self, plugin: PluginEntry, scene_pos: QPointF | None, target_edge_id: str = ""
    ) -> None:
        if not self._ensure_editable():
            return
        gid = self._current_graph_id
        assert gid is not None
        stem = plugin.name or os.path.splitext(os.path.basename(plugin.path))[0]
        node_id = self._next_node_id(stem)
        if scene_pos is not None:
            self.scene.record_drop_position(node_id, scene_pos)
        stereo = rps_pb2.ChannelLayoutMsg(format="stereo", channel_count=2)

        def _work():
            assert self.backend.client is not None
            if target_edge_id:
                resp = self.backend.client.insert_node_on_edge(
                    gid,
                    node_id,
                    "plugin",
                    target_edge_id,
                    plugin_path=plugin.path,
                    plugin_format=plugin.format,
                    plugin_uid=plugin.uid,
                    plugin_io_layout=stereo,
                )
                if not resp.success:
                    raise RuntimeError(resp.error or f"InsertNodeOnEdge failed for '{node_id}'")
                return resp
            return self.backend.client.add_node(
                gid,
                node_id,
                "plugin",
                plugin_path=plugin.path,
                plugin_format=plugin.format,
                plugin_uid=plugin.uid,
                plugin_io_layout=stereo,
            )

        def _done(_):
            self.val_banner.setVisible(False)
            if target_edge_id:
                self.backend.log_message.emit(
                    "ok", f"Spliced plugin '{node_id}' ({plugin.name}) onto edge '{target_edge_id}'"
                )
            else:
                self.backend.log_message.emit("ok", f"Added plugin node '{node_id}' ({plugin.name})")
            self.refresh_current_graph()

        self.backend.run_async(_work, _done, on_error=self._show_live_edit_error)

    def _on_connection_requested(
        self, src: str, src_p: int, dst: str, dst_p: int, replace_existing: bool = False
    ) -> None:
        if not self._ensure_editable():
            return
        gid = self._current_graph_id
        assert gid is not None
        had_existing = bool(
            self._current_detail
            and any(
                e.dest_node_id == dst and e.dest_port == dst_p
                for e in self._current_detail.edges
            )
        )

        def _work():
            assert self.backend.client is not None
            return self.backend.client.connect_nodes(
                gid, src, src_p, dst, dst_p, replace_existing=replace_existing
            )

        def _done(resp):
            self.val_banner.setVisible(False)
            if replace_existing and had_existing:
                verb = "Re-patched"
            elif had_existing:
                verb = "Summed in parallel"
            else:
                verb = "Connected"
            self.backend.log_message.emit(
                "ok", f"{verb} {src}:{src_p} → {dst}:{dst_p} ({resp.edge_id})"
            )
            self.refresh_current_graph()

        self.backend.run_async(_work, _done, on_error=self._show_live_edit_error)

    def _on_delete_requested(
        self, node_ids: list[str], edge_ids: list[str], heal_bypass: bool = True
    ) -> None:
        if not self._ensure_editable():
            return
        gid = self._current_graph_id
        assert gid is not None

        def _work():
            c = self.backend.client
            assert c is not None
            for eid in edge_ids:
                c.disconnect_nodes(gid, eid)
            for nid in node_ids:
                c.remove_node(gid, nid, heal_bypass=heal_bypass)

        def _done(_):
            self.val_banner.setVisible(False)
            for nid in node_ids:
                self._open_gui_nodes.discard(nid)
                self._open_gui_titles.pop(nid, None)
                self._node_always_on_top.pop(nid, None)
            self.scene.set_open_gui_nodes(self._open_gui_nodes)
            heal_note = " (healed wires)" if heal_bypass and node_ids else ""
            self.backend.log_message.emit(
                "info", f"Removed {len(node_ids)} node(s) and {len(edge_ids)} edge(s){heal_note}"
            )
            self.refresh_current_graph()

        self.backend.run_async(_work, _done, on_error=self._show_live_edit_error)

    # --- Live per-node controls (GUI, State, Params, Presets, Gain) ---

    def _on_scene_node_selected(self, node: NodeModel | None) -> None:
        self.inspector.inspect_node(node)
        if (
            node is not None
            and node.node_type == "plugin"
            and self._current_detail is not None
            and self._current_detail.state == "active"
            and node.node_id not in self._open_gui_nodes
        ):
            if not self.inspector.has_cached_params(node.node_id):
                self._fetch_node_params(node.node_id)
            if not self.inspector.has_cached_presets(node.node_id):
                self._fetch_node_presets(node.node_id)

    def _on_toggle_node_gui(self, node_id: str) -> None:
        if node_id in self._open_gui_nodes:
            self._close_node_gui(node_id)
        else:
            self._open_node_gui(node_id)

    def _open_node_gui(self, node_id: str) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        if not self._current_detail or self._current_detail.state != "active":
            self.backend.log_message.emit("warn", "Activate the graph before opening a plugin node's GUI.")
            return
        gid = self._current_graph_id
        client = self.backend.client

        # Grant the slice's rps-pluginhost process foreground permission on Windows
        # (both now and shortly after mouse-up so double-click release doesn't steal focus back).
        slice_pid: int | None = None
        node_obj = self._current_detail.node_map().get(node_id)
        if node_obj is not None and node_obj.slice_index >= 0:
            for sl in self._current_detail.slices:
                if sl.slice_index == node_obj.slice_index and sl.pid > 0:
                    slice_pid = sl.pid
                    break
        allow_foreground_window(slice_pid)
        QTimer.singleShot(150, lambda pid=slice_pid: allow_foreground_window(pid))

        def _stream() -> None:
            try:
                for evt in client.open_graph_node_gui(gid, node_id):
                    which = evt.WhichOneof("event")
                    if which == "gui_opened":
                        o = evt.gui_opened
                        self._gui_signals.gui_opened.emit(node_id, o.plugin_name, int(o.width), int(o.height))
                    elif which == "gui_closed":
                        self._gui_signals.gui_closed.emit(node_id, evt.gui_closed.reason)
                    elif which == "gui_error":
                        self._gui_signals.gui_error.emit(node_id, evt.gui_error.error, evt.gui_error.details)
                    elif which == "parameter_list":
                        plist = [
                            {
                                "id": p.id,
                                "index": int(p.index),
                                "name": p.name,
                                "module": p.module,
                                "value": float(p.current_value),
                                "display": p.display_text,
                                "flags": int(p.flags),
                            }
                            for p in evt.parameter_list.parameters
                        ]
                        self._gui_signals.params_received.emit(node_id, plist)
                    elif which == "parameter_updates":
                        ul = [
                            {"id": u.param_id, "value": float(u.value), "display": u.display_text}
                            for u in evt.parameter_updates.updates
                        ]
                        self._gui_signals.param_updates_received.emit(node_id, ul)
                    elif which == "preset_list":
                        prl = [
                            {"id": p.id, "index": int(p.index), "name": p.name, "category": p.category}
                            for p in evt.preset_list.presets
                        ]
                        self._gui_signals.presets_received.emit(node_id, prl)
                    elif which == "preset_loaded":
                        self._gui_signals.preset_loaded.emit(
                            node_id, evt.preset_loaded.preset_name or evt.preset_loaded.preset_id
                        )
            except Exception as exc:  # noqa: BLE001
                self._gui_signals.gui_error.emit(node_id, "stream_error", str(exc))

        threading.Thread(target=_stream, daemon=True).start()

    def _close_node_gui(self, node_id: str) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id
        self.backend.run_async(lambda: self.backend.client.close_graph_node_gui(gid, node_id))  # type: ignore[union-attr]

    def _clear_open_gui_tracking(self) -> None:
        self._open_gui_nodes.clear()
        self._open_gui_titles.clear()
        self._node_always_on_top.clear()

    def _on_node_gui_opened(self, node_id: str, name: str, w: int, h: int) -> None:
        self._open_gui_nodes.add(node_id)
        self._node_always_on_top.pop(node_id, None)
        if name:
            self._open_gui_titles[node_id] = name
        self.scene.set_open_gui_nodes(self._open_gui_nodes)
        self.backend.log_message.emit("ok", f"GUI opened for '{node_id}': {name} ({w}x{h})")
        self.plugin_gui_opened.emit()

    def _on_node_gui_closed(self, node_id: str, reason: str) -> None:
        self._open_gui_nodes.discard(node_id)
        self._open_gui_titles.pop(node_id, None)
        self._node_always_on_top.pop(node_id, None)
        self.scene.set_open_gui_nodes(self._open_gui_nodes)
        self.backend.log_message.emit("info", f"GUI closed for '{node_id}' ({reason})")

    def _on_node_gui_error(self, node_id: str, err: str, details: str) -> None:
        self._open_gui_nodes.discard(node_id)
        self._open_gui_titles.pop(node_id, None)
        self._node_always_on_top.pop(node_id, None)
        self.scene.set_open_gui_nodes(self._open_gui_nodes)
        self.backend.log_message.emit("err", f"GUI error on '{node_id}': {err} — {details}")

    def set_open_guis_always_on_top(
        self, always_on_top: bool, *, synchronous: bool = False
    ) -> int:
        """Toggle OS always-on-top for open graph plugin GUIs via gRPC (macOS/Linux path)."""
        if not self.backend.client or not self._current_graph_id or not self._open_gui_nodes:
            return 0
        targets = [
            nid
            for nid in sorted(self._open_gui_nodes)
            if self._node_always_on_top.get(nid, False) != always_on_top
        ]
        if not targets:
            return 0
        for nid in targets:
            self._node_always_on_top[nid] = always_on_top
        gid = self._current_graph_id
        client = self.backend.client

        def _work() -> None:
            for nid in targets:
                client.set_graph_node_gui_always_on_top(gid, nid, always_on_top)

        if synchronous:
            try:
                _work()
            except (grpc.RpcError, OSError, RuntimeError) as exc:
                logger.debug("Ignored set_graph_node_gui_always_on_top error: %s", exc)
        else:
            self.backend.run_async(_work, on_error=lambda _msg: None)
        return len(targets)

    def open_plugin_gui_targets(self) -> tuple[set[int], set[str]]:
        """Return (worker_pids, window_titles) for currently open native plugin GUI windows."""
        pids: set[int] = set()
        titles: set[str] = set()
        if not self._open_gui_nodes:
            return pids, titles
        d = self._current_detail
        nodes_by_id = d.node_map() if d is not None else {}
        slice_pid_by_idx = {s.slice_index: s.pid for s in d.slices if s.pid > 0} if d is not None else {}
        for nid in self._open_gui_nodes:
            node = nodes_by_id.get(nid)
            if node is not None and node.slice_index in slice_pid_by_idx:
                pids.add(slice_pid_by_idx[node.slice_index])
            title = self._open_gui_titles.get(nid)
            if title:
                titles.add(title)
        return pids, titles

    def _on_node_params_received(self, node_id: str, params: list) -> None:
        self.inspector.set_node_parameters(node_id, params)

    def _on_node_param_updates(self, node_id: str, updates: list) -> None:
        self.inspector.apply_node_parameter_updates(node_id, updates)

    def _on_node_presets_received(self, node_id: str, presets: list) -> None:
        self.inspector.set_node_presets(node_id, presets)

    def _on_node_preset_loaded(self, node_id: str, name: str) -> None:
        self.backend.log_message.emit("ok", f"Preset loaded on '{node_id}': {name}")
        self.refresh_current_graph()

    def _fetch_node_params(self, node_id: str) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            resp = self.backend.client.get_graph_node_parameters(gid, node_id)
            return [
                {
                    "id": p.id,
                    "index": int(p.index),
                    "name": p.name,
                    "module": p.module,
                    "value": float(p.current_value),
                    "display": p.display_text,
                    "flags": int(p.flags),
                }
                for p in resp.parameters
            ]

        self.backend.run_async(_work, lambda plist: self.inspector.set_node_parameters(node_id, plist))

    def _fetch_node_presets(self, node_id: str) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            resp = self.backend.client.get_graph_node_presets(gid, node_id)
            return [
                {"id": p.id, "index": int(p.index), "name": p.name, "category": p.category}
                for p in resp.presets
            ]

        self.backend.run_async(_work, lambda prl: self.inspector.set_node_presets(node_id, prl))

    def _load_node_preset(self, node_id: str, preset_id: str) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.load_graph_node_preset(gid, node_id, preset_id)

        def _done(resp) -> None:
            if resp.success:
                self.backend.log_message.emit("ok", f"Loaded preset '{preset_id}' on '{node_id}'")
                self._fetch_node_params(node_id)
                self.refresh_current_graph()
            else:
                self.backend.log_message.emit("err", f"LoadPreset failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _save_node_state(self, node_id: str) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        path, _ = QFileDialog.getSaveFileName(self, f"Save State for {node_id}", f"{node_id}.state", "State Files (*.state *.bin);;All Files (*)")
        if not path:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.get_graph_node_state(gid, node_id)

        def _done(resp) -> None:
            if resp.success:
                with open(path, "wb") as f:
                    f.write(resp.state_data)
                self.backend.log_message.emit("ok", f"Saved {len(resp.state_data)}B state for '{node_id}' → {path}")
            else:
                self.backend.log_message.emit("err", f"GetGraphNodeState failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _load_node_state(self, node_id: str) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        path, _ = QFileDialog.getOpenFileName(self, f"Load State for {node_id}", "", "State Files (*.state *.bin);;All Files (*)")
        if not path:
            return
        with open(path, "rb") as f:
            blob = f.read()
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.set_graph_node_state(gid, node_id, blob)

        def _done(resp) -> None:
            if resp.success:
                self.backend.log_message.emit("ok", f"Restored {len(blob)}B state on '{node_id}'")
                self._fetch_node_params(node_id)
                self.refresh_current_graph()
            else:
                self.backend.log_message.emit("err", f"SetGraphNodeState failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _set_node_gain(self, node_id: str, gain: float, mute: bool, bypass: bool) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.set_node_gain(gid, node_id, gain, mute=mute, bypass=bypass)

        def _done(resp) -> None:
            if resp.success:
                if self._current_detail:
                    nm = self._current_detail.node_map().get(node_id)
                    if nm:
                        nm.gain_value = gain
                        nm.gain_mute = mute
                        nm.gain_bypass = bypass
                        nm.bypassed = bypass
                        item = self.scene.node_items.get(node_id)
                        if item:
                            item.update_model(nm, self._current_detail.sample_rate)
            else:
                self.backend.log_message.emit("err", f"SetNodeGain failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _set_node_bypass(self, node_id: str, bypassed: bool) -> None:
        if not self.backend.client or not self._current_graph_id or not self._current_detail:
            return
        gid = self._current_graph_id
        nm = self._current_detail.node_map().get(node_id)
        if nm is None or not nm.supports_bypass:
            return
        prev_bypassed = nm.bypassed
        prev_delta = nm.delta

        def _apply_local(state: bool, restore_delta: bool | None = None) -> None:
            if self._current_detail and self._current_detail.graph_id == gid:
                cur_nm = self._current_detail.node_map().get(node_id)
                if cur_nm is not None:
                    cur_nm.bypassed = state
                    if state:
                        cur_nm.delta = False
                    elif restore_delta is not None:
                        cur_nm.delta = restore_delta
                    if cur_nm.node_type == "gain":
                        cur_nm.gain_bypass = state
            self.scene.set_node_bypass_visual(node_id, state)
            self.inspector.set_node_bypass_ui(node_id, state)
            if restore_delta:
                self.scene.set_node_delta_visual(node_id, True)
                self.inspector.set_node_delta_ui(node_id, True)

        # Optimistic instant canvas + inspector update
        _apply_local(bypassed)
        self._pending_bypass_ops += 1

        def _work():
            assert self.backend.client is not None
            return self.backend.client.set_node_bypass(gid, node_id, bypassed)

        def _done(resp) -> None:
            self._pending_bypass_ops = max(0, self._pending_bypass_ops - 1)
            if resp.success:
                self.val_banner.setVisible(False)
                state_word = "Bypassed" if bypassed else "Enabled"
                self.backend.log_message.emit("info", f"{state_word} node '{node_id}'")
            else:
                _apply_local(prev_bypassed, prev_delta)
                self._show_live_edit_error(resp.error or f"SetNodeBypass failed for '{node_id}'")

        def _err(msg: str) -> None:
            self._pending_bypass_ops = max(0, self._pending_bypass_ops - 1)
            _apply_local(prev_bypassed, prev_delta)
            self._show_live_edit_error(msg)

        self.backend.run_async(_work, _done, on_error=_err)

    def _set_node_delta(self, node_id: str, delta: bool) -> None:
        if not self.backend.client or not self._current_graph_id or not self._current_detail:
            return
        gid = self._current_graph_id
        nm = self._current_detail.node_map().get(node_id)
        if nm is None or not nm.supports_delta:
            return
        prev_delta = nm.delta
        prev_bypassed = nm.bypassed

        def _apply_local(state: bool, restore_bypassed: bool | None = None) -> None:
            if self._current_detail and self._current_detail.graph_id == gid:
                cur_nm = self._current_detail.node_map().get(node_id)
                if cur_nm is not None:
                    cur_nm.delta = state
                    if state:
                        cur_nm.bypassed = False
                    elif restore_bypassed is not None:
                        cur_nm.bypassed = restore_bypassed
            self.scene.set_node_delta_visual(node_id, state)
            self.inspector.set_node_delta_ui(node_id, state)
            if restore_bypassed:
                self.scene.set_node_bypass_visual(node_id, True)
                self.inspector.set_node_bypass_ui(node_id, True)

        _apply_local(delta)
        self._pending_bypass_ops += 1

        def _work():
            assert self.backend.client is not None
            return self.backend.client.set_node_delta(gid, node_id, delta)

        def _done(resp) -> None:
            self._pending_bypass_ops = max(0, self._pending_bypass_ops - 1)
            if resp.success:
                self.val_banner.setVisible(False)
                mode = "Delta (wet − dry) enabled" if delta else "Delta disabled"
                self.backend.log_message.emit("info", f"{mode} on '{node_id}'")
            else:
                _apply_local(prev_delta, prev_bypassed)
                self._show_live_edit_error(resp.error or f"SetNodeDelta failed for '{node_id}'")

        def _err(msg: str) -> None:
            self._pending_bypass_ops = max(0, self._pending_bypass_ops - 1)
            _apply_local(prev_delta, prev_bypassed)
            self._show_live_edit_error(msg)

        self.backend.run_async(_work, _done, on_error=_err)

    def _set_node_delay(self, node_id: str, delay_samples: int) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.set_node_delay(gid, node_id, delay_samples)

        def _done(resp) -> None:
            if resp.success:
                self.val_banner.setVisible(False)
                self.backend.log_message.emit(
                    "ok", f"Updated DelayNode '{node_id}' → {delay_samples} smp"
                )
                self.refresh_current_graph()
            else:
                self._show_live_edit_error(resp.error or f"SetNodeDelay failed for '{node_id}'")

        self.backend.run_async(_work, _done, on_error=self._show_live_edit_error)

    def _set_node_mixer_gains(self, node_id: str, input_gains: list[float]) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id

        def _work():
            assert self.backend.client is not None
            return self.backend.client.set_node_mixer_gains(gid, node_id, input_gains)

        def _done(resp) -> None:
            if resp.success:
                if self._current_detail and self._current_detail.graph_id == gid:
                    nm = self._current_detail.node_map().get(node_id)
                    if nm is not None:
                        nm.mixer_input_gains = list(input_gains)
                        item = self.scene.node_items.get(node_id)
                        if item:
                            item.update_model(nm, self._current_detail.sample_rate)
            else:
                self._show_live_edit_error(
                    resp.error or f"SetNodeMixerGains failed for '{node_id}'"
                )

        self.backend.run_async(_work, _done, on_error=self._show_live_edit_error)

    def _restart_graph_slice(self, slice_id: str) -> None:
        if not self.backend.client or not self._current_graph_id:
            return
        gid = self._current_graph_id
        self.backend.log_message.emit("info", f"Restarting slice '{slice_id}'…")

        def _work():
            assert self.backend.client is not None
            return self.backend.client.restart_graph_slice(gid, slice_id)

        def _done(resp) -> None:
            if resp.success:
                self.val_banner.setVisible(False)
                self.backend.log_message.emit(
                    "ok",
                    f"Restarted slice '{slice_id}' (PID {resp.new_pid}, "
                    f"{resp.restored_plugin_states} plugin state(s) restored)",
                )
                self.refresh_current_graph()
            else:
                self._show_live_edit_error(resp.error or f"RestartGraphSlice failed for '{slice_id}'")

        self.backend.run_async(_work, _done, on_error=self._show_live_edit_error)

    # --- Slice health event streaming (WatchGraphEvents) ---

    def _start_health_watcher(self, graph_id: str) -> None:
        if not self.backend.client or not graph_id:
            return
        if self._health_stream_gid == graph_id and self._health_stream_call is not None:
            return
        self._stop_health_watcher()
        self._health_stream_gid = graph_id
        client = self.backend.client
        call = client.watch_graph_events(graph_id)
        self._health_stream_call = call

        def _watch() -> None:
            try:
                for evt in call:
                    which = evt.WhichOneof("event")
                    if which == "slice_crashed":
                        c = evt.slice_crashed
                        self._health_signals.slice_crashed.emit(
                            evt.graph_id,
                            c.slice_id,
                            int(c.slice_index),
                            int(c.exit_code),
                            c.stderr_summary,
                            list(c.affected_node_ids),
                        )
                    elif which == "slice_restarting":
                        r = evt.slice_restarting
                        self._health_signals.slice_restarting.emit(
                            evt.graph_id,
                            r.slice_id,
                            int(r.slice_index),
                            int(r.attempt),
                            int(r.max_attempts),
                            int(r.backoff_ms),
                        )
                    elif which == "slice_restarted":
                        r = evt.slice_restarted
                        self._health_signals.slice_restarted.emit(
                            evt.graph_id,
                            r.slice_id,
                            int(r.slice_index),
                            int(r.new_pid),
                            int(r.restored_plugin_states),
                        )
                    elif which == "slice_failed_permanently":
                        f = evt.slice_failed_permanently
                        self._health_signals.slice_failed_permanently.emit(
                            evt.graph_id,
                            f.slice_id,
                            int(f.slice_index),
                            f.reason,
                        )
                    elif which == "graph_deactivated":
                        self._health_signals.graph_deactivated.emit(evt.graph_id)
                        break
            except grpc.RpcError as exc:
                if exc.code() != grpc.StatusCode.CANCELLED:
                    logger.debug("WatchGraphEvents stream ended for %s: %s", graph_id, exc)
            except Exception as exc:  # noqa: BLE001
                logger.debug("WatchGraphEvents watcher exited for %s: %s", graph_id, exc)

        threading.Thread(target=_watch, daemon=True).start()

    def _stop_health_watcher(self) -> None:
        call = self._health_stream_call
        self._health_stream_call = None
        self._health_stream_gid = None
        if call is not None:
            try:
                call.cancel()
            except Exception as exc:  # noqa: BLE001
                logger.debug("Ignored WatchGraphEvents cancel error: %s", exc)

    def _on_slice_crashed(
        self,
        graph_id: str,
        slice_id: str,
        slice_idx: int,
        exit_code: int,
        stderr_summary: str,
        affected_nodes: list,
    ) -> None:
        if graph_id != self._current_graph_id:
            return
        nodes_str = ", ".join(affected_nodes) if affected_nodes else "none"
        msg = (
            f"Slice S{slice_idx} ('{slice_id}') crashed (exit={exit_code}, nodes: {nodes_str})"
            + (f" — {stderr_summary}" if stderr_summary else "")
        )
        self.val_banner.setText(msg)
        self.val_banner.setVisible(True)
        self.backend.log_message.emit("err", msg)
        self.refresh_current_graph()

    def _on_slice_restarting(
        self,
        graph_id: str,
        slice_id: str,
        slice_idx: int,
        attempt: int,
        max_attempts: int,
        backoff_ms: int,
    ) -> None:
        if graph_id != self._current_graph_id:
            return
        msg = (
            f"Auto-restarting slice S{slice_idx} ('{slice_id}'): "
            f"attempt {attempt}/{max_attempts} after {backoff_ms} ms…"
        )
        self.val_banner.setText(msg)
        self.val_banner.setVisible(True)
        self.backend.log_message.emit("warn", msg)

    def _on_slice_restarted(
        self,
        graph_id: str,
        slice_id: str,
        slice_idx: int,
        new_pid: int,
        restored_states: int,
    ) -> None:
        if graph_id != self._current_graph_id:
            return
        self.val_banner.setVisible(False)
        self.backend.log_message.emit(
            "ok",
            f"Slice S{slice_idx} ('{slice_id}') recovered (new PID {new_pid}, "
            f"{restored_states} plugin state(s) restored)",
        )
        self.refresh_current_graph()

    def _on_slice_failed_permanently(
        self,
        graph_id: str,
        slice_id: str,
        slice_idx: int,
        reason: str,
    ) -> None:
        if graph_id != self._current_graph_id:
            return
        msg = f"Slice S{slice_idx} ('{slice_id}') failed permanently: {reason}"
        self.val_banner.setText(msg)
        self.val_banner.setVisible(True)
        self.backend.log_message.emit("err", msg)
        self.refresh_current_graph()

    def _on_graph_health_deactivated(self, graph_id: str) -> None:
        if graph_id == self._health_stream_gid:
            self._health_stream_call = None
            self._health_stream_gid = None

    # --- Developer PDC Impulse Alignment Measurement ---

    def _measure_pdc_impulse(self) -> None:
        if not self.backend.client or not self._current_detail or self._current_detail.state != "active":
            self.backend.log_message.emit("warn", "Activate the graph first to measure impulse latency.")
            return
        d = self._current_detail
        gid = d.graph_id
        bs = d.block_size
        sr = d.sample_rate
        reported = d.total_output_latency_samples
        ch = 2
        for n in d.nodes:
            if n.node_type == "input" and n.output_channels > 0:
                ch = n.output_channels
                break

        def _work() -> tuple[int, float, int]:
            c = self.backend.client
            assert c is not None
            # Send enough blocks to cover reported latency + margin
            needed_frames = max(reported + bs * 4, bs * 8)
            num_blocks = (needed_frames + bs - 1) // bs
            imp_frame = 4
            zero_blk = (array.array("f", [0.0] * (bs * ch))).tobytes()
            first = array.array("f", [0.0] * (bs * ch))
            for ci in range(ch):
                first[imp_frame * ch + ci] = 1.0
            first_blk = first.tobytes()

            def _gen():
                yield first_blk
                for _ in range(num_blocks - 1):
                    yield zero_blk

            out_floats = array.array("f")
            for resp in c.stream_graph_audio(gid, _gen(), audio_device=""):
                chunk = array.array("f")
                chunk.frombytes(resp.audio_data)
                out_floats.extend(chunk)

            peak_idx = -1
            peak_val = 0.0
            n_frames = len(out_floats) // ch
            for f_idx in range(n_frames):
                v = abs(out_floats[f_idx * ch])
                if v > peak_val:
                    peak_val = v
                    peak_idx = f_idx
            measured = (peak_idx - imp_frame) if peak_idx >= imp_frame else -1
            return measured, peak_val, reported

        def _done(res: tuple[int, float, int]) -> None:
            measured, peak, rep = res
            if measured < 0 or peak < 1e-4:
                msg = f"PDC Impulse Test: no clear impulse peak detected (peak={peak:.5f}, reported={rep} smp)"
                self.backend.log_message.emit("warn", msg)
            else:
                delta = measured - rep
                status = "EXACT MATCH" if delta == 0 else f"Δ = {delta:+d} smp"
                msg = (
                    f"PDC Impulse Test: measured={format_latency(measured, sr)} vs "
                    f"reported={format_latency(rep, sr)} | peak={peak:.3f} [{status}]"
                )
                self.backend.log_message.emit("ok" if delta == 0 else "warn", msg)
            self.audio_bar.status_label.setText(msg)

        self.backend.run_async(_work, _done)
