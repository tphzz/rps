"""Single-Plugin Host tab — full feature parity with `rps_client pluginhost`."""

from __future__ import annotations

import logging
import threading

import grpc
from PySide6.QtCore import QObject, Qt, Signal
from PySide6.QtWidgets import (
    QCheckBox,
    QComboBox,
    QFileDialog,
    QGroupBox,
    QHBoxLayout,
    QHeaderView,
    QLabel,
    QLineEdit,
    QPushButton,
    QSpinBox,
    QSplitter,
    QTableWidget,
    QTableWidgetItem,
    QVBoxLayout,
    QWidget,
)

from rps_client.rps_audio import AudioRing
from rps_client_gui.backend import RpsBackend, allow_foreground_window
from rps_client_gui.models import (
    PLUGIN_CATEGORY_FILTERS,
    PLUGIN_LATENCY_FILTERS,
    PluginEntry,
    format_latency,
    format_plugin_latency,
    format_plugin_version,
    plugin_matches_category,
    plugin_matches_latency,
)
from rps_client_gui.theme import mono_font
from rps_client_gui.widgets.audio_bar import AudioHarnessWidget
from rps_client_gui.widgets.vendor_filter_combo import VendorFilterCombo

logger = logging.getLogger(__name__)


class _HostStreamSignals(QObject):
    gui_opened = Signal(str, int, int)
    gui_closed = Signal(str)
    gui_error = Signal(str, str)
    param_list = Signal(list)
    param_updates = Signal(list)
    preset_list = Signal(list)
    preset_loaded = Signal(str)
    audio_ready = Signal(str, int, int, int, int, int)  # shm, sr, bs, ch, rings, lat
    audio_device_started = Signal(str, str, int, int)
    stream_ended = Signal(str)


