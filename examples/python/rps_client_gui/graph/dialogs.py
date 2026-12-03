"""Dialogs for creating graphs, quick linear chains, typed DSP nodes, and PDC impulse tests."""

from __future__ import annotations

from PySide6.QtCore import Qt
from PySide6.QtWidgets import (
    QCheckBox,
    QComboBox,
    QDialog,
    QDialogButtonBox,
    QDoubleSpinBox,
    QFormLayout,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QListWidget,
    QListWidgetItem,
    QPushButton,
    QSpinBox,
    QVBoxLayout,
    QWidget,
)

from rps_client_gui.models import (
    PLUGIN_CATEGORY_FILTERS,
    PLUGIN_LATENCY_FILTERS,
    PluginEntry,
    format_plugin_latency,
    format_plugin_version,
    plugin_matches_category,
    plugin_matches_latency,
)
from rps_client_gui.widgets.vendor_filter_combo import VendorFilterCombo

CHANNEL_FORMATS = [
    ("stereo", 2),
    ("mono", 1),
    ("lcr", 3),
    ("quad", 4),
    ("5.1", 6),
    ("7.1", 8),
    ("7.1.4", 12),
]


class CreateGraphDialog(QDialog):
    """Create a new empty RPS graph with custom name, sample rate, and block size."""

    def __init__(self, default_sr: int = 48000, default_bs: int = 128, parent: QWidget | None = None):
        super().__init__(parent)
        self.setWindowTitle("New Empty Graph")
        self.resize(360, 175)
        layout = QFormLayout(self)

        self.name_edit = QLineEdit()
        self.name_edit.setPlaceholderText("Optional graph name (e.g. Parallel PDC Test)")
        layout.addRow("Name:", self.name_edit)

        self.sr_combo = QComboBox()
        self.sr_combo.setEditable(True)
        for sr in (44100, 48000, 88200, 96000, 192000):
            self.sr_combo.addItem(str(sr))
        self.sr_combo.setCurrentText(str(default_sr))
        layout.addRow("Sample Rate (Hz):", self.sr_combo)

        self.bs_combo = QComboBox()
        self.bs_combo.setEditable(True)
        for bs in (32, 64, 128, 256, 512, 1024, 2048):
            self.bs_combo.addItem(str(bs))
        self.bs_combo.setCurrentText(str(default_bs))
        layout.addRow("Block Size:", self.bs_combo)

        self.scaffold_cb = QCheckBox("Add default stereo 'in' and 'out' nodes")
        self.scaffold_cb.setChecked(True)
        layout.addRow("", self.scaffold_cb)

        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.accepted.connect(self.accept)
        buttons.rejected.connect(self.reject)
        layout.addRow(buttons)

    def values(self) -> tuple[str, int, int, bool]:
        sr = max(8000, int(self.sr_combo.currentText() or "48000"))
        bs = max(16, int(self.bs_combo.currentText() or "128"))
        return self.name_edit.text().strip(), sr, bs, self.scaffold_cb.isChecked()


