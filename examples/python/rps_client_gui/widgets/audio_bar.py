"""Shared Audio Harness widget: live/offline resampled WAV playback, format conversion, and meters."""

from __future__ import annotations

import array
import math
import os
import random
import threading
import time
from collections.abc import Callable
from pathlib import Path

import numpy as np
from PySide6.QtCore import QObject, QSettings, Signal
from PySide6.QtGui import QColor, QLinearGradient, QPainter
from PySide6.QtWidgets import (
    QComboBox,
    QFileDialog,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QPushButton,
    QVBoxLayout,
    QWidget,
)

from rps_client.rps_audio import AudioRing
from rps_client_gui.audio_io import (
    OUTPUT_WAV_FORMATS,
    RESAMPLE_QUALITIES,
    StreamingWavReader,
    WavInfo,
    adapt_channels,
    convert_wav_file,
    probe_wav,
    read_wav_any,
    resample_audio,
    write_wav_formatted,
)
from rps_client_gui.theme import mono_font


def compute_peak_stereo(block_bytes: bytes, num_channels: int) -> tuple[float, float]:
    """Compute linear peak amplitude [0..1+] for left and right channels from interleaved float32."""
    n_floats = len(block_bytes) // 4
    if n_floats == 0 or num_channels <= 0:
        return 0.0, 0.0
    vals = np.frombuffer(block_bytes, dtype="<f4", count=n_floats)
    ch = max(1, num_channels)
    if ch == 1:
        p = float(np.max(np.abs(vals)))
        return p, p
    n_frames = n_floats // ch
    if n_frames == 0:
        return 0.0, 0.0
    frames = vals[: n_frames * ch].reshape(n_frames, ch)
    return float(np.max(np.abs(frames[:, 0]))), float(np.max(np.abs(frames[:, 1])))


def _rms_db_np(arr: np.ndarray) -> str:
    if arr.size == 0:
        return "-inf dB"
    r = float(np.sqrt(np.mean(arr.astype(np.float64) ** 2)))
    if r < 1e-10:
        return "-inf dB"
    return f"{20.0 * math.log10(r):.1f} dB"


def build_test_signal(
    kind: str,
    sample_rate: int,
    num_channels: int,
    duration_s: float = 2.0,
) -> array.array:
    """Generate interleaved float32 developer test signal (sine / noise / unit impulse)."""
    n_frames = max(1, int(sample_rate * duration_s))
    out = array.array("f", [0.0] * (n_frames * num_channels))
    if kind == "1 kHz Sine":
        amp = 0.25
        for i in range(n_frames):
            v = amp * math.sin(2.0 * math.pi * 1000.0 * i / sample_rate)
            base = i * num_channels
            for c in range(num_channels):
                out[base + c] = v
    elif kind == "440 Hz Sine":
        amp = 0.25
        for i in range(n_frames):
            v = amp * math.sin(2.0 * math.pi * 440.0 * i / sample_rate)
            base = i * num_channels
            for c in range(num_channels):
                out[base + c] = v
    elif kind == "White Noise":
        rng = random.Random(42)
        for i in range(n_frames * num_channels):
            out[i] = rng.uniform(-0.18, 0.18)
    elif kind == "Unit Impulse":
        for c in range(num_channels):
            out[c] = 1.0
    return out


