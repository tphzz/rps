"""MainWindow and QApplication launcher for rps_client_gui."""

from __future__ import annotations

import atexit
import json
import os
import signal
import sys
import time

from PySide6.QtCore import QEvent, QObject, QSettings, Qt, QTimer
from PySide6.QtGui import QAction
from PySide6.QtWidgets import (
    QApplication,
    QDialog,
    QDialogButtonBox,
    QFileDialog,
    QHBoxLayout,
    QInputDialog,
    QLabel,
    QMainWindow,
    QPlainTextEdit,
    QPushButton,
    QSplitter,
    QTabWidget,
    QVBoxLayout,
    QWidget,
)

from rps_client_gui.backend import ConnectionConfig, RpsBackend, float_plugin_windows
from rps_client_gui.theme import apply_dark_theme, mono_font
from rps_client_gui.widgets.graph_workbench_tab import GraphWorkbenchTab
from rps_client_gui.widgets.pluginhost_tab import PluginHostTab
from rps_client_gui.widgets.scanner_tab import ScannerTab
from rps_client_gui.widgets.server_bar import ServerBar


class _SwapGraphDialog(QDialog):
    """Developer modal to edit current graph JSON and invoke SwapGraphLive atomically."""

    def __init__(self, graph_id: str, initial_json: str, parent: QWidget | None = None):
        super().__init__(parent)
        self.setWindowTitle(f"SwapGraphLive — {graph_id}")
        self.resize(700, 520)
        layout = QVBoxLayout(self)
        layout.addWidget(
            QLabel("Edit graph topology JSON (single-slice active graph) and click OK to hot-swap off-RT:")
        )
        self.editor = QPlainTextEdit(initial_json)
        self.editor.setFont(mono_font(9.0))
        layout.addWidget(self.editor, stretch=1)
        btns = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok | QDialogButtonBox.StandardButton.Cancel
        )
        btns.accepted.connect(self.accept)
        btns.rejected.connect(self.reject)
        layout.addWidget(btns)

    def json_text(self) -> str:
        return self.editor.toPlainText()


