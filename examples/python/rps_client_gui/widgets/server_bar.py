"""Top server status & connection toolbar widget."""

from __future__ import annotations

from PySide6.QtCore import Signal
from PySide6.QtWidgets import (
    QDialog,
    QDialogButtonBox,
    QFormLayout,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QPushButton,
    QSpinBox,
    QWidget,
)

from rps_client_gui.backend import ConnectionConfig, RpsBackend
from rps_client_gui.theme import COLOR_ERR, COLOR_OK, COLOR_WARN, mono_font


class ConnectionDialog(QDialog):
    """Dialog to edit server connection / managed spawn parameters."""

    def __init__(self, current: ConnectionConfig, parent: QWidget | None = None):
        super().__init__(parent)
        self.setWindowTitle("RPS Server Connection")
        self.resize(520, 220)

        layout = QFormLayout(self)

        self.server_edit = QLineEdit(current.server_addr or "")
        self.server_edit.setPlaceholderText("Leave empty to auto-spawn managed rps-server")
        layout.addRow("Remote Server (host:port):", self.server_edit)

        self.server_bin_edit = QLineEdit(current.server_bin or "")
        self.server_bin_edit.setPlaceholderText("Auto-detect rps-server binary")
        layout.addRow("Server Binary (--server-bin):", self.server_bin_edit)

        self.port_spin = QSpinBox()
        self.port_spin.setRange(1024, 65535)
        self.port_spin.setValue(current.port)
        layout.addRow("Port (--port):", self.port_spin)

        self.db_edit = QLineEdit(current.db or "")
        self.db_edit.setPlaceholderText(
            "Default: RPS_DB_PATH or %LOCALAPPDATA%\\tphzz\\rps\\rps-plugins.db"
        )
        layout.addRow("Database Override (--db):", self.db_edit)

        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.accepted.connect(self.accept)
        buttons.rejected.connect(self.reject)
        layout.addRow(buttons)
        self._base = current

    def result_config(self) -> ConnectionConfig:
        return ConnectionConfig(
            server_addr=self.server_edit.text().strip() or None,
            server_bin=self.server_bin_edit.text().strip() or None,
            port=self.port_spin.value(),
            db=self.db_edit.text().strip() or None,
            sample_rate=self._base.sample_rate,
            block_size=self._base.block_size,
            channels=self._base.channels,
            audio_device=self._base.audio_device,
        )


class ServerBar(QWidget):
    """Compact persistent top status strip showing server connection, state, uptime, and DB."""

    reconnect_requested = Signal(object)  # ConnectionConfig

    def __init__(self, backend: RpsBackend, parent: QWidget | None = None):
        super().__init__(parent)
        self.backend = backend

        layout = QHBoxLayout(self)
        layout.setContentsMargins(8, 4, 8, 4)
        layout.setSpacing(10)

        self.conn_dot = QLabel("●")
        self.conn_dot.setStyleSheet(f"color: {COLOR_ERR}; font-size: 12pt;")
        layout.addWidget(self.conn_dot)

        self.conn_label = QLabel("Connecting...")
        self.conn_label.setFont(mono_font(9.0))
        layout.addWidget(self.conn_label)

        self.state_badge = QLabel("OFFLINE")
        self.state_badge.setStyleSheet(
            "padding: 2px 8px; border-radius: 3px; background: #374151; font-weight: 600;"
        )
        layout.addWidget(self.state_badge)

        self.uptime_label = QLabel("Uptime: —")
        self.uptime_label.setStyleSheet("color: #9CA3AF;")
        layout.addWidget(self.uptime_label)

        self.db_label = QLabel("DB: —")
        self.db_label.setFont(mono_font(8.5))
        self.db_label.setStyleSheet("color: #93C5FD;")
        layout.addWidget(self.db_label, stretch=1)

        self.refresh_btn = QPushButton("Refresh Status")
        self.refresh_btn.clicked.connect(self.backend.refresh_all)
        layout.addWidget(self.refresh_btn)

        self.connect_btn = QPushButton("Connection…")
        self.connect_btn.clicked.connect(self._open_connection_dialog)
        layout.addWidget(self.connect_btn)

        self.shutdown_btn = QPushButton("Shutdown Server")
        self.shutdown_btn.setProperty("accent", "danger")
        self.shutdown_btn.clicked.connect(self.backend.shutdown_server)
        layout.addWidget(self.shutdown_btn)

        backend.connected_changed.connect(self._on_connected_changed)
        backend.status_updated.connect(self._on_status_updated)

    def _on_connected_changed(self, connected: bool, desc: str) -> None:
        self.conn_dot.setStyleSheet(
            f"color: {COLOR_OK if connected else COLOR_ERR}; font-size: 12pt;"
        )
        self.conn_label.setText(desc)
        self.refresh_btn.setEnabled(connected)
        self.shutdown_btn.setEnabled(connected)
        if not connected:
            self.state_badge.setText("OFFLINE")
            self.state_badge.setStyleSheet(
                "padding: 2px 8px; border-radius: 3px; background: #374151; font-weight: 600;"
            )
            self.uptime_label.setText("Uptime: —")

    def _on_status_updated(self, resp) -> None:
        is_scanning = resp.state == 1
        state_str = "SCANNING" if is_scanning else "IDLE"
        bg = COLOR_WARN if is_scanning else "#14532D"
        self.state_badge.setText(state_str)
        self.state_badge.setStyleSheet(
            f"padding: 2px 8px; border-radius: 3px; background: {bg}; color: #FFFFFF; font-weight: 600;"
        )
        uptime_s = resp.uptime_ms / 1000.0
        self.uptime_label.setText(f"Uptime: {uptime_s:.1f}s")
        self.db_label.setText(f"DB: {resp.db_path}")
        self.db_label.setToolTip(resp.db_path)

    def _open_connection_dialog(self) -> None:
        dlg = ConnectionDialog(self.backend.config, self)
        if dlg.exec() == QDialog.DialogCode.Accepted:
            self.reconnect_requested.emit(dlg.result_config())
