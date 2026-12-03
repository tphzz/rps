"""Scanner & Plugin Catalog tab — full feature parity with `rps_client scan`."""

from __future__ import annotations

import threading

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
    QListWidget,
    QPlainTextEdit,
    QProgressBar,
    QPushButton,
    QSpinBox,
    QSplitter,
    QTableWidget,
    QTableWidgetItem,
    QVBoxLayout,
    QWidget,
)

from rps_client.proto import rps_pb2
from rps_client_gui.backend import RpsBackend
from rps_client_gui.models import (
    PLUGIN_CATEGORY_FILTERS,
    PLUGIN_LATENCY_FILTERS,
    PluginEntry,
    format_plugin_latency,
    plugin_matches_category,
    plugin_matches_latency,
)
from rps_client_gui.theme import mono_font
from rps_client_gui.widgets.export_dialog import export_plugins_dialog
from rps_client_gui.widgets.vendor_filter_combo import VendorFilterCombo


class _NumericSortItem(QTableWidgetItem):
    """QTableWidgetItem that sorts by a numeric sort key stored in UserRole+1."""

    SORT_ROLE = int(Qt.ItemDataRole.UserRole) + 1

    def __init__(self, text: str, sort_key: float):
        super().__init__(text)
        self.setData(self.SORT_ROLE, float(sort_key))

    def __lt__(self, other: QTableWidgetItem) -> bool:
        a = self.data(self.SORT_ROLE)
        b = other.data(self.SORT_ROLE)
        if isinstance(a, (int, float)) and isinstance(b, (int, float)):
            return a < b
        return super().__lt__(other)


class _ScanSignals(QObject):
    event_received = Signal(object)
    stream_finished = Signal(str)