class MainWindow(QMainWindow):
    """Top-level RPS Developer Workbench window."""

    def __init__(self, config: ConnectionConfig, auto_connect: bool = True):
        super().__init__()
        self.setWindowTitle("RPS Developer Workbench (rps_client_gui)")
        self.resize(1420, 880)

        self.backend = RpsBackend(config, self)
        self._settings = QSettings("tphzz", "rps_client_gui")
        self._float_plugin_windows = bool(
            self._settings.value("window/float_plugin_windows", True, type=bool)
        )
        # Windows uses a zero-IPC Win32 HWND_TOP Z-order lift; macOS & Linux sync
        # per-window always-on-top over gRPC while the workbench is active.
        self._use_ipc_floating = os.name != "nt"

        self._float_timer = QTimer(self)
        self._float_timer.setSingleShot(True)
        self._float_timer.setInterval(15)
        self._float_timer.timeout.connect(self._float_open_plugin_windows)

        self._build_menu()
        self._build_central()

        app_inst = QApplication.instance()
        if app_inst is not None:
            app_inst.installEventFilter(self)

        self.backend.log_message.connect(self._append_log)

        # Periodic status heartbeat (uptime + scan state)
        self._status_timer = QTimer(self)
        self._status_timer.setInterval(4000)
        self._status_timer.timeout.connect(self._heartbeat_status)
        self._status_timer.start()

        geom = self._settings.value("window/geometry")
        if geom is not None:
            self.restoreGeometry(geom)

        if auto_connect:
            QTimer.singleShot(50, self.backend.connect_server)

    def _build_menu(self) -> None:
        mb = self.menuBar()

        file_menu = mb.addMenu("&File")
        act_refresh = QAction("Refresh All", self)
        act_refresh.setShortcut("F5")
        act_refresh.triggered.connect(self.backend.refresh_all)
        file_menu.addAction(act_refresh)
        file_menu.addSeparator()
        act_quit = QAction("Quit", self)
        act_quit.setShortcut("Ctrl+Q")
        act_quit.triggered.connect(self.close)
        file_menu.addAction(act_quit)

        view_menu = mb.addMenu("&View")
        self.act_float_plugins = QAction("Float Plugin Windows Above Workbench", self)
        self.act_float_plugins.setCheckable(True)
        self.act_float_plugins.setChecked(self._float_plugin_windows)
        self.act_float_plugins.setToolTip(
            "Keep open native plugin GUIs above the workbench window when clicking Play/Loop/controls "
            "(without forcing global Always-on-Top over other apps)"
        )
        self.act_float_plugins.toggled.connect(self._on_float_plugins_toggled)
        view_menu.addAction(self.act_float_plugins)

        tools_menu = mb.addMenu("&Tools")
        act_save_path = QAction("Save Running Plugin State by Path…", self)
        act_save_path.triggered.connect(self._tool_save_state_by_path)
        tools_menu.addAction(act_save_path)

        act_load_path = QAction("Load Running Plugin State by Path…", self)
        act_load_path.triggered.connect(self._tool_load_state_by_path)
        tools_menu.addAction(act_load_path)

        tools_menu.addSeparator()
        act_live_swap = QAction("Live Swap Active Graph JSON (SwapGraphLive)…", self)
        act_live_swap.triggered.connect(self._tool_swap_graph_live)
        tools_menu.addAction(act_live_swap)

    def _build_central(self) -> None:
        central = QWidget(self)
        self.setCentralWidget(central)
        root = QVBoxLayout(central)
        root.setContentsMargins(0, 0, 0, 0)
        root.setSpacing(0)

        self.server_bar = ServerBar(self.backend, self)
        self.server_bar.reconnect_requested.connect(self.backend.connect_server)
        root.addWidget(self.server_bar)

        v_split = QSplitter(Qt.Orientation.Vertical)

        self.tabs = QTabWidget()
        self.graph_tab = GraphWorkbenchTab(self.backend, self)
        self.host_tab = PluginHostTab(self.backend, self)
        self.scanner_tab = ScannerTab(self.backend, self)

        self.tabs.addTab(self.graph_tab, "Graph Workbench")
        self.tabs.addTab(self.host_tab, "Single-Plugin Host")
        self.tabs.addTab(self.scanner_tab, "Scanner & Plugin Library")

        # Cross-tab navigation from Scanner catalog
        self.scanner_tab.add_plugin_to_graph.connect(self._on_add_plugin_to_graph)
        self.scanner_tab.open_plugin_in_host.connect(self._on_open_plugin_in_host)

        # Keep selected WAV file in sync across Graph Workbench and Single-Plugin Host
        self.graph_tab.audio_bar.wav_path_changed.connect(self.host_tab.audio_bar.set_wav_path)
        self.host_tab.audio_bar.wav_path_changed.connect(self.graph_tab.audio_bar.set_wav_path)

        # Sync cross-platform floating state whenever a new native plugin GUI opens
        self.graph_tab.plugin_gui_opened.connect(self._on_plugin_gui_opened)
        self.host_tab.plugin_gui_opened.connect(self._on_plugin_gui_opened)

        v_split.addWidget(self.tabs)

        # Bottom collapsible Activity / RPC log
        log_panel = QWidget()
        log_layout = QVBoxLayout(log_panel)
        log_layout.setContentsMargins(6, 2, 6, 4)
        log_layout.setSpacing(2)
        log_hdr = QHBoxLayout()
        log_hdr.addWidget(QLabel("Activity / RPC Log"))
        log_hdr.addStretch()
        clear_btn = QPushButton("Clear")
        clear_btn.setFixedHeight(20)
        clear_btn.clicked.connect(lambda: self.log_console.clear())
        log_hdr.addWidget(clear_btn)
        log_layout.addLayout(log_hdr)

        self.log_console = QPlainTextEdit()
        self.log_console.setReadOnly(True)
        self.log_console.setFont(mono_font(8.3))
        self.log_console.setMaximumBlockCount(1500)
        log_layout.addWidget(self.log_console)

        v_split.addWidget(log_panel)
        v_split.setSizes([720, 110])
        root.addWidget(v_split, stretch=1)

    def _on_add_plugin_to_graph(self, plugin) -> None:
        self.tabs.setCurrentWidget(self.graph_tab)
        self.graph_tab.add_plugin_from_catalog(plugin)

    def _on_open_plugin_in_host(self, plugin) -> None:
        self.tabs.setCurrentWidget(self.host_tab)
        self.host_tab.load_plugin_from_catalog(plugin)

    def _heartbeat_status(self) -> None:
        if self.backend.is_connected:
            self.backend.refresh_status()

    def _append_log(self, level: str, msg: str) -> None:
        ts = time.strftime("%H:%M:%S")
        tag = level.upper().ljust(4)
        self.log_console.appendPlainText(f"[{ts}] [{tag}] {msg}")

    # --- Tools menu parity with CLI save-state / load-state & SwapGraphLive ---

    def _tool_save_state_by_path(self) -> None:
        if not self.backend.client:
            return
        plugin_path, ok = QInputDialog.getText(
            self, "Save Plugin State", "Running plugin path (exact DB path):"
        )
        if not ok or not plugin_path.strip():
            return
        out_path, _ = QFileDialog.getSaveFileName(self, "Save State File", "plugin.state", "State Files (*.state *.bin);;All Files (*)")
        if not out_path:
            return
        pp = plugin_path.strip()

        def _work():
            assert self.backend.client is not None
            return self.backend.client.get_plugin_state(pp)

        def _done(resp) -> None:
            if resp.success:
                with open(out_path, "wb") as f:
                    f.write(resp.state_data)
                self._append_log("ok", f"Saved {len(resp.state_data)}B state for {pp} → {out_path}")
            else:
                self._append_log("err", f"GetPluginState failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _tool_load_state_by_path(self) -> None:
        if not self.backend.client:
            return
        plugin_path, ok = QInputDialog.getText(
            self, "Load Plugin State", "Running plugin path (exact DB path):"
        )
        if not ok or not plugin_path.strip():
            return
        in_path, _ = QFileDialog.getOpenFileName(self, "Select State File", "", "State Files (*.state *.bin);;All Files (*)")
        if not in_path:
            return
        with open(in_path, "rb") as f:
            blob = f.read()
        pp = plugin_path.strip()

        def _work():
            assert self.backend.client is not None
            return self.backend.client.set_plugin_state(pp, blob)

        def _done(resp) -> None:
            if resp.success:
                self._append_log("ok", f"Restored {len(blob)}B state for {pp}")
            else:
                self._append_log("err", f"SetPluginState failed: {resp.error}")

        self.backend.run_async(_work, _done)

    def _tool_swap_graph_live(self) -> None:
        if not self.backend.client or not self.graph_tab._current_graph_id:
            self._append_log("warn", "Select an active single-slice graph first.")
            return
        gid = self.graph_tab._current_graph_id

        def _fetch():
            assert self.backend.client is not None
            return self.backend.client.save_graph(gid)

        def _open_dlg(resp) -> None:
            if not resp.success:
                self._append_log("err", f"Could not fetch graph JSON: {resp.error}")
                return
            try:
                env = json.loads(resp.graph_json)
                graph_obj = env.get("graph", env)
                pretty = json.dumps(graph_obj, indent=2)
            except (json.JSONDecodeError, TypeError, AttributeError):
                pretty = resp.graph_json
            dlg = _SwapGraphDialog(gid, pretty, self)
            if dlg.exec() != QDialog.DialogCode.Accepted:
                return
            updated = dlg.json_text()

            def _swap():
                assert self.backend.client is not None
                return self.backend.client.swap_graph_live(gid, updated)

            def _swap_done(sresp) -> None:
                if sresp.success:
                    self._append_log("ok", f"SwapGraphLive succeeded on '{gid}'")
                    self.graph_tab.refresh_current_graph()
                else:
                    self._append_log("err", f"SwapGraphLive failed: {sresp.error}")

            self.backend.run_async(_swap, _swap_done)

        self.backend.run_async(_fetch, _open_dlg)

    def _should_float_plugin_windows(self) -> bool:
        return (
            self._float_plugin_windows
            and self.isActiveWindow()
            and QApplication.activeModalWidget() is None
            and QApplication.activePopupWidget() is None
        )

    def _sync_ipc_floating_state(
        self, *, force_off: bool = False, synchronous: bool = False
    ) -> int:
        desired = False if force_off else self._should_float_plugin_windows()
        sent = self.graph_tab.set_open_guis_always_on_top(desired, synchronous=synchronous)
        sent += self.host_tab.set_open_guis_always_on_top(desired, synchronous=synchronous)
        return sent

    def _on_plugin_gui_opened(self) -> None:
        if self._use_ipc_floating and self._should_float_plugin_windows():
            self._sync_ipc_floating_state()

    def _on_float_plugins_toggled(self, checked: bool) -> None:
        self._float_plugin_windows = checked
        self._settings.setValue("window/float_plugin_windows", checked)
        self._settings.sync()
        if self._use_ipc_floating:
            self._sync_ipc_floating_state(force_off=not checked)
        elif checked:
            self._float_timer.start()

    def _float_open_plugin_windows(self) -> None:
        if self._use_ipc_floating:
            self._sync_ipc_floating_state()
            return
        if not self._should_float_plugin_windows():
            return
        g_pids, g_titles = self.graph_tab.open_plugin_gui_targets()
        h_pids, h_titles = self.host_tab.open_plugin_gui_targets()
        pids = g_pids | h_pids
        titles = g_titles | h_titles
        if pids or titles:
            float_plugin_windows(pids, titles)

    def eventFilter(self, watched: QObject, event: QEvent) -> bool:
        etype = event.type()
        if self._use_ipc_floating:
            if etype == QEvent.Type.WindowDeactivate and watched is self:
                # Immediately drop always-on-top when leaving the workbench so native
                # OS dialogs (e.g. macOS NSOpenPanel) or Cmd+Tab targets aren't covered.
                self._sync_ipc_floating_state(force_off=True)
            elif self._float_plugin_windows and (
                etype in (QEvent.Type.ApplicationActivate, QEvent.Type.ApplicationDeactivate)
                or (
                    etype in (QEvent.Type.WindowActivate, QEvent.Type.Show, QEvent.Type.Hide)
                    and (watched is self or (isinstance(watched, QWidget) and watched.isWindow()))
                )
            ):
                self._float_timer.start()
        elif self._float_plugin_windows and etype in (
            QEvent.Type.WindowActivate,
            QEvent.Type.MouseButtonPress,
            QEvent.Type.MouseButtonRelease,
            QEvent.Type.NonClientAreaMouseButtonPress,
        ):
            is_own_window = watched is self or (
                isinstance(watched, QWidget) and watched.window() is self
            )
            if is_own_window:
                self._float_timer.start()
        return super().eventFilter(watched, event)

    def closeEvent(self, event) -> None:
        self._status_timer.stop()
        self._float_timer.stop()
        app_inst = QApplication.instance()
        if app_inst is not None:
            app_inst.removeEventFilter(self)
        if self._use_ipc_floating:
            self._sync_ipc_floating_state(force_off=True, synchronous=True)
        self._settings.setValue("window/geometry", self.saveGeometry())
        self.graph_tab.shutdown_cleanup()
        self.host_tab.shutdown_cleanup()
        self.backend.shutdown_and_cleanup(shutdown_remote=False)
        super().closeEvent(event)


def launch_gui(config: ConnectionConfig) -> int:
    app = QApplication.instance() or QApplication(sys.argv)
    assert isinstance(app, QApplication)
    apply_dark_theme(app)
    win = MainWindow(config)

    # Ensure managed rps-server subprocess is always cleaned up on Ctrl+C / SIGTERM / exit
    def _cleanup() -> None:
        win.backend.shutdown_and_cleanup(shutdown_remote=False)

    atexit.register(_cleanup)

    def _on_signal(_signum, _frame) -> None:
        win.close()
        app.quit()

    signal.signal(signal.SIGINT, _on_signal)
    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, _on_signal)

    # Periodic wake-up so Python delivers SIGINT while inside Qt's C++ event loop
    sig_timer = QTimer(win)
    sig_timer.setInterval(250)
    sig_timer.timeout.connect(lambda: None)
    sig_timer.start()

    win.show()
    try:
        return app.exec()
    finally:
        atexit.unregister(_cleanup)
        _cleanup()
