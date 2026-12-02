"""Offscreen PySide6 unit tests and live gRPC E2E telemetry/PDC tests for rps_client_gui."""

from __future__ import annotations

import array
import math
import os
import sys
import tempfile
import time
import unittest

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

import numpy as np
from PySide6.QtCore import QPointF, QSettings
from PySide6.QtWidgets import QApplication

from rps_client.client import RpsClient
from rps_client.proto import rps_pb2
from rps_client.server_manager import ServerManager
from rps_client_gui.app import MainWindow
from rps_client_gui.audio_io import (
    StreamingWavReader,
    adapt_channels,
    convert_wav_file,
    probe_wav,
    read_wav_any,
    resample_audio,
    write_wav_formatted,
)
from rps_client_gui.backend import ConnectionConfig, find_server_bin
from rps_client_gui.graph.canvas_scene import GraphScene
from rps_client_gui.graph.layout import compute_layered_layout
from rps_client_gui.models import (
    BridgeModel,
    EdgeModel,
    GraphDetailModel,
    NodeModel,
    PdcNodeModel,
    SliceModel,
    format_latency,
)
from rps_client_gui.widgets.audio_bar import (
    AudioHarnessWidget,
    build_test_signal,
    compute_peak_stereo,
)


def _ensure_qapp() -> QApplication:
    app = QApplication.instance()
    if app is None:
        app = QApplication(sys.argv)
    assert isinstance(app, QApplication)
    return app


def _sample_diamond_graph() -> GraphDetailModel:
    return GraphDetailModel(
        graph_id="graph_0",
        name="PDC Diamond",
        state="active",
        strategy="crash_isolation",
        sample_rate=48000,
        block_size=128,
        total_output_latency_samples=24,
        audio_shm_name="rps_g0_io",
        telemetry_generation=3,
        nodes=[
            NodeModel(
                node_id="in",
                node_type="input",
                output_channels=2,
                output_port_count=1,
                slice_index=0,
            ),
            NodeModel(
                node_id="wet_plugin",
                node_type="plugin",
                plugin_path="/plugins/LinearPhaseEQ.vst3",
                plugin_format="vst3",
                input_channels=2,
                output_channels=2,
                input_port_count=1,
                output_port_count=1,
                latency_samples=24,
                cumulative_latency_samples=24,
                slice_index=0,
            ),
            NodeModel(
                node_id="dry_gain",
                node_type="gain",
                input_channels=2,
                output_channels=2,
                input_port_count=1,
                output_port_count=1,
                gain_value=0.5,
                latency_samples=0,
                cumulative_latency_samples=0,
                slice_index=1,
            ),
            NodeModel(
                node_id="mix",
                node_type="mixer",
                input_channels=2,
                output_channels=2,
                input_port_count=2,
                output_port_count=1,
                latency_samples=0,
                cumulative_latency_samples=24,
                slice_index=1,
                mixer_input_gains=[1.0, 1.0],
            ),
            NodeModel(
                node_id="out",
                node_type="output",
                input_channels=2,
                input_port_count=1,
                cumulative_latency_samples=24,
                slice_index=1,
            ),
        ],
        edges=[
            EdgeModel("e1", "in", 0, "wet_plugin", 0),
            EdgeModel("e2", "in", 0, "dry_gain", 0, is_cross_slice=True, bridge_shm_name="b0", bridge_latency_samples=0),
            EdgeModel("e3", "wet_plugin", 0, "mix", 0, is_cross_slice=True, bridge_shm_name="b1", bridge_latency_samples=24),
            EdgeModel("e4", "dry_gain", 0, "mix", 1, pdc_delay_samples=24, pdc_node_id="__pdc_0"),
            EdgeModel("e5", "mix", 0, "out", 0),
        ],
        slices=[
            SliceModel(0, "graph_0_0", "running", 12345, ["in", "wet_plugin"], ""),
            SliceModel(1, "graph_0_1", "running", 12346, ["dry_gain", "mix", "out"], ""),
        ],
        bridges=[
            BridgeModel("b0", 0, 1, "in", 0, "dry_gain", 0, 2, 0),
            BridgeModel("b1", 0, 1, "wet_plugin", 0, "mix", 0, 2, 24),
        ],
        pdc_nodes=[
            PdcNodeModel("__pdc_0", 24, "dry_gain", 0, "mix", 1, 1),
        ],
    )


