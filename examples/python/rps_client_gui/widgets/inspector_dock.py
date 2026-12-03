"""Contextual right-hand Inspector for nodes, edges, slices, latencies, and PDC."""

from __future__ import annotations

import math

from PySide6.QtCore import Qt, Signal
from PySide6.QtWidgets import (
    QCheckBox,
    QDoubleSpinBox,
    QFormLayout,
    QGroupBox,
    QHBoxLayout,
    QHeaderView,
    QLabel,
    QLineEdit,
    QPlainTextEdit,
    QPushButton,
    QSlider,
    QSpinBox,
    QStackedWidget,
    QTableWidget,
    QTableWidgetItem,
    QTabWidget,
    QVBoxLayout,
    QWidget,
)

from rps_client_gui.models import (
    EdgeModel,
    GraphDetailModel,
    NodeModel,
    SliceModel,
    format_latency,
    samples_to_ms,
)
from rps_client_gui.theme import mono_font


class InspectorWidget(QWidget):
    """Right-hand developer inspector: Selection details + Slices/PDC/Bridges overview."""

    open_gui_clicked = Signal(str)           # node_id
    close_gui_clicked = Signal(str)          # node_id
    save_node_state_clicked = Signal(str)    # node_id
    load_node_state_clicked = Signal(str)    # node_id
    refresh_params_clicked = Signal(str)     # node_id
    refresh_presets_clicked = Signal(str)    # node_id
    load_preset_clicked = Signal(str, str)   # (node_id, preset_id)
    gain_changed = Signal(str, float, bool, bool)  # (node_id, linear_gain, mute, bypass)
    node_bypass_toggled = Signal(str, bool)  # (node_id, bypassed)
    node_delta_toggled = Signal(str, bool)   # (node_id, delta)
    delay_changed = Signal(str, int)         # (node_id, delay_samples)
    mixer_gains_changed = Signal(str, list)  # (node_id, list[float])
    restart_slice_clicked = Signal(str)      # slice_id
    remove_node_clicked = Signal(str)        # node_id
    disconnect_edge_clicked = Signal(str)    # edge_id

    def __init__(self, parent: QWidget | None = None):
        super().__init__(parent)
        self._graph: GraphDetailModel | None = None
        self._selected_node: NodeModel | None = None
        self._selected_edge: EdgeModel | None = None
        self._selected_slice: SliceModel | None = None
        self._updating_gain_ui = False
        self._updating_bypass_ui = False
        self._updating_delta_ui = False
        self._updating_delay_ui = False
        self._updating_mixer_ui = False
        self._mixer_rows: list[tuple[QSlider, QDoubleSpinBox, QLabel]] = []
        self._node_params_cache: dict[str, list[dict]] = {}
        self._node_params_by_id: dict[str, dict[str, dict]] = {}
        self._param_row_map: dict[str, int] = {}
        self._node_presets_cache: dict[str, list[dict]] = {}
        self._rendered_param_node_id: str | None = None
        self._rendered_preset_node_id: str | None = None

        self._build_ui()

    def _build_ui(self) -> None:
        root = QVBoxLayout(self)
        root.setContentsMargins(4, 4, 4, 4)

        self.tabs = QTabWidget()
        root.addWidget(self.tabs)

        # --- Tab 1: Selection Inspector ---
        sel_container = QWidget()
        sel_layout = QVBoxLayout(sel_container)
        sel_layout.setContentsMargins(4, 4, 4, 4)
        self.stack = QStackedWidget()
        sel_layout.addWidget(self.stack)

        # Page 0: Graph Summary
        self.page_graph = self._build_graph_summary_page()
        self.stack.addWidget(self.page_graph)

        # Page 1: Plugin Node Inspector
        self.page_plugin = self._build_plugin_page()
        self.stack.addWidget(self.page_plugin)

        # Page 2: Gain Node Inspector
        self.page_gain = self._build_gain_page()
        self.stack.addWidget(self.page_gain)

        # Page 3: Delay Node Inspector (user DelayNode live editor)
        self.page_delay = self._build_delay_page()
        self.stack.addWidget(self.page_delay)

        # Page 4: Mixer Node Inspector (multi-input gain sliders)
        self.page_mixer = self._build_mixer_page()
        self.stack.addWidget(self.page_mixer)

        # Page 5: Generic DSP / IO / Synthetic PDC Node Inspector
        self.page_generic = self._build_generic_node_page()
        self.stack.addWidget(self.page_generic)

        # Page 6: Edge Inspector
        self.page_edge = self._build_edge_page()
        self.stack.addWidget(self.page_edge)

        # Page 7: Slice Inspector
        self.page_slice = self._build_slice_page()
        self.stack.addWidget(self.page_slice)

        self.tabs.addTab(sel_container, "Inspector")

        # --- Tab 2: Slices, Bridges & PDC Diagnostics ---
        diag_container = self._build_diagnostics_tab()
        self.tabs.addTab(diag_container, "Slices / PDC")

    def _build_graph_summary_page(self) -> QWidget:
        w = QWidget()
        form = QFormLayout(w)
        self.g_id_lbl = QLabel("—")
        self.g_id_lbl.setFont(mono_font(9.0))
        self.g_state_lbl = QLabel("—")
        self.g_strat_lbl = QLabel("—")
        self.g_audio_lbl = QLabel("—")
        self.g_lat_lbl = QLabel("—")
        self.g_lat_lbl.setFont(mono_font(9.0))
        self.g_lat_lbl.setStyleSheet("color: #FDE68A; font-weight: 600;")
        self.g_pdc_lbl = QLabel("—")
        self.g_shm_lbl = QLabel("—")
        self.g_shm_lbl.setFont(mono_font(8.0))
        form.addRow("Graph ID:", self.g_id_lbl)
        form.addRow("State:", self.g_state_lbl)
        form.addRow("Strategy:", self.g_strat_lbl)
        form.addRow("Format:", self.g_audio_lbl)
        form.addRow("Total Output Latency:", self.g_lat_lbl)
        form.addRow("PDC Delay Nodes:", self.g_pdc_lbl)
        form.addRow("External SHM:", self.g_shm_lbl)
        hint = QLabel("Click any Node, Edge, or Slice on the canvas to inspect & control it.")
        hint.setWordWrap(True)
        hint.setStyleSheet("color: #9CA3AF; padding-top: 12px;")
        form.addRow(hint)
        return w

    def _build_plugin_page(self) -> QWidget:
        w = QWidget()
        layout = QVBoxLayout(w)
        layout.setContentsMargins(2, 2, 2, 2)
        layout.setSpacing(6)

        info_box = QGroupBox("Plugin Node")
        form = QFormLayout(info_box)
        self.p_id_lbl = QLabel("—")
        self.p_id_lbl.setFont(mono_font(9.0))
        self.p_name_lbl = QLabel("—")
        self.p_fmt_lbl = QLabel("—")
        self.p_slice_lbl = QLabel("—")
        self.p_own_lat_lbl = QLabel("—")
        self.p_own_lat_lbl.setStyleSheet("color: #FDE68A; font-weight: 600;")
        self.p_cum_lat_lbl = QLabel("—")
        self.p_cum_lat_lbl.setStyleSheet("color: #93C5FD;")
        self.p_path_lbl = QLabel("—")
        self.p_path_lbl.setWordWrap(True)
        self.p_path_lbl.setFont(mono_font(8.0))
        self.p_uid_lbl = QLabel("—")
        self.p_uid_lbl.setWordWrap(True)
        self.p_uid_lbl.setFont(mono_font(8.0))
        form.addRow("Node ID:", self.p_id_lbl)
        form.addRow("Plugin:", self.p_name_lbl)
        form.addRow("Format:", self.p_fmt_lbl)
        form.addRow("Slice:", self.p_slice_lbl)
        form.addRow("Own Latency:", self.p_own_lat_lbl)
        form.addRow("Cumulative Latency:", self.p_cum_lat_lbl)
        form.addRow("Path:", self.p_path_lbl)
        form.addRow("UID:", self.p_uid_lbl)
        layout.addWidget(info_box)

        # Action buttons
        btn_row1 = QHBoxLayout()
        self.p_bypass_btn = QPushButton("Bypass (B)")
        self.p_bypass_btn.setCheckable(True)
        self.p_bypass_btn.setToolTip("Toggle latency-compensated live bypass (B)")
        self.p_bypass_btn.toggled.connect(self._on_inspector_bypass_toggled)
        self.p_delta_btn = QPushButton("Δ Delta")
        self.p_delta_btn.setCheckable(True)
        self.p_delta_btn.setToolTip(
            "Toggle session-only Delta monitoring (wet minus latency-compensated dry)"
        )
        self.p_delta_btn.toggled.connect(self._on_inspector_delta_toggled)
        self.p_open_gui_btn = QPushButton("Open Native GUI")
        self.p_open_gui_btn.setProperty("accent", "primary")
        self.p_open_gui_btn.clicked.connect(
            lambda: self._selected_node and self.open_gui_clicked.emit(self._selected_node.node_id)
        )
        self.p_close_gui_btn = QPushButton("Close GUI")
        self.p_close_gui_btn.clicked.connect(
            lambda: self._selected_node and self.close_gui_clicked.emit(self._selected_node.node_id)
        )
        btn_row1.addWidget(self.p_bypass_btn)
        btn_row1.addWidget(self.p_delta_btn)
        btn_row1.addWidget(self.p_open_gui_btn)
        btn_row1.addWidget(self.p_close_gui_btn)
        layout.addLayout(btn_row1)

        btn_row2 = QHBoxLayout()
        self.p_save_state_btn = QPushButton("Save State…")
        self.p_save_state_btn.clicked.connect(
            lambda: self._selected_node and self.save_node_state_clicked.emit(self._selected_node.node_id)
        )
        self.p_load_state_btn = QPushButton("Load State…")
        self.p_load_state_btn.clicked.connect(
            lambda: self._selected_node and self.load_node_state_clicked.emit(self._selected_node.node_id)
        )
        self.p_remove_btn = QPushButton("Remove")
        self.p_remove_btn.setProperty("accent", "danger")
        self.p_remove_btn.clicked.connect(
            lambda: self._selected_node and self.remove_node_clicked.emit(self._selected_node.node_id)
        )
        btn_row2.addWidget(self.p_save_state_btn)
        btn_row2.addWidget(self.p_load_state_btn)
        btn_row2.addWidget(self.p_remove_btn)
        layout.addLayout(btn_row2)

        # Sub-tabs for Parameters and Presets
        sub_tabs = QTabWidget()

        # Parameters tab
        ptab = QWidget()
        pl = QVBoxLayout(ptab)
        pl.setContentsMargins(4, 4, 4, 4)
        pbar = QHBoxLayout()
        self.p_param_filter = QLineEdit()
        self.p_param_filter.setPlaceholderText("Filter parameters…")
        self.p_param_filter.textChanged.connect(self._render_plugin_params)
        pbar.addWidget(self.p_param_filter, stretch=1)
        pref_btn = QPushButton("Refresh")
        pref_btn.clicked.connect(
            lambda: self._selected_node and self.refresh_params_clicked.emit(self._selected_node.node_id)
        )
        pbar.addWidget(pref_btn)
        pl.addLayout(pbar)

        self.p_param_table = QTableWidget(0, 4)
        self.p_param_table.setHorizontalHeaderLabels(["#", "Name", "Value", "Display"])
        self.p_param_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.p_param_table.setAlternatingRowColors(True)
        self.p_param_table.verticalHeader().setVisible(False)
        self.p_param_table.verticalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Fixed)
        self.p_param_table.verticalHeader().setDefaultSectionSize(22)
        p_hdr = self.p_param_table.horizontalHeader()
        p_hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.Interactive)
        p_hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        p_hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.Interactive)
        p_hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.Interactive)
        self.p_param_table.setColumnWidth(0, 46)
        self.p_param_table.setColumnWidth(2, 72)
        self.p_param_table.setColumnWidth(3, 96)
        pl.addWidget(self.p_param_table)
        sub_tabs.addTab(ptab, "Parameters")

        # Presets tab
        prtab = QWidget()
        prl = QVBoxLayout(prtab)
        prl.setContentsMargins(4, 4, 4, 4)
        prbar = QHBoxLayout()
        self.p_preset_filter = QLineEdit()
        self.p_preset_filter.setPlaceholderText("Filter presets…")
        self.p_preset_filter.textChanged.connect(self._render_plugin_presets)
        prbar.addWidget(self.p_preset_filter, stretch=1)
        prref_btn = QPushButton("Refresh")
        prref_btn.clicked.connect(
            lambda: self._selected_node and self.refresh_presets_clicked.emit(self._selected_node.node_id)
        )
        prbar.addWidget(prref_btn)
        prl.addLayout(prbar)

        self.p_preset_table = QTableWidget(0, 3)
        self.p_preset_table.setHorizontalHeaderLabels(["#", "Name", "Category"])
        self.p_preset_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.p_preset_table.setSelectionBehavior(QTableWidget.SelectionBehavior.SelectRows)
        self.p_preset_table.setAlternatingRowColors(True)
        self.p_preset_table.verticalHeader().setVisible(False)
        self.p_preset_table.verticalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Fixed)
        self.p_preset_table.verticalHeader().setDefaultSectionSize(22)
        pr_hdr = self.p_preset_table.horizontalHeader()
        pr_hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.Interactive)
        pr_hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        pr_hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.Interactive)
        self.p_preset_table.setColumnWidth(0, 44)
        self.p_preset_table.setColumnWidth(2, 100)
        self.p_preset_table.itemDoubleClicked.connect(lambda _: self._emit_load_selected_preset())
        prl.addWidget(self.p_preset_table)

        load_pr_btn = QPushButton("Load Selected Preset")
        load_pr_btn.setProperty("accent", "primary")
        load_pr_btn.clicked.connect(self._emit_load_selected_preset)
        prl.addWidget(load_pr_btn)
        sub_tabs.addTab(prtab, "Presets")

        layout.addWidget(sub_tabs, stretch=1)
        return w

    def _build_gain_page(self) -> QWidget:
        w = QWidget()
        layout = QVBoxLayout(w)
        box = QGroupBox("Gain Node (Live Control)")
        form = QFormLayout(box)

        self.gn_id_lbl = QLabel("—")
        self.gn_id_lbl.setFont(mono_font(9.0))
        self.gn_lat_lbl = QLabel("—")
        self.gn_db_lbl = QLabel("0.0 dB")
        self.gn_db_lbl.setFont(mono_font(9.5))

        self.gn_slider = QSlider(Qt.Orientation.Horizontal)
        self.gn_slider.setRange(-600, 240)  # -60.0 dB to +24.0 dB in 0.1 dB steps
        self.gn_slider.setValue(0)
        self.gn_slider.valueChanged.connect(self._on_gain_slider)

        self.gn_linear_spin = QDoubleSpinBox()
        self.gn_linear_spin.setRange(0.0, 16.0)
        self.gn_linear_spin.setDecimals(4)
        self.gn_linear_spin.setSingleStep(0.05)
        self.gn_linear_spin.setValue(1.0)
        self.gn_linear_spin.valueChanged.connect(self._on_gain_spin)

        self.gn_mute_cb = QCheckBox("Mute")
        self.gn_mute_cb.toggled.connect(self._emit_gain_update)
        self.gn_bypass_cb = QCheckBox("Bypass (B)")
        self.gn_bypass_cb.toggled.connect(self._on_inspector_bypass_toggled)

        form.addRow("Node ID:", self.gn_id_lbl)
        form.addRow("Cumulative Lat:", self.gn_lat_lbl)
        form.addRow("Gain (dB):", self.gn_db_lbl)
        form.addRow("Slider:", self.gn_slider)
        form.addRow("Linear Gain:", self.gn_linear_spin)
        flags_row = QHBoxLayout()
        flags_row.addWidget(self.gn_mute_cb)
        flags_row.addWidget(self.gn_bypass_cb)
        form.addRow("Flags:", flags_row)
        layout.addWidget(box)

        rm_btn = QPushButton("Remove Node")
        rm_btn.setProperty("accent", "danger")
        rm_btn.clicked.connect(
            lambda: self._selected_node and self.remove_node_clicked.emit(self._selected_node.node_id)
        )
        layout.addWidget(rm_btn)
        layout.addStretch()
        return w

    def _build_delay_page(self) -> QWidget:
        w = QWidget()
        layout = QVBoxLayout(w)
        box = QGroupBox("Delay Node (Live PDC Editor)")
        form = QFormLayout(box)

        self.dl_id_lbl = QLabel("—")
        self.dl_id_lbl.setFont(mono_font(9.0))
        self.dl_cum_lat_lbl = QLabel("—")
        self.dl_cum_lat_lbl.setStyleSheet("color: #93C5FD;")

        self.dl_spin = QSpinBox()
        self.dl_spin.setRange(0, 480000)
        self.dl_spin.setSingleStep(16)
        self.dl_spin.setSuffix(" smp")
        self.dl_spin.valueChanged.connect(self._update_delay_ms_label)

        self.dl_ms_lbl = QLabel("0.00 ms")
        self.dl_ms_lbl.setFont(mono_font(9.0))
        self.dl_ms_lbl.setStyleSheet("color: #FDE68A; font-weight: 600;")

        form.addRow("Node ID:", self.dl_id_lbl)
        form.addRow("Cumulative Lat:", self.dl_cum_lat_lbl)
        form.addRow("Delay (samples):", self.dl_spin)
        form.addRow("Delay (ms):", self.dl_ms_lbl)
        layout.addWidget(box)

        btn_row = QHBoxLayout()
        self.dl_apply_btn = QPushButton("Apply Delay")
        self.dl_apply_btn.setProperty("accent", "primary")
        self.dl_apply_btn.clicked.connect(self._emit_delay_update)
        self.dl_bypass_btn = QPushButton("Bypass (B)")
        self.dl_bypass_btn.setCheckable(True)
        self.dl_bypass_btn.setToolTip("Toggle live bypass (B)")
        self.dl_bypass_btn.toggled.connect(self._on_inspector_bypass_toggled)
        btn_row.addWidget(self.dl_apply_btn)
        btn_row.addWidget(self.dl_bypass_btn)
        layout.addLayout(btn_row)

        rm_btn = QPushButton("Remove Node")
        rm_btn.setProperty("accent", "danger")
        rm_btn.clicked.connect(
            lambda: self._selected_node and self.remove_node_clicked.emit(self._selected_node.node_id)
        )
        layout.addWidget(rm_btn)
        layout.addStretch()
        return w

    def _build_mixer_page(self) -> QWidget:
        w = QWidget()
        layout = QVBoxLayout(w)
        box = QGroupBox("Mixer Node (Per-Input Gains)")
        form = QFormLayout(box)

        self.mx_id_lbl = QLabel("—")
        self.mx_id_lbl.setFont(mono_font(9.0))
        self.mx_layout_lbl = QLabel("—")
        self.mx_cum_lat_lbl = QLabel("—")
        self.mx_cum_lat_lbl.setStyleSheet("color: #93C5FD;")

        form.addRow("Node ID:", self.mx_id_lbl)
        form.addRow("Layout:", self.mx_layout_lbl)
        form.addRow("Cumulative Lat:", self.mx_cum_lat_lbl)
        layout.addWidget(box)

        gains_box = QGroupBox("Input Channel Weights")
        self.mx_inputs_layout = QVBoxLayout(gains_box)
        self.mx_inputs_layout.setSpacing(6)
        layout.addWidget(gains_box)

        btn_row = QHBoxLayout()
        self.mx_reset_btn = QPushButton("Reset Unity (0 dB)")
        self.mx_reset_btn.clicked.connect(self._reset_mixer_unity)
        btn_row.addWidget(self.mx_reset_btn)
        layout.addLayout(btn_row)

        rm_btn = QPushButton("Remove Node")
        rm_btn.setProperty("accent", "danger")
        rm_btn.clicked.connect(
            lambda: self._selected_node and self.remove_node_clicked.emit(self._selected_node.node_id)
        )
        layout.addWidget(rm_btn)
        layout.addStretch()
        return w

    def _build_generic_node_page(self) -> QWidget:
        w = QWidget()
        layout = QVBoxLayout(w)
        box = QGroupBox("Node Details")
        form = QFormLayout(box)
        self.gen_id_lbl = QLabel("—")
        self.gen_id_lbl.setFont(mono_font(9.0))
        self.gen_type_lbl = QLabel("—")
        self.gen_layout_lbl = QLabel("—")
        self.gen_ports_lbl = QLabel("—")
        self.gen_slice_lbl = QLabel("—")
        self.gen_own_lat_lbl = QLabel("—")
        self.gen_own_lat_lbl.setStyleSheet("color: #FDE68A; font-weight: 600;")
        self.gen_cum_lat_lbl = QLabel("—")
        self.gen_extra_lbl = QLabel("—")
        self.gen_extra_lbl.setWordWrap(True)
        self.gen_extra_lbl.setFont(mono_font(8.5))

        form.addRow("Node ID:", self.gen_id_lbl)
        form.addRow("Type:", self.gen_type_lbl)
        form.addRow("Layout:", self.gen_layout_lbl)
        form.addRow("Ports:", self.gen_ports_lbl)
        form.addRow("Slice:", self.gen_slice_lbl)
        form.addRow("Own Latency:", self.gen_own_lat_lbl)
        form.addRow("Cumulative Lat:", self.gen_cum_lat_lbl)
        form.addRow("Config:", self.gen_extra_lbl)
        layout.addWidget(box)

        self.gen_bypass_btn = QPushButton("Bypass (B)")
        self.gen_bypass_btn.setCheckable(True)
        self.gen_bypass_btn.setToolTip("Toggle live bypass (B)")
        self.gen_bypass_btn.toggled.connect(self._on_inspector_bypass_toggled)
        layout.addWidget(self.gen_bypass_btn)

        self.gen_remove_btn = QPushButton("Remove Node")
        self.gen_remove_btn.setProperty("accent", "danger")
        self.gen_remove_btn.clicked.connect(
            lambda: self._selected_node and self.remove_node_clicked.emit(self._selected_node.node_id)
        )
        layout.addWidget(self.gen_remove_btn)
        layout.addStretch()
        return w

    def _build_edge_page(self) -> QWidget:
        w = QWidget()
        layout = QVBoxLayout(w)
        box = QGroupBox("Edge / Connection Telemetry")
        form = QFormLayout(box)
        self.e_id_lbl = QLabel("—")
        self.e_id_lbl.setFont(mono_font(9.0))
        self.e_conn_lbl = QLabel("—")
        self.e_conn_lbl.setFont(mono_font(9.0))
        self.e_pdc_lbl = QLabel("—")
        self.e_pdc_lbl.setStyleSheet("color: #FDE68A; font-weight: 600;")
        self.e_pdc_node_lbl = QLabel("—")
        self.e_bridge_lbl = QLabel("—")
        self.e_bridge_lat_lbl = QLabel("—")
        form.addRow("Edge ID:", self.e_id_lbl)
        form.addRow("Route:", self.e_conn_lbl)
        form.addRow("PDC Compensation:", self.e_pdc_lbl)
        form.addRow("PDC DelayNode:", self.e_pdc_node_lbl)
        form.addRow("Cross-Slice SHM:", self.e_bridge_lbl)
        form.addRow("Bridge Latency:", self.e_bridge_lat_lbl)
        layout.addWidget(box)

        disc_btn = QPushButton("Disconnect Edge")
        disc_btn.setProperty("accent", "danger")
        disc_btn.clicked.connect(
            lambda: self._selected_edge and self.disconnect_edge_clicked.emit(self._selected_edge.edge_id)
        )
        layout.addWidget(disc_btn)
        layout.addStretch()
        return w

    def _build_slice_page(self) -> QWidget:
        w = QWidget()
        layout = QVBoxLayout(w)
        box = QGroupBox("Process Slice Diagnostics")
        form = QFormLayout(box)
        self.s_idx_lbl = QLabel("—")
        self.s_id_lbl = QLabel("—")
        self.s_state_lbl = QLabel("—")
        self.s_pid_lbl = QLabel("—")
        self.s_restarts_lbl = QLabel("0")
        self.s_nodes_lbl = QLabel("—")
        self.s_nodes_lbl.setWordWrap(True)
        form.addRow("Slice Index:", self.s_idx_lbl)
        form.addRow("Slice ID:", self.s_id_lbl)
        form.addRow("State:", self.s_state_lbl)
        form.addRow("Worker PID:", self.s_pid_lbl)
        form.addRow("Restarts:", self.s_restarts_lbl)
        form.addRow("Owned Nodes:", self.s_nodes_lbl)
        layout.addWidget(box)

        self.s_restart_btn = QPushButton("Restart Slice")
        self.s_restart_btn.setProperty("accent", "warn")
        self.s_restart_btn.setToolTip(
            "Restart this worker slice process and restore cached plugin states"
        )
        self.s_restart_btn.clicked.connect(
            lambda: self._selected_slice and self.restart_slice_clicked.emit(self._selected_slice.slice_id)
        )
        layout.addWidget(self.s_restart_btn)

        layout.addWidget(QLabel("Recent Worker stderr:"))
        self.s_stderr_edit = QPlainTextEdit()
        self.s_stderr_edit.setReadOnly(True)
        self.s_stderr_edit.setFont(mono_font(8.0))
        layout.addWidget(self.s_stderr_edit, stretch=1)
        return w

    def _build_diagnostics_tab(self) -> QWidget:
        w = QWidget()
        layout = QVBoxLayout(w)
        layout.setContentsMargins(4, 4, 4, 4)
        layout.setSpacing(6)

        layout.addWidget(QLabel("Process Slices"))
        self.slices_table = QTableWidget(0, 6)
        self.slices_table.setHorizontalHeaderLabels(["#", "Slice ID", "State", "PID", "Restarts", "Nodes"])
        self.slices_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.slices_table.verticalHeader().setVisible(False)
        self.slices_table.verticalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Fixed)
        self.slices_table.verticalHeader().setDefaultSectionSize(22)
        s_hdr = self.slices_table.horizontalHeader()
        s_hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.Interactive)
        s_hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Interactive)
        s_hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.Interactive)
        s_hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.Interactive)
        s_hdr.setSectionResizeMode(4, QHeaderView.ResizeMode.Interactive)
        s_hdr.setSectionResizeMode(5, QHeaderView.ResizeMode.Stretch)
        self.slices_table.setColumnWidth(0, 34)
        self.slices_table.setColumnWidth(1, 86)
        self.slices_table.setColumnWidth(2, 72)
        self.slices_table.setColumnWidth(3, 60)
        self.slices_table.setColumnWidth(4, 56)
        self.slices_table.itemSelectionChanged.connect(self._on_diag_slice_selected)
        layout.addWidget(self.slices_table)

        layout.addWidget(QLabel("PDC Delay Compensations"))
        self.pdc_table = QTableWidget(0, 4)
        self.pdc_table.setHorizontalHeaderLabels(["PDC Node", "Compensated Edge", "Delay", "Slice"])
        self.pdc_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.pdc_table.verticalHeader().setVisible(False)
        self.pdc_table.verticalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Fixed)
        self.pdc_table.verticalHeader().setDefaultSectionSize(22)
        pdc_hdr = self.pdc_table.horizontalHeader()
        pdc_hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.Interactive)
        pdc_hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        pdc_hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.Interactive)
        pdc_hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.Interactive)
        self.pdc_table.setColumnWidth(0, 76)
        self.pdc_table.setColumnWidth(2, 92)
        self.pdc_table.setColumnWidth(3, 46)
        layout.addWidget(self.pdc_table)

        layout.addWidget(QLabel("Cross-Slice SHM Bridges"))
        self.bridges_table = QTableWidget(0, 4)
        self.bridges_table.setHorizontalHeaderLabels(["SHM Name", "Slices", "Edge", "Latency"])
        self.bridges_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.bridges_table.verticalHeader().setVisible(False)
        self.bridges_table.verticalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Fixed)
        self.bridges_table.verticalHeader().setDefaultSectionSize(22)
        br_hdr = self.bridges_table.horizontalHeader()
        br_hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.Stretch)
        br_hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Interactive)
        br_hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.Interactive)
        br_hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.Interactive)
        self.bridges_table.setColumnWidth(1, 68)
        self.bridges_table.setColumnWidth(2, 110)
        self.bridges_table.setColumnWidth(3, 86)
        layout.addWidget(self.bridges_table)

        layout.addWidget(QLabel("Selected Slice stderr:"))
        self.diag_stderr = QPlainTextEdit()
        self.diag_stderr.setReadOnly(True)
        self.diag_stderr.setMaximumHeight(95)
        self.diag_stderr.setFont(mono_font(8.0))
        layout.addWidget(self.diag_stderr)
        return w

    # --- Public update methods ---

    def set_graph(self, graph: GraphDetailModel | None) -> None:
        prev_gid = self._graph.graph_id if self._graph else None
        new_gid = graph.graph_id if graph else None
        if new_gid != prev_gid:
            self._node_params_cache.clear()
            self._node_params_by_id.clear()
            self._param_row_map.clear()
            self._node_presets_cache.clear()
            self._rendered_param_node_id = None
            self._rendered_preset_node_id = None
        self._graph = graph
        if graph is None:
            self._selected_node = None
            self._selected_edge = None
            self._selected_slice = None
            self._rendered_param_node_id = None
            self._rendered_preset_node_id = None
            self.g_id_lbl.setText("—")
            self.g_state_lbl.setText("—")
            self.g_strat_lbl.setText("—")
            self.g_audio_lbl.setText("—")
            self.g_lat_lbl.setText("—")
            self.g_pdc_lbl.setText("—")
            self.g_shm_lbl.setText("—")
            self.slices_table.setRowCount(0)
            self.pdc_table.setRowCount(0)
            self.bridges_table.setRowCount(0)
            self.stack.setCurrentWidget(self.page_graph)
            return

        sr = graph.sample_rate
        self.g_id_lbl.setText(f"{graph.name} ({graph.graph_id})" if graph.name else graph.graph_id)
        self.g_state_lbl.setText(graph.state.upper())
        self.g_strat_lbl.setText(graph.strategy)
        self.g_audio_lbl.setText(f"{sr} Hz / {graph.block_size} smp")
        self.g_lat_lbl.setText(format_latency(graph.total_output_latency_samples, sr))
        self.g_pdc_lbl.setText(str(len(graph.pdc_nodes)))
        self.g_shm_lbl.setText(graph.audio_shm_name or "(inactive)")

        # Populate Slices table
        self.slices_table.setUpdatesEnabled(False)
        try:
            self.slices_table.setRowCount(len(graph.slices))
            for row, s in enumerate(graph.slices):
                idx_item = QTableWidgetItem(f"S{s.slice_index}")
                idx_item.setData(Qt.ItemDataRole.UserRole, s)
                self.slices_table.setItem(row, 0, idx_item)
                self.slices_table.setItem(row, 1, QTableWidgetItem(s.slice_id))
                self.slices_table.setItem(row, 2, QTableWidgetItem(s.state.upper()))
                self.slices_table.setItem(row, 3, QTableWidgetItem(str(s.pid) if s.pid > 0 else "—"))
                self.slices_table.setItem(row, 4, QTableWidgetItem(str(s.restart_count)))
                self.slices_table.setItem(row, 5, QTableWidgetItem(", ".join(s.node_ids)))
        finally:
            self.slices_table.setUpdatesEnabled(True)

        # Populate PDC table
        self.pdc_table.setUpdatesEnabled(False)
        try:
            self.pdc_table.setRowCount(len(graph.pdc_nodes))
            for row, p in enumerate(graph.pdc_nodes):
                self.pdc_table.setItem(row, 0, QTableWidgetItem(p.pdc_node_id))
                self.pdc_table.setItem(
                    row, 1, QTableWidgetItem(f"{p.source_node_id}:{p.source_port} → {p.dest_node_id}:{p.dest_port}")
                )
                self.pdc_table.setItem(row, 2, QTableWidgetItem(f"+{format_latency(p.delay_samples, sr)}"))
                self.pdc_table.setItem(row, 3, QTableWidgetItem(f"S{p.slice_index}" if p.slice_index >= 0 else "—"))
        finally:
            self.pdc_table.setUpdatesEnabled(True)

        # Populate Bridges table
        self.bridges_table.setUpdatesEnabled(False)
        try:
            self.bridges_table.setRowCount(len(graph.bridges))
            for row, b in enumerate(graph.bridges):
                self.bridges_table.setItem(row, 0, QTableWidgetItem(b.shm_name))
                self.bridges_table.setItem(row, 1, QTableWidgetItem(f"S{b.source_slice_index} → S{b.dest_slice_index}"))
                self.bridges_table.setItem(
                    row, 2, QTableWidgetItem(f"{b.source_node_id}:{b.source_port} → {b.dest_node_id}:{b.dest_port}")
                )
                self.bridges_table.setItem(row, 3, QTableWidgetItem(format_latency(b.latency_samples, sr)))
        finally:
            self.bridges_table.setUpdatesEnabled(True)

        # Refresh currently inspected item if still present
        if self._selected_node is not None and not self._selected_node.is_pdc_node:
            updated = graph.node_map().get(self._selected_node.node_id)
            if updated:
                self.inspect_node(updated)
            else:
                self.inspect_node(None)
        elif self._selected_edge is not None:
            updated_e = graph.edge_map().get(self._selected_edge.edge_id)
            if updated_e:
                self.inspect_edge(updated_e)
            else:
                self.inspect_node(None)
        elif self._selected_slice is not None:
            updated_s = next(
                (s for s in graph.slices if s.slice_id == self._selected_slice.slice_id),
                None,
            )
            if updated_s:
                self.inspect_slice(updated_s)
            else:
                self.inspect_node(None)

    def inspect_node(self, node: NodeModel | None) -> None:
        self._selected_node = node
        self._selected_edge = None
        self._selected_slice = None
        if node is None:
            self.stack.setCurrentWidget(self.page_graph)
            return

        sr = self._graph.sample_rate if self._graph else 48000
        if node.node_type == "plugin":
            self.p_id_lbl.setText(node.node_id)
            self.p_name_lbl.setText(node.display_title)
            self.p_fmt_lbl.setText(node.plugin_format.upper())
            s_txt = f"S{node.slice_index}" if node.slice_index >= 0 else "unassigned"
            if node.slice_hint:
                s_txt += f" (hint: {node.slice_hint})"
            self.p_slice_lbl.setText(s_txt)
            self.p_own_lat_lbl.setText(format_latency(node.latency_samples, sr))
            self.p_cum_lat_lbl.setText(format_latency(node.cumulative_latency_samples, sr))
            self.p_path_lbl.setText(node.plugin_path)
            self.p_uid_lbl.setText(node.plugin_uid or "—")
            is_active = bool(self._graph and self._graph.state == "active")
            self._updating_bypass_ui = True
            self._updating_delta_ui = True
            self.p_bypass_btn.setVisible(node.supports_bypass)
            self.p_bypass_btn.setChecked(node.bypassed)
            self._apply_bypass_btn_style(self.p_bypass_btn, node.bypassed)
            self.p_delta_btn.setVisible(node.supports_delta)
            is_delta = bool(node.delta and node.supports_delta and not node.bypassed)
            self.p_delta_btn.setChecked(is_delta)
            self._apply_delta_btn_style(self.p_delta_btn, is_delta)
            self._updating_delta_ui = False
            self._updating_bypass_ui = False
            self.p_open_gui_btn.setEnabled(is_active)
            self.p_close_gui_btn.setEnabled(is_active)
            self.p_save_state_btn.setEnabled(is_active)
            self.p_load_state_btn.setEnabled(is_active)
            if self._rendered_param_node_id != node.node_id:
                self._render_plugin_params()
            if self._rendered_preset_node_id != node.node_id:
                self._render_plugin_presets()
            self.stack.setCurrentWidget(self.page_plugin)
        elif node.node_type == "gain":
            self._updating_gain_ui = True
            self._updating_bypass_ui = True
            self.gn_id_lbl.setText(node.node_id)
            self.gn_lat_lbl.setText(format_latency(node.cumulative_latency_samples, sr))
            lin = max(0.0, node.gain_value)
            db = -60.0 if lin <= 1e-3 else max(-60.0, min(24.0, 20.0 * math.log10(lin)))
            self.gn_db_lbl.setText("-inf dB" if lin <= 1e-6 else f"{db:+.1f} dB")
            self.gn_slider.setValue(round(db * 10))
            self.gn_linear_spin.setValue(lin)
            self.gn_mute_cb.setChecked(node.gain_mute)
            self.gn_bypass_cb.setChecked(node.bypassed or node.gain_bypass)
            self._updating_bypass_ui = False
            self._updating_gain_ui = False
            self.stack.setCurrentWidget(self.page_gain)
        elif node.node_type == "delay" and not node.is_pdc_node and not node.node_id.startswith("__pdc_"):
            self._updating_delay_ui = True
            self._updating_bypass_ui = True
            self.dl_id_lbl.setText(node.node_id)
            self.dl_cum_lat_lbl.setText(format_latency(node.cumulative_latency_samples, sr))
            self.dl_spin.setValue(max(0, min(480000, node.delay_samples)))
            self._update_delay_ms_label(self.dl_spin.value())
            self.dl_bypass_btn.setVisible(node.supports_bypass)
            self.dl_bypass_btn.setChecked(node.bypassed)
            self._apply_bypass_btn_style(self.dl_bypass_btn, node.bypassed)
            self._updating_bypass_ui = False
            self._updating_delay_ui = False
            self.stack.setCurrentWidget(self.page_delay)
        elif node.node_type == "mixer":
            self._updating_mixer_ui = True
            self.mx_id_lbl.setText(node.node_id)
            self.mx_layout_lbl.setText(
                f"{node.channel_format} ({node.input_port_count} in → {node.output_channels}ch)"
            )
            self.mx_cum_lat_lbl.setText(format_latency(node.cumulative_latency_samples, sr))
            gains = list(node.mixer_input_gains) if node.mixer_input_gains else [1.0] * max(node.input_port_count, 2)
            self._rebuild_mixer_rows(gains)
            self._updating_mixer_ui = False
            self.stack.setCurrentWidget(self.page_mixer)
        else:
            self.gen_id_lbl.setText(node.node_id)
            self.gen_type_lbl.setText("synthetic PDC delay" if node.is_pdc_node else node.node_type)
            self.gen_layout_lbl.setText(f"{node.channel_format} ({node.input_channels}→{node.output_channels}ch)")
            self.gen_ports_lbl.setText(f"{node.input_port_count} in / {node.output_port_count} out")
            s_txt = f"S{node.slice_index}" if node.slice_index >= 0 else "—"
            if node.slice_hint:
                s_txt += f" (hint: {node.slice_hint})"
            self.gen_slice_lbl.setText(s_txt)
            self.gen_own_lat_lbl.setText(format_latency(node.latency_samples, sr))
            self.gen_cum_lat_lbl.setText(format_latency(node.cumulative_latency_samples, sr))
            extra_parts = []
            if node.node_type == "delay" or node.is_pdc_node:
                extra_parts.append(f"delay_samples = {node.delay_samples}")
            if node.mixer_input_gains:
                extra_parts.append("mixer_gains = [" + ", ".join(f"{g:.2f}" for g in node.mixer_input_gains) + "]")
            if node.shm_name:
                extra_parts.append(f"shm = {node.shm_name}")
            self.gen_extra_lbl.setText("\n".join(extra_parts) if extra_parts else "—")
            self._updating_bypass_ui = True
            self.gen_bypass_btn.setVisible(node.supports_bypass)
            self.gen_bypass_btn.setChecked(node.bypassed)
            self._apply_bypass_btn_style(self.gen_bypass_btn, node.bypassed)
            self._updating_bypass_ui = False
            self.gen_remove_btn.setEnabled(not node.is_pdc_node)
            self.stack.setCurrentWidget(self.page_generic)

    def inspect_edge(self, edge: EdgeModel) -> None:
        self._selected_node = None
        self._selected_edge = edge
        self._selected_slice = None
        sr = self._graph.sample_rate if self._graph else 48000
        self.e_id_lbl.setText(edge.edge_id)
        self.e_conn_lbl.setText(f"{edge.source_node_id}:{edge.source_port} → {edge.dest_node_id}:{edge.dest_port}")
        if edge.pdc_delay_samples > 0:
            self.e_pdc_lbl.setText(f"+{format_latency(edge.pdc_delay_samples, sr)}")
            self.e_pdc_node_lbl.setText(edge.pdc_node_id or "—")
        else:
            self.e_pdc_lbl.setText("0 smp (aligned)")
            self.e_pdc_node_lbl.setText("—")
        if edge.is_cross_slice:
            self.e_bridge_lbl.setText(edge.bridge_shm_name)
            self.e_bridge_lat_lbl.setText(format_latency(edge.bridge_latency_samples, sr))
        else:
            self.e_bridge_lbl.setText("Intra-slice (zero-copy)")
            self.e_bridge_lat_lbl.setText("—")
        self.stack.setCurrentWidget(self.page_edge)

    def inspect_slice(self, s: SliceModel) -> None:
        self._selected_node = None
        self._selected_edge = None
        self._selected_slice = s
        self.s_idx_lbl.setText(f"S{s.slice_index}")
        self.s_id_lbl.setText(s.slice_id)
        self.s_state_lbl.setText(s.state.upper())
        self.s_pid_lbl.setText(str(s.pid) if s.pid > 0 else "—")
        self.s_restarts_lbl.setText(str(s.restart_count))
        self.s_nodes_lbl.setText(", ".join(s.node_ids) or "—")
        self.s_stderr_edit.setPlainText(s.recent_stderr or "(no stderr captured)")
        is_active = bool(self._graph and self._graph.state == "active")
        self.s_restart_btn.setEnabled(is_active and s.state not in ("preview", "in_process"))
        self.stack.setCurrentWidget(self.page_slice)

    # --- Parameter & Preset caches for PluginNodes ---

    def has_cached_params(self, node_id: str) -> bool:
        return node_id in self._node_params_cache

    def has_cached_presets(self, node_id: str) -> bool:
        return node_id in self._node_presets_cache

    def set_node_parameters(self, node_id: str, params: list[dict]) -> None:
        prev = self._node_params_cache.get(node_id)
        self._node_params_cache[node_id] = params
        self._node_params_by_id[node_id] = {p["id"]: p for p in params}
        if self._selected_node and self._selected_node.node_id == node_id:
            if self._rendered_param_node_id == node_id and prev == params:
                return
            self._render_plugin_params()

    def apply_node_parameter_updates(self, node_id: str, updates: list[dict]) -> None:
        by_id = self._node_params_by_id.get(node_id)
        if not by_id:
            return
        is_selected = self._selected_node is not None and self._selected_node.node_id == node_id
        for u in updates:
            pid = u["id"]
            if pid in by_id:
                by_id[pid]["value"] = u["value"]
                by_id[pid]["display"] = u["display"]
            if is_selected:
                row = self._param_row_map.get(pid)
                if row is not None:
                    val_item = self.p_param_table.item(row, 2)
                    if val_item is not None:
                        val_item.setText(f"{u['value']:.4f}")
                    disp_item = self.p_param_table.item(row, 3)
                    if disp_item is not None:
                        disp_item.setText(u["display"])

    def set_node_presets(self, node_id: str, presets: list[dict]) -> None:
        prev = self._node_presets_cache.get(node_id)
        self._node_presets_cache[node_id] = presets
        if self._selected_node and self._selected_node.node_id == node_id:
            if self._rendered_preset_node_id == node_id and prev == presets:
                return
            self._render_plugin_presets()

    def _render_plugin_params(self) -> None:
        if not self._selected_node:
            return
        self._rendered_param_node_id = self._selected_node.node_id
        params = self._node_params_cache.get(self._selected_node.node_id, [])
        q = self.p_param_filter.text().strip().lower()
        rows = [p for p in params if not (p.get("flags", 0) & 2) and (not q or q in p["name"].lower() or q in p.get("module", "").lower())]
        self._param_row_map.clear()
        self.p_param_table.setUpdatesEnabled(False)
        try:
            self.p_param_table.setRowCount(len(rows))
            for r, p in enumerate(rows):
                self._param_row_map[p["id"]] = r
                self.p_param_table.setItem(r, 0, QTableWidgetItem(str(p["index"])))
                self.p_param_table.setItem(r, 1, QTableWidgetItem(p["name"]))
                self.p_param_table.setItem(r, 2, QTableWidgetItem(f"{p['value']:.4f}"))
                self.p_param_table.setItem(r, 3, QTableWidgetItem(p.get("display", "")))
        finally:
            self.p_param_table.setUpdatesEnabled(True)

    def _render_plugin_presets(self) -> None:
        if not self._selected_node:
            return
        self._rendered_preset_node_id = self._selected_node.node_id
        presets = self._node_presets_cache.get(self._selected_node.node_id, [])
        q = self.p_preset_filter.text().strip().lower()
        rows = [p for p in presets if not q or q in p["name"].lower() or q in p.get("category", "").lower()]
        self.p_preset_table.setUpdatesEnabled(False)
        try:
            self.p_preset_table.setRowCount(len(rows))
            for r, p in enumerate(rows):
                idx_item = QTableWidgetItem(str(p["index"]))
                idx_item.setData(Qt.ItemDataRole.UserRole, p["id"])
                self.p_preset_table.setItem(r, 0, idx_item)
                self.p_preset_table.setItem(r, 1, QTableWidgetItem(p["name"]))
                self.p_preset_table.setItem(r, 2, QTableWidgetItem(p.get("category", "")))
        finally:
            self.p_preset_table.setUpdatesEnabled(True)

    def _emit_load_selected_preset(self) -> None:
        if not self._selected_node:
            return
        row = self.p_preset_table.currentRow()
        if row < 0:
            return
        item = self.p_preset_table.item(row, 0)
        if item:
            pid = str(item.data(Qt.ItemDataRole.UserRole) or "")
            if pid:
                self.load_preset_clicked.emit(self._selected_node.node_id, pid)

    def _on_gain_slider(self, val: int) -> None:
        if self._updating_gain_ui:
            return
        self._updating_gain_ui = True
        db = val / 10.0
        lin = 0.0 if val <= -600 else 10.0 ** (db / 20.0)
        self.gn_db_lbl.setText("-inf dB" if val <= -600 else f"{db:+.1f} dB")
        self.gn_linear_spin.setValue(lin)
        self._updating_gain_ui = False
        self._emit_gain_update()

    def _on_gain_spin(self, lin: float) -> None:
        if self._updating_gain_ui:
            return
        self._updating_gain_ui = True
        db = -60.0 if lin <= 1e-3 else max(-60.0, min(24.0, 20.0 * math.log10(lin)))
        self.gn_db_lbl.setText("-inf dB" if lin <= 1e-6 else f"{db:+.1f} dB")
        self.gn_slider.setValue(round(db * 10))
        self._updating_gain_ui = False
        self._emit_gain_update()

    @staticmethod
    def _apply_bypass_btn_style(btn: QPushButton, bypassed: bool) -> None:
        if bypassed:
            btn.setText("Bypassed")
            btn.setStyleSheet(
                "QPushButton { background-color: #DC2626; color: #FFFFFF; "
                "border: 1px solid #FCA5A5; font-weight: 600; }"
                "QPushButton:hover { background-color: #EF4444; border: 1px solid #FDE68A; }"
            )
        else:
            btn.setText("Bypass (B)")
            btn.setStyleSheet("")

    @staticmethod
    def _apply_delta_btn_style(btn: QPushButton, delta: bool) -> None:
        if delta:
            btn.setText("Δ Active")
            btn.setStyleSheet(
                "QPushButton { background-color: #D97706; color: #FFFFFF; "
                "border: 1px solid #FDE68A; font-weight: 600; }"
                "QPushButton:hover { background-color: #F59E0B; border: 1px solid #FEF3C7; }"
            )
        else:
            btn.setText("Δ Delta")
            btn.setStyleSheet("")

    def set_node_bypass_ui(self, node_id: str, bypassed: bool) -> None:
        """Sync Inspector bypass controls immediately when toggled from the canvas or toolbar."""
        if self._selected_node is None or self._selected_node.node_id != node_id:
            return
        self._selected_node.bypassed = bypassed
        if bypassed:
            self._selected_node.delta = False
        if self._selected_node.node_type == "gain":
            self._selected_node.gain_bypass = bypassed
        self._updating_bypass_ui = True
        self._updating_delta_ui = True
        self._updating_gain_ui = True
        try:
            if self._selected_node.node_type == "plugin":
                self.p_bypass_btn.setChecked(bypassed)
                self._apply_bypass_btn_style(self.p_bypass_btn, bypassed)
                if bypassed:
                    self.p_delta_btn.setChecked(False)
                    self._apply_delta_btn_style(self.p_delta_btn, False)
            elif self._selected_node.node_type == "gain":
                self.gn_bypass_cb.setChecked(bypassed)
            elif (
                self._selected_node.node_type == "delay"
                and not self._selected_node.is_pdc_node
                and not self._selected_node.node_id.startswith("__pdc_")
            ):
                self.dl_bypass_btn.setChecked(bypassed)
                self._apply_bypass_btn_style(self.dl_bypass_btn, bypassed)
            else:
                self.gen_bypass_btn.setChecked(bypassed)
                self._apply_bypass_btn_style(self.gen_bypass_btn, bypassed)
        finally:
            self._updating_bypass_ui = False
            self._updating_delta_ui = False
            self._updating_gain_ui = False

    def set_node_delta_ui(self, node_id: str, delta: bool) -> None:
        """Sync Inspector Delta control immediately (and clear Bypass if mutually excluded)."""
        if self._selected_node is None or self._selected_node.node_id != node_id:
            return
        self._selected_node.delta = delta
        if delta:
            self._selected_node.bypassed = False
        self._updating_delta_ui = True
        self._updating_bypass_ui = True
        try:
            if self._selected_node.node_type == "plugin":
                self.p_delta_btn.setChecked(delta)
                self._apply_delta_btn_style(self.p_delta_btn, delta)
                if delta:
                    self.p_bypass_btn.setChecked(False)
                    self._apply_bypass_btn_style(self.p_bypass_btn, False)
        finally:
            self._updating_delta_ui = False
            self._updating_bypass_ui = False

    def _on_inspector_bypass_toggled(self, checked: bool) -> None:
        if self._updating_bypass_ui or not self._selected_node or not self._selected_node.supports_bypass:
            return
        bypassed = bool(checked)
        if self._selected_node.node_type == "plugin":
            self._apply_bypass_btn_style(self.p_bypass_btn, bypassed)
            if bypassed:
                self._updating_delta_ui = True
                self.p_delta_btn.setChecked(False)
                self._apply_delta_btn_style(self.p_delta_btn, False)
                self._updating_delta_ui = False
        elif (
            self._selected_node.node_type == "delay"
            and not self._selected_node.is_pdc_node
            and not self._selected_node.node_id.startswith("__pdc_")
        ):
            self._apply_bypass_btn_style(self.dl_bypass_btn, bypassed)
        elif self._selected_node.node_type != "gain":
            self._apply_bypass_btn_style(self.gen_bypass_btn, bypassed)
        self.node_bypass_toggled.emit(self._selected_node.node_id, bypassed)

    def _on_inspector_delta_toggled(self, checked: bool) -> None:
        if self._updating_delta_ui or not self._selected_node or not self._selected_node.supports_delta:
            return
        delta = bool(checked)
        self._apply_delta_btn_style(self.p_delta_btn, delta)
        if delta:
            self._updating_bypass_ui = True
            self.p_bypass_btn.setChecked(False)
            self._apply_bypass_btn_style(self.p_bypass_btn, False)
            self._updating_bypass_ui = False
        self.node_delta_toggled.emit(self._selected_node.node_id, delta)

    def _update_delay_ms_label(self, samples: int) -> None:
        sr = self._graph.sample_rate if self._graph else 48000
        self.dl_ms_lbl.setText(f"{samples_to_ms(samples, sr):.2f} ms")

    def _emit_delay_update(self) -> None:
        if self._updating_delay_ui or not self._selected_node or self._selected_node.node_type != "delay":
            return
        self.delay_changed.emit(self._selected_node.node_id, int(self.dl_spin.value()))

    def _clear_mixer_rows(self) -> None:
        self._mixer_rows.clear()
        while self.mx_inputs_layout.count():
            item = self.mx_inputs_layout.takeAt(0)
            w = item.widget()
            if w is not None:
                w.deleteLater()

    def _rebuild_mixer_rows(self, gains: list[float]) -> None:
        if len(self._mixer_rows) == len(gains):
            for (slider, spin, db_lbl), lin in zip(self._mixer_rows, gains, strict=True):
                lin_clamped = max(0.0, float(lin))
                db = -60.0 if lin_clamped <= 1e-3 else max(-60.0, min(12.0, 20.0 * math.log10(lin_clamped)))
                slider.setValue(round(db * 10))
                spin.setValue(lin_clamped)
                db_lbl.setText("-inf" if lin_clamped <= 1e-6 else f"{db:+.1f} dB")
            return

        self._clear_mixer_rows()
        for idx, lin in enumerate(gains):
            row_w = QWidget()
            row_l = QHBoxLayout(row_w)
            row_l.setContentsMargins(0, 0, 0, 0)
            row_l.setSpacing(6)

            in_lbl = QLabel(f"In {idx}")
            in_lbl.setFont(mono_font(8.5))
            in_lbl.setFixedWidth(34)

            slider = QSlider(Qt.Orientation.Horizontal)
            slider.setRange(-600, 120)  # -60.0 dB to +12.0 dB

            spin = QDoubleSpinBox()
            spin.setRange(0.0, 4.0)
            spin.setDecimals(3)
            spin.setSingleStep(0.05)
            spin.setFixedWidth(72)

            db_lbl = QLabel("0.0 dB")
            db_lbl.setFont(mono_font(8.0))
            db_lbl.setFixedWidth(54)

            lin_clamped = max(0.0, float(lin))
            db = -60.0 if lin_clamped <= 1e-3 else max(-60.0, min(12.0, 20.0 * math.log10(lin_clamped)))
            slider.setValue(round(db * 10))
            spin.setValue(lin_clamped)
            db_lbl.setText("-inf" if lin_clamped <= 1e-6 else f"{db:+.1f} dB")

            slider.valueChanged.connect(lambda val, i=idx: self._on_mixer_slider(i, val))
            spin.valueChanged.connect(lambda val, i=idx: self._on_mixer_spin(i, val))

            row_l.addWidget(in_lbl)
            row_l.addWidget(slider, stretch=1)
            row_l.addWidget(spin)
            row_l.addWidget(db_lbl)
            self.mx_inputs_layout.addWidget(row_w)
            self._mixer_rows.append((slider, spin, db_lbl))

    def _on_mixer_slider(self, idx: int, val: int) -> None:
        if self._updating_mixer_ui or not (0 <= idx < len(self._mixer_rows)):
            return
        self._updating_mixer_ui = True
        _, spin, db_lbl = self._mixer_rows[idx]
        db = val / 10.0
        lin = 0.0 if val <= -600 else 10.0 ** (db / 20.0)
        db_lbl.setText("-inf" if val <= -600 else f"{db:+.1f} dB")
        spin.setValue(lin)
        self._updating_mixer_ui = False
        self._emit_mixer_update()

    def _on_mixer_spin(self, idx: int, lin: float) -> None:
        if self._updating_mixer_ui or not (0 <= idx < len(self._mixer_rows)):
            return
        self._updating_mixer_ui = True
        slider, _, db_lbl = self._mixer_rows[idx]
        db = -60.0 if lin <= 1e-3 else max(-60.0, min(12.0, 20.0 * math.log10(lin)))
        db_lbl.setText("-inf" if lin <= 1e-6 else f"{db:+.1f} dB")
        slider.setValue(round(db * 10))
        self._updating_mixer_ui = False
        self._emit_mixer_update()

    def _reset_mixer_unity(self) -> None:
        if not self._mixer_rows:
            return
        self._updating_mixer_ui = True
        for slider, spin, db_lbl in self._mixer_rows:
            slider.setValue(0)
            spin.setValue(1.0)
            db_lbl.setText("+0.0 dB")
        self._updating_mixer_ui = False
        self._emit_mixer_update()

    def _emit_mixer_update(self) -> None:
        if self._updating_mixer_ui or not self._selected_node or self._selected_node.node_type != "mixer":
            return
        gains = [float(spin.value()) for _, spin, _ in self._mixer_rows]
        self.mixer_gains_changed.emit(self._selected_node.node_id, gains)

    def _emit_gain_update(self) -> None:
        if self._updating_gain_ui or not self._selected_node or self._selected_node.node_type != "gain":
            return
        self.gain_changed.emit(
            self._selected_node.node_id,
            float(self.gn_linear_spin.value()),
            self.gn_mute_cb.isChecked(),
            self.gn_bypass_cb.isChecked(),
        )

    def _on_diag_slice_selected(self) -> None:
        row = self.slices_table.currentRow()
        if row < 0:
            return
        item = self.slices_table.item(row, 0)
        if item:
            s: SliceModel = item.data(Qt.ItemDataRole.UserRole)
            self.diag_stderr.setPlainText(s.recent_stderr or "(no stderr captured)")