class ScannerTab(QWidget):
    """Plugin scanner UI + filterable scanned plugin catalog."""

    add_plugin_to_graph = Signal(object)     # PluginEntry
    open_plugin_in_host = Signal(object)     # PluginEntry

    def __init__(self, backend: RpsBackend, parent: QWidget | None = None):
        super().__init__(parent)
        self.backend = backend
        self._scan_signals = _ScanSignals(self)
        self._scan_signals.event_received.connect(self._on_scan_event)
        self._scan_signals.stream_finished.connect(self._on_scan_finished)
        self._scan_thread: threading.Thread | None = None
        self._scanning = False
        self._worker_rows: dict[int, int] = {}
        self._all_plugins: list[PluginEntry] = []
        self._counts = {
            "total": 0,
            "completed": 0,
            "success": 0,
            "fail": 0,
            "crash": 0,
            "timeout": 0,
            "skipped": 0,
            "cached": 0,
            "blocked": 0,
        }

        self._build_ui()
        backend.plugins_updated.connect(self._on_plugins_updated)

    def _build_ui(self) -> None:
        root = QVBoxLayout(self)
        root.setContentsMargins(8, 8, 8, 8)
        root.setSpacing(8)

        # --- Scan configuration group ---
        cfg_group = QGroupBox("Scan Configuration")
        cfg_layout = QVBoxLayout(cfg_group)

        row1 = QHBoxLayout()
        row1.addWidget(QLabel("Mode:"))
        self.mode_combo = QComboBox()
        self.mode_combo.addItems(["incremental", "full", "scan-latencies", "scan-latencies-all"])
        row1.addWidget(self.mode_combo)

        row1.addWidget(QLabel("Formats:"))
        self.fmt_all_cb = QCheckBox("all")
        self.fmt_all_cb.setChecked(True)
        self.fmt_all_cb.toggled.connect(self._on_fmt_all_toggled)
        row1.addWidget(self.fmt_all_cb)
        self._fmt_checks: dict[str, QCheckBox] = {}
        for fmt in ("vst3", "clap", "au", "aax", "lv2", "ladspa", "vst2"):
            cb = QCheckBox(fmt)
            cb.setEnabled(False)
            self._fmt_checks[fmt] = cb
            row1.addWidget(cb)

        row1.addStretch()
        self.verbose_cb = QCheckBox("Verbose")
        row1.addWidget(self.verbose_cb)
        cfg_layout.addLayout(row1)

        row2 = QHBoxLayout()
        row2.addWidget(QLabel("Jobs:"))
        self.jobs_spin = QSpinBox()
        self.jobs_spin.setRange(1, 64)
        self.jobs_spin.setValue(6)
        row2.addWidget(self.jobs_spin)

        row2.addWidget(QLabel("Retries:"))
        self.retries_spin = QSpinBox()
        self.retries_spin.setRange(0, 10)
        self.retries_spin.setValue(3)
        row2.addWidget(self.retries_spin)

        row2.addWidget(QLabel("Timeout (ms):"))
        self.timeout_spin = QSpinBox()
        self.timeout_spin.setRange(0, 600000)
        self.timeout_spin.setSingleStep(10000)
        self.timeout_spin.setValue(120000)
        row2.addWidget(self.timeout_spin)

        row2.addWidget(QLabel("Limit (0=all):"))
        self.limit_spin = QSpinBox()
        self.limit_spin.setRange(0, 100000)
        self.limit_spin.setValue(0)
        row2.addWidget(self.limit_spin)

        row2.addWidget(QLabel("Filter:"))
        self.filter_edit = QLineEdit()
        self.filter_edit.setPlaceholderText("Filename substring…")
        row2.addWidget(self.filter_edit, stretch=1)

        row2.addWidget(QLabel("Single Plugin:"))
        self.single_edit = QLineEdit()
        self.single_edit.setPlaceholderText("Optional single plugin path")
        row2.addWidget(self.single_edit, stretch=1)
        browse_single = QPushButton("…")
        browse_single.setFixedWidth(28)
        browse_single.clicked.connect(self._pick_single_plugin)
        row2.addWidget(browse_single)
        cfg_layout.addLayout(row2)

        row3 = QHBoxLayout()
        row3.addWidget(QLabel("Custom Scan Dirs:"))
        self.dirs_list = QListWidget()
        self.dirs_list.setMaximumHeight(44)
        row3.addWidget(self.dirs_list, stretch=1)
        add_dir_btn = QPushButton("+ Dir")
        add_dir_btn.clicked.connect(self._add_scan_dir)
        row3.addWidget(add_dir_btn)
        rm_dir_btn = QPushButton("- Dir")
        rm_dir_btn.clicked.connect(self._remove_scan_dir)
        row3.addWidget(rm_dir_btn)

        self.start_btn = QPushButton("Start Scan")
        self.start_btn.setProperty("accent", "primary")
        self.start_btn.clicked.connect(self._start_scan)
        row3.addWidget(self.start_btn)

        self.probe_lat_btn = QPushButton("Probe Latencies (48 kHz)")
        self.probe_lat_btn.setToolTip(
            "Measure default 48 kHz audio latency in isolated scanner workers for already-scanned VST3/CLAP plugins with unknown latency"
        )
        self.probe_lat_btn.clicked.connect(self._probe_latencies)
        row3.addWidget(self.probe_lat_btn)

        self.stop_btn = QPushButton("Stop Scan")
        self.stop_btn.setProperty("accent", "danger")
        self.stop_btn.setEnabled(False)
        self.stop_btn.clicked.connect(self._stop_scan)
        row3.addWidget(self.stop_btn)
        cfg_layout.addLayout(row3)

        root.addWidget(cfg_group)

        # --- Progress bar + stats ---
        prog_row = QHBoxLayout()
        self.overall_bar = QProgressBar()
        self.overall_bar.setRange(0, 100)
        self.overall_bar.setValue(0)
        prog_row.addWidget(self.overall_bar, stretch=1)
        self.stats_label = QLabel("Idle")
        self.stats_label.setFont(mono_font(8.5))
        prog_row.addWidget(self.stats_label)
        root.addLayout(prog_row)

        # --- Main splitter: Workers+Logs (top) vs Scanned Plugin Catalog (bottom) ---
        v_split = QSplitter(Qt.Orientation.Vertical)

        top_split = QSplitter(Qt.Orientation.Horizontal)
        self.worker_table = QTableWidget(0, 4)
        self.worker_table.setHorizontalHeaderLabels(["Worker", "Progress", "Plugin / Stage", "Last Result"])
        self.worker_table.horizontalHeader().setSectionResizeMode(0, QHeaderView.ResizeMode.ResizeToContents)
        self.worker_table.horizontalHeader().setSectionResizeMode(1, QHeaderView.ResizeMode.Fixed)
        self.worker_table.setColumnWidth(1, 120)
        self.worker_table.horizontalHeader().setSectionResizeMode(2, QHeaderView.ResizeMode.Stretch)
        self.worker_table.horizontalHeader().setSectionResizeMode(3, QHeaderView.ResizeMode.ResizeToContents)
        self.worker_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        top_split.addWidget(self.worker_table)

        self.log_view = QPlainTextEdit()
        self.log_view.setReadOnly(True)
        self.log_view.setFont(mono_font(8.5))
        self.log_view.setMaximumBlockCount(2000)
        top_split.addWidget(self.log_view)
        top_split.setSizes([520, 480])
        v_split.addWidget(top_split)

        # --- Scanned Plugin Library ---
        lib_box = QGroupBox("Scanned Plugin Catalog")
        lib_layout = QVBoxLayout(lib_box)

        lib_bar = QHBoxLayout()
        self.lib_search = QLineEdit()
        self.lib_search.setPlaceholderText("Search catalog by name, developer, version, category, or path…")
        self.lib_search.textChanged.connect(self._render_catalog)
        lib_bar.addWidget(self.lib_search, stretch=1)

        self.lib_fmt_combo = QComboBox()
        self.lib_fmt_combo.addItems(["All Formats", "vst3", "clap", "au", "aax", "lv2", "ladspa", "vst2"])
        self.lib_fmt_combo.currentTextChanged.connect(self._render_catalog)
        lib_bar.addWidget(self.lib_fmt_combo)

        self.lib_cat_combo = QComboBox()
        for key, label in PLUGIN_CATEGORY_FILTERS:
            self.lib_cat_combo.addItem(label, key)
        self.lib_cat_combo.currentIndexChanged.connect(self._render_catalog)
        lib_bar.addWidget(self.lib_cat_combo)

        self.lib_count_label = QLabel("0 plugins")
        lib_bar.addWidget(self.lib_count_label)
        lib_layout.addLayout(lib_bar)

        lib_bar2 = QHBoxLayout()
        lib_bar2.addWidget(QLabel("Developer:"))
        self.lib_vendor_combo = VendorFilterCombo(min_contents_length=16)
        self.lib_vendor_combo.vendorChanged.connect(self._render_catalog)
        lib_bar2.addWidget(self.lib_vendor_combo)

        lib_bar2.addWidget(QLabel("Latency:"))
        self.lib_latency_combo = QComboBox()
        for key, label in PLUGIN_LATENCY_FILTERS:
            self.lib_latency_combo.addItem(label, key)
        self.lib_latency_combo.currentIndexChanged.connect(self._render_catalog)
        lib_bar2.addWidget(self.lib_latency_combo)

        lib_bar2.addStretch()

        refresh_lib_btn = QPushButton("Reload DB")
        refresh_lib_btn.clicked.connect(lambda: self.backend.refresh_plugins())
        lib_bar2.addWidget(refresh_lib_btn)

        self.export_btn = QPushButton("Export XLSX…")
        self.export_btn.setToolTip(
            "Export the currently filtered and sorted catalog rows to Excel (.xlsx) or CSV with all SQLite metadata and measured latency"
        )
        self.export_btn.clicked.connect(self._export_filtered_catalog)
        lib_bar2.addWidget(self.export_btn)

        add_graph_btn = QPushButton("Add to Graph")
        add_graph_btn.setProperty("accent", "primary")
        add_graph_btn.clicked.connect(self._emit_selected_to_graph)
        lib_bar2.addWidget(add_graph_btn)

        open_host_btn = QPushButton("Open in Single-Plugin Host")
        open_host_btn.clicked.connect(self._emit_selected_to_host)
        lib_bar2.addWidget(open_host_btn)
        lib_layout.addLayout(lib_bar2)

        self.catalog_table = QTableWidget(0, 8)
        self.catalog_table.setHorizontalHeaderLabels(
            ["Format", "Name", "Vendor", "Version", "Category", "I/O", "Latency", "Path"]
        )
        self.catalog_table.setAlternatingRowColors(True)
        self.catalog_table.setSelectionBehavior(QTableWidget.SelectionBehavior.SelectRows)
        self.catalog_table.setSelectionMode(QTableWidget.SelectionMode.SingleSelection)
        self.catalog_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.catalog_table.setSortingEnabled(True)
        self.catalog_table.verticalHeader().setVisible(False)
        self.catalog_table.verticalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Fixed)
        self.catalog_table.verticalHeader().setDefaultSectionSize(22)
        hdr = self.catalog_table.horizontalHeader()
        hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(4, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(5, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(6, QHeaderView.ResizeMode.Interactive)
        hdr.setSectionResizeMode(7, QHeaderView.ResizeMode.Stretch)
        self.catalog_table.setColumnWidth(0, 58)
        self.catalog_table.setColumnWidth(1, 210)
        self.catalog_table.setColumnWidth(2, 150)
        self.catalog_table.setColumnWidth(3, 84)
        self.catalog_table.setColumnWidth(4, 140)
        self.catalog_table.setColumnWidth(5, 58)
        self.catalog_table.setColumnWidth(6, 108)
        self.catalog_table.itemDoubleClicked.connect(lambda _: self._emit_selected_to_graph())
        lib_layout.addWidget(self.catalog_table)

        v_split.addWidget(lib_box)
        v_split.setSizes([280, 420])
        root.addWidget(v_split, stretch=1)

    def _on_fmt_all_toggled(self, checked: bool) -> None:
        for cb in self._fmt_checks.values():
            cb.setEnabled(not checked)

    def _selected_formats_str(self) -> str:
        if self.fmt_all_cb.isChecked():
            return "all"
        chosen = [fmt for fmt, cb in self._fmt_checks.items() if cb.isChecked()]
        return ",".join(chosen) if chosen else "all"

    def _pick_single_plugin(self) -> None:
        path, _ = QFileDialog.getOpenFileName(self, "Select Single Plugin File")
        if path:
            self.single_edit.setText(path)

    def _add_scan_dir(self) -> None:
        d = QFileDialog.getExistingDirectory(self, "Select Plugin Directory")
        if d:
            self.dirs_list.addItem(d)

    def _remove_scan_dir(self) -> None:
        row = self.dirs_list.currentRow()
        if row >= 0:
            self.dirs_list.takeItem(row)

    def _probe_latencies(self) -> None:
        if self._scanning or not self.backend.client:
            return
        self.mode_combo.setCurrentText("scan-latencies")
        self._start_scan(mode_override="scan-latencies")

    def _start_scan(self, *, mode_override: str | None = None) -> None:
        if self._scanning or not self.backend.client:
            return
        client = self.backend.client
        scan_dirs = [self.dirs_list.item(i).text() for i in range(self.dirs_list.count())]
        formats = self._selected_formats_str()
        mode = mode_override or self.mode_combo.currentText()
        jobs = self.jobs_spin.value()
        retries = self.retries_spin.value()
        timeout_ms = self.timeout_spin.value()
        limit = self.limit_spin.value()
        filter_str = self.filter_edit.text().strip()
        single_plugin = self.single_edit.text().strip()
        verbose = self.verbose_cb.isChecked()

        self._scanning = True
        self.start_btn.setEnabled(False)
        self.probe_lat_btn.setEnabled(False)
        self.stop_btn.setEnabled(True)
        self.worker_table.setRowCount(0)
        self._worker_rows.clear()
        self.log_view.clear()
        for k in self._counts:
            self._counts[k] = 0
        self.overall_bar.setRange(0, 1)
        self.overall_bar.setValue(0)
        self.stats_label.setText("Starting scan…")
        self.backend.log_message.emit("info", f"Starting {mode} scan ({formats}, jobs={jobs})")

        def _worker() -> None:
            err_msg = ""
            try:
                stream = client.start_scan(
                    scan_dirs=scan_dirs,
                    single_plugin=single_plugin,
                    mode=mode,
                    formats=formats,
                    filter_str=filter_str,
                    limit=limit,
                    jobs=jobs,
                    retries=retries,
                    timeout_ms=timeout_ms,
                    verbose=verbose,
                )
                for evt in stream:
                    self._scan_signals.event_received.emit(evt)
            except Exception as exc:  # noqa: BLE001
                err_msg = str(exc)
            self._scan_signals.stream_finished.emit(err_msg)

        self._scan_thread = threading.Thread(target=_worker, daemon=True)
        self._scan_thread.start()

    def _stop_scan(self) -> None:
        if not self.backend.client:
            return
        self.backend.run_async(
            lambda: self.backend.client.stop_scan(),  # type: ignore[union-attr]
            on_done=lambda _: self.backend.log_message.emit("warn", "StopScan requested."),
        )

    def _ensure_worker_row(self, wid: int) -> int:
        if wid in self._worker_rows:
            return self._worker_rows[wid]
        row = self.worker_table.rowCount()
        self.worker_table.insertRow(row)
        self._worker_rows[wid] = row
        self.worker_table.setItem(row, 0, QTableWidgetItem(f"#{wid}"))
        bar = QProgressBar()
        bar.setRange(0, 100)
        bar.setValue(0)
        self.worker_table.setCellWidget(row, 1, bar)
        self.worker_table.setItem(row, 2, QTableWidgetItem("idle"))
        self.worker_table.setItem(row, 3, QTableWidgetItem(""))
        return row

    def _on_scan_event(self, evt) -> None:
        which = evt.WhichOneof("event")
        if which == "scan_started":
            e = evt.scan_started
            self._counts["total"] = int(e.total_plugins)
            self._counts["cached"] = int(e.skipped_unchanged)
            self._counts["blocked"] = int(e.skipped_blocked)
            self.overall_bar.setRange(0, max(int(e.total_plugins), 1))
            self.overall_bar.setValue(0)
            for wid in range(1, int(e.worker_count) + 1):
                self._ensure_worker_row(wid)
            self.log_view.appendPlainText(
                f"Scan started: {e.total_plugins} to scan "
                f"(cached={e.skipped_unchanged}, blocked={e.skipped_blocked}, workers={e.worker_count})"
            )
            self._update_stats_label()

        elif which == "plugin_started":
            e = evt.plugin_started
            row = self._ensure_worker_row(int(e.worker_id))
            bar = self.worker_table.cellWidget(row, 1)
            if isinstance(bar, QProgressBar):
                bar.setValue(0)
            self.worker_table.item(row, 2).setText(f"{e.plugin_filename} — Starting…")

        elif which == "plugin_progress":
            e = evt.plugin_progress
            row = self._ensure_worker_row(int(e.worker_id))
            bar = self.worker_table.cellWidget(row, 1)
            if isinstance(bar, QProgressBar):
                bar.setValue(int(e.percentage))
            if e.stage:
                self.worker_table.item(row, 2).setText(f"{e.stage}")

        elif which == "plugin_completed":
            e = evt.plugin_completed
            self._counts["completed"] += 1
            self.overall_bar.setValue(self._counts["completed"])
            row = self._ensure_worker_row(int(e.worker_id))
            bar = self.worker_table.cellWidget(row, 1)
            if isinstance(bar, QProgressBar):
                bar.setValue(0)
            self.worker_table.item(row, 2).setText("idle")

            outcome = e.outcome
            if outcome == rps_pb2.OUTCOME_SUCCESS:
                self._counts["success"] += 1
                res_txt = f"OK {e.plugin_name}"
                self.log_view.appendPlainText(
                    f"[OK] {e.plugin_filename} -> {e.plugin_name} v{e.plugin_version} ({e.elapsed_ms} ms)"
                )
            elif outcome == rps_pb2.OUTCOME_FAIL:
                self._counts["fail"] += 1
                res_txt = "FAIL"
                self.log_view.appendPlainText(
                    f"[FAIL] {e.plugin_filename}: {e.error_message} ({e.elapsed_ms} ms)"
                )
            elif outcome == rps_pb2.OUTCOME_CRASH:
                self._counts["crash"] += 1
                res_txt = "CRASH"
                self.log_view.appendPlainText(
                    f"[CRASH] {e.plugin_filename}: {e.error_message} ({e.elapsed_ms} ms)"
                )
            elif outcome == rps_pb2.OUTCOME_TIMEOUT:
                self._counts["timeout"] += 1
                res_txt = "TIMEOUT"
                self.log_view.appendPlainText(
                    f"[TIMEOUT] {e.plugin_filename} ({e.elapsed_ms} ms)"
                )
            elif outcome == rps_pb2.OUTCOME_SKIPPED:
                self._counts["skipped"] += 1
                res_txt = "SKIP"
                self.log_view.appendPlainText(f"[SKIP] {e.plugin_filename}: {e.error_message}")
            else:
                res_txt = "?"
            self.worker_table.item(row, 3).setText(res_txt)
            self._update_stats_label()

        elif which == "plugin_retry":
            e = evt.plugin_retry
            self.log_view.appendPlainText(
                f"[RETRY {e.attempt}/{e.max_retries}] {e.plugin_path}: {e.reason}"
            )

        elif which == "worker_log":
            e = evt.worker_log
            tag = "STDERR" if e.is_stderr else "STDOUT"
            self.log_view.appendPlainText(f"[W#{e.worker_id} {tag}] {e.line}")

        elif which == "scan_completed":
            e = evt.scan_completed
            self._counts["success"] = int(e.success)
            self._counts["fail"] = int(e.fail)
            self._counts["crash"] = int(e.crash)
            self._counts["timeout"] = int(e.timeout)
            self._counts["skipped"] = int(e.skipped)
            self.overall_bar.setValue(self.overall_bar.maximum())
            self._update_stats_label(elapsed_ms=int(e.total_ms))
            self.log_view.appendPlainText(
                f"=== Scan completed in {e.total_ms / 1000.0:.2f}s: "
                f"ok={e.success} fail={e.fail} crash={e.crash} timeout={e.timeout} skip={e.skipped} ==="
            )
            for f in e.failures:
                self.log_view.appendPlainText(f"  FAILURE: {f.path} -> {f.reason}")

    def _on_scan_finished(self, err_msg: str) -> None:
        self._scanning = False
        self.start_btn.setEnabled(True)
        self.probe_lat_btn.setEnabled(True)
        self.stop_btn.setEnabled(False)
        if err_msg:
            self.log_view.appendPlainText(f"[ERROR] Scan stream ended: {err_msg}")
            self.backend.log_message.emit("err", f"Scan error: {err_msg}")
        else:
            self.backend.log_message.emit("ok", "Plugin scan finished; refreshing catalog.")
        self.backend.refresh_status()
        self.backend.refresh_plugins()

    def _update_stats_label(self, elapsed_ms: int | None = None) -> None:
        c = self._counts
        txt = (
            f"{c['completed']}/{c['total']}  "
            f"ok:{c['success']} fail:{c['fail']} crash:{c['crash']} "
            f"timeout:{c['timeout']} skip:{c['skipped']} "
            f"(cached:{c['cached']} blocked:{c['blocked']})"
        )
        if elapsed_ms is not None:
            txt += f"  [{elapsed_ms / 1000.0:.1f}s]"
        self.stats_label.setText(txt)

    def _on_plugins_updated(self, plugins: list[PluginEntry]) -> None:
        self._all_plugins = list(plugins)
        self.lib_vendor_combo.populate_vendors(self._all_plugins)
        self._render_catalog()

    def _render_catalog(self) -> None:
        q = self.lib_search.text().strip().lower()
        fmt_sel = self.lib_fmt_combo.currentText()
        cat_sel = str(self.lib_cat_combo.currentData() or "all")
        lat_sel = str(self.lib_latency_combo.currentData() or "all")
        filtered: list[PluginEntry] = []
        for p in self._all_plugins:
            if fmt_sel != "All Formats" and p.format.lower() != fmt_sel.lower():
                continue
            if not plugin_matches_category(p.category, cat_sel):
                continue
            if not self.lib_vendor_combo.matches(p.vendor):
                continue
            if not plugin_matches_latency(p.latency_samples, lat_sel, p.latency_sample_rate):
                continue
            if q and not (
                q in p.name.lower()
                or q in p.vendor.lower()
                or q in p.version.lower()
                or q in p.category.lower()
                or q in p.path.lower()
            ):
                continue
            filtered.append(p)

        self.catalog_table.setUpdatesEnabled(False)
        self.catalog_table.setSortingEnabled(False)
        try:
            self.catalog_table.setRowCount(len(filtered))
            for row, p in enumerate(filtered):
                fmt_item = QTableWidgetItem(p.format.upper())
                fmt_item.setData(Qt.ItemDataRole.UserRole, p)
                self.catalog_table.setItem(row, 0, fmt_item)
                self.catalog_table.setItem(row, 1, QTableWidgetItem(p.name))
                self.catalog_table.setItem(row, 2, QTableWidgetItem(p.vendor))
                self.catalog_table.setItem(row, 3, QTableWidgetItem(p.version))
                self.catalog_table.setItem(row, 4, QTableWidgetItem(p.category))
                self.catalog_table.setItem(row, 5, QTableWidgetItem(f"{p.num_inputs}→{p.num_outputs}"))
                lat_txt = format_plugin_latency(p.latency_samples, p.latency_sample_rate)
                sort_key = float(p.latency_samples) if p.latency_samples >= 0 else float("inf")
                self.catalog_table.setItem(row, 6, _NumericSortItem(lat_txt, sort_key))
                self.catalog_table.setItem(row, 7, QTableWidgetItem(p.path))
        finally:
            self.catalog_table.setSortingEnabled(True)
            self.catalog_table.setUpdatesEnabled(True)
        self.lib_count_label.setText(f"{len(filtered)} / {len(self._all_plugins)} plugins")

    def visible_catalog_plugins(self) -> list[PluginEntry]:
        """Return currently visible catalog plugins in the table's active sort order."""
        plugins: list[PluginEntry] = []
        for row in range(self.catalog_table.rowCount()):
            item = self.catalog_table.item(row, 0)
            if item is not None:
                p = item.data(Qt.ItemDataRole.UserRole)
                if isinstance(p, PluginEntry):
                    plugins.append(p)
        return plugins

    def _export_filtered_catalog(self) -> None:
        export_plugins_dialog(
            self,
            self.visible_catalog_plugins(),
            suggested_filename="rps_plugins_catalog.xlsx",
            on_log=self.backend.log_message.emit,
        )

    def _selected_plugin(self) -> PluginEntry | None:
        row = self.catalog_table.currentRow()
        if row < 0:
            return None
        item = self.catalog_table.item(row, 0)
        return item.data(Qt.ItemDataRole.UserRole) if item else None

    def _emit_selected_to_graph(self) -> None:
        p = self._selected_plugin()
        if p:
            self.add_plugin_to_graph.emit(p)

    def _emit_selected_to_host(self) -> None:
        p = self._selected_plugin()
        if p:
            self.open_plugin_in_host.emit(p)
