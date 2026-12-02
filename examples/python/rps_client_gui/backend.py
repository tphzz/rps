"""Thread-safe gRPC backend controller and server lifecycle manager for rps_client_gui."""

from __future__ import annotations

import logging
import os
import shutil
import threading
import traceback
from collections.abc import Callable
from dataclasses import dataclass
from typing import Any

import grpc
from PySide6.QtCore import QObject, QRunnable, QThreadPool, Signal

from rps_client.client import RpsClient
from rps_client.server_manager import ServerManager
from rps_client_gui.models import GraphDetailModel, GraphSummary, PluginEntry

logger = logging.getLogger(__name__)


@dataclass
class ConnectionConfig:
    server_addr: str | None = None
    server_bin: str | None = None
    port: int = 50051
    db: str | None = None
    sample_rate: int = 48000
    block_size: int = 128
    channels: int = 2
    audio_device: str = ""


def find_server_bin() -> str | None:
    """Locate rps-server binary next to examples/python, in CWD, build dirs, or on PATH."""
    names = ["rps-server.exe", "rps-server"] if os.name == "nt" else ["rps-server", "rps-server.exe"]
    pkg_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    repo_root = os.path.dirname(os.path.dirname(pkg_dir))
    search_dirs = [
        os.getcwd(),
        pkg_dir,
        os.path.join(repo_root, "build", "apps", "rps-server"),
        os.path.join(repo_root, "build", "apps", "rps-server", "Release"),
        os.path.join(repo_root, "build-vc", "apps", "rps-server", "Release"),
        os.path.join(repo_root, "build-clang", "apps", "rps-server", "Release"),
    ]
    for d in search_dirs:
        for name in names:
            path = os.path.join(d, name)
            if os.path.isfile(path):
                return path
    for name in names:
        found = shutil.which(name)
        if found:
            return found
    return None


class _TaskSignals(QObject):
    finished = Signal(object)
    failed = Signal(str)


class _RpcTask(QRunnable):
    def __init__(self, fn: Callable[[], Any]):
        super().__init__()
        self.fn = fn
        self.signals = _TaskSignals()
        self.setAutoDelete(True)

    def run(self) -> None:
        try:
            res = self.fn()
            self.signals.finished.emit(res)
        except Exception as exc:  # noqa: BLE001
            self.signals.failed.emit(f"{exc}")