class QuickChainDialog(QDialog):
    """Multi-select plugin wizard matching `rps_client chain` `create [--name]`."""

    def __init__(
        self,
        plugins: list[PluginEntry],
        default_sr: int = 48000,
        default_bs: int = 128,
        default_ch: int = 2,
        parent: QWidget | None = None,
    ):
        super().__init__(parent)
        self.setWindowTitle("Quick Linear Chain Wizard (CreateChain)")
        self.resize(680, 480)
        self._plugins = plugins

        root = QVBoxLayout(self)

        top = QFormLayout()
        self.name_edit = QLineEdit()
        self.name_edit.setPlaceholderText("e.g. Mastering Chain")
        top.addRow("Chain Name:", self.name_edit)

        cfg_row = QHBoxLayout()
        self.sr_spin = QSpinBox()
        self.sr_spin.setRange(8000, 384000)
        self.sr_spin.setValue(default_sr)
        self.bs_spin = QSpinBox()
        self.bs_spin.setRange(16, 4096)
        self.bs_spin.setValue(default_bs)
        self.ch_spin = QSpinBox()
        self.ch_spin.setRange(1, 16)
        self.ch_spin.setValue(default_ch)
        cfg_row.addWidget(QLabel("SR:"))
        cfg_row.addWidget(self.sr_spin)
        cfg_row.addWidget(QLabel("BS:"))
        cfg_row.addWidget(self.bs_spin)
        cfg_row.addWidget(QLabel("Ch:"))
        cfg_row.addWidget(self.ch_spin)
        top.addRow("Audio Config:", cfg_row)
        root.addLayout(top)

        filter_row = QHBoxLayout()
        self.filter_edit = QLineEdit()
        self.filter_edit.setPlaceholderText("Filter available VST3/CLAP plugins (name, developer, version, category)…")
        self.filter_edit.textChanged.connect(self._populate_available)
        filter_row.addWidget(self.filter_edit, stretch=1)

        self.fmt_combo = QComboBox()
        self.fmt_combo.addItems(["All", "vst3", "clap"])
        self.fmt_combo.currentTextChanged.connect(self._populate_available)
        filter_row.addWidget(self.fmt_combo)

        self.cat_combo = QComboBox()
        for key, label in PLUGIN_CATEGORY_FILTERS:
            self.cat_combo.addItem(label, key)
        self.cat_combo.currentIndexChanged.connect(self._populate_available)
        filter_row.addWidget(self.cat_combo)
        root.addLayout(filter_row)

        filter_row2 = QHBoxLayout()
        filter_row2.addWidget(QLabel("Developer:"))
        self.vendor_combo = VendorFilterCombo(min_contents_length=16)
        hostable = [p for p in self._plugins if p.format.lower() in ("vst3", "clap")]
        self.vendor_combo.populate_vendors(hostable)
        self.vendor_combo.vendorChanged.connect(self._populate_available)
        filter_row2.addWidget(self.vendor_combo, stretch=1)

        filter_row2.addWidget(QLabel("Latency:"))
        self.latency_combo = QComboBox()
        for key, label in PLUGIN_LATENCY_FILTERS:
            self.latency_combo.addItem(label, key)
        self.latency_combo.currentIndexChanged.connect(self._populate_available)
        filter_row2.addWidget(self.latency_combo, stretch=1)
        root.addLayout(filter_row2)

        lists = QHBoxLayout()
        left_col = QVBoxLayout()
        left_col.addWidget(QLabel("Available Plugins (double-click to add):"))
        self.avail_list = QListWidget()
        self.avail_list.itemDoubleClicked.connect(self._add_selected)
        left_col.addWidget(self.avail_list)
        lists.addLayout(left_col, stretch=1)

        mid_col = QVBoxLayout()
        mid_col.addStretch()
        add_btn = QPushButton("Add →")
        add_btn.clicked.connect(self._add_selected)
        rm_btn = QPushButton("← Remove")
        rm_btn.clicked.connect(self._remove_selected)
        up_btn = QPushButton("Move Up")
        up_btn.clicked.connect(lambda: self._move_selected(-1))
        dn_btn = QPushButton("Move Down")
        dn_btn.clicked.connect(lambda: self._move_selected(1))
        for b in (add_btn, rm_btn, up_btn, dn_btn):
            mid_col.addWidget(b)
        mid_col.addStretch()
        lists.addLayout(mid_col)

        right_col = QVBoxLayout()
        right_col.addWidget(QLabel("Chain Order (in → … → out):"))
        self.chain_list = QListWidget()
        right_col.addWidget(self.chain_list)
        lists.addLayout(right_col, stretch=1)
        root.addLayout(lists, stretch=1)

        self.auto_activate_cb = QCheckBox("Activate immediately")
        self.auto_activate_cb.setChecked(True)
        self.auto_activate_cb.setToolTip(
            "Uncheck to create the linear chain in inactive mode so you can customize slicing or topology first"
        )
        root.addWidget(self.auto_activate_cb)

        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.accepted.connect(self.accept)
        buttons.rejected.connect(self.reject)
        root.addWidget(buttons)

        self._populate_available()

    def _populate_available(self) -> None:
        q = self.filter_edit.text().strip().lower()
        fmt_f = self.fmt_combo.currentText()
        cat_f = str(self.cat_combo.currentData() or "all")
        lat_f = str(self.latency_combo.currentData() or "all")
        self.avail_list.clear()
        for p in self._plugins:
            if p.format.lower() not in ("vst3", "clap"):
                continue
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
            item = QListWidgetItem(f"[{p.format.upper()}] {p.name}{ver_part} ({p.vendor}){lat_part}")
            tip = f"{p.name}{ver_part} ({p.vendor})"
            if p.category:
                tip += f"\nCategory: {p.category}"
            tip += f"\nLatency: {format_plugin_latency(p.latency_samples, p.latency_sample_rate)}"
            if p.uid:
                tip += f"\nUID: {p.uid}"
            tip += f"\n{p.path}"
            item.setToolTip(tip)
            item.setData(Qt.ItemDataRole.UserRole, p)
            self.avail_list.addItem(item)

    def _add_selected(self) -> None:
        item = self.avail_list.currentItem()
        if not item:
            return
        p: PluginEntry = item.data(Qt.ItemDataRole.UserRole)
        new_item = QListWidgetItem(f"[{p.format.upper()}] {p.name}")
        new_item.setData(Qt.ItemDataRole.UserRole, p)
        self.chain_list.addItem(new_item)

    def _remove_selected(self) -> None:
        row = self.chain_list.currentRow()
        if row >= 0:
            self.chain_list.takeItem(row)

    def _move_selected(self, delta: int) -> None:
        row = self.chain_list.currentRow()
        new_row = row + delta
        if row < 0 or not (0 <= new_row < self.chain_list.count()):
            return
        item = self.chain_list.takeItem(row)
        self.chain_list.insertItem(new_row, item)
        self.chain_list.setCurrentRow(new_row)

    def result_payload(self) -> dict:
        plugins = []
        for i in range(self.chain_list.count()):
            p: PluginEntry = self.chain_list.item(i).data(Qt.ItemDataRole.UserRole)
            plugins.append({"plugin_path": p.path, "format": p.format, "plugin_uid": p.uid})
        return {
            "name": self.name_edit.text().strip(),
            "plugins": plugins,
            "sample_rate": self.sr_spin.value(),
            "block_size": self.bs_spin.value(),
            "num_channels": self.ch_spin.value(),
            "auto_activate": self.auto_activate_cb.isChecked(),
        }