class PluginHostTab(QWidget):
    """Single-plugin headless/GUI session host with SHM & gRPC audio, state, params, and presets."""

    plugin_gui_opened = Signal()

    def __init__(self, backend: RpsBackend, parent: QWidget | None = None):
        super().__init__(parent)
        self.backend = backend
        self._plugins: list[PluginEntry] = []
        self._active_plugin_path: str = ""
        self._active_plugin_uid: str = ""
        self._active_plugin_name: str = ""
        self._gui_open = False
        self._gui_always_on_top = False
        self._session_active = False
        self._audio_ring: AudioRing | None = None
        self._session_sr = backend.config.sample_rate
        self._session_bs = backend.config.block_size
        self._session_ch = backend.config.channels
        self._params: list[dict] = []
        self._param_row_map: dict[str, int] = {}
        self._presets: list[dict] = []
        self._restart_after_close = False
        self._pending_restore_state: bytes | None = None
        self._pending_restart_gui = False

        self._signals = _HostStreamSignals(self)
        self._signals.gui_opened.connect(self._on_gui_opened)
        self._signals.gui_closed.connect(self._on_gui_closed)
        self._signals.gui_error.connect(self._on_gui_error)
        self._signals.param_list.connect(self._on_param_list)
        self._signals.param_updates.connect(self._on_param_updates)
        self._signals.preset_list.connect(self._on_preset_list)
        self._signals.preset_loaded.connect(self._on_preset_loaded)
        self._signals.audio_ready.connect(self._on_audio_ready)
        self._signals.audio_device_started.connect(self._on_audio_device_started)
        self._signals.stream_ended.connect(self._on_stream_ended)

        self._build_ui()
        backend.plugins_updated.connect(self._on_plugins_updated)
        backend.audio_devices_updated.connect(self.audio_bar.set_audio_devices)

    def _build_ui(self) -> None:
        root = QVBoxLayout(self)
        root.setContentsMargins(8, 8, 8, 8)
        root.setSpacing(6)

        # --- Top plugin selector & session config ---
        sel_group = QGroupBox("Single-Plugin Session")
        sel_v = QVBoxLayout(sel_group)

        row1 = QHBoxLayout()
        row1.addWidget(QLabel("Format:"))
        self.fmt_combo = QComboBox()
        self.fmt_combo.addItems(["All", "vst3", "clap"])
        self.fmt_combo.currentTextChanged.connect(self._populate_plugin_combo)
        row1.addWidget(self.fmt_combo)

        self.cat_combo = QComboBox()
        for key, label in PLUGIN_CATEGORY_FILTERS:
            self.cat_combo.addItem(label, key)
        self.cat_combo.currentIndexChanged.connect(self._populate_plugin_combo)
        row1.addWidget(self.cat_combo)

        self.vendor_combo = VendorFilterCombo(min_contents_length=12)
        self.vendor_combo.vendorChanged.connect(self._populate_plugin_combo)
        row1.addWidget(self.vendor_combo)

        self.latency_combo = QComboBox()
        for key, label in PLUGIN_LATENCY_FILTERS:
            self.latency_combo.addItem(label, key)
        self.latency_combo.currentIndexChanged.connect(self._populate_plugin_combo)
        row1.addWidget(self.latency_combo)

        self.search_edit = QLineEdit()
        self.search_edit.setPlaceholderText("Filter plugin / version…")
        self.search_edit.setMaximumWidth(180)
        self.search_edit.textChanged.connect(self._populate_plugin_combo)
        row1.addWidget(self.search_edit)

        self.plugin_combo = QComboBox()
        self.plugin_combo.setMinimumWidth(300)
        row1.addWidget(self.plugin_combo, stretch=1)

        self.enable_audio_cb = QCheckBox("Audio")
        self.enable_audio_cb.setChecked(True)
        row1.addWidget(self.enable_audio_cb)

        row1.addWidget(QLabel("SR:"))
        self.sr_combo = QComboBox()
        self.sr_combo.setEditable(True)
        self.sr_combo.setMinimumWidth(82)
        for sr_opt in (44100, 48000, 88200, 96000, 192000):
            self.sr_combo.addItem(str(sr_opt))
        self.sr_combo.setCurrentText(str(self.backend.config.sample_rate))
        self.sr_combo.currentTextChanged.connect(lambda _: self._on_audio_cfg_changed())
        row1.addWidget(self.sr_combo)

        row1.addWidget(QLabel("BS:"))
        self.bs_combo = QComboBox()
        self.bs_combo.setEditable(True)
        self.bs_combo.setMinimumWidth(68)
        for bs_opt in (32, 64, 128, 256, 512, 1024, 2048):
            self.bs_combo.addItem(str(bs_opt))
        self.bs_combo.setCurrentText(str(self.backend.config.block_size))
        row1.addWidget(self.bs_combo)

        row1.addWidget(QLabel("Ch:"))
        self.ch_spin = QSpinBox()
        self.ch_spin.setRange(1, 16)
        self.ch_spin.setValue(self.backend.config.channels)
        self.ch_spin.valueChanged.connect(lambda _: self._on_audio_cfg_changed())
        row1.addWidget(self.ch_spin)
        sel_v.addLayout(row1)

        row2 = QHBoxLayout()
        self.load_btn = QPushButton("Load Headless Session")
        self.load_btn.setProperty("accent", "primary")
        self.load_btn.clicked.connect(self._start_session)
        row2.addWidget(self.load_btn)

        self.reconfig_btn = QPushButton("Apply SR/BS/Ch")
        self.reconfig_btn.setToolTip(
            "Restart running plugin session with new sample rate / block size / channels (preserves plugin state)"
        )
        self.reconfig_btn.setEnabled(False)
        self.reconfig_btn.clicked.connect(self._reconfigure_session)
        row2.addWidget(self.reconfig_btn)

        self.show_gui_btn = QPushButton("Show Native GUI")
        self.show_gui_btn.setProperty("accent", "success")
        self.show_gui_btn.setEnabled(False)
        self.show_gui_btn.clicked.connect(self._show_gui)
        row2.addWidget(self.show_gui_btn)

        self.hide_gui_btn = QPushButton("Hide GUI")
        self.hide_gui_btn.setEnabled(False)
        self.hide_gui_btn.clicked.connect(self._hide_gui)
        row2.addWidget(self.hide_gui_btn)

        self.end_btn = QPushButton("End Session")
        self.end_btn.setProperty("accent", "danger")
        self.end_btn.setEnabled(False)
        self.end_btn.clicked.connect(self._end_session)
        row2.addWidget(self.end_btn)

        row2.addStretch()

        self.save_state_btn = QPushButton("Save State…")
        self.save_state_btn.setEnabled(False)
        self.save_state_btn.clicked.connect(self._save_state)
        row2.addWidget(self.save_state_btn)

        self.load_state_btn = QPushButton("Load State…")
        self.load_state_btn.setEnabled(False)
        self.load_state_btn.clicked.connect(self._load_state)
        row2.addWidget(self.load_state_btn)
        sel_v.addLayout(row2)

        # Telemetry readout strip
        self.info_banner = QLabel("No active plugin session.")
        self.info_banner.setFont(mono_font(8.8))
        self.info_banner.setStyleSheet(
            "padding: 4px 10px; background: #202530; border: 1px solid #343A46; "
            "border-radius: 4px; color: #93C5FD;"
        )
        sel_v.addWidget(self.info_banner)
        root.addWidget(sel_group)

        # --- Middle splitter: Parameters (left) | Presets (right) ---
        split = QSplitter(Qt.Orientation.Horizontal)

        p_box = QGroupBox("Parameters (Live)")
        p_layout = QVBoxLayout(p_box)
        self.param_filter = QLineEdit()
        self.param_filter.setPlaceholderText("Filter parameters by name or module…")
        self.param_filter.textChanged.connect(self._render_params)
        p_layout.addWidget(self.param_filter)

        self.param_table = QTableWidget(0, 6)
        self.param_table.setHorizontalHeaderLabels(["#", "Name", "Value", "Display", "Range", "Module"])
        self.param_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.param_table.setAlternatingRowColors(True)
        self.param_table.verticalHeader().setVisible(False)
        self.param_table.verticalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Fixed)
        self.param_table.verticalHeader().setDefaultSectionSize(22)
        hdr = self.param_table.horizontalHeader()
        hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(4, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(5, QHeaderView.ResizeMode.Interactive)
        self.param_table.setColumnWidth(0, 48)
        self.param_table.setColumnWidth(2, 76)
        self.param_table.setColumnWidth(3, 110)
        self.param_table.setColumnWidth(4, 110)
        self.param_table.setColumnWidth(5, 110)
        p_layout.addWidget(self.param_table)
        split.addWidget(p_box)

        pr_box = QGroupBox("Presets")
        pr_layout = QVBoxLayout(pr_box)
        self.preset_filter = QLineEdit()
        self.preset_filter.setPlaceholderText("Filter presets…")
        self.preset_filter.textChanged.connect(self._render_presets)
        pr_layout.addWidget(self.preset_filter)

        self.preset_table = QTableWidget(0, 4)
        self.preset_table.setHorizontalHeaderLabels(["#", "Name", "Category", "Creator"])
        self.preset_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.preset_table.setSelectionBehavior(QTableWidget.SelectionBehavior.SelectRows)
        self.preset_table.setAlternatingRowColors(True)
        self.preset_table.verticalHeader().setVisible(False)
        self.preset_table.verticalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Fixed)
        self.preset_table.verticalHeader().setDefaultSectionSize(22)
        pr_hdr = self.preset_table.horizontalHeader()
        pr_hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.Interactive)
        pr_hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        pr_hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.Interactive)
        pr_hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.Interactive)
        self.preset_table.setColumnWidth(0, 44)
        self.preset_table.setColumnWidth(2, 110)
        self.preset_table.setColumnWidth(3, 100)
        self.preset_table.itemDoubleClicked.connect(lambda _: self._load_selected_preset())
        pr_layout.addWidget(self.preset_table)

        self.load_preset_btn = QPushButton("Load Selected Preset")
        self.load_preset_btn.setProperty("accent", "primary")
        self.load_preset_btn.setEnabled(False)
        self.load_preset_btn.clicked.connect(self._load_selected_preset)
        pr_layout.addWidget(self.load_preset_btn)
        split.addWidget(pr_box)

        split.setSizes([640, 400])
        root.addWidget(split, stretch=1)

        # --- Bottom Audio Harness (SHM + gRPC parity) ---
        self.audio_bar = AudioHarnessWidget(
            allow_shm=True,
            show_impulse_btn=False,
            default_device=self.backend.config.audio_device,
            parent=self,
        )
        self.audio_bar.set_target_provider(self._audio_target)
        self.audio_bar.set_config_provider(self._audio_config)
        self.audio_bar.log_signal.connect(self.backend.log_message.emit)
        root.addWidget(self.audio_bar)

    def shutdown_cleanup(self) -> None:
        self.audio_bar.stop()
        self._close_audio_ring()
        if self._session_active and self._active_plugin_path and self.backend.client:
            try:
                self.backend.client.close_plugin_session(
                    self._active_plugin_path, plugin_uid=self._active_plugin_uid
                )
            except (grpc.RpcError, OSError, RuntimeError) as exc:
                logger.debug("Ignored close_plugin_session error during cleanup: %s", exc)
        self._session_active = False
        self._gui_open = False
        self._gui_always_on_top = False
        self._active_plugin_uid = ""

    def open_plugin_gui_targets(self) -> tuple[set[int], set[str]]:
        """Return (worker_pids, window_titles) when the single-plugin native GUI is open."""
        if self._session_active and self._gui_open and self._active_plugin_name:
            return set(), {self._active_plugin_name}
        return set(), set()

    def set_open_guis_always_on_top(
        self, always_on_top: bool, *, synchronous: bool = False
    ) -> int:
        """Toggle OS always-on-top for the single-plugin GUI via gRPC (macOS/Linux path)."""
        if not (
            self._session_active
            and self._gui_open
            and self._active_plugin_path
            and self.backend.client
        ):
            return 0
        if self._gui_always_on_top == always_on_top:
            return 0
        self._gui_always_on_top = always_on_top
        path = self._active_plugin_path
        uid = self._active_plugin_uid
        client = self.backend.client

        if synchronous:
            try:
                client.set_plugin_gui_always_on_top(path, always_on_top, plugin_uid=uid)
            except (grpc.RpcError, OSError, RuntimeError) as exc:
                logger.debug("Ignored set_plugin_gui_always_on_top error: %s", exc)
        else:
            self.backend.run_async(
                lambda: client.set_plugin_gui_always_on_top(path, always_on_top, plugin_uid=uid),
                on_error=lambda _msg: None,
            )
        return 1

    def load_plugin_from_catalog(self, plugin: PluginEntry) -> None:
        self.fmt_combo.setCurrentText("All")
        self.cat_combo.setCurrentIndex(0)
        self.vendor_combo.reset()
        self.latency_combo.setCurrentIndex(0)
        self.search_edit.clear()
        matched_idx = -1
        fallback_idx = -1
        for i in range(self.plugin_combo.count()):
            p: PluginEntry = self.plugin_combo.itemData(i)
            if not p:
                continue
            if p.identity_key == plugin.identity_key:
                matched_idx = i
                break
            if fallback_idx < 0 and p.path == plugin.path:
                fallback_idx = i
        if matched_idx >= 0:
            self.plugin_combo.setCurrentIndex(matched_idx)
        elif fallback_idx >= 0:
            self.plugin_combo.setCurrentIndex(fallback_idx)
        if not self._session_active:
            self._start_session()

    def _on_audio_cfg_changed(self) -> None:
        if hasattr(self, "audio_bar"):
            self.audio_bar.refresh_format_info()

    def _parsed_sr_bs_ch(self) -> tuple[int, int, int]:
        try:
            sr = max(8000, int(self.sr_combo.currentText().strip()))
        except ValueError:
            sr = self._session_sr
        try:
            bs = max(16, int(self.bs_combo.currentText().strip()))
        except ValueError:
            bs = self._session_bs
        return sr, bs, self.ch_spin.value()

    def _audio_config(self) -> tuple[int, int]:
        if self._session_active:
            return self._session_sr, self._session_ch
        sr, _, ch = self._parsed_sr_bs_ch()
        return sr, ch

    def _audio_target(self) -> dict | None:
        if not self._session_active or not self.backend.client or not self._active_plugin_path:
            return None
        return {
            "mode": "plugin",
            "client": self.backend.client,
            "plugin_path": self._active_plugin_path,
            "plugin_uid": self._active_plugin_uid,
            "audio_ring": self._audio_ring,
            "sample_rate": self._session_sr,
            "block_size": self._session_bs,
            "num_channels": self._session_ch,
        }

    def _on_plugins_updated(self, plugins: list[PluginEntry]) -> None:
        self._plugins = [p for p in plugins if p.format.lower() in ("vst3", "clap")]
        self.vendor_combo.populate_vendors(self._plugins)
        self._populate_plugin_combo()

    def _populate_plugin_combo(self) -> None:
        q = self.search_edit.text().strip().lower()
        fmt_f = self.fmt_combo.currentText()
        cat_f = str(self.cat_combo.currentData() or "all")
        lat_f = str(self.latency_combo.currentData() or "all")
        cur_p: PluginEntry | None = self.plugin_combo.currentData()
        cur_key = cur_p.identity_key if cur_p else None

        self.plugin_combo.clear()
        sel_idx = 0
        for p in self._plugins:
            if fmt_f != "All" and p.format.lower() != fmt_f.lower():
                continue
            if not plugin_matches_category(p.category, cat_f):
                continue
            if not self.vendor_combo.matches(p.vendor):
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
            ver = format_plugin_version(p.version)
            ver_part = f" {ver}" if ver else ""
            lat_part = (
                f" [{format_plugin_latency(p.latency_samples, p.latency_sample_rate, compact=True)}]"
                if p.latency_samples >= 0
                else ""
            )
            self.plugin_combo.addItem(f"[{p.format.upper()}] {p.name}{ver_part} ({p.vendor}){lat_part}", p)
            if cur_key is not None and p.identity_key == cur_key:
                sel_idx = self.plugin_combo.count() - 1
        if self.plugin_combo.count() > 0:
            self.plugin_combo.setCurrentIndex(sel_idx)

    def _close_audio_ring(self) -> None:
        if self._audio_ring is not None:
            try:
                self._audio_ring.close()
            except (OSError, RuntimeError) as exc:
                logger.debug("Ignored AudioRing.close() error: %s", exc)
            self._audio_ring = None

    def _start_session(self) -> None:
        if self._session_active or not self.backend.client:
            return
        plugin: PluginEntry | None = self.plugin_combo.currentData()
        if not plugin:
            self.backend.log_message.emit("warn", "No plugin selected.")
            return

        client = self.backend.client
        enable_audio = self.enable_audio_cb.isChecked()
        sr, bs, ch = self._parsed_sr_bs_ch()
        device = self.audio_bar.selected_audio_device()

        self._active_plugin_path = plugin.path
        self._active_plugin_uid = plugin.uid
        self._active_plugin_name = plugin.name
        self._session_sr = sr
        self._session_bs = bs
        self._session_ch = ch
        self._session_active = True
        self._gui_open = False
        self._params.clear()
        self._presets.clear()
        self._render_params()
        self._render_presets()
        self._update_controls()
        self.info_banner.setText(f"Loading headless session: {plugin.name} ({plugin.format.upper()})…")
        self.backend.log_message.emit("info", f"Starting single-plugin session: {plugin.name}")

        def _worker() -> None:
            err = ""
            try:
                if enable_audio:
                    stream = client.open_plugin_gui_with_audio(
                        plugin.path,
                        plugin.format,
                        sample_rate=sr,
                        block_size=bs,
                        num_channels=ch,
                        audio_device=device,
                        plugin_uid=plugin.uid,
                    )
                else:
                    stream = client.open_plugin_gui(
                        plugin.path, plugin.format, plugin_uid=plugin.uid
                    )

                for evt in stream:
                    which = evt.WhichOneof("event")
                    if which == "gui_opened":
                        g = evt.gui_opened
                        self._signals.gui_opened.emit(g.plugin_name, int(g.width), int(g.height))
                    elif which == "gui_closed":
                        self._signals.gui_closed.emit(evt.gui_closed.reason)
                    elif which == "gui_error":
                        self._signals.gui_error.emit(evt.gui_error.error, evt.gui_error.details)
                    elif which == "parameter_list":
                        plist = [
                            {
                                "id": p.id,
                                "index": int(p.index),
                                "name": p.name,
                                "module": p.module,
                                "min": float(p.min_value),
                                "max": float(p.max_value),
                                "value": float(p.current_value),
                                "display": p.display_text,
                                "flags": int(p.flags),
                            }
                            for p in evt.parameter_list.parameters
                        ]
                        self._signals.param_list.emit(plist)
                    elif which == "parameter_updates":
                        ul = [
                            {"id": u.param_id, "value": float(u.value), "display": u.display_text}
                            for u in evt.parameter_updates.updates
                        ]
                        self._signals.param_updates.emit(ul)
                    elif which == "preset_list":
                        prl = [
                            {
                                "id": p.id,
                                "index": int(p.index),
                                "name": p.name,
                                "category": p.category,
                                "creator": p.creator,
                            }
                            for p in evt.preset_list.presets
                        ]
                        self._signals.preset_list.emit(prl)
                    elif which == "preset_loaded":
                        self._signals.preset_loaded.emit(
                            evt.preset_loaded.preset_name or evt.preset_loaded.preset_id
                        )
                    elif which == "audio_ready":
                        ar = evt.audio_ready
                        self._signals.audio_ready.emit(
                            ar.shm_name,
                            int(ar.sample_rate),
                            int(ar.block_size),
                            int(ar.num_channels),
                            int(ar.ring_blocks),
                            int(ar.latency_samples),
                        )
                    elif which == "audio_device_started":
                        ad = evt.audio_device_started
                        self._signals.audio_device_started.emit(
                            ad.backend,
                            ad.device_name,
                            int(ad.actual_sample_rate),
                            int(ad.actual_block_size),
                        )
            except Exception as exc:  # noqa: BLE001
                err = str(exc)
            self._signals.stream_ended.emit(err)

        threading.Thread(target=_worker, daemon=True).start()

    def _update_controls(self) -> None:
        self.load_btn.setEnabled(not self._session_active)
        self.reconfig_btn.setEnabled(self._session_active)
        self.show_gui_btn.setEnabled(self._session_active and not self._gui_open)
        self.hide_gui_btn.setEnabled(self._session_active and self._gui_open)
        self.end_btn.setEnabled(self._session_active)
        self.save_state_btn.setEnabled(self._session_active)
        self.load_state_btn.setEnabled(self._session_active)
        self.load_preset_btn.setEnabled(self._session_active and bool(self._presets))

    def _reconfigure_session(self) -> None:
        if not self._session_active or not self.backend.client or not self._active_plugin_path:
            return
        sr, bs, ch = self._parsed_sr_bs_ch()
        if sr == self._session_sr and bs == self._session_bs and ch == self._session_ch:
            self.audio_bar.refresh_format_info()
            return
        self.audio_bar.stop()
        self._close_audio_ring()
        path = self._active_plugin_path
        uid = self._active_plugin_uid
        self._pending_restart_gui = self._gui_open
        self._restart_after_close = True
        self.backend.log_message.emit(
            "info", f"Reconfiguring '{self._active_plugin_name}' to {sr} Hz / {bs} smp / {ch}ch…"
        )

        def _work() -> None:
            assert self.backend.client is not None
            blob: bytes | None = None
            try:
                st = self.backend.client.get_plugin_state(path, plugin_uid=uid)
                if st.success and st.state_data:
                    blob = bytes(st.state_data)
            except (grpc.RpcError, OSError, RuntimeError) as exc:
                logger.debug("Could not snapshot plugin state before reconfigure: %s", exc)
            self._pending_restore_state = blob
            self.backend.client.close_plugin_session(path, plugin_uid=uid)

        self.backend.run_async(_work)

    def _show_gui(self) -> None:
        if not self.backend.client or not self._active_plugin_path:
            return
        allow_foreground_window()
        path = self._active_plugin_path
        uid = self._active_plugin_uid
        self.backend.run_async(
            lambda: self.backend.client.show_plugin_gui(path, plugin_uid=uid)  # type: ignore[union-attr]
        )

    def _hide_gui(self) -> None:
        if not self.backend.client or not self._active_plugin_path:
            return
        path = self._active_plugin_path
        uid = self._active_plugin_uid
        self.backend.run_async(
            lambda: self.backend.client.close_plugin_gui(path, plugin_uid=uid)  # type: ignore[union-attr]
        )

    def _end_session(self) -> None:
        self.audio_bar.stop()
        self._close_audio_ring()
        if not self.backend.client or not self._active_plugin_path:
            return
        path = self._active_plugin_path
        uid = self._active_plugin_uid
        self.backend.run_async(
            lambda: self.backend.client.close_plugin_session(path, plugin_uid=uid)  # type: ignore[union-attr]
        )

    def _save_state(self) -> None:
        if not self.backend.client or not self._active_plugin_path:
            return
        path, _ = QFileDialog.getSaveFileName(
            self, "Save Plugin State", f"{self._active_plugin_name}.state", "State Files (*.state *.bin);;All Files (*)"
        )
        if not path:
            return
        plugin_path = self._active_plugin_path
        plugin_uid = self._active_plugin_uid

        def _work():
            assert self.backend.client is not None
            return self.backend.client.get_plugin_state(plugin_path, plugin_uid=plugin_uid)

        def _done(resp) -> None:
            if resp.success:
                with open(path, "wb") as f:
                    f.write(resp.state_data)
                self.backend.log_message.emit("ok", f"Saved {len(resp.state_data)}B state → {path}")
            else:
                self.backend.log_message.emit("err", f"GetPluginState failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _load_state(self) -> None:
        if not self.backend.client or not self._active_plugin_path:
            return
        path, _ = QFileDialog.getOpenFileName(
            self, "Load Plugin State", "", "State Files (*.state *.bin);;All Files (*)"
        )
        if not path:
            return
        with open(path, "rb") as f:
            blob = f.read()
        plugin_path = self._active_plugin_path
        plugin_uid = self._active_plugin_uid

        def _work():
            assert self.backend.client is not None
            return self.backend.client.set_plugin_state(plugin_path, blob, plugin_uid=plugin_uid)

        def _done(resp) -> None:
            if resp.success:
                self.backend.log_message.emit("ok", f"Restored {len(blob)}B state from {path}")
            else:
                self.backend.log_message.emit("err", f"SetPluginState failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _load_selected_preset(self) -> None:
        if not self.backend.client or not self._active_plugin_path:
            return
        row = self.preset_table.currentRow()
        if row < 0:
            return
        item = self.preset_table.item(row, 0)
        if not item:
            return
        preset_id = str(item.data(Qt.ItemDataRole.UserRole) or "")
        if not preset_id:
            return
        plugin_path = self._active_plugin_path
        plugin_uid = self._active_plugin_uid

        def _work():
            assert self.backend.client is not None
            return self.backend.client.load_preset(plugin_path, preset_id, plugin_uid=plugin_uid)

        def _done(resp) -> None:
            if resp.success:
                self.backend.log_message.emit("ok", f"Preset '{preset_id}' loaded")
            else:
                self.backend.log_message.emit("err", f"LoadPreset failed: {resp.error}")

        self.backend.run_async(_work, _done)

    # --- Stream event handlers ---

    def _on_gui_opened(self, name: str, w: int, h: int) -> None:
        self._active_plugin_name = name or self._active_plugin_name
        if w == 0 and h == 0:
            self._gui_open = False
            self.info_banner.setText(f"Loaded headless: {self._active_plugin_name}")
            self.backend.log_message.emit("ok", f"Plugin loaded headlessly: {self._active_plugin_name}")
            if self._pending_restore_state and self.backend.client and self._active_plugin_path:
                blob = self._pending_restore_state
                self._pending_restore_state = None
                pp = self._active_plugin_path
                puid = self._active_plugin_uid
                self.backend.run_async(
                    lambda: self.backend.client.set_plugin_state(pp, blob, plugin_uid=puid),  # type: ignore[union-attr]
                    on_done=lambda r: self.backend.log_message.emit(
                        "ok" if r.success else "warn",
                        f"Restored {len(blob)}B plugin state after reconfigure"
                        if r.success
                        else f"State restore after reconfigure failed: {r.error}",
                    ),
                )
            if self._pending_restart_gui:
                self._pending_restart_gui = False
                self._show_gui()
        else:
            self._gui_open = True
            self._gui_always_on_top = False
            self.backend.log_message.emit("ok", f"Native GUI opened: {self._active_plugin_name} ({w}x{h})")
            self.plugin_gui_opened.emit()
        self._update_controls()

    def _on_gui_closed(self, reason: str) -> None:
        self._gui_open = False
        self._gui_always_on_top = False
        if reason in ("session_ended", "crash"):
            self._session_active = False
            self.audio_bar.stop()
            self._close_audio_ring()
            self.info_banner.setText(f"Session ended ({reason})")
            self.backend.log_message.emit("warn", f"Single-plugin session ended: {reason}")
        else:
            self.backend.log_message.emit("info", f"Plugin GUI window closed ({reason}); session still alive.")
        self._update_controls()

    def _on_gui_error(self, err: str, details: str) -> None:
        self.backend.log_message.emit("err", f"Plugin host error: {err} — {details}")

    def _on_audio_ready(self, shm: str, sr: int, bs: int, ch: int, rings: int, lat: int) -> None:
        self._session_sr = sr
        self._session_bs = bs
        self._session_ch = ch
        self._close_audio_ring()
        try:
            self._audio_ring = AudioRing(shm)
        except (OSError, RuntimeError, ValueError) as exc:
            self.backend.log_message.emit("warn", f"Could not mmap SHM '{shm}' (gRPC still available): {exc}")
        lat_str = format_latency(lat, sr)
        self.info_banner.setText(
            f"{self._active_plugin_name}  |  Latency: {lat_str}  |  "
            f"SHM: {shm} ({sr}Hz, bs={bs}, {ch}ch, {rings} rings)"
        )
        self.audio_bar.refresh_format_info()
        active_uid = self._active_plugin_uid.lower()
        for p in self._plugins:
            if (
                p.path == self._active_plugin_path
                and (not active_uid or p.uid.lower() == active_uid)
                and (p.latency_samples != lat or p.latency_sample_rate != sr)
            ):
                p.latency_samples = lat
                p.latency_sample_rate = sr
                self.backend.refresh_plugins()
                break

    def _on_audio_device_started(self, backend_name: str, dev_name: str, sr: int, bs: int) -> None:
        self.backend.log_message.emit(
            "ok", f"Audio device started: [{backend_name}] {dev_name} ({sr}Hz, bs={bs})"
        )

    def _on_param_list(self, plist: list[dict]) -> None:
        self._params = plist
        self._render_params()

    def _on_param_updates(self, updates: list[dict]) -> None:
        by_id = {p["id"]: p for p in self._params}
        for u in updates:
            pid = u["id"]
            if pid in by_id:
                by_id[pid]["value"] = u["value"]
                by_id[pid]["display"] = u["display"]
            row = self._param_row_map.get(pid)
            if row is not None:
                val_item = self.param_table.item(row, 2)
                if val_item is not None:
                    val_item.setText(f"{u['value']:.4f}")
                disp_item = self.param_table.item(row, 3)
                if disp_item is not None:
                    disp_item.setText(u["display"])

    def _on_preset_list(self, prl: list[dict]) -> None:
        self._presets = prl
        self._render_presets()
        self._update_controls()

    def _on_preset_loaded(self, name: str) -> None:
        self.backend.log_message.emit("ok", f"Preset loaded: {name}")

    def _on_stream_ended(self, err: str) -> None:
        self._session_active = False
        self._gui_open = False
        self._gui_always_on_top = False
        self.audio_bar.stop()
        self._close_audio_ring()
        self._update_controls()
        self.audio_bar.refresh_format_info()
        if self._restart_after_close:
            self._restart_after_close = False
            self._start_session()
            return
        if err:
            self.backend.log_message.emit("warn", f"Plugin session stream closed: {err}")

    def _render_params(self) -> None:
        q = self.param_filter.text().strip().lower()
        rows = [
            p for p in self._params
            if not (p.get("flags", 0) & 2)
            and (not q or q in p["name"].lower() or q in p.get("module", "").lower())
        ]
        self._param_row_map.clear()
        self.param_table.setUpdatesEnabled(False)
        try:
            self.param_table.setRowCount(len(rows))
            for r, p in enumerate(rows):
                self._param_row_map[p["id"]] = r
                self.param_table.setItem(r, 0, QTableWidgetItem(str(p["index"])))
                self.param_table.setItem(r, 1, QTableWidgetItem(p["name"]))
                self.param_table.setItem(r, 2, QTableWidgetItem(f"{p['value']:.4f}"))
                self.param_table.setItem(r, 3, QTableWidgetItem(p.get("display", "")))
                self.param_table.setItem(r, 4, QTableWidgetItem(f"{p['min']:.2f} — {p['max']:.2f}"))
                self.param_table.setItem(r, 5, QTableWidgetItem(p.get("module", "")))
        finally:
            self.param_table.setUpdatesEnabled(True)

    def _render_presets(self) -> None:
        q = self.preset_filter.text().strip().lower()
        rows = [
            p for p in self._presets
            if not q or q in p["name"].lower() or q in p.get("category", "").lower() or q in p.get("creator", "").lower()
        ]
        self.preset_table.setUpdatesEnabled(False)
        try:
            self.preset_table.setRowCount(len(rows))
            for r, p in enumerate(rows):
                idx_item = QTableWidgetItem(str(p["index"]))
                idx_item.setData(Qt.ItemDataRole.UserRole, p["id"])
                self.preset_table.setItem(r, 0, idx_item)
                self.preset_table.setItem(r, 1, QTableWidgetItem(p["name"]))
                self.preset_table.setItem(r, 2, QTableWidgetItem(p.get("category", "")))
                self.preset_table.setItem(r, 3, QTableWidgetItem(p.get("creator", "")))
        finally:
            self.preset_table.setUpdatesEnabled(True)