class TestLayoutAndModels(unittest.TestCase):
    def test_layered_layout_diamond_ordering(self) -> None:
        pos = compute_layered_layout(
            ["in", "wet", "dry", "mix", "out"],
            [("in", "wet"), ("in", "dry"), ("wet", "mix"), ("dry", "mix"), ("mix", "out")],
            node_types={"in": "input", "out": "output"},
        )
        self.assertLess(pos["in"][0], pos["wet"][0])
        self.assertEqual(pos["wet"][0], pos["dry"][0])
        self.assertNotEqual(pos["wet"][1], pos["dry"][1])
        self.assertLess(pos["wet"][0], pos["mix"][0])
        self.assertLess(pos["mix"][0], pos["out"][0])

    def test_latency_formatting_and_test_signals(self) -> None:
        self.assertEqual(format_latency(48, 48000), "48 smp (1.00 ms)")
        imp = build_test_signal("Unit Impulse", 48000, 2, duration_s=0.01)
        self.assertAlmostEqual(imp[0], 1.0, places=5)
        self.assertAlmostEqual(imp[1], 1.0, places=5)
        self.assertAlmostEqual(imp[2], 0.0, places=5)
        pl, pr = compute_peak_stereo(imp.tobytes(), 2)
        self.assertAlmostEqual(pl, 1.0, places=5)
        self.assertAlmostEqual(pr, 1.0, places=5)

    def test_wav_formats_resampling_and_streaming_reader(self) -> None:
        src_sr = 44100
        dst_sr = 48000
        duration_s = 0.25
        n_frames = int(src_sr * duration_s)
        t = np.arange(n_frames, dtype=np.float32) / float(src_sr)
        sine_mono = (0.5 * np.sin(2.0 * math.pi * 1000.0 * t)).astype(np.float32)[:, np.newaxis]

        with tempfile.TemporaryDirectory() as tmp:
            # Round-trip all 4 supported output WAV formats
            for depth, fmt in ((16, "pcm"), (24, "pcm"), (32, "pcm"), (32, "float")):
                p = os.path.join(tmp, f"rt_{depth}_{fmt}.wav")
                write_wav_formatted(p, sine_mono, src_sr, 1, bit_depth=depth, sample_format=fmt)
                info = probe_wav(p)
                self.assertEqual(info.sample_rate, src_sr)
                self.assertEqual(info.num_channels, 1)
                self.assertEqual(info.bit_depth, depth)
                self.assertEqual(info.sample_format, fmt)
                self.assertEqual(info.num_frames, n_frames)
                decoded, _ = read_wav_any(p)
                self.assertEqual(decoded.shape, (n_frames, 1))
                tol = 1e-3 if depth == 16 else 1e-5
                self.assertLess(float(np.max(np.abs(decoded - sine_mono))), tol)

            # Offline convert: 44.1kHz mono 16-bit PCM -> 48kHz stereo 24-bit PCM
            src_path = os.path.join(tmp, "rt_16_pcm.wav")
            dst_path = os.path.join(tmp, "converted_48k_24b.wav")
            src_info, dst_info = convert_wav_file(
                src_path,
                dst_path,
                target_sr=dst_sr,
                target_channels=2,
                bit_depth=24,
                sample_format="pcm",
                quality="HQ",
            )
            self.assertEqual(src_info.sample_rate, src_sr)
            self.assertEqual(dst_info.sample_rate, dst_sr)
            self.assertEqual(dst_info.num_channels, 2)
            self.assertEqual(dst_info.bit_depth, 24)
            expected_frames = round(n_frames * dst_sr / src_sr)
            self.assertAlmostEqual(dst_info.num_frames, expected_frames, delta=4)

            # Verify fundamental frequency stays 1000 Hz after resampling
            conv_frames, _ = read_wav_any(dst_path)
            self.assertLess(float(np.max(np.abs(conv_frames[:, 0] - conv_frames[:, 1]))), 1e-5)
            spectrum = np.abs(np.fft.rfft(conv_frames[:, 0]))
            freqs = np.fft.rfftfreq(conv_frames.shape[0], d=1.0 / dst_sr)
            peak_freq = float(freqs[int(np.argmax(spectrum))])
            self.assertAlmostEqual(peak_freq, 1000.0, delta=12.0)

            # Verify live StreamingWavReader matches expected length & loops via reset()
            bs = 128
            with StreamingWavReader(src_path, target_sr=dst_sr, target_channels=2, block_size=bs, quality="HQ") as rdr:
                pass1_blocks = []
                while (blk := rdr.read_block()) is not None:
                    self.assertEqual(len(blk), bs * 2 * 4)
                    pass1_blocks.append(blk)
                rdr.reset()
                pass2_blocks = []
                while (blk := rdr.read_block()) is not None:
                    pass2_blocks.append(blk)
            self.assertEqual(len(pass1_blocks), len(pass2_blocks))
            self.assertGreaterEqual(len(pass1_blocks) * bs, expected_frames - bs)

            # Verify adapt_channels & resample_audio direct helpers
            stereo_up = adapt_channels(sine_mono, 2)
            self.assertEqual(stereo_up.shape, (n_frames, 2))
            mono_dn = adapt_channels(stereo_up, 1)
            self.assertEqual(mono_dn.shape, (n_frames, 1))
            res = resample_audio(stereo_up, src_sr, dst_sr, quality="HQ")
            self.assertAlmostEqual(res.shape[0], expected_frames, delta=4)
            self.assertEqual(res.shape[1], 2)