class AddDspNodeDialog(QDialog):
    """Configure parameters when creating a typed DSP/I/O node."""

    def __init__(self, node_type: str, default_id: str, parent: QWidget | None = None):
        super().__init__(parent)
        self.node_type = node_type
        self.setWindowTitle(f"Add '{node_type}' Node")
        self.resize(360, 230)

        layout = QFormLayout(self)
        self.id_edit = QLineEdit(default_id)
        layout.addRow("Node ID:", self.id_edit)

        self.slice_hint_edit = QLineEdit()
        self.slice_hint_edit.setPlaceholderText("Optional slice_hint (for 'default' strategy)")
        layout.addRow("Slice Hint:", self.slice_hint_edit)

        self.fmt_combo = QComboBox()
        for fmt_name, ch in CHANNEL_FORMATS:
            self.fmt_combo.addItem(f"{fmt_name} ({ch}ch)", (fmt_name, ch))
        layout.addRow("Channel Layout:", self.fmt_combo)

        self.out_fmt_combo: QComboBox | None = None
        self.gain_spin: QDoubleSpinBox | None = None
        self.delay_spin: QSpinBox | None = None
        self.mixer_inputs_spin: QSpinBox | None = None
        self.routing_edit: QLineEdit | None = None
        self.shm_edit: QLineEdit | None = None

        if node_type == "gain":
            self.gain_spin = QDoubleSpinBox()
            self.gain_spin.setRange(0.0, 16.0)
            self.gain_spin.setSingleStep(0.1)
            self.gain_spin.setValue(1.0)
            layout.addRow("Linear Gain:", self.gain_spin)
        elif node_type == "delay":
            self.delay_spin = QSpinBox()
            self.delay_spin.setRange(0, 192000)
            self.delay_spin.setSingleStep(16)
            self.delay_spin.setValue(32)
            layout.addRow("Delay (samples):", self.delay_spin)
        elif node_type == "mixer":
            self.mixer_inputs_spin = QSpinBox()
            self.mixer_inputs_spin.setRange(2, 16)
            self.mixer_inputs_spin.setValue(2)
            layout.addRow("Input Count:", self.mixer_inputs_spin)
        elif node_type in ("downmix", "channel_router"):
            self.out_fmt_combo = QComboBox()
            for fmt_name, ch in CHANNEL_FORMATS:
                self.out_fmt_combo.addItem(f"{fmt_name} ({ch}ch)", (fmt_name, ch))
            if node_type == "downmix":
                self.fmt_combo.setCurrentIndex(4)  # 5.1
                self.out_fmt_combo.setCurrentIndex(0)  # stereo
            layout.addRow("Output Layout:", self.out_fmt_combo)
            if node_type == "channel_router":
                self.routing_edit = QLineEdit("1,0")
                self.routing_edit.setPlaceholderText("Comma-separated src channel indices per output ch")
                layout.addRow("Routing Map:", self.routing_edit)
        elif node_type in ("input", "output", "sidechain_input"):
            self.shm_edit = QLineEdit()
            self.shm_edit.setPlaceholderText("Leave empty for default graph SHM")
            layout.addRow("SHM Name:", self.shm_edit)

        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.accepted.connect(self.accept)
        buttons.rejected.connect(self.reject)
        layout.addRow(buttons)

    def build_add_node_kwargs(self) -> tuple[str, dict]:
        from rps_client.proto import rps_pb2

        node_id = self.id_edit.text().strip()
        fmt_name, ch = self.fmt_combo.currentData()
        layout_msg = rps_pb2.ChannelLayoutMsg(format=fmt_name, channel_count=ch)
        kwargs: dict = {}
        hint = self.slice_hint_edit.text().strip()
        if hint:
            kwargs["slice_hint"] = hint

        t = self.node_type
        if t in ("input", "output", "sidechain_input"):
            kwargs["io_layout"] = layout_msg
            if self.shm_edit and self.shm_edit.text().strip():
                kwargs["shm_name"] = self.shm_edit.text().strip()
        elif t == "gain":
            kwargs["gain_layout"] = layout_msg
            kwargs["gain_value"] = self.gain_spin.value() if self.gain_spin else 1.0
        elif t == "delay":
            kwargs["delay_layout"] = layout_msg
            kwargs["delay_samples"] = self.delay_spin.value() if self.delay_spin else 0
        elif t == "mixer":
            n_in = self.mixer_inputs_spin.value() if self.mixer_inputs_spin else 2
            kwargs["mixer_output_layout"] = layout_msg
            kwargs["mixer_num_inputs"] = n_in
            kwargs["mixer_input_gains"] = [1.0] * n_in
        elif t == "downmix":
            out_fmt, out_ch = self.out_fmt_combo.currentData() if self.out_fmt_combo else ("stereo", 2)
            kwargs["downmix_input_layout"] = layout_msg
            kwargs["downmix_output_layout"] = rps_pb2.ChannelLayoutMsg(format=out_fmt, channel_count=out_ch)
        elif t == "channel_router":
            out_fmt, out_ch = self.out_fmt_combo.currentData() if self.out_fmt_combo else ("stereo", 2)
            kwargs["router_input_layout"] = layout_msg
            kwargs["router_output_layout"] = rps_pb2.ChannelLayoutMsg(format=out_fmt, channel_count=out_ch)
            raw_map = self.routing_edit.text().strip() if self.routing_edit else ""
            if raw_map:
                kwargs["router_routing"] = [int(x.strip()) for x in raw_map.split(",") if x.strip()]
            else:
                kwargs["router_routing"] = list(range(out_ch))
        return node_id, kwargs