class StereoLevelMeter(QWidget):
    """Compact horizontal stereo peak meter (-60 dB .. 0 dB)."""

    def __init__(self, parent: QWidget | None = None):
        super().__init__(parent)
        self.setMinimumSize(130, 22)
        self.setMaximumHeight(24)
        self._left = 0.0
        self._right = 0.0

    def set_levels(self, left_lin: float, right_lin: float) -> None:
        self._left = self._lin_to_norm(left_lin)
        self._right = self._lin_to_norm(right_lin)
        self.update()

    def reset(self) -> None:
        self._left = 0.0
        self._right = 0.0
        self.update()

    @staticmethod
    def _lin_to_norm(lin: float) -> float:
        if lin <= 1e-6:
            return 0.0
        db = 20.0 * math.log10(lin)
        return max(0.0, min(1.0, (db + 60.0) / 60.0))

    def paintEvent(self, event) -> None:
        painter = QPainter(self)
        w = self.width()
        h = self.height()
        painter.fillRect(0, 0, w, h, QColor("#111318"))
        painter.setPen(QColor("#343A46"))
        painter.drawRect(0, 0, w - 1, h - 1)

        grad = QLinearGradient(0, 0, w, 0)
        grad.setColorAt(0.0, QColor("#16A34A"))
        grad.setColorAt(0.72, QColor("#22C55E"))
        grad.setColorAt(0.88, QColor("#FACC15"))
        grad.setColorAt(1.0, QColor("#EF4444"))

        bar_h = max(4, (h - 7) // 2)
        lw = int((w - 4) * self._left)
        rw = int((w - 4) * self._right)
        if lw > 0:
            painter.fillRect(2, 2, lw, bar_h, grad)
        if rw > 0:
            painter.fillRect(2, 4 + bar_h, rw, bar_h, grad)


class _AudioSignals(QObject):
    levels = Signal(float, float)
    status = Signal(str)
    finished = Signal(str)
    log = Signal(str, str)


class AudioHarnessWidget(QWidget):
    """Reusable audio transport & offline WAV processor with live/offline resampling and bit-depth export."""

    impulse_verify_requested = Signal()
    wav_path_changed = Signal(str)

    def __init__(
        self,
        *,
        allow_shm: bool = False,
        show_impulse_btn: bool = False,
        default_device: str = "sdl3",
        settings: QSettings | None = None,
        persist_settings: bool = True,
        parent: QWidget | None = None,
    ):
        super().__init__(parent)
        self._allow_shm = allow_shm
        self._default_device = default_device
        self._settings = settings if settings is not None else (
            QSettings("tphzz", "rps_client_gui") if persist_settings else None
        )
        self._last_wav_dir = ""
        self._restoring_settings = False
        self._signals = _AudioSignals(self)
        self._signals.levels.connect(self._on_levels)
        self._signals.status.connect(self._on_status)
        self._signals.finished.connect(self._on_finished)

        self._thread: threading.Thread | None = None
        self._stop_event = threading.Event()
        self._probed_wav: WavInfo | None = None

        # Runtime provider hooks set by owning tab
        self._target_provider: Callable[[], dict | None] | None = None
        self._config_provider: Callable[[], tuple[int, int]] | None = None

        self._build_ui(show_impulse_btn)
        self._restore_settings()

    @property
    def log_signal(self) -> Signal:
        return self._signals.log

    @property
    def is_running(self) -> bool:
        return self._thread is not None and self._thread.is_alive()

    def set_target_provider(self, fn: Callable[[], dict | None]) -> None:
        """Register callback returning current active audio target dict:
        {
            'mode': 'graph' | 'plugin',
            'client': RpsClient,
            'graph_id': str (if graph),
            'plugin_path': str (if plugin),
            'audio_ring': AudioRing | None (if plugin SHM),
            'sample_rate': int,
            'block_size': int,
            'num_channels': int,
        }
        """
        self._target_provider = fn

    def set_config_provider(self, fn: Callable[[], tuple[int, int]]) -> None:
        """Register callback returning current configured (sample_rate, num_channels) even when inactive."""
        self._config_provider = fn
        self.refresh_format_info()

    def set_audio_devices(self, devices: list) -> None:
        cur = self.device_combo.currentData()
        self.device_combo.clear()
        self.device_combo.addItem("Offline (No Device)", "")
        backends_seen: set[str] = set()
        for d in devices:
            b = d.backend.lower()
            if b and b not in backends_seen:
                backends_seen.add(b)
                self.device_combo.addItem(f"{d.backend} ({d.name})", b)
        if "sdl3" not in backends_seen:
            self.device_combo.addItem("SDL3 (default)", "sdl3")

        target = cur if cur is not None else self._default_device
        idx = self.device_combo.findData(target)
        if idx >= 0:
            self.device_combo.setCurrentIndex(idx)

    def selected_audio_device(self) -> str:
        return str(self.device_combo.currentData() or "")

    def selected_resample_quality(self) -> str:
        return str(self.resample_combo.currentData() or "HQ")

    def selected_output_format(self) -> tuple[int, str, str]:
        """Return (bit_depth, sample_format, label) for WAV output export."""
        data = self.format_combo.currentData()
        if isinstance(data, tuple) and len(data) == 2:
            return int(data[0]), str(data[1]), self.format_combo.currentText()
        return 24, "pcm", "24-bit PCM"

    def _current_target_sr_ch(self) -> tuple[int, int]:
        if self._target_provider:
            t = self._target_provider()
            if t:
                return int(t["sample_rate"]), int(t["num_channels"])
        if self._config_provider:
            return self._config_provider()
        return 48000, 2

    def _build_ui(self, show_impulse_btn: bool) -> None:
        root = QVBoxLayout(self)
        root.setContentsMargins(6, 4, 6, 4)
        root.setSpacing(4)

        row1 = QHBoxLayout()
        row1.setSpacing(6)

        row1.addWidget(QLabel("Source:"))
        self.source_combo = QComboBox()
        self.source_combo.addItems(["WAV File", "1 kHz Sine", "440 Hz Sine", "White Noise", "Unit Impulse"])
        self.source_combo.currentTextChanged.connect(self._on_source_changed)
        row1.addWidget(self.source_combo)

        self.wav_edit = QLineEdit()
        self.wav_edit.setPlaceholderText("Select input .wav file (PCM 8/16/24/32 or IEEE Float)…")
        self.wav_edit.textChanged.connect(self._on_wav_path_changed)
        row1.addWidget(self.wav_edit, stretch=1)

        self.browse_btn = QPushButton("Browse…")
        self.browse_btn.clicked.connect(self._browse_wav)
        row1.addWidget(self.browse_btn)

        row1.addWidget(QLabel("Resample:"))
        self.resample_combo = QComboBox()
        for label, key in RESAMPLE_QUALITIES:
            self.resample_combo.addItem(label, key)
        self.resample_combo.setToolTip(
            "Live & offline libsoxr sample-rate conversion to match target graph/plugin sample rate"
        )
        self.resample_combo.currentIndexChanged.connect(self._on_resample_changed)
        row1.addWidget(self.resample_combo)

        row1.addWidget(QLabel("Out Bit Depth:"))
        self.format_combo = QComboBox()
        for label, depth, fmt in OUTPUT_WAV_FORMATS:
            self.format_combo.addItem(label, (depth, fmt))
        self.format_combo.setToolTip("Bit depth / sample format for Offline Process & Resample WAV export")
        self.format_combo.currentIndexChanged.connect(self._on_format_changed)
        row1.addWidget(self.format_combo)

        if self._allow_shm:
            row1.addWidget(QLabel("Transport:"))
            self.transport_combo = QComboBox()
            self.transport_combo.addItems(["Shared Memory (SHM)", "gRPC StreamAudio"])
            row1.addWidget(self.transport_combo)
        else:
            self.transport_combo = None

        row1.addWidget(QLabel("Device:"))
        self.device_combo = QComboBox()
        self.device_combo.addItem("Offline (No Device)", "")
        self.device_combo.addItem("SDL3 (default)", "sdl3")
        if self._default_device:
            idx = self.device_combo.findData(self._default_device)
            if idx >= 0:
                self.device_combo.setCurrentIndex(idx)
        row1.addWidget(self.device_combo)
        root.addLayout(row1)

        # Compact WAV source -> target format & resampling readout bar
        self.format_info_label = QLabel("")
        self.format_info_label.setFont(mono_font(8.3))
        self.format_info_label.setStyleSheet(
            "padding: 2px 8px; background: #171B24; border: 1px solid #2A3140; "
            "border-radius: 3px; color: #9CA3AF;"
        )
        self.format_info_label.setVisible(False)
        root.addWidget(self.format_info_label)

        row2 = QHBoxLayout()
        row2.setSpacing(6)

        self.play_btn = QPushButton("▶ Play")
        self.play_btn.setProperty("accent", "success")
        self.play_btn.clicked.connect(lambda: self._start_playback(looped=False))
        row2.addWidget(self.play_btn)

        self.loop_btn = QPushButton("⟳ Loop")
        self.loop_btn.setProperty("accent", "primary")
        self.loop_btn.clicked.connect(lambda: self._start_playback(looped=True))
        row2.addWidget(self.loop_btn)

        self.stop_btn = QPushButton("■ Stop")
        self.stop_btn.setProperty("accent", "danger")
        self.stop_btn.setEnabled(False)
        self.stop_btn.clicked.connect(self.stop)
        row2.addWidget(self.stop_btn)

        self.offline_btn = QPushButton("Process Offline (WAV)")
        self.offline_btn.clicked.connect(self._process_offline)
        row2.addWidget(self.offline_btn)

        self.resample_export_btn = QPushButton("Resample WAV…")
        self.resample_export_btn.setToolTip(
            "Directly resample & convert the selected WAV file to the target SR / channels / bit depth"
        )
        self.resample_export_btn.clicked.connect(self._resample_wav_direct)
        row2.addWidget(self.resample_export_btn)

        if show_impulse_btn:
            self.impulse_btn = QPushButton("Measure PDC Impulse")
            self.impulse_btn.setProperty("accent", "warn")
            self.impulse_btn.setToolTip(
                "Send a unit impulse through the active graph and compare measured delay vs reported total latency"
            )
            self.impulse_btn.clicked.connect(self.impulse_verify_requested.emit)
            row2.addWidget(self.impulse_btn)

        self.meter = StereoLevelMeter()
        row2.addWidget(self.meter)

        self.status_label = QLabel("Audio idle")
        self.status_label.setFont(mono_font(8.5))
        self.status_label.setStyleSheet("color: #9CA3AF;")
        row2.addWidget(self.status_label, stretch=1)

        root.addLayout(row2)

    def _restore_settings(self) -> None:
        if self._settings is None:
            return
        self._restoring_settings = True
        try:
            saved_dir = str(self._settings.value("audio/last_wav_dir", "") or "")
            if saved_dir and os.path.isdir(saved_dir):
                self._last_wav_dir = saved_dir

            saved_wav = str(self._settings.value("audio/last_wav_path", "") or "")
            if saved_wav and os.path.isfile(saved_wav):
                self._last_wav_dir = os.path.dirname(saved_wav)
                self.wav_edit.setText(saved_wav)

            saved_q = str(self._settings.value("audio/resample_quality", "") or "")
            if saved_q:
                idx = self.resample_combo.findData(saved_q)
                if idx >= 0:
                    self.resample_combo.setCurrentIndex(idx)

            saved_fmt = str(self._settings.value("audio/output_format", "") or "")
            if saved_fmt:
                idx = self.format_combo.findText(saved_fmt)
                if idx >= 0:
                    self.format_combo.setCurrentIndex(idx)
        finally:
            self._restoring_settings = False
        self.refresh_format_info()

    def set_wav_path(self, path: str) -> None:
        """Programmatically set the WAV path without causing feedback loops across tabs."""
        if self.wav_edit.text().strip() == path:
            return
        prev = self._restoring_settings
        self._restoring_settings = True
        try:
            self.wav_edit.setText(path)
            if path and os.path.isfile(path):
                self._last_wav_dir = os.path.dirname(path)
        finally:
            self._restoring_settings = prev
        self.refresh_format_info()

    def _on_resample_changed(self, _idx: int) -> None:
        if self._settings is not None and not self._restoring_settings:
            self._settings.setValue("audio/resample_quality", self.selected_resample_quality())
            self._settings.sync()
        self.refresh_format_info()

    def _on_format_changed(self, _idx: int) -> None:
        if self._settings is not None and not self._restoring_settings:
            self._settings.setValue("audio/output_format", self.format_combo.currentText())
            self._settings.sync()
        self.refresh_format_info()

    def _on_source_changed(self, text: str) -> None:
        is_wav = text == "WAV File"
        self.wav_edit.setEnabled(is_wav)
        self.browse_btn.setEnabled(is_wav)
        self.resample_export_btn.setEnabled(is_wav and not self.is_running)
        self.refresh_format_info()

    def _browse_wav(self) -> None:
        cur = self.wav_edit.text().strip()
        start_dir = ""
        if cur:
            cand = cur if os.path.isdir(cur) else os.path.dirname(cur)
            if cand and os.path.isdir(cand):
                start_dir = cand
        if not start_dir and self._last_wav_dir and os.path.isdir(self._last_wav_dir):
            start_dir = self._last_wav_dir
        path, _ = QFileDialog.getOpenFileName(
            self, "Select WAV Audio File", start_dir, "WAV Files (*.wav);;All Files (*)"
        )
        if path:
            self.wav_edit.setText(path)

    def _on_wav_path_changed(self, text: str) -> None:
        path = text.strip()
        if path and os.path.isfile(path):
            self._last_wav_dir = os.path.dirname(path)
            if self._settings is not None and not self._restoring_settings:
                self._settings.setValue("audio/last_wav_path", path)
                self._settings.setValue("audio/last_wav_dir", self._last_wav_dir)
                self._settings.sync()
            if not self._restoring_settings:
                self.wav_path_changed.emit(path)
        self.refresh_format_info()

    def refresh_format_info(self) -> None:
        """Probe selected WAV (if any) and show live source -> target conversion readout."""
        if self.source_combo.currentText() != "WAV File":
            self._probed_wav = None
            self.format_info_label.setVisible(False)
            return

        path = self.wav_edit.text().strip()
        if not path:
            self._probed_wav = None
            self.format_info_label.setVisible(False)
            return

        if not os.path.isfile(path):
            self._probed_wav = None
            self.format_info_label.setText(f"WAV not found: {path}")
            self.format_info_label.setStyleSheet(
                "padding: 2px 8px; background: #2D1518; border: 1px solid #991B1B; "
                "border-radius: 3px; color: #FCA5A5;"
            )
            self.format_info_label.setVisible(True)
            return

        try:
            info = probe_wav(path)
            self._probed_wav = info
        except (OSError, ValueError) as exc:
            self._probed_wav = None
            self.format_info_label.setText(f"Invalid WAV: {exc}")
            self.format_info_label.setStyleSheet(
                "padding: 2px 8px; background: #2D1518; border: 1px solid #991B1B; "
                "border-radius: 3px; color: #FCA5A5;"
            )
            self.format_info_label.setVisible(True)
            return

        target_sr, target_ch = self._current_target_sr_ch()
        out_depth, out_fmt, out_label = self.selected_output_format()
        quality = self.selected_resample_quality()

        out_sr = target_sr if quality != "Off" else info.sample_rate
        out_kbps = (out_sr * out_depth * target_ch) / 1000.0

        actions: list[str] = []
        if info.sample_rate != target_sr:
            if quality == "Off":
                actions.append("RAW SR MISMATCH")
            else:
                actions.append(f"Live/Offline Resample ({quality})")
        if info.num_channels != target_ch:
            actions.append(f"Ch {info.num_channels}→{target_ch}")
        if info.bit_depth != out_depth or info.sample_format != out_fmt:
            actions.append(f"Out {out_label}")

        if not actions:
            tag = "Native match"
            border = "#166534"
            color = "#86EFAC"
        elif quality == "Off" and info.sample_rate != target_sr:
            tag = " • ".join(actions)
            border = "#B45309"
            color = "#FCD34D"
        else:
            tag = " • ".join(actions)
            border = "#1D4ED8"
            color = "#93C5FD"

        target_sr_k = f"{out_sr / 1000.0:g} kHz"
        self.format_info_label.setText(
            f"WAV: {info.summary()}   →   Target: {target_sr_k} • {out_label} • "
            f"{target_ch}ch ({out_kbps:.0f} kbps)   [{tag}]"
        )
        self.format_info_label.setStyleSheet(
            f"padding: 2px 8px; background: #171B24; border: 1px solid {border}; "
            f"border-radius: 3px; color: {color};"
        )
        self.format_info_label.setVisible(True)

    def _set_transport_busy(self, busy: bool) -> None:
        self.stop_btn.setEnabled(busy)
        self.play_btn.setEnabled(not busy)
        self.loop_btn.setEnabled(not busy)
        self.offline_btn.setEnabled(not busy)
        is_wav = self.source_combo.currentText() == "WAV File"
        self.resample_export_btn.setEnabled(is_wav and not busy)

    def stop(self) -> None:
        if not self.is_running:
            return
        self._stop_event.set()
        if self._thread:
            self._thread.join(timeout=3.0)
        self._thread = None
        self.meter.reset()
        self._set_transport_busy(False)
        self.status_label.setText("Audio stopped")

    def _use_shm(self, target: dict) -> bool:
        if not self._allow_shm or self.transport_combo is None:
            return False
        return self.transport_combo.currentIndex() == 0 and target.get("audio_ring") is not None

    def _start_playback(self, *, looped: bool) -> None:
        if not self._target_provider:
            return
        target = self._target_provider()
        if not target:
            self._signals.log.emit("warn", "No active graph or plugin session for audio playback.")
            return
        if self.is_running:
            self.stop()

        sr = int(target["sample_rate"])
        bs = int(target["block_size"])
        ch = int(target["num_channels"])
        src = self.source_combo.currentText()
        quality = self.selected_resample_quality()
        wav_path = ""
        pre_blocks: list[bytes] | None = None

        if src == "WAV File":
            wav_path = self.wav_edit.text().strip()
            if not wav_path or not os.path.isfile(wav_path):
                self._signals.log.emit("err", f"WAV file not found: {wav_path or '(none selected)'}")
                return
            try:
                info = probe_wav(wav_path)
            except (OSError, ValueError) as exc:
                self._signals.log.emit("err", f"Cannot open WAV: {exc}")
                return
            if info.sample_rate != sr:
                if quality == "Off":
                    self._signals.log.emit(
                        "warn", f"WAV SR={info.sample_rate}Hz != target {sr}Hz (resampling OFF — raw playback)"
                    )
                else:
                    self._signals.log.emit(
                        "info",
                        f"Live resampling WAV {info.sample_rate}Hz/{info.num_channels}ch → "
                        f"{sr}Hz/{ch}ch (soxr {quality})",
                    )
            elif info.num_channels != ch:
                self._signals.log.emit("info", f"Adapting WAV channels {info.num_channels}ch → {ch}ch")
            status_fmt = (
                f"{info.sample_rate}→{sr}Hz/{ch}ch ({quality})"
                if (info.sample_rate != sr and quality != "Off")
                else f"{sr}Hz/{ch}ch"
            )
        else:
            samples = build_test_signal(src, sr, ch, duration_s=2.0)
            block_floats = bs * ch
            n_samples = len(samples)
            total_blocks = max(1, (n_samples + block_floats - 1) // block_floats)
            pad = total_blocks * block_floats - n_samples
            if pad > 0:
                samples.extend([0.0] * pad)
            raw_bytes = samples.tobytes()
            block_bytes = block_floats * 4
            pre_blocks = [
                raw_bytes[i * block_bytes : (i + 1) * block_bytes]
                for i in range(total_blocks)
            ]
            status_fmt = f"{src}, {sr}Hz/{ch}ch"

        block_dur = bs / float(sr)
        use_shm = self._use_shm(target)
        device = self.selected_audio_device()

        self._stop_event.clear()
        self._set_transport_busy(True)
        mode_tag = "SHM" if use_shm else "gRPC"
        self.status_label.setText(f"{'Looping' if looped else 'Playing'} ({mode_tag}, {status_fmt})…")

        def _worker() -> None:
            loops = 0
            t0 = time.monotonic()
            reader: StreamingWavReader | None = None
            try:
                if wav_path:
                    reader = StreamingWavReader(
                        wav_path,
                        target_sr=sr,
                        target_channels=ch,
                        block_size=bs,
                        quality=quality,
                    )

                def _iter_pass_blocks():
                    if reader is not None:
                        while not self._stop_event.is_set():
                            blk = reader.read_block()
                            if blk is None:
                                break
                            yield blk
                    else:
                        assert pre_blocks is not None
                        for blk in pre_blocks:
                            if self._stop_event.is_set():
                                break
                            yield blk

                lead_blocks = max(8, min(20, int(0.06 / block_dur))) if block_dur > 0 else 10
                meter_interval = 1.0 / 30.0
                last_meter_emit = 0.0
                hold_l = 0.0
                hold_r = 0.0

                def _emit_meter(block_data: bytes) -> None:
                    nonlocal last_meter_emit, hold_l, hold_r
                    pl, pr = compute_peak_stereo(block_data, ch)
                    hold_l = max(hold_l, pl)
                    hold_r = max(hold_r, pr)
                    now_m = time.monotonic()
                    if now_m - last_meter_emit >= meter_interval:
                        self._signals.levels.emit(hold_l, hold_r)
                        hold_l = 0.0
                        hold_r = 0.0
                        last_meter_emit = now_m

                if use_shm:
                    ring: AudioRing = target["audio_ring"]
                    while not self._stop_event.is_set():
                        loops += 1
                        if reader is not None and loops > 1:
                            reader.reset()
                        sent = 0
                        loop_t0 = time.monotonic()
                        for blk in _iter_pass_blocks():
                            while not self._stop_event.is_set():
                                if ring.write_input_block(blk):
                                    sent += 1
                                    break
                                time.sleep(block_dur * 0.25)
                            while True:
                                out_blk = ring.read_output_block()
                                if out_blk is None:
                                    break
                                _emit_meter(out_blk)
                            target_t = loop_t0 + (sent - lead_blocks) * block_dur
                            now = time.monotonic()
                            if now < target_t:
                                self._stop_event.wait(target_t - now)
                        if not looped:
                            break
                else:
                    client = target["client"]
                    while not self._stop_event.is_set():
                        loops += 1
                        if reader is not None and loops > 1:
                            reader.reset()

                        def _paced():
                            loop_t0 = time.monotonic()
                            for i, blk in enumerate(_iter_pass_blocks()):
                                if self._stop_event.is_set():
                                    return
                                yield blk
                                target_t = loop_t0 + (i - lead_blocks) * block_dur
                                now = time.monotonic()
                                if now < target_t:
                                    self._stop_event.wait(target_t - now)
                                elif now - target_t > 0.12:
                                    # Re-anchor after a transient stall (e.g. plugin GUI init)
                                    # so we never burst-flood catch-up blocks into the server ring.
                                    loop_t0 = now - i * block_dur

                        if target["mode"] == "graph":
                            resp_iter = client.stream_graph_audio(
                                target["graph_id"], _paced(), audio_device=device
                            )
                        else:
                            resp_iter = client.stream_audio(
                                target["plugin_path"],
                                _paced(),
                                plugin_uid=target.get("plugin_uid", ""),
                            )

                        for out_msg in resp_iter:
                            if self._stop_event.is_set():
                                break
                            _emit_meter(out_msg.audio_data)
                        if not looped:
                            break
                elapsed = time.monotonic() - t0
                self._signals.finished.emit(f"Done ({loops} pass, {elapsed:.1f}s, {mode_tag})")
            except Exception as exc:  # noqa: BLE001
                if not self._stop_event.is_set():
                    self._signals.log.emit("err", f"Audio playback error: {exc}")
                self._signals.finished.emit("Stopped")
            finally:
                if reader is not None:
                    reader.close()

        self._thread = threading.Thread(target=_worker, daemon=True)
        self._thread.start()

    def _process_offline(self) -> None:
        if not self._target_provider:
            return
        target = self._target_provider()
        if not target:
            self._signals.log.emit("warn", "No active graph or plugin session for offline processing.")
            return
        if self.is_running:
            self.stop()

        sr = int(target["sample_rate"])
        bs = int(target["block_size"])
        ch = int(target["num_channels"])
        src = self.source_combo.currentText()
        quality = self.selected_resample_quality()
        out_depth, out_fmt, out_label = self.selected_output_format()
        src_path = ""

        if src == "WAV File":
            src_path = self.wav_edit.text().strip()
            if not src_path or not os.path.isfile(src_path):
                self._signals.log.emit("err", f"WAV file not found: {src_path or '(none selected)'}")
                return

        default_out = (
            str(Path(src_path).with_name(f"{Path(src_path).stem}_{sr}Hz_{out_depth}b_processed.wav"))
            if src_path
            else f"rps_processed_{sr}Hz_{out_depth}b.wav"
        )
        out_path, _ = QFileDialog.getSaveFileName(
            self, "Save Processed Output WAV", default_out, "WAV Files (*.wav)"
        )
        if not out_path:
            return

        use_shm = self._use_shm(target)
        self._stop_event.clear()
        self._set_transport_busy(True)
        self.status_label.setText("Preparing & processing offline…")

        def _worker() -> None:
            t0 = time.perf_counter()
            out_parts: list[bytes] = []
            try:
                out_sr = sr
                if src_path:
                    frames, wav_info = read_wav_any(src_path)
                    frames = adapt_channels(frames, ch)
                    if wav_info.sample_rate != sr:
                        if quality != "Off":
                            self._signals.status.emit(
                                f"Resampling {wav_info.sample_rate}Hz → {sr}Hz ({quality})…"
                            )
                            frames = resample_audio(frames, wav_info.sample_rate, sr, quality=quality)
                            self._signals.log.emit(
                                "info",
                                f"Offline resampled {wav_info.sample_rate}Hz/{wav_info.num_channels}ch → "
                                f"{sr}Hz/{ch}ch (soxr {quality})",
                            )
                        else:
                            out_sr = wav_info.sample_rate
                            self._signals.log.emit(
                                "warn",
                                f"WAV SR={wav_info.sample_rate}Hz != target {sr}Hz (resampling OFF)",
                            )
                else:
                    sig = build_test_signal(src, sr, ch, duration_s=2.0)
                    frames = np.asarray(sig, dtype=np.float32).reshape(-1, ch)

                n_frames = frames.shape[0]
                n_samples = n_frames * ch
                total_blocks = max(1, (n_frames + bs - 1) // bs)
                pad_frames = total_blocks * bs - n_frames
                if pad_frames > 0:
                    padded = np.concatenate(
                        (frames, np.zeros((pad_frames, ch), dtype=np.float32)), axis=0
                    )
                else:
                    padded = frames
                raw_bytes = np.ascontiguousarray(padded, dtype=np.float32).tobytes()
                block_bytes = bs * ch * 4

                self._signals.status.emit(f"Processing {total_blocks} blocks offline ({out_sr}Hz)…")

                if use_shm:
                    ring: AudioRing = target["audio_ring"]
                    sent = 0
                    recv = 0
                    while recv < total_blocks and not self._stop_event.is_set():
                        while sent < total_blocks:
                            off = sent * block_bytes
                            if ring.write_input_block(raw_bytes[off : off + block_bytes]):
                                sent += 1
                            else:
                                break
                        drained = 0
                        while recv < sent:
                            if ring.wait_for_output(timeout_ms=2000):
                                blk = ring.read_output_block()
                                if blk is not None:
                                    out_parts.append(blk)
                                    recv += 1
                                    drained += 1
                                else:
                                    break
                            else:
                                break
                        if drained == 0 and sent >= total_blocks:
                            break
                else:
                    client = target["client"]

                    def _gen():
                        for i in range(total_blocks):
                            if self._stop_event.is_set():
                                return
                            off = i * block_bytes
                            yield raw_bytes[off : off + block_bytes]

                    if target["mode"] == "graph":
                        resp_iter = client.stream_graph_audio(target["graph_id"], _gen(), audio_device="")
                    else:
                        resp_iter = client.stream_audio(
                            target["plugin_path"],
                            _gen(),
                            plugin_uid=target.get("plugin_uid", ""),
                        )
                    for out_msg in resp_iter:
                        out_parts.append(out_msg.audio_data)

                elapsed = time.perf_counter() - t0
                if not out_parts:
                    self._signals.log.emit("err", "No audio output received.")
                    self._signals.finished.emit("Offline failed")
                    return

                out_bytes = b"".join(out_parts)
                out_np = np.frombuffer(out_bytes, dtype="<f4")[:n_samples].reshape(-1, ch)

                dst_info = write_wav_formatted(
                    out_path,
                    out_np,
                    out_sr,
                    ch,
                    bit_depth=out_depth,
                    sample_format=out_fmt,
                )
                in_r = _rms_db_np(frames)
                out_r = _rms_db_np(out_np)
                summary = (
                    f"Offline OK ({elapsed:.2f}s) | {dst_info.sample_rate}Hz {out_label} {ch}ch | "
                    f"In: {in_r} → Out: {out_r}"
                )
                self._signals.log.emit("ok", f"{summary} → {out_path}")
                self._signals.finished.emit(summary)
            except Exception as exc:  # noqa: BLE001
                self._signals.log.emit("err", f"Offline processing failed: {exc}")
                self._signals.finished.emit("Offline error")

        self._thread = threading.Thread(target=_worker, daemon=True)
        self._thread.start()

    def _resample_wav_direct(self) -> None:
        """Directly resample & convert the selected WAV file to target SR/channels/bit depth."""
        if self.is_running:
            self.stop()
        src_path = self.wav_edit.text().strip()
        if not src_path or not os.path.isfile(src_path):
            self._signals.log.emit("err", f"WAV file not found: {src_path or '(none selected)'}")
            return

        target_sr, target_ch = self._current_target_sr_ch()
        out_depth, out_fmt, out_label = self.selected_output_format()
        quality = self.selected_resample_quality()
        if quality == "Off":
            quality = "HQ"

        default_out = str(
            Path(src_path).with_name(f"{Path(src_path).stem}_{target_sr}Hz_{out_depth}b.wav")
        )
        out_path, _ = QFileDialog.getSaveFileName(
            self, "Save Resampled / Converted WAV", default_out, "WAV Files (*.wav)"
        )
        if not out_path:
            return

        self._stop_event.clear()
        self._set_transport_busy(True)
        self.status_label.setText(f"Resampling WAV → {target_sr}Hz {out_label} {target_ch}ch ({quality})…")

        def _worker() -> None:
            t0 = time.perf_counter()
            try:
                src_info, dst_info = convert_wav_file(
                    src_path,
                    out_path,
                    target_sr=target_sr,
                    target_channels=target_ch,
                    bit_depth=out_depth,
                    sample_format=out_fmt,
                    quality=quality,
                )
                elapsed = time.perf_counter() - t0
                summary = (
                    f"Converted ({elapsed:.2f}s): {src_info.sample_rate}Hz/{src_info.format_label}/{src_info.num_channels}ch "
                    f"→ {dst_info.sample_rate}Hz/{dst_info.format_label}/{dst_info.num_channels}ch"
                )
                self._signals.log.emit("ok", f"{summary} → {out_path}")
                self._signals.finished.emit(summary)
            except Exception as exc:  # noqa: BLE001
                self._signals.log.emit("err", f"WAV conversion failed: {exc}")
                self._signals.finished.emit("Convert error")

        self._thread = threading.Thread(target=_worker, daemon=True)
        self._thread.start()

    def _on_levels(self, left: float, right: float) -> None:
        self.meter.set_levels(left, right)

    def _on_status(self, msg: str) -> None:
        self.status_label.setText(msg)

    def _on_finished(self, msg: str) -> None:
        self.meter.reset()
        self._set_transport_busy(False)
        self.status_label.setText(msg)