class RpsBackend(QObject):
    """Owns the RpsClient & optional managed ServerManager with async Qt dispatch."""

    connected_changed = Signal(bool, str)       # (is_connected, display_addr)
    status_updated = Signal(object)             # GetStatusResponse
    plugins_updated = Signal(list)              # list[PluginEntry]
    graphs_updated = Signal(list)               # list[GraphSummary]
    audio_devices_updated = Signal(list)        # list[AudioDeviceEntry]
    log_message = Signal(str, str)              # (level: info|ok|warn|err, message)

    def __init__(self, config: ConnectionConfig, parent: QObject | None = None):
        super().__init__(parent)
        self.config = config
        self._manager: ServerManager | None = None
        self._client: RpsClient | None = None
        self._managed = False
        self._active_addr = ""
        self._pool = QThreadPool.globalInstance()
        self._lock = threading.Lock()
        self._pending_tasks: set[_RpcTask] = set()

    @property
    def is_connected(self) -> bool:
        return self._client is not None

    @property
    def is_managed(self) -> bool:
        return self._managed

    @property
    def active_address(self) -> str:
        return self._active_addr

    @property
    def client(self) -> RpsClient | None:
        return self._client

    def run_async(
        self,
        fn: Callable[[], Any],
        on_done: Callable[[Any], None] | None = None,
        on_error: Callable[[str], None] | None = None,
    ) -> None:
        task = _RpcTask(fn)
        self._pending_tasks.add(task)

        def _cleanup_done(res: Any) -> None:
            self._pending_tasks.discard(task)
            if on_done:
                on_done(res)

        def _cleanup_err(msg: str) -> None:
            self._pending_tasks.discard(task)
            if on_error:
                on_error(msg)
            else:
                self.log_message.emit("err", msg)

        task.signals.finished.connect(_cleanup_done)
        task.signals.failed.connect(_cleanup_err)
        self._pool.start(task)

    def connect_server(self, config: ConnectionConfig | None = None) -> None:
        if config is not None:
            self.config = config

        def _work() -> tuple[str, bool]:
            self._disconnect_sync()
            cfg = self.config
            if cfg.server_addr:
                client = RpsClient(cfg.server_addr)
                client.connect()
                client.get_status()
                with self._lock:
                    self._client = client
                    self._managed = False
                    self._active_addr = cfg.server_addr
                return cfg.server_addr, False

            server_bin = cfg.server_bin or find_server_bin()
            if not server_bin:
                raise FileNotFoundError(
                    "Cannot locate rps-server binary. Pass --server-bin or connect with --server."
                )
            self.log_message.emit("info", f"Starting rps-server ({server_bin}) on port {cfg.port}...")
            mgr = ServerManager(
                server_bin=server_bin,
                port=cfg.port,
                db=cfg.db,
                install_signal_handlers=False,
            )
            mgr.start()
            addr = mgr.uds_address
            client = RpsClient(addr)
            client.connect()
            client.get_status()
            with self._lock:
                self._manager = mgr
                self._client = client
                self._managed = True
                self._active_addr = addr
            return addr, True

        def _done(result: tuple[str, bool]) -> None:
            addr, managed = result
            mode = "managed (UDS)" if managed else "remote"
            self.log_message.emit("ok", f"Connected to rps-server [{mode}]: {addr}")
            self.connected_changed.emit(True, f"{addr} ({mode})")
            self.refresh_all()

        def _err(msg: str) -> None:
            self.log_message.emit("err", f"Server connection failed: {msg}")
            self.connected_changed.emit(False, "Disconnected")

        self.run_async(_work, _done, _err)

    def _disconnect_sync(self) -> None:
        with self._lock:
            client = self._client
            mgr = self._manager
            self._client = None
            self._manager = None
            self._managed = False
            self._active_addr = ""
        if client is not None:
            try:
                client.close()
            except (grpc.RpcError, OSError, RuntimeError) as exc:
                logger.debug("Ignored client.close() error during disconnect: %s", exc)
        if mgr is not None:
            try:
                mgr.stop()
            except (OSError, RuntimeError) as exc:
                logger.debug("Ignored ServerManager.stop() error during disconnect: %s", exc)

    def shutdown_and_cleanup(self, shutdown_remote: bool = False) -> None:
        with self._lock:
            client = self._client
            mgr = self._manager
            managed = self._managed
        had_connection = client is not None or mgr is not None
        if client is not None and (shutdown_remote and not managed):
            try:
                client.shutdown()
            except (grpc.RpcError, OSError, RuntimeError) as exc:
                logger.debug("Ignored remote shutdown error during cleanup: %s", exc)
        self._disconnect_sync()
        if had_connection:
            self.connected_changed.emit(False, "Disconnected")

    def shutdown_server(self) -> None:
        def _work() -> None:
            with self._lock:
                client = self._client
            if client:
                client.shutdown()
            self._disconnect_sync()

        def _done(_: Any) -> None:
            self.log_message.emit("warn", "rps-server shut down.")
            self.connected_changed.emit(False, "Disconnected")

        self.run_async(_work, _done)

    def refresh_status(self) -> None:
        def _work():
            c = self._require_client()
            return c.get_status()

        self.run_async(_work, lambda resp: self.status_updated.emit(resp))

    def refresh_plugins(self, format_filter: str = "") -> None:
        def _work() -> list[PluginEntry]:
            c = self._require_client()
            return [PluginEntry.from_proto(p) for p in c.list_plugins(format_filter=format_filter)]

        self.run_async(_work, lambda items: self.plugins_updated.emit(items))

    def refresh_graphs(self) -> None:
        def _work() -> list[GraphSummary]:
            c = self._require_client()
            return [GraphSummary.from_proto(g) for g in c.list_graphs()]

        self.run_async(_work, lambda items: self.graphs_updated.emit(items))

    def refresh_audio_devices(self) -> None:
        def _work() -> list:
            c = self._require_client()
            return list(c.list_audio_devices())

        self.run_async(_work, lambda devs: self.audio_devices_updated.emit(devs))

    def refresh_all(self) -> None:
        self.refresh_status()
        self.refresh_plugins()
        self.refresh_graphs()
        self.refresh_audio_devices()

    def fetch_graph_detail(
        self,
        graph_id: str,
        preview_strategy: str = "",
        on_done: Callable[[GraphDetailModel], None] | None = None,
        on_error: Callable[[str], None] | None = None,
    ) -> None:
        def _work() -> GraphDetailModel:
            c = self._require_client()
            resp = c.get_graph_detail(graph_id, preview_strategy=preview_strategy)
            return GraphDetailModel.from_proto(resp)

        self.run_async(_work, on_done, on_error)

    def _require_client(self) -> RpsClient:
        with self._lock:
            if self._client is None:
                raise RuntimeError("Not connected to rps-server")
            return self._client

    def format_exception(self, exc: Exception) -> str:
        return "".join(traceback.format_exception_only(type(exc), exc)).strip()