class TestGraphSceneAndMainWindow(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.app = _ensure_qapp()

    def test_scene_pdc_badges_and_expanded_pdc_toggle(self) -> None:
        scene = GraphScene()
        graph = _sample_diamond_graph()
        scene.load_graph(graph, reset_positions=True)

        # Logical mode: 5 nodes, 5 edges, 2 slice frames
        self.assertEqual(len(scene.node_items), 5)
        self.assertEqual(len(scene.edge_items), 5)
        self.assertEqual(len(scene.slice_items), 2)

        # PDC edge badge + cross-slice SHM badge
        pdc_txt, br_txt = scene.edge_items["e4"]._badge_texts()
        self.assertIn("PDC +24 smp", pdc_txt)
        self.assertEqual(br_txt, "")

        pdc_txt_b, br_txt_b = scene.edge_items["e3"]._badge_texts()
        self.assertEqual(pdc_txt_b, "")
        self.assertIn("SHM", br_txt_b)
        self.assertIn("24 smp", br_txt_b)

        # Move a node manually and verify position persists across expanded PDC toggle
        scene.node_items["in"].setPos(QPointF(-120.0, 40.0))
        scene.set_show_expanded_pdc(True)
        self.assertIn("__pdc_0", scene.node_items)
        self.assertTrue(scene.node_items["__pdc_0"].model.is_pdc_node)
        self.assertIn("e4__pre", scene.edge_items)
        self.assertIn("e4__post", scene.edge_items)
        self.assertEqual(scene.node_items["in"].pos(), QPointF(-120.0, 40.0))

        # Toggle back to compact logical PDC badges
        scene.set_show_expanded_pdc(False)
        self.assertNotIn("__pdc_0", scene.node_items)
        self.assertIn("e4", scene.edge_items)

    def test_main_window_and_inspector_pages(self) -> None:
        win = MainWindow(ConnectionConfig(), auto_connect=False)
        graph = _sample_diamond_graph()
        win.graph_tab.scene.load_graph(graph, reset_positions=True)
        win.graph_tab.inspector.set_graph(graph)

        # Inspect every entity type without errors
        win.graph_tab.inspector.inspect_node(graph.node_map()["wet_plugin"])
        self.assertEqual(win.graph_tab.inspector.stack.currentWidget(), win.graph_tab.inspector.page_plugin)

        # Verify in-place parameter cell updates (no table rebuild on 20Hz GUI parameter updates)
        win.graph_tab.inspector.set_node_parameters(
            "wet_plugin",
            [
                {"id": "p0", "index": 0, "name": "Gain", "module": "", "value": 0.5, "display": "0.0 dB", "flags": 0},
                {"id": "p1", "index": 1, "name": "Freq", "module": "", "value": 0.25, "display": "440 Hz", "flags": 0},
            ],
        )
        orig_item = win.graph_tab.inspector.p_param_table.item(0, 2)
        win.graph_tab.inspector.apply_node_parameter_updates(
            "wet_plugin",
            [{"id": "p0", "value": 0.75, "display": "+3.0 dB"}],
        )
        self.assertIs(win.graph_tab.inspector.p_param_table.item(0, 2), orig_item)
        self.assertEqual(orig_item.text(), "0.7500")
        self.assertEqual(win.graph_tab.inspector.p_param_table.item(0, 3).text(), "+3.0 dB")

        win.graph_tab.inspector.inspect_node(graph.node_map()["dry_gain"])
        self.assertEqual(win.graph_tab.inspector.stack.currentWidget(), win.graph_tab.inspector.page_gain)

        win.graph_tab.inspector.inspect_node(graph.node_map()["mix"])
        self.assertEqual(win.graph_tab.inspector.stack.currentWidget(), win.graph_tab.inspector.page_generic)

        win.graph_tab.inspector.inspect_edge(graph.edge_map()["e4"])
        self.assertEqual(win.graph_tab.inspector.stack.currentWidget(), win.graph_tab.inspector.page_edge)

        win.graph_tab.inspector.inspect_slice(graph.slices[0])
        self.assertEqual(win.graph_tab.inspector.stack.currentWidget(), win.graph_tab.inspector.page_slice)

        # AudioHarnessWidget live WAV format & resampling preview badge + QSettings persistence
        with tempfile.TemporaryDirectory() as tmp:
            wav_p = os.path.join(tmp, "test_44k1_mono.wav")
            zeros = np.zeros((4410, 1), dtype=np.float32)
            write_wav_formatted(wav_p, zeros, 44100, 1, bit_depth=16, sample_format="pcm")
            ini_path = os.path.join(tmp, "test_settings.ini")
            settings1 = QSettings(ini_path, QSettings.Format.IniFormat)
            harness = AudioHarnessWidget(default_device="", settings=settings1)
            harness.set_config_provider(lambda: (48000, 2))
            harness.wav_edit.setText(wav_p)
            self.assertIn("44.1 kHz", harness.format_info_label.text())
            self.assertIn("48 kHz", harness.format_info_label.text())
            self.assertIn("Live/Offline Resample", harness.format_info_label.text())
            self.assertIn("Ch 1→2", harness.format_info_label.text())
            settings1.sync()

            # A new AudioHarnessWidget restores the remembered WAV file automatically
            settings2 = QSettings(ini_path, QSettings.Format.IniFormat)
            harness2 = AudioHarnessWidget(default_device="", settings=settings2)
            self.assertEqual(harness2.wav_edit.text(), wav_p)

        win.close()

    def test_cross_platform_ipc_floating_state_machine(self) -> None:
        win = MainWindow(ConnectionConfig(), auto_connect=False)
        calls: list[tuple] = []

        class _FakeClient:
            def set_graph_node_gui_always_on_top(self, gid: str, nid: str, on_top: bool):
                calls.append(("graph", gid, nid, on_top))
                return rps_pb2.SetGraphNodeGuiAlwaysOnTopResponse(success=True)

            def set_plugin_gui_always_on_top(self, path: str, on_top: bool):
                calls.append(("plugin", path, on_top))
                return rps_pb2.SetPluginGuiAlwaysOnTopResponse(success=True)

        win.backend._client = _FakeClient()  # type: ignore[assignment]
        win._use_ipc_floating = True
        win._float_plugin_windows = True
        win.graph_tab._current_graph_id = "graph_0"
        win.graph_tab._open_gui_nodes = {"plug_a"}
        win.host_tab._session_active = True
        win.host_tab._gui_open = True
        win.host_tab._active_plugin_path = "/plugins/Test.vst3"

        active_state = [True]
        win.isActiveWindow = lambda: active_state[0]  # type: ignore[method-assign]

        try:
            # Active workbench -> floats both graph and single-plugin GUIs once
            self.assertEqual(win._sync_ipc_floating_state(synchronous=True), 2)
            self.assertEqual(
                calls,
                [
                    ("graph", "graph_0", "plug_a", True),
                    ("plugin", "/plugins/Test.vst3", True),
                ],
            )
            # Idempotent: repeated sync sends zero redundant RPCs
            self.assertEqual(win._sync_ipc_floating_state(synchronous=True), 0)

            # Opening a second plugin GUI while active floats only the new node
            calls.clear()
            win.graph_tab._on_node_gui_opened("plug_b", "Plugin B", 800, 600)
            self.assertEqual(win._sync_ipc_floating_state(synchronous=True), 0)  # already synced by signal
            # Wait for async QThreadPool task from signal
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline and not calls:
                self.app.processEvents()
                time.sleep(0.01)
            self.assertEqual(calls, [("graph", "graph_0", "plug_b", True)])

            # Workbench deactivated (user switched to plugin or other app) -> drops always-on-top
            calls.clear()
            active_state[0] = False
            self.assertEqual(win._sync_ipc_floating_state(synchronous=True), 3)
            self.assertEqual(
                calls,
                [
                    ("graph", "graph_0", "plug_a", False),
                    ("graph", "graph_0", "plug_b", False),
                    ("plugin", "/plugins/Test.vst3", False),
                ],
            )

            # Re-activating with View toggle disabled keeps always-on-top OFF
            calls.clear()
            active_state[0] = True
            win._float_plugin_windows = False
            self.assertEqual(win._sync_ipc_floating_state(synchronous=True), 0)
            self.assertEqual(calls, [])
        finally:
            win.backend._client = None
            win.close()


class TestLiveGrpcTelemetryE2E(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.app = _ensure_qapp()

    def test_main_window_auto_spawns_managed_rps_server(self) -> None:
        server_bin = find_server_bin()
        if not server_bin:
            self.skipTest("rps-server binary not found")

        win = MainWindow(ConnectionConfig(port=50279), auto_connect=True)
        connected_events: list[tuple[bool, str]] = []
        status_events: list[object] = []
        win.backend.connected_changed.connect(lambda ok, desc: connected_events.append((ok, desc)))
        win.backend.status_updated.connect(status_events.append)

        try:
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline and not status_events:
                self.app.processEvents()
                time.sleep(0.02)

            self.assertTrue(win.backend.is_connected, f"Failed to connect: {connected_events}")
            self.assertTrue(win.backend.is_managed)
            self.assertTrue(any(ok and "managed" in desc for ok, desc in connected_events))
            self.assertTrue(status_events, "Expected GetStatus response from auto-spawned rps-server")
            self.assertIn("IDLE", win.server_bar.state_badge.text())

            # Create a 48kHz/64 graph, activate it, then reconfigure via toolbar SR/BS -> 96kHz/256
            assert win.backend.client is not None
            cg = win.backend.client.create_graph(sample_rate=48000, block_size=64, name="SR Reconfig")
            stereo = rps_pb2.ChannelLayoutMsg(format="stereo", channel_count=2)
            win.backend.client.add_node(cg.graph_id, "in", "input", io_layout=stereo)
            win.backend.client.add_node(cg.graph_id, "out", "output", io_layout=stereo)
            win.backend.client.connect_nodes(cg.graph_id, "in", 0, "out", 0)
            win.backend.client.activate_graph(cg.graph_id, strategy="performance")
            win.backend.refresh_graphs()

            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline and (
                win.graph_tab._current_detail is None
                or win.graph_tab._current_detail.graph_id != cg.graph_id
            ):
                self.app.processEvents()
                time.sleep(0.02)

            self.assertIsNotNone(win.graph_tab._current_detail)
            self.assertEqual(win.graph_tab.graph_sr_combo.currentText(), "48000")

            win.graph_tab.graph_sr_combo.setCurrentText("96000")
            win.graph_tab.graph_bs_combo.setCurrentText("256")
            win.graph_tab._apply_graph_audio_config()

            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline and (
                win.graph_tab._current_detail is None
                or win.graph_tab._current_detail.sample_rate != 96000
                or win.graph_tab._current_detail.block_size != 256
            ):
                self.app.processEvents()
                time.sleep(0.02)

            assert win.graph_tab._current_detail is not None
            self.assertEqual(win.graph_tab._current_detail.sample_rate, 96000)
            self.assertEqual(win.graph_tab._current_detail.block_size, 256)
            self.assertEqual(win.graph_tab._current_detail.state, "active")
            win.backend.client.destroy_graph(win.graph_tab._current_detail.graph_id)
        finally:
            win.close()
            self.app.processEvents()

        self.assertFalse(win.backend.is_connected)

    def test_live_server_pdc_telemetry_and_impulse_alignment(self) -> None:
        server_bin = find_server_bin()
        if not server_bin:
            self.skipTest("rps-server binary not found")

        port = 50277
        with (
            ServerManager(server_bin=server_bin, port=port, db=None) as mgr,
            RpsClient(mgr.uds_address) as client,
        ):
            # Create asymmetric DelayNode diamond: delay20 (20 smp) || dry (0 smp) -> mix -> out
            cg = client.create_graph(sample_rate=48000, block_size=64, name="GUI E2E PDC")
            gid = cg.graph_id
            stereo = rps_pb2.ChannelLayoutMsg(format="stereo", channel_count=2)

            client.add_node(gid, "in", "input", io_layout=stereo)
            client.add_node(gid, "delay20", "delay", delay_layout=stereo, delay_samples=20)
            client.add_node(gid, "dry", "gain", gain_layout=stereo, gain_value=1.0)
            client.add_node(gid, "mix", "mixer", mixer_output_layout=stereo, mixer_num_inputs=2, mixer_input_gains=[1.0, 1.0])
            client.add_node(gid, "out", "output", io_layout=stereo)

            client.connect_nodes(gid, "in", 0, "delay20", 0)
            client.connect_nodes(gid, "in", 0, "dry", 0)
            client.connect_nodes(gid, "delay20", 0, "mix", 0)
            dry_edge_id = client.connect_nodes(gid, "dry", 0, "mix", 1).edge_id
            client.connect_nodes(gid, "mix", 0, "out", 0)

            # Verify ListGraphs discovers it
            graphs = client.list_graphs()
            self.assertTrue(any(g.graph_id == gid and g.name == "GUI E2E PDC" for g in graphs))

            # Verify inactive preview telemetry reports PDC compensation = 20 smp
            preview = GraphDetailModel.from_proto(client.get_graph_detail(gid, preview_strategy="performance"))
            self.assertEqual(preview.total_output_latency_samples, 20)
            self.assertEqual(preview.edge_map()[dry_edge_id].pdc_delay_samples, 20)
            self.assertTrue(bool(preview.edge_map()[dry_edge_id].pdc_node_id))

            # Activate out-of-process and verify live worker PID + PDC metrics
            act = client.activate_graph(gid, strategy="performance")
            self.assertTrue(act.success, act.error)

            live_model: GraphDetailModel | None = None
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                cand = GraphDetailModel.from_proto(client.get_graph_detail(gid))
                if (
                    cand.telemetry_generation >= 1
                    and cand.total_output_latency_samples == 20
                    and cand.edge_map()[dry_edge_id].pdc_delay_samples == 20
                ):
                    live_model = cand
                    break
                time.sleep(0.05)

            self.assertIsNotNone(live_model)
            assert live_model is not None
            self.assertEqual(len(live_model.slices), 1)
            self.assertEqual(live_model.slices[0].state, "running")
            self.assertGreater(live_model.slices[0].pid, 0)
            self.assertEqual(live_model.node_map()["delay20"].latency_samples, 20)
            self.assertEqual(live_model.node_map()["out"].cumulative_latency_samples, 20)

            # Load live server telemetry directly into GraphScene
            scene = GraphScene()
            scene.load_graph(live_model, reset_positions=True)
            pdc_txt, _ = scene.edge_items[dry_edge_id]._badge_texts()
            self.assertIn("PDC +20 smp", pdc_txt)

            # Verify live impulse arrives phase-aligned at frame 4 + 20 = 24 with amplitude 2.0
            bs, ch = 64, 2
            first = array.array("f", [0.0] * (bs * ch))
            first[4 * ch + 0] = 1.0
            first[4 * ch + 1] = 1.0
            zero = array.array("f", [0.0] * (bs * ch)).tobytes()

            def _gen():
                yield first.tobytes()
                yield zero

            out_samples = array.array("f")
            for blk in client.stream_graph_audio(gid, _gen(), audio_device=""):
                chunk = array.array("f")
                chunk.frombytes(blk.audio_data)
                out_samples.extend(chunk)

            self.assertAlmostEqual(out_samples[24 * ch + 0], 2.0, places=4)
            self.assertAlmostEqual(out_samples[4 * ch + 0], 0.0, places=4)

            # Verify cross-platform AlwaysOnTop RPCs route cleanly to active slice & missing targets
            aot_ok = client.set_graph_node_gui_always_on_top(gid, "delay20", True)
            self.assertTrue(aot_ok.success)
            aot_off = client.set_graph_node_gui_always_on_top(gid, "delay20", False)
            self.assertTrue(aot_off.success)
            aot_missing_node = client.set_graph_node_gui_always_on_top(gid, "no_such_node", True)
            self.assertFalse(aot_missing_node.success)
            aot_missing_plug = client.set_plugin_gui_always_on_top("/nonexistent.vst3", True)
            self.assertFalse(aot_missing_plug.success)

            client.destroy_graph(gid)


if __name__ == "__main__":
    unittest.main()
