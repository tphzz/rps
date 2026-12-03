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
from PySide6.QtWidgets import QApplication, QHeaderView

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
from rps_client_gui.graph.dialogs import QuickChainDialog
from rps_client_gui.graph.layout import compute_layered_layout
from rps_client_gui.models import (
    PLUGIN_EXPORT_COLUMNS,
    BridgeModel,
    EdgeModel,
    GraphDetailModel,
    NodeModel,
    PdcNodeModel,
    PluginEntry,
    SliceModel,
    format_latency,
    format_plugin_latency,
    format_plugin_version,
    plugin_matches_category,
    plugin_matches_latency,
    plugin_matches_vendor,
    write_plugins_csv,
    write_plugins_xlsx,
)
from rps_client_gui.theme import apply_dark_theme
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

    def test_live_canvas_drop_on_wire_heal_delete_and_dormant_indicator(self) -> None:
        scene = GraphScene()
        graph = _sample_diamond_graph()
        # Add an unwired/dormant gain node on the active graph
        graph.nodes.append(
            NodeModel(
                node_id="dormant_fx",
                node_type="gain",
                input_channels=2,
                output_channels=2,
                input_port_count=1,
                output_port_count=1,
                gain_value=1.0,
                slice_index=0,
            )
        )
        scene.load_graph(graph, reset_positions=True)

        # Dormant node flagged UNWIRED, wired nodes not dormant
        self.assertTrue(scene.node_items["dormant_fx"]._dormant)
        self.assertFalse(scene.node_items["dry_gain"]._dormant)
        self.assertFalse(scene.node_items["in"]._dormant)

        # edge_near hits e4 midpoint and normalizes expanded PDC split edges back to e4
        mid = scene.edge_items["e4"].path().pointAtPercent(0.5)
        self.assertEqual(scene.edge_near(mid, radius=20.0), "e4")
        scene.set_drop_highlight_edge("e4")
        self.assertTrue(scene.edge_items["e4"]._drop_highlighted)
        self.assertFalse(scene.edge_items["e1"]._drop_highlighted)
        scene.set_drop_highlight_edge(None)
        self.assertFalse(scene.edge_items["e4"]._drop_highlighted)

        scene.set_show_expanded_pdc(True)
        pre_mid = scene.edge_items["e4__pre"].path().pointAtPercent(0.5)
        self.assertEqual(scene.edge_near(pre_mid, radius=20.0), "e4")
        scene.set_drop_highlight_edge("e4")
        self.assertTrue(scene.edge_items["e4__pre"]._drop_highlighted)
        self.assertTrue(scene.edge_items["e4__post"]._drop_highlighted)

        # delete_selected_items routes heal_bypass flag cleanly
        emitted: list[tuple[list[str], list[str], bool]] = []
        scene.delete_requested.connect(lambda n, e, h: emitted.append((n, e, h)))
        scene.node_items["dry_gain"].setSelected(True)
        scene.delete_selected_items(heal_bypass=True)
        scene.delete_selected_items(heal_bypass=False)
        self.assertEqual(emitted, [(["dry_gain"], [], True), (["dry_gain"], [], False)])

        # Workbench allows editing while graph is active (no deactivate gate)
        win = MainWindow(ConnectionConfig(), auto_connect=False)
        try:
            win.graph_tab._current_graph_id = graph.graph_id
            win.graph_tab._current_detail = graph
            self.assertTrue(win.graph_tab._ensure_editable())
        finally:
            win.close()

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
        self.assertEqual(win.graph_tab.inspector.stack.currentWidget(), win.graph_tab.inspector.page_mixer)

        win.graph_tab.inspector.inspect_node(graph.node_map()["in"])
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

            def set_plugin_gui_always_on_top(
                self, path: str, on_top: bool, plugin_uid: str = ""
            ):
                calls.append(("plugin", path, plugin_uid, on_top))
                return rps_pb2.SetPluginGuiAlwaysOnTopResponse(success=True)

        win.backend._client = _FakeClient()  # type: ignore[assignment]
        win._use_ipc_floating = True
        win._float_plugin_windows = True
        win.graph_tab._current_graph_id = "graph_0"
        win.graph_tab._open_gui_nodes = {"plug_a"}
        win.host_tab._session_active = True
        win.host_tab._gui_open = True
        win.host_tab._active_plugin_path = "/plugins/Test.vst3"
        win.host_tab._active_plugin_uid = "ABCD1234"

        active_state = [True]
        win.isActiveWindow = lambda: active_state[0]  # type: ignore[method-assign]

        try:
            # Active workbench -> floats both graph and single-plugin GUIs once
            self.assertEqual(win._sync_ipc_floating_state(synchronous=True), 2)
            self.assertEqual(
                calls,
                [
                    ("graph", "graph_0", "plug_a", True),
                    ("plugin", "/plugins/Test.vst3", "ABCD1234", True),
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
                    ("plugin", "/plugins/Test.vst3", "ABCD1234", False),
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

    def test_large_parameter_table_repopulate_and_cache_invalidation(self) -> None:
        """Regression guard for O(N^2) ResizeToContents freeze on 2,000+ param VST3 plugins."""
        apply_dark_theme(self.app)
        win = MainWindow(ConnectionConfig(), auto_connect=False)
        try:
            # Verify no large or telemetry-polled table uses ResizeToContents
            tables = (
                win.graph_tab.inspector.p_param_table,
                win.graph_tab.inspector.p_preset_table,
                win.graph_tab.inspector.slices_table,
                win.graph_tab.inspector.pdc_table,
                win.graph_tab.inspector.bridges_table,
                win.host_tab.param_table,
                win.host_tab.preset_table,
                win.scanner_tab.catalog_table,
            )
            for tbl in tables:
                hdr = tbl.horizontalHeader()
                for col in range(tbl.columnCount()):
                    self.assertNotEqual(
                        hdr.sectionResizeMode(col),
                        QHeaderView.ResizeMode.ResizeToContents,
                        f"Table {tbl} col {col} must not use ResizeToContents",
                    )

            # Populate + repopulate 2,500 parameters (JUCE MIDI CC VST3 scale)
            params = [
                {
                    "id": str(i),
                    "index": i,
                    "name": f"MIDI CC {i // 16}|{i % 16}",
                    "module": "CC",
                    "min": 0.0,
                    "max": 1.0,
                    "value": 0.0,
                    "display": "0.0%",
                    "flags": 0,
                }
                for i in range(2500)
            ]

            graph = _sample_diamond_graph()
            insp = win.graph_tab.inspector
            insp.set_graph(graph)
            insp.inspect_node(graph.node_map()["wet_plugin"])

            t0 = time.monotonic()
            insp.set_node_parameters("wet_plugin", params)
            self.app.processEvents()
            first_item = insp.p_param_table.item(0, 1)
            self.assertIsNotNone(first_item)

            # Redundant set_graph() telemetry refresh and identical ParameterList must NOT rebuild table
            insp.set_graph(graph)
            insp.set_node_parameters("wet_plugin", list(params))
            self.assertIs(insp.p_param_table.item(0, 1), first_item)

            # Forced repopulation with modified values must still complete quickly (< 2.0s)
            modified = [dict(p, value=0.5, display="50%") for p in params]
            insp.set_node_parameters("wet_plugin", modified)
            self.app.processEvents()

            # Single-Plugin Host 2,500-param populate + repopulate
            win.host_tab._on_param_list(params)
            self.app.processEvents()
            win.host_tab._on_param_list(modified)
            self.app.processEvents()
            elapsed = time.monotonic() - t0
            self.assertEqual(insp.p_param_table.rowCount(), 2500)
            self.assertEqual(win.host_tab.param_table.rowCount(), 2500)
            self.assertLess(elapsed, 2.0, f"2,500-param repopulation took too long: {elapsed:.2f}s")

            # Switching to a different graph_id clears cached params/presets for reused node IDs
            graph2 = _sample_diamond_graph()
            graph2.graph_id = "graph_1"
            insp.set_graph(graph2)
            self.assertFalse(insp.has_cached_params("wet_plugin"))
            self.assertFalse(insp.has_cached_presets("wet_plugin"))
        finally:
            win.close()

    def test_plugin_category_filtering_across_workbench_lists(self) -> None:
        # Cross-format category matching semantics
        self.assertTrue(plugin_matches_category("Fx|Reverb", "effect"))
        self.assertTrue(plugin_matches_category("Fx|Reverb", "reverb"))
        self.assertFalse(plugin_matches_category("Fx|Reverb", "instrument"))
        self.assertTrue(plugin_matches_category("audio-effect, compressor, stereo", "effect"))
        self.assertTrue(plugin_matches_category("audio-effect, compressor, stereo", "dynamics"))
        self.assertFalse(plugin_matches_category("audio-effect, compressor, stereo", "spatial"))
        self.assertTrue(plugin_matches_category("Fx|Stereo", "spatial"))
        self.assertTrue(plugin_matches_category("Instrument|Synth", "instrument"))
        self.assertTrue(plugin_matches_category("instrument, synthesizer, stereo", "instrument"))
        self.assertFalse(plugin_matches_category("instrument, synthesizer, stereo", "spatial"))
        self.assertFalse(plugin_matches_category("note-effect, utility", "effect"))
        self.assertTrue(plugin_matches_category("note-effect, utility", "note_effect"))
        self.assertTrue(plugin_matches_category("", "uncategorized"))
        self.assertFalse(plugin_matches_category("Fx|EQ", "uncategorized"))

        sample_plugins = [
            PluginEntry(1, "vst3", "/p/Blackhole.vst3", "Blackhole", "u1", "Eventide", "3.8.5", "Fx|Reverb", 2, 2, 8, 48000),
            PluginEntry(2, "vst3", "/p/Diva.vst3", "Diva", "u2", "u-he", "1.4.8", "Instrument|Synth", 0, 2, 0, 48000),
            PluginEntry(3, "clap", "/p/ProQ.clap", "Pro-Q", "u3", "FabFilter", "3.24", "audio-effect, equalizer, stereo", 2, 2, 2048, 48000),
            PluginEntry(4, "clap", "/p/Surge.clap", "Surge XT", "u4", "Surge", "1.3.1", "instrument, synthesizer", 0, 2, -1, 0),
            PluginEntry(5, "aax", "/p/Legacy.aaxplugin", "Legacy", "u5", "Vendor", "1.0", "", 2, 2, -1, 0),
        ]

        # Latency preset & version formatting checks (including 96 kHz normalization)
        self.assertEqual(format_plugin_version("3.8.5"), "v3.8.5")
        self.assertEqual(format_plugin_version("v2.0"), "v2.0")
        self.assertEqual(format_plugin_latency(-1), "—")
        self.assertEqual(format_plugin_latency(0), "0 smp")
        self.assertIn("8 smp", format_plugin_latency(8, 48000))
        self.assertTrue(plugin_matches_latency(0, "zero", 48000))
        self.assertTrue(plugin_matches_latency(8, "low", 48000))
        self.assertTrue(plugin_matches_latency(128, "low", 96000))  # 128 @ 96k == 64 @ 48k
        self.assertFalse(plugin_matches_latency(2048, "tracking", 48000))
        self.assertTrue(plugin_matches_latency(2048, "high", 48000))
        self.assertTrue(plugin_matches_latency(-1, "unknown", 0))
        self.assertFalse(plugin_matches_latency(-1, "zero", 0))
        self.assertTrue(plugin_matches_vendor("Eventide", "eventide"))
        self.assertTrue(plugin_matches_vendor("Eventide", "event"))
        self.assertFalse(plugin_matches_vendor("Eventide", "event", exact=True))
        self.assertFalse(plugin_matches_vendor("Eventide", "FabFilter"))

        # QuickChainDialog category + format + developer + latency filtering + version display
        dlg = QuickChainDialog(sample_plugins)
        try:
            self.assertEqual(dlg.avail_list.count(), 4)  # VST3 + CLAP only
            self.assertIn("v3.8.5", dlg.avail_list.item(0).text())
            self.assertIn("[8 smp]", dlg.avail_list.item(0).text())
            dlg.cat_combo.setCurrentIndex(dlg.cat_combo.findData("effect"))
            self.assertEqual(dlg.avail_list.count(), 2)
            dlg.cat_combo.setCurrentIndex(dlg.cat_combo.findData("instrument"))
            self.assertEqual(dlg.avail_list.count(), 2)
            dlg.fmt_combo.setCurrentText("clap")
            self.assertEqual(dlg.avail_list.count(), 1)
            self.assertIn("Surge XT", dlg.avail_list.item(0).text())
            dlg.fmt_combo.setCurrentText("All")
            dlg.cat_combo.setCurrentIndex(dlg.cat_combo.findData("all"))
            dlg.vendor_combo.setCurrentIndex(dlg.vendor_combo.findData("Eventide"))
            self.assertEqual(dlg.avail_list.count(), 1)
            self.assertIn("Blackhole", dlg.avail_list.item(0).text())
            dlg.vendor_combo.setCurrentIndex(0)
            dlg.latency_combo.setCurrentIndex(dlg.latency_combo.findData("low"))
            self.assertEqual(dlg.avail_list.count(), 2)  # Blackhole (8 smp) + Diva (0 smp)
            dlg.latency_combo.setCurrentIndex(dlg.latency_combo.findData("high"))
            self.assertEqual(dlg.avail_list.count(), 1)
            self.assertIn("Pro-Q", dlg.avail_list.item(0).text())
            dlg.latency_combo.setCurrentIndex(dlg.latency_combo.findData("unknown"))
            self.assertEqual(dlg.avail_list.count(), 1)
            self.assertIn("Surge XT", dlg.avail_list.item(0).text())
        finally:
            dlg.close()

        # GraphWorkbenchTab palette, ScannerTab catalog, and PluginHostTab selector
        win = MainWindow(ConnectionConfig(), auto_connect=False)
        try:
            win.graph_tab._on_plugins_updated(sample_plugins)
            win.scanner_tab._on_plugins_updated(sample_plugins)
            win.host_tab._on_plugins_updated(sample_plugins)

            # Graph Workbench Scanned Plugins palette
            self.assertEqual(win.graph_tab.plugin_palette.count(), 4)
            self.assertIn("v3.8.5", win.graph_tab.plugin_palette.item(0).text())
            win.graph_tab.pal_cat.setCurrentIndex(win.graph_tab.pal_cat.findData("instrument"))
            self.assertEqual(win.graph_tab.plugin_palette.count(), 2)
            win.graph_tab.pal_cat.setCurrentIndex(0)
            win.graph_tab.pal_vendor.setCurrentIndex(win.graph_tab.pal_vendor.findData("FabFilter"))
            self.assertEqual(win.graph_tab.plugin_palette.count(), 1)
            self.assertIn("Pro-Q", win.graph_tab.plugin_palette.item(0).text())
            win.graph_tab.pal_vendor.setCurrentIndex(0)
            win.graph_tab.pal_latency.setCurrentIndex(win.graph_tab.pal_latency.findData("zero"))
            self.assertEqual(win.graph_tab.plugin_palette.count(), 1)
            self.assertIn("Diva", win.graph_tab.plugin_palette.item(0).text())

            # Scanner Catalog table (includes all formats + uncategorized AAX + Latency column)
            self.assertEqual(win.scanner_tab.catalog_table.rowCount(), 5)
            self.assertEqual(win.scanner_tab.catalog_table.columnCount(), 8)
            win.scanner_tab.lib_cat_combo.setCurrentIndex(
                win.scanner_tab.lib_cat_combo.findData("uncategorized")
            )
            self.assertEqual(win.scanner_tab.catalog_table.rowCount(), 1)
            win.scanner_tab.lib_cat_combo.setCurrentIndex(0)
            win.scanner_tab.lib_vendor_combo.setCurrentIndex(
                win.scanner_tab.lib_vendor_combo.findData("Eventide")
            )
            self.assertEqual(win.scanner_tab.catalog_table.rowCount(), 1)
            self.assertIn("8 smp", win.scanner_tab.catalog_table.item(0, 6).text())
            win.scanner_tab.lib_vendor_combo.setCurrentIndex(0)
            win.scanner_tab.lib_latency_combo.setCurrentIndex(
                win.scanner_tab.lib_latency_combo.findData("tracking")
            )
            self.assertEqual(win.scanner_tab.catalog_table.rowCount(), 2)  # Blackhole (8) + Diva (0)

            # Single-Plugin Host selector
            self.assertEqual(win.host_tab.plugin_combo.count(), 4)
            self.assertIn("v3.8.5", win.host_tab.plugin_combo.itemText(0))
            win.host_tab.vendor_combo.setCurrentIndex(win.host_tab.vendor_combo.findData("u-he"))
            self.assertEqual(win.host_tab.plugin_combo.count(), 1)
            self.assertIn("Diva", win.host_tab.plugin_combo.currentText())
            win.host_tab.vendor_combo.setCurrentIndex(0)
            self.assertEqual(win.host_tab.vendor_combo.lineEdit().text(), "")
            win.host_tab.latency_combo.setCurrentIndex(win.host_tab.latency_combo.findData("high"))
            self.assertEqual(win.host_tab.plugin_combo.count(), 1)
            self.assertIn("Pro-Q", win.host_tab.plugin_combo.currentText())

            # Autocomplete developer dropdown: live substring typing, completer popup, exact pick, refresh preservation
            win.host_tab.latency_combo.setCurrentIndex(0)
            win.scanner_tab.lib_latency_combo.setCurrentIndex(0)
            win.scanner_tab.lib_vendor_combo.lineEdit().setText("filt")
            self.assertEqual(win.scanner_tab.catalog_table.rowCount(), 1)
            self.assertEqual(win.scanner_tab.catalog_table.item(0, 1).text(), "Pro-Q")
            comp = win.scanner_tab.lib_vendor_combo.completer()
            self.assertIsNotNone(comp)
            comp.setCompletionPrefix("filt")
            self.assertEqual(comp.currentCompletion(), "FabFilter")
            # Refreshing catalog preserves typed query
            win.scanner_tab._on_plugins_updated(sample_plugins)
            self.assertEqual(win.scanner_tab.lib_vendor_combo.lineEdit().text(), "filt")
            self.assertEqual(win.scanner_tab.catalog_table.rowCount(), 1)
            # Clearing text resets to All Developers
            win.scanner_tab.lib_vendor_combo.lineEdit().clear()
            self.assertEqual(win.scanner_tab.catalog_table.rowCount(), 5)
        finally:
            win.close()

    def test_vendor_autocomplete_exact_vs_substring_matching(self) -> None:
        from rps_client_gui.widgets.vendor_filter_combo import VendorFilterCombo

        plugins = [
            PluginEntry(
                id=1, name="Alpha", vendor="Art", version="1.0", uid="u1",
                category="Fx", format="vst3", path="/a.vst3", num_inputs=2, num_outputs=2,
            ),
            PluginEntry(
                id=2, name="Pigments", vendor="Arturia", version="5.0", uid="u2",
                category="Instrument", format="vst3", path="/b.vst3", num_inputs=0, num_outputs=2,
            ),
            PluginEntry(
                id=3, name="Utopia", vendor="Plugin Alliance", version="1.0", uid="u3",
                category="Fx|Reverb", format="vst3", path="/c.vst3", num_inputs=2, num_outputs=2,
            ),
        ]
        combo = VendorFilterCombo()
        try:
            combo.populate_vendors(plugins)
            self.assertEqual(combo.lineEdit().text(), "")
            self.assertEqual(combo.lineEdit().placeholderText(), "All Developers")
            self.assertEqual(combo.selected_vendor(), "all")

            # Typing substring "art" matches both "Art" and "Arturia"
            combo.lineEdit().setText("art")
            self.assertTrue(combo.matches("Art"))
            self.assertTrue(combo.matches("Arturia"))
            self.assertFalse(combo.matches("Plugin Alliance"))

            # Completer matches pure vendor names (not "All Developers")
            comp = combo.completer()
            assert comp is not None
            comp.setCompletionPrefix("all")
            self.assertEqual(comp.completionCount(), 1)
            self.assertEqual(comp.currentCompletion(), "Plugin Alliance")

            # Picking exact "Art" from dropdown/completer excludes "Arturia"
            combo.setCurrentIndex(combo.findData("Art"))
            self.assertTrue(combo.matches("Art"))
            self.assertFalse(combo.matches("Arturia"))

            # Resetting back to index 0 clears input to placeholder and matches all
            combo.setCurrentIndex(0)
            self.assertEqual(combo.lineEdit().text(), "")
            self.assertTrue(combo.matches("Arturia"))

            # Pressing Return inside QuickChainDialog commits single autocomplete match without accepting dialog
            dlg = QuickChainDialog(plugins)
            try:
                dlg.vendor_combo.lineEdit().setText("alli")
                dlg.vendor_combo.completer().setCompletionPrefix("alli")
                from PySide6.QtCore import QCoreApplication, Qt
                from PySide6.QtGui import QKeyEvent
                key_ev = QKeyEvent(QKeyEvent.Type.KeyPress, Qt.Key.Key_Return, Qt.KeyboardModifier.NoModifier)
                QCoreApplication.sendEvent(dlg.vendor_combo.lineEdit(), key_ev)
                self.assertEqual(dlg.vendor_combo.lineEdit().text(), "Plugin Alliance")
                self.assertEqual(dlg.avail_list.count(), 1)
                self.assertEqual(dlg.result(), 0)
            finally:
                dlg.close()
        finally:
            combo.close()

    def test_xlsx_and_csv_export_all_sqlite_columns(self) -> None:
        import csv

        import openpyxl

        shell = r"C:\Program Files\Common Files\VST3\WaveShell1-VST3 17.1_x64.vst3"
        entries = [
            PluginEntry(
                id=10,
                format="vst3",
                path=shell,
                name="CLA-76 Mono",
                uid="0007B650DEADBEEF0000000012345678",
                vendor="Waves",
                version="1.2",
                category="Fx|Dynamics",
                num_inputs=1,
                num_outputs=1,
                latency_samples=0,
                latency_sample_rate=48000,
                description="FET compressor",
                url="https://www.waves.com",
                status="SUCCESS",
                error_message="",
                scan_time_ms=42,
                file_mtime="1710000000",
                file_hash="00123456",
                factory_email="support@waves.com",
                factory_flags=16,
                architecture="x86_64",
                last_scanned="2026-12-03 00:00:00",
                parameter_count=24,
                class_index=0,
                class_category="Audio Module Class",
                sub_categories="Fx|Dynamics",
                sdk_version="VST 3.7.7",
                class_flags=2,
                cardinality=2147483647,
            ),
            PluginEntry(
                id=10,
                format="vst3",
                path=shell,
                name="API-2500 Stereo",
                uid="56535441504953546170692D32353030",
                vendor="Waves",
                version="17.1.42.50",
                category="Fx|Dynamics",
                num_inputs=2,
                num_outputs=2,
                latency_samples=64,
                latency_sample_rate=48000,
                architecture="x86_64",
                parameter_count=38,
                class_index=42,
                class_category="Audio Module Class",
                sub_categories="Fx|Dynamics",
                sdk_version="VST 3.7.7",
            ),
            PluginEntry(
                id=22,
                format="clap",
                path="/plugins/UnknownLat.clap",
                name="UnknownLat",
                uid="com.example.unknown",
                vendor="Example",
                version="2.0",
                category="audio-effect",
                num_inputs=2,
                num_outputs=2,
                latency_samples=-1,
                latency_sample_rate=0,
                class_index=-1,
            ),
        ]

        with tempfile.TemporaryDirectory() as tmp:
            xlsx_path = os.path.join(tmp, "plugins.xlsx")
            csv_path = os.path.join(tmp, "plugins.csv")
            self.assertEqual(write_plugins_xlsx(xlsx_path, entries), 3)
            self.assertEqual(write_plugins_csv(csv_path, entries), 3)

            wb = openpyxl.load_workbook(xlsx_path)
            self.assertEqual(wb.sheetnames, ["Plugins"])
            ws = wb["Plugins"]
            self.assertEqual(ws.freeze_panes, "A2")
            self.assertEqual(ws.auto_filter.ref, "A1:AE4")

            headers = [ws.cell(row=1, column=c).value for c in range(1, ws.max_column + 1)]
            self.assertEqual(headers, PLUGIN_EXPORT_COLUMNS)
            self.assertEqual(len(headers), 31)

            col = {name: idx + 1 for idx, name in enumerate(PLUGIN_EXPORT_COLUMNS)}
            # Row 2: CLA-76 Mono — check text preservation on version, UID, file_hash
            self.assertEqual(ws.cell(row=2, column=col["name"]).value, "CLA-76 Mono")
            self.assertEqual(ws.cell(row=2, column=col["version"]).value, "1.2")
            self.assertEqual(ws.cell(row=2, column=col["version"]).number_format, "@")
            self.assertEqual(
                ws.cell(row=2, column=col["uid"]).value, "0007B650DEADBEEF0000000012345678"
            )
            self.assertEqual(ws.cell(row=2, column=col["file_hash"]).value, "00123456")
            self.assertEqual(ws.cell(row=2, column=col["latency_samples"]).value, 0)
            self.assertAlmostEqual(ws.cell(row=2, column=col["latency_ms"]).value, 0.0, places=3)
            self.assertEqual(ws.cell(row=2, column=col["parameter_count"]).value, 24)
            self.assertEqual(ws.cell(row=2, column=col["class_index"]).value, 0)

            # Row 3: API-2500 Stereo — 64 smp @ 48 kHz = 1.333 ms
            self.assertEqual(ws.cell(row=3, column=col["latency_samples"]).value, 64)
            self.assertAlmostEqual(ws.cell(row=3, column=col["latency_ms"]).value, 1.333, places=3)
            self.assertEqual(ws.cell(row=3, column=col["class_index"]).value, 42)

            # Row 4: Unknown latency (-1) exports blank latency_ms and blank class_index
            self.assertEqual(ws.cell(row=4, column=col["latency_samples"]).value, -1)
            self.assertIsNone(ws.cell(row=4, column=col["latency_ms"]).value)
            self.assertIsNone(ws.cell(row=4, column=col["class_index"]).value)
            wb.close()

            with open(csv_path, encoding="utf-8-sig", newline="") as f:
                rows = list(csv.reader(f))
            self.assertEqual(rows[0], PLUGIN_EXPORT_COLUMNS)
            self.assertEqual(len(rows), 4)
            self.assertEqual(rows[1][col["uid"] - 1], "0007B650DEADBEEF0000000012345678")
            self.assertEqual(rows[2][col["latency_ms"] - 1], "1.333")
            self.assertEqual(rows[3][col["latency_ms"] - 1], "")

    def test_multiclass_waveshell_identity_across_workbench(self) -> None:
        from PySide6.QtCore import Qt

        shell = r"C:\Program Files\Common Files\VST3\WaveShell1-VST3 17.1_x64.vst3"
        waves_plugins = [
            PluginEntry(
                id=1, format="vst3", path=shell, name="CLA-76 Mono",
                uid="AAAA0001", vendor="Waves", version="17.1.42.50",
                category="Fx|Dynamics", num_inputs=1, num_outputs=1,
                latency_samples=0, latency_sample_rate=48000, class_index=0,
            ),
            PluginEntry(
                id=1, format="vst3", path=shell, name="API-2500 Stereo",
                uid="BBBB0002", vendor="Waves", version="17.1.42.50",
                category="Fx|Dynamics", num_inputs=2, num_outputs=2,
                latency_samples=64, latency_sample_rate=48000, class_index=1,
            ),
            PluginEntry(
                id=1, format="vst3", path=shell, name="L3-LL Multimaximizer Stereo",
                uid="CCCC0003", vendor="Waves", version="17.1.42.50",
                category="Fx|Mastering", num_inputs=2, num_outputs=2,
                latency_samples=3840, latency_sample_rate=48000, class_index=2,
            ),
        ]

        # QuickChainDialog carries distinct plugin_uid for each WaveShell entry
        dlg = QuickChainDialog(waves_plugins)
        try:
            self.assertEqual(dlg.avail_list.count(), 3)
            dlg.avail_list.setCurrentRow(1)
            dlg._add_selected()
            dlg.avail_list.setCurrentRow(2)
            dlg._add_selected()
            payload = dlg.result_payload()
            self.assertEqual(
                payload["plugins"],
                [
                    {"plugin_path": shell, "format": "vst3", "plugin_uid": "BBBB0002"},
                    {"plugin_path": shell, "format": "vst3", "plugin_uid": "CCCC0003"},
                ],
            )
        finally:
            dlg.close()

        win = MainWindow(ConnectionConfig(), auto_connect=False)
        try:
            win.graph_tab._on_plugins_updated(waves_plugins)
            win.scanner_tab._on_plugins_updated(waves_plugins)
            win.host_tab._on_plugins_updated(waves_plugins)

            # Graph palette tracks filtered list + carries plugin_uid in drag payload
            self.assertEqual(len(win.graph_tab._filtered_plugins), 3)
            item_payload = win.graph_tab.plugin_palette.item(1).data(Qt.ItemDataRole.UserRole)
            self.assertEqual(item_payload["plugin_uid"], "BBBB0002")
            win.graph_tab.pal_cat.setCurrentIndex(win.graph_tab.pal_cat.findData("mastering"))
            self.assertEqual([p.name for p in win.graph_tab._filtered_plugins], ["L3-LL Multimaximizer Stereo"])
            win.graph_tab.pal_cat.setCurrentIndex(0)

            # Graph node display_title resolves friendly WaveShell class name & per-UID latency sync
            detail = GraphDetailModel(
                graph_id="g_waves",
                name="Waves Test",
                state="active",
                strategy="performance",
                sample_rate=48000,
                block_size=128,
                nodes=[
                    NodeModel(
                        node_id="api_1",
                        node_type="plugin",
                        plugin_path=shell,
                        plugin_format="vst3",
                        plugin_uid="BBBB0002",
                        latency_samples=128,
                    )
                ],
            )
            self.assertTrue(win.graph_tab._enrich_detail_plugin_names(detail))
            self.assertEqual(detail.nodes[0].display_title, "API-2500 Stereo")
            win.graph_tab._sync_learned_latencies(detail)
            by_uid = {p.uid: p.latency_samples for p in win.graph_tab._plugins}
            self.assertEqual(by_uid["AAAA0001"], 0)
            self.assertEqual(by_uid["BBBB0002"], 128)
            self.assertEqual(by_uid["CCCC0003"], 3840)

            # Scanner catalog visible_catalog_plugins respects filter + sort order
            win.scanner_tab.catalog_table.sortItems(6, Qt.SortOrder.DescendingOrder)
            vis = win.scanner_tab.visible_catalog_plugins()
            self.assertEqual([p.uid for p in vis], ["CCCC0003", "BBBB0002", "AAAA0001"])

            # PluginHostTab selects exact WaveShell class by (path, uid)
            win.host_tab.load_plugin_from_catalog(waves_plugins[1])
            chosen = win.host_tab.plugin_combo.currentData()
            self.assertIsNotNone(chosen)
            self.assertEqual(chosen.uid, "BBBB0002")
            # Repopulating preserves exact WaveShell class selection
            win.host_tab._populate_plugin_combo()
            self.assertEqual(win.host_tab.plugin_combo.currentData().uid, "BBBB0002")
        finally:
            win.close()

    def test_node_bypass_button_hit_test_double_click_guard_and_shortcut(self) -> None:
        from PySide6.QtCore import QEvent, Qt
        from PySide6.QtGui import QKeyEvent, QPainter, QPixmap
        from PySide6.QtWidgets import QGraphicsSceneMouseEvent, QStyleOptionGraphicsItem

        from rps_client_gui.graph.canvas_view import GraphView
        from rps_client_gui.widgets.inspector_dock import InspectorWidget

        graph = GraphDetailModel(
            graph_id="g_byp",
            name="Bypass UI Test",
            state="active",
            strategy="performance",
            sample_rate=48000,
            block_size=128,
            nodes=[
                NodeModel(node_id="in", node_type="input", output_channels=2, output_port_count=1, slice_index=0),
                NodeModel(
                    node_id="wet_plugin",
                    node_type="plugin",
                    plugin_path="/p/ReelADT.vst3",
                    plugin_format="vst3",
                    plugin_name="Abbey Road Reel ADT",
                    input_channels=2,
                    output_channels=2,
                    input_port_count=1,
                    output_port_count=1,
                    latency_samples=2037,
                    cumulative_latency_samples=2037,
                    slice_index=0,
                ),
                NodeModel(
                    node_id="g1",
                    node_type="gain",
                    input_channels=2,
                    output_channels=2,
                    input_port_count=1,
                    output_port_count=1,
                    gain_value=0.5,
                    slice_index=0,
                ),
                NodeModel(
                    node_id="dly1",
                    node_type="delay",
                    input_channels=2,
                    output_channels=2,
                    input_port_count=1,
                    output_port_count=1,
                    delay_samples=16,
                    latency_samples=16,
                    slice_index=0,
                ),
                NodeModel(
                    node_id="mix",
                    node_type="mixer",
                    input_channels=2,
                    output_channels=2,
                    input_port_count=2,
                    output_port_count=1,
                    slice_index=0,
                ),
                NodeModel(node_id="out", node_type="output", input_channels=2, input_port_count=1, slice_index=0),
            ],
            edges=[
                EdgeModel(edge_id="e0", source_node_id="in", source_port=0, dest_node_id="wet_plugin", dest_port=0),
                EdgeModel(edge_id="e1", source_node_id="wet_plugin", source_port=0, dest_node_id="mix", dest_port=0),
                EdgeModel(
                    edge_id="e2",
                    source_node_id="in",
                    source_port=0,
                    dest_node_id="mix",
                    dest_port=1,
                    pdc_delay_samples=2037,
                    pdc_node_id="__pdc_0",
                ),
                EdgeModel(edge_id="e3", source_node_id="mix", source_port=0, dest_node_id="out", dest_port=0),
            ],
            pdc_nodes=[
                PdcNodeModel(
                    pdc_node_id="__pdc_0",
                    delay_samples=2037,
                    source_node_id="in",
                    source_port=0,
                    dest_node_id="mix",
                    dest_port=1,
                    slice_index=0,
                )
            ],
        )

        scene = GraphScene()
        scene.set_show_expanded_pdc(True)
        scene.load_graph(graph, reset_positions=True)

        # Verify bypass button availability by node type
        for supported_id in ("wet_plugin", "g1", "dly1"):
            item = scene.node_items[supported_id]
            self.assertTrue(item.model.supports_bypass)
            self.assertFalse(item._bypass_btn_rect.isEmpty(), f"{supported_id} must expose _bypass_btn_rect")
        for unsupported_id in ("in", "mix", "out", "__pdc_0"):
            item = scene.node_items[unsupported_id]
            self.assertFalse(item.model.supports_bypass)
            self.assertTrue(item._bypass_btn_rect.isEmpty(), f"{unsupported_id} must NOT expose _bypass_btn_rect")

        bypass_events: list[tuple[str, bool]] = []
        gui_events: list[str] = []
        scene.node_bypass_toggled.connect(lambda nid, byp: bypass_events.append((nid, byp)))
        scene.node_gui_toggled.connect(gui_events.append)

        plug_item = scene.node_items["wet_plugin"]
        byp_center = plug_item._bypass_btn_rect.center()

        # Left-click inside _bypass_btn_rect emits node_bypass_toggled, NOT node_gui_toggled
        press_ev = QGraphicsSceneMouseEvent(QEvent.Type.GraphicsSceneMousePress)
        press_ev.setButton(Qt.MouseButton.LeftButton)
        press_ev.setPos(byp_center)
        plug_item.mousePressEvent(press_ev)
        self.assertEqual(bypass_events, [("wet_plugin", True)])
        self.assertEqual(gui_events, [])

        # Double-click inside _bypass_btn_rect must NEVER open native plugin GUI
        scene.set_node_bypass_visual("wet_plugin", True)
        dbl_ev = QGraphicsSceneMouseEvent(QEvent.Type.GraphicsSceneMouseDoubleClick)
        dbl_ev.setButton(Qt.MouseButton.LeftButton)
        dbl_ev.setPos(byp_center)
        plug_item.mouseDoubleClickEvent(dbl_ev)
        self.assertEqual(gui_events, [])
        self.assertEqual(bypass_events[-1], ("wet_plugin", False))

        # Visual bypassed styling + offscreen paint smoke test
        scene.set_node_bypass_visual("wet_plugin", True)
        self.assertTrue(plug_item.model.bypassed)
        self.assertIn("[BYPASSED]", plug_item._subtitle_text())
        pix = QPixmap(300, 160)
        painter = QPainter(pix)
        try:
            plug_item.paint(painter, QStyleOptionGraphicsItem(), None)
        finally:
            painter.end()

        # 'B' key shortcut on GraphView toggles bypass only on selected bypassable nodes
        view = GraphView(scene)
        try:
            scene.clearSelection()
            scene.node_items["in"].setSelected(True)
            scene.node_items["g1"].setSelected(True)
            scene.node_items["dly1"].setSelected(True)
            bypass_events.clear()
            key_ev = QKeyEvent(QKeyEvent.Type.KeyPress, Qt.Key.Key_B, Qt.KeyboardModifier.NoModifier)
            view.keyPressEvent(key_ev)
            self.assertEqual(sorted(bypass_events), [("dly1", True), ("g1", True)])
        finally:
            view.close()

        # Inspector bypass button syncs with node state & emits node_bypass_toggled
        insp = InspectorWidget()
        try:
            insp_events: list[tuple[str, bool]] = []
            insp.node_bypass_toggled.connect(lambda nid, byp: insp_events.append((nid, byp)))
            insp.set_graph(graph)
            insp.inspect_node(graph.node_map()["wet_plugin"])
            self.assertFalse(insp.p_bypass_btn.isChecked())
            insp.set_node_bypass_ui("wet_plugin", True)
            self.assertTrue(insp.p_bypass_btn.isChecked())
            self.assertEqual(insp.p_bypass_btn.text(), "Bypassed")
            self.assertEqual(insp_events, [])  # Programmatic sync must not re-emit
            insp.p_bypass_btn.click()
            self.assertEqual(insp_events, [("wet_plugin", False)])
        finally:
            insp.close()

    def test_parallel_fan_in_wire_drag_shift_replace_and_sum_badge(self) -> None:
        from PySide6.QtCore import QEvent, Qt
        from PySide6.QtGui import QPainter, QPixmap
        from PySide6.QtWidgets import QGraphicsSceneMouseEvent, QStyleOptionGraphicsItem

        graph = GraphDetailModel(
            graph_id="g_fanin",
            name="Parallel Fan-In UI",
            state="active",
            strategy="performance",
            sample_rate=48000,
            block_size=128,
            nodes=[
                NodeModel(node_id="in", node_type="input", output_channels=2, output_port_count=1, slice_index=0),
                NodeModel(
                    node_id="p1", node_type="plugin", plugin_path="/p/Diode.vst3", plugin_format="vst3",
                    plugin_name="AIR Diode Clip", input_channels=2, output_channels=2,
                    input_port_count=1, output_port_count=1, slice_index=0,
                ),
                NodeModel(
                    node_id="p2", node_type="plugin", plugin_path="/p/Vinyl.vst3", plugin_format="vst3",
                    plugin_name="Abbey Road Vinyl Stereo", input_channels=2, output_channels=2,
                    input_port_count=1, output_port_count=1, latency_samples=117, cumulative_latency_samples=117,
                    slice_index=0,
                ),
                NodeModel(node_id="out", node_type="output", input_channels=2, input_port_count=1, slice_index=0),
            ],
            edges=[
                EdgeModel(edge_id="e0", source_node_id="in", source_port=0, dest_node_id="p1", dest_port=0),
                EdgeModel(edge_id="e1", source_node_id="in", source_port=0, dest_node_id="p2", dest_port=0),
                EdgeModel(edge_id="e2", source_node_id="p1", source_port=0, dest_node_id="out", dest_port=0),
            ],
        )

        scene = GraphScene()
        scene.load_graph(graph, reset_positions=True)

        conn_events: list[tuple[str, int, str, int, bool]] = []
        scene.connection_requested.connect(
            lambda s, sp, d, dp, rep: conn_events.append((s, sp, d, dp, rep))
        )

        def _drag_sockets(src_sock, dst_sock, mods=Qt.KeyboardModifier.NoModifier) -> None:
            p_ev = QGraphicsSceneMouseEvent(QEvent.Type.GraphicsSceneMousePress)
            p_ev.setButton(Qt.MouseButton.LeftButton)
            p_ev.setScenePos(src_sock.scene_center())
            p_ev.setModifiers(mods)
            scene.mousePressEvent(p_ev)

            m_ev = QGraphicsSceneMouseEvent(QEvent.Type.GraphicsSceneMouseMove)
            m_ev.setScenePos(dst_sock.scene_center())
            m_ev.setModifiers(mods)
            scene.mouseMoveEvent(m_ev)

            r_ev = QGraphicsSceneMouseEvent(QEvent.Type.GraphicsSceneMouseRelease)
            r_ev.setButton(Qt.MouseButton.LeftButton)
            r_ev.setScenePos(dst_sock.scene_center())
            r_ev.setModifiers(mods)
            scene.mouseReleaseEvent(r_ev)

        p1_out = scene.node_items["p1"].get_port_socket("out", 0)
        p2_out = scene.node_items["p2"].get_port_socket("out", 0)
        out_in = scene.node_items["out"].get_port_socket("in", 0)
        assert p1_out and p2_out and out_in
        self.assertEqual(out_in.incoming_count, 1)

        # 1. Normal drag from p2:0 to occupied out:0 emits replace_existing=False (parallel sum!)
        _drag_sockets(p2_out, out_in, Qt.KeyboardModifier.NoModifier)
        self.assertEqual(conn_events, [("p2", 0, "out", 0, False)])

        # 2. Shift+drag from p2:0 to occupied out:0 emits replace_existing=True (replace!)
        conn_events.clear()
        _drag_sockets(p2_out, out_in, Qt.KeyboardModifier.ShiftModifier)
        self.assertEqual(conn_events, [("p2", 0, "out", 0, True)])

        # 3. Exact duplicate drag (p1:0 -> out:0 again without Shift) is ignored cleanly
        conn_events.clear()
        _drag_sockets(p1_out, out_in, Qt.KeyboardModifier.NoModifier)
        self.assertEqual(conn_events, [])

        # 4. Reload with 2 incoming edges on out:0 -> incoming_count == 2 and offscreen Σ2 paint succeeds
        graph.edges.append(
            EdgeModel(edge_id="e3", source_node_id="p2", source_port=0, dest_node_id="out", dest_port=0)
        )
        scene.load_graph(graph, reset_positions=False)
        out_item = scene.node_items["out"]
        out_in2 = out_item.get_port_socket("in", 0)
        assert out_in2 is not None
        self.assertEqual(out_in2.incoming_count, 2)
        self.assertIn("Summing 2 parallel inputs", out_in2.toolTip())
        pix = QPixmap(300, 160)
        painter = QPainter(pix)
        try:
            out_item.paint(painter, QStyleOptionGraphicsItem(), None)
            out_in2.paint(painter, QStyleOptionGraphicsItem(), None)
        finally:
            painter.end()


class TestLiveGrpcTelemetryE2E(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.app = _ensure_qapp()

    def test_main_window_auto_spawns_managed_rps_server(self) -> None:
        server_bin = find_server_bin()
        if not server_bin:
            self.skipTest("rps-server binary not found")

        with tempfile.TemporaryDirectory() as tmp:
            win = MainWindow(
                ConnectionConfig(port=50279, db=os.path.join(tmp, "gui_e2e.db")),
                auto_connect=True,
            )
            connected_events: list[tuple[bool, str]] = []
            status_events: list[object] = []
            win.backend.connected_changed.connect(
                lambda ok, desc: connected_events.append((ok, desc))
            )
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

    def test_live_server_active_graph_topology_editing(self) -> None:
        server_bin = find_server_bin()
        if not server_bin:
            self.skipTest("rps-server binary not found")

        port = 50278
        bs, ch = 64, 2
        with (
            ServerManager(server_bin=server_bin, port=port, db=None) as mgr,
            RpsClient(mgr.uds_address) as client,
        ):
            cg = client.create_graph(sample_rate=48000, block_size=bs, name="Live Edit E2E")
            gid = cg.graph_id
            stereo = rps_pb2.ChannelLayoutMsg(format="stereo", channel_count=ch)

            client.add_node(gid, "in", "input", io_layout=stereo)
            client.add_node(gid, "out", "output", io_layout=stereo)
            e_direct = client.connect_nodes(gid, "in", 0, "out", 0).edge_id

            act = client.activate_graph(gid, strategy="default")
            self.assertTrue(act.success, act.error)

            def _measure_steady_amplitude() -> float:
                ones = array.array("f", [1.0] * (bs * ch)).tobytes()

                def _gen():
                    for _ in range(4):
                        yield ones

                last_chunk = array.array("f")
                for blk in client.stream_graph_audio(gid, _gen(), audio_device=""):
                    chunk = array.array("f")
                    chunk.frombytes(blk.audio_data)
                    last_chunk = chunk
                self.assertGreater(len(last_chunk), 0)
                return float(last_chunk[-ch])

            # 1. Baseline pass-through: 1.0
            self.assertAlmostEqual(_measure_steady_amplitude(), 1.0, places=3)

            # 2. Live inline splice gain_a (0.5, slice_hint="sA") onto in -> out
            ins_a = client.insert_node_on_edge(
                gid, "gain_a", "gain", e_direct,
                gain_layout=stereo, gain_value=0.5, slice_hint="sA",
            )
            self.assertTrue(ins_a.success, ins_a.error)
            self.assertAlmostEqual(_measure_steady_amplitude(), 0.5, places=3)

            # Capture slice sA PID
            d1 = GraphDetailModel.from_proto(client.get_graph_detail(gid))
            self.assertEqual(d1.state, "active")
            self.assertEqual(len(d1.slices), 1)
            pid_a = d1.slices[0].pid
            self.assertGreater(pid_a, 0)

            # 3. Live inline splice gain_b (0.5, slice_hint="sB") -> expands to 2 slices!
            ins_b = client.insert_node_on_edge(
                gid, "gain_b", "gain", ins_a.out_edge_id,
                gain_layout=stereo, gain_value=0.5, slice_hint="sB",
            )
            self.assertTrue(ins_b.success, ins_b.error)
            d2 = GraphDetailModel.from_proto(client.get_graph_detail(gid))
            self.assertEqual(d2.state, "active")
            self.assertEqual(len(d2.slices), 2)
            s_idx_a = d2.node_map()["gain_a"].slice_index
            self.assertEqual(d2.slices[s_idx_a].pid, pid_a)  # Untouched sliceA kept exact PID!
            self.assertAlmostEqual(_measure_steady_amplitude(), 0.25, places=3)

            # 4. Live add dormant gain_c (0.5, slice_hint="sB"), then re-patch via replace_existing
            client.add_node(gid, "gain_c", "gain", gain_layout=stereo, gain_value=0.5, slice_hint="sB")
            self.assertAlmostEqual(_measure_steady_amplitude(), 0.25, places=3)
            client.connect_nodes(gid, "gain_b", 0, "gain_c", 0)
            client.connect_nodes(gid, "gain_c", 0, "out", 0, replace_existing=True)
            self.assertAlmostEqual(_measure_steady_amplitude(), 0.125, places=3)

            # 5. Cycle attempt is rejected cleanly without disturbing audio
            import grpc

            with self.assertRaises(grpc.RpcError):
                client.connect_nodes(gid, "gain_c", 0, "gain_a", 0, replace_existing=True)
            self.assertAlmostEqual(_measure_steady_amplitude(), 0.125, places=3)

            # 6. Live heal-remove gain_b -> gain_a -> gain_c -> out (amplitude returns to 0.25)
            client.remove_node(gid, "gain_b", heal_bypass=True)
            self.assertAlmostEqual(_measure_steady_amplitude(), 0.25, places=3)

            client.destroy_graph(gid)

    def test_live_server_node_bypass_and_persistence(self) -> None:
        server_bin = find_server_bin()
        if not server_bin:
            self.skipTest("rps-server binary not found")

        port = 50280
        bs, ch = 64, 2
        with (
            ServerManager(server_bin=server_bin, port=port, db=None) as mgr,
            RpsClient(mgr.uds_address) as client,
        ):
            cg = client.create_graph(sample_rate=48000, block_size=bs, name="Live Bypass E2E")
            gid = cg.graph_id
            stereo = rps_pb2.ChannelLayoutMsg(format="stereo", channel_count=ch)

            client.add_node(gid, "in", "input", io_layout=stereo)
            client.add_node(gid, "gain", "gain", gain_layout=stereo, gain_value=0.5)
            client.add_node(gid, "dly", "delay", delay_layout=stereo, delay_samples=16)
            client.add_node(gid, "out", "output", io_layout=stereo)
            client.connect_nodes(gid, "in", 0, "gain", 0)
            client.connect_nodes(gid, "gain", 0, "dly", 0)
            client.connect_nodes(gid, "dly", 0, "out", 0)

            act = client.activate_graph(gid, strategy="performance")
            self.assertTrue(act.success, act.error)

            initial_detail = GraphDetailModel.from_proto(client.get_graph_detail(gid))
            initial_pid = initial_detail.slices[0].pid
            self.assertGreater(initial_pid, 0)

            def _measure_impulse(target_gid: str) -> array.array:
                zero = array.array("f", [0.0] * (bs * ch)).tobytes()
                imp = array.array("f", [0.0] * (bs * ch))
                imp[4 * ch] = 1.0
                imp[4 * ch + 1] = 1.0
                imp_bytes = imp.tobytes()

                def _gen():
                    yield zero
                    yield zero
                    yield imp_bytes

                last = array.array("f")
                for blk in client.stream_graph_audio(target_gid, _gen(), audio_device=""):
                    chunk = array.array("f")
                    chunk.frombytes(blk.audio_data)
                    last = chunk
                return last

            # Active: impulse arrives delayed by 16 samples (frame 20) scaled by 0.5
            out_active = _measure_impulse(gid)
            self.assertAlmostEqual(out_active[4 * ch], 0.0, places=3)
            self.assertAlmostEqual(out_active[20 * ch], 0.5, places=3)

            # Live bypass GainNode -> amplitude jumps to 1.0, delay still 16, same PID
            resp_g = client.set_node_bypass(gid, "gain", True)
            self.assertTrue(resp_g.success, resp_g.error)
            out_byp_gain = _measure_impulse(gid)
            self.assertAlmostEqual(out_byp_gain[20 * ch], 1.0, places=3)
            d_after_g = GraphDetailModel.from_proto(client.get_graph_detail(gid))
            self.assertEqual(d_after_g.slices[0].pid, initial_pid)
            self.assertTrue(d_after_g.node_map()["gain"].bypassed)
            self.assertTrue(d_after_g.node_map()["gain"].gain_bypass)
            self.assertFalse(d_after_g.node_map()["dly"].bypassed)

            # Live bypass DelayNode -> impulse arrives immediately at frame 4 with amplitude 1.0!
            resp_d = client.set_node_bypass(gid, "dly", True)
            self.assertTrue(resp_d.success, resp_d.error)
            out_byp_both = _measure_impulse(gid)
            self.assertAlmostEqual(out_byp_both[4 * ch], 1.0, places=3)
            self.assertAlmostEqual(out_byp_both[20 * ch], 0.0, places=3)

            # Rejecting bypass on unsupported Input node fails gracefully
            resp_bad = client.set_node_bypass(gid, "in", True)
            self.assertFalse(resp_bad.success)

            # Persistence: SaveGraph -> LoadGraph preserves bypassed=True on both nodes
            saved = client.save_graph(gid)
            self.assertTrue(saved.success, saved.error)
            loaded = client.load_graph(graph_json=saved.graph_json, activate=True, strategy="performance")
            self.assertTrue(loaded.success, loaded.error)
            d_loaded = GraphDetailModel.from_proto(client.get_graph_detail(loaded.graph_id))
            self.assertTrue(d_loaded.node_map()["gain"].bypassed)
            self.assertTrue(d_loaded.node_map()["dly"].bypassed)
            out_restored = _measure_impulse(loaded.graph_id)
            self.assertAlmostEqual(out_restored[4 * ch], 1.0, places=3)
            self.assertAlmostEqual(out_restored[20 * ch], 0.0, places=3)

            client.destroy_graph(loaded.graph_id)
            client.destroy_graph(gid)

    def test_live_server_parallel_fan_in_without_mixer_and_pdc(self) -> None:
        server_bin = find_server_bin()
        if not server_bin:
            self.skipTest("rps-server binary not found")

        port = 50281
        bs, ch = 64, 2
        with (
            ServerManager(server_bin=server_bin, port=port, db=None) as mgr,
            RpsClient(mgr.uds_address) as client,
        ):
            cg = client.create_graph(sample_rate=48000, block_size=bs, name="Parallel Fan-In E2E")
            gid = cg.graph_id
            stereo = rps_pb2.ChannelLayoutMsg(format="stereo", channel_count=ch)

            # Build: in -> { gain(1.0, 0 smp), dly(16 smp) } -> out (direct fan-in on out:0, no Mixer!)
            client.add_node(gid, "in", "input", io_layout=stereo)
            client.add_node(gid, "dry", "gain", gain_layout=stereo, gain_value=1.0)
            client.add_node(gid, "dly", "delay", delay_layout=stereo, delay_samples=16)
            client.add_node(gid, "out", "output", io_layout=stereo)
            client.connect_nodes(gid, "in", 0, "dry", 0)
            client.connect_nodes(gid, "in", 0, "dly", 0)
            dry_to_out = client.connect_nodes(gid, "dry", 0, "out", 0).edge_id

            # Activate with only dry branch first, then connect dly -> out LIVE without replacing!
            act = client.activate_graph(gid, strategy="performance")
            self.assertTrue(act.success, act.error)

            conn2 = client.connect_nodes(gid, "dly", 0, "out", 0, replace_existing=False)
            self.assertTrue(bool(conn2.edge_id))

            # Wait for live telemetry to report PDC +16 smp on dry -> out
            live_model: GraphDetailModel | None = None
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                cand = GraphDetailModel.from_proto(client.get_graph_detail(gid))
                if (
                    cand.total_output_latency_samples == 16
                    and cand.edge_map()[dry_to_out].pdc_delay_samples == 16
                ):
                    live_model = cand
                    break
                time.sleep(0.05)

            self.assertIsNotNone(live_model)
            assert live_model is not None
            self.assertEqual(live_model.edge_map()[conn2.edge_id].pdc_delay_samples, 0)

            # Verify impulse sums phase-aligned at frame 4 + 16 = 20 with amplitude 2.0
            zero = array.array("f", [0.0] * (bs * ch)).tobytes()
            imp = array.array("f", [0.0] * (bs * ch))
            imp[4 * ch] = 1.0
            imp[4 * ch + 1] = 1.0
            imp_bytes = imp.tobytes()

            def _gen():
                yield zero
                yield zero
                yield imp_bytes

            last = array.array("f")
            for blk in client.stream_graph_audio(gid, _gen(), audio_device=""):
                chunk = array.array("f")
                chunk.frombytes(blk.audio_data)
                last = chunk

            self.assertAlmostEqual(last[4 * ch], 0.0, places=3)
            self.assertAlmostEqual(last[20 * ch], 2.0, places=3)

            # Heal-deleting parallel branch 'dly' leaves only 'dry -> out' (amplitude 1.0 at frame 4)
            client.remove_node(gid, "dly", heal_bypass=True)
            last2 = array.array("f")
            for blk in client.stream_graph_audio(gid, _gen(), audio_device=""):
                chunk = array.array("f")
                chunk.frombytes(blk.audio_data)
                last2 = chunk
            self.assertAlmostEqual(last2[4 * ch], 1.0, places=3)
            self.assertAlmostEqual(last2[20 * ch], 0.0, places=3)

            client.destroy_graph(gid)

    def test_inspector_delta_delay_mixer_slice_and_quick_chain_dialog(self) -> None:
        from rps_client_gui.graph.dialogs import QuickChainDialog
        from rps_client_gui.models import (
            EdgeModel,
            GraphDetailModel,
            NodeModel,
            PluginEntry,
            SliceModel,
        )
        from rps_client_gui.widgets.inspector_dock import InspectorWidget

        detail = GraphDetailModel(
            graph_id="graph_99",
            name="Inspector Suite",
            state="active",
            strategy="default",
            sample_rate=48000,
            block_size=128,
            nodes=[
                NodeModel(
                    node_id="plug_0",
                    node_type="plugin",
                    plugin_path="fake.vst3",
                    plugin_format="vst3",
                    plugin_name="FakeComp",
                    input_channels=2,
                    output_channels=2,
                    input_port_count=1,
                    output_port_count=1,
                    latency_samples=32,
                    slice_index=0,
                ),
                NodeModel(
                    node_id="dly_0",
                    node_type="delay",
                    input_channels=2,
                    output_channels=2,
                    input_port_count=1,
                    output_port_count=1,
                    latency_samples=16,
                    delay_samples=16,
                    slice_index=0,
                ),
                NodeModel(
                    node_id="mix_0",
                    node_type="mixer",
                    input_channels=2,
                    output_channels=2,
                    input_port_count=3,
                    output_port_count=1,
                    mixer_input_gains=[1.0, 0.5, 0.25],
                    slice_index=0,
                ),
            ],
            edges=[
                EdgeModel("e0", "plug_0", 0, "mix_0", 0),
                EdgeModel("e1", "dly_0", 0, "mix_0", 1),
            ],
            slices=[
                SliceModel(
                    slice_index=0,
                    slice_id="graph_99_0",
                    state="running",
                    pid=4321,
                    node_ids=["plug_0", "dly_0", "mix_0"],
                    recent_stderr="",
                    restart_count=2,
                )
            ],
        )

        # 1. Canvas visual sync for Delta vs Bypass
        scene = GraphScene()
        scene.load_graph(detail, reset_positions=True)
        p_item = scene.node_items["plug_0"]
        scene.set_node_delta_visual("plug_0", True)
        self.assertTrue(p_item.model.delta)
        self.assertFalse(p_item.model.bypassed)
        self.assertIn("[Δ]", p_item._subtitle_text())
        scene.set_node_bypass_visual("plug_0", True)
        self.assertTrue(p_item.model.bypassed)
        self.assertFalse(p_item.model.delta)
        self.assertIn("[BYPASSED]", p_item._subtitle_text())

        # 2. Inspector controls: Delta, Delay, Synthetic PDC, Mixer, Slice Restart
        insp = InspectorWidget()
        insp.set_graph(detail)

        delta_events: list[tuple[str, bool]] = []
        delay_events: list[tuple[str, int]] = []
        mixer_events: list[tuple[str, list[float]]] = []
        restart_events: list[str] = []
        insp.node_delta_toggled.connect(lambda nid, d: delta_events.append((nid, d)))
        insp.delay_changed.connect(lambda nid, smp: delay_events.append((nid, smp)))
        insp.mixer_gains_changed.connect(lambda nid, gs: mixer_events.append((nid, gs)))
        insp.restart_slice_clicked.connect(lambda sid: restart_events.append(sid))

        insp.inspect_node(detail.node_map()["plug_0"])
        self.assertIs(insp.stack.currentWidget(), insp.page_plugin)
        self.assertFalse(insp.p_delta_btn.isHidden())
        insp.p_delta_btn.setChecked(True)
        self.assertEqual(delta_events[-1], ("plug_0", True))
        self.assertFalse(insp.p_bypass_btn.isChecked())
        insp.set_node_bypass_ui("plug_0", True)
        self.assertFalse(insp.p_delta_btn.isChecked())
        insp.set_node_delta_ui("plug_0", True)
        self.assertTrue(insp.p_delta_btn.isChecked())
        self.assertFalse(insp.p_bypass_btn.isChecked())

        insp.inspect_node(detail.node_map()["dly_0"])
        self.assertIs(insp.stack.currentWidget(), insp.page_delay)
        insp.dl_spin.setValue(48)
        self.assertIn("1.00 ms", insp.dl_ms_lbl.text())
        insp.dl_apply_btn.click()
        self.assertEqual(delay_events, [("dly_0", 48)])

        pdc_node = NodeModel(
            node_id="__pdc_0",
            node_type="delay",
            input_channels=2,
            output_channels=2,
            input_port_count=1,
            output_port_count=1,
            delay_samples=16,
            is_pdc_node=True,
        )
        insp.inspect_node(pdc_node)
        self.assertIs(insp.stack.currentWidget(), insp.page_generic)

        insp.inspect_node(detail.node_map()["mix_0"])
        self.assertIs(insp.stack.currentWidget(), insp.page_mixer)
        self.assertEqual(len(insp._mixer_rows), 3)
        insp._mixer_rows[1][1].setValue(0.75)
        self.assertEqual(mixer_events[-1][0], "mix_0")
        self.assertAlmostEqual(mixer_events[-1][1][1], 0.75, places=3)
        insp.mx_reset_btn.click()
        self.assertEqual(mixer_events[-1], ("mix_0", [1.0, 1.0, 1.0]))

        insp.inspect_slice(detail.slices[0])
        self.assertIs(insp.stack.currentWidget(), insp.page_slice)
        self.assertEqual(insp.s_restarts_lbl.text(), "2")
        self.assertTrue(insp.s_restart_btn.isEnabled())
        insp.s_restart_btn.click()
        self.assertEqual(restart_events, ["graph_99_0"])

        # 3. QuickChainDialog "Activate immediately" checkbox
        sample_plugin = PluginEntry(
            id=1,
            format="vst3",
            path="/plugins/Test.vst3",
            name="Test",
            uid="uid1",
            vendor="Vendor",
            version="1.0",
            category="Effect",
            num_inputs=2,
            num_outputs=2,
        )
        dlg = QuickChainDialog([sample_plugin])
        self.assertTrue(dlg.auto_activate_cb.isChecked())
        self.assertTrue(dlg.result_payload()["auto_activate"])
        dlg.auto_activate_cb.setChecked(False)
        self.assertFalse(dlg.result_payload()["auto_activate"])

    def test_live_server_delay_mixer_create_chain_and_slice_recovery(self) -> None:
        server_bin = find_server_bin()
        if not server_bin:
            self.skipTest("rps-server binary not found")

        import ctypes
        import signal
        import sys
        import threading

        import grpc

        def _kill_pid_hard(pid: int) -> None:
            if sys.platform == "win32":
                PROCESS_TERMINATE = 0x0001
                handle = ctypes.windll.kernel32.OpenProcess(PROCESS_TERMINATE, False, pid)
                self.assertTrue(bool(handle), f"OpenProcess failed for PID {pid}")
                try:
                    ok = ctypes.windll.kernel32.TerminateProcess(handle, 42)
                    self.assertTrue(bool(ok), f"TerminateProcess failed for PID {pid}")
                finally:
                    ctypes.windll.kernel32.CloseHandle(handle)
            else:
                os.kill(pid, signal.SIGKILL)

        port = 50282
        bs, ch = 64, 2
        with (
            ServerManager(server_bin=server_bin, port=port, db=None) as mgr,
            RpsClient(mgr.uds_address) as client,
        ):
            # 1. CreateChain(auto_activate=False) creates an inactive chain without launching workers
            chain_resp = client.create_chain(
                [{"plugin_path": "inactive_only_placeholder.vst3", "format": "vst3"}],
                name="Inactive Chain",
                auto_activate=False,
            )
            self.assertTrue(chain_resp.success, chain_resp.error)
            chain_detail = GraphDetailModel.from_proto(client.get_graph_detail(chain_resp.graph_id))
            self.assertEqual(chain_detail.state, "inactive")
            self.assertEqual(len(chain_detail.nodes), 3)
            client.destroy_chain(chain_resp.graph_id)

            # 2. Live SetNodeDelay (with live PDC re-compensation) & SetNodeMixerGains
            cg = client.create_graph(sample_rate=48000, block_size=bs, name="Live Delay+Mixer E2E")
            gid = cg.graph_id
            stereo = rps_pb2.ChannelLayoutMsg(format="stereo", channel_count=ch)
            client.add_node(gid, "in", "input", io_layout=stereo)
            client.add_node(gid, "dly", "delay", delay_layout=stereo, delay_samples=16)
            client.add_node(gid, "dry", "gain", gain_layout=stereo, gain_value=1.0)
            client.add_node(
                gid, "mix", "mixer",
                mixer_output_layout=stereo, mixer_num_inputs=2, mixer_input_gains=[1.0, 1.0],
            )
            client.add_node(gid, "out", "output", io_layout=stereo)
            client.connect_nodes(gid, "in", 0, "dly", 0)
            client.connect_nodes(gid, "in", 0, "dry", 0)
            client.connect_nodes(gid, "dly", 0, "mix", 0)
            client.connect_nodes(gid, "dry", 0, "mix", 1)
            client.connect_nodes(gid, "mix", 0, "out", 0)
            act = client.activate_graph(gid, strategy="performance")
            self.assertTrue(act.success, act.error)

            def _measure_impulse(target_gid: str) -> array.array:
                zero = array.array("f", [0.0] * (bs * ch)).tobytes()
                imp = array.array("f", [0.0] * (bs * ch))
                imp[4 * ch] = 1.0
                imp[4 * ch + 1] = 1.0
                imp_bytes = imp.tobytes()

                def _gen():
                    yield zero
                    yield zero
                    yield imp_bytes

                last = array.array("f")
                for blk in client.stream_graph_audio(target_gid, _gen(), audio_device=""):
                    chunk = array.array("f")
                    chunk.frombytes(blk.audio_data)
                    last = chunk
                return last

            r0 = _measure_impulse(gid)
            self.assertAlmostEqual(r0[20 * ch], 2.0, places=3)

            d_resp = client.set_node_delay(gid, "dly", 32)
            self.assertTrue(d_resp.success, d_resp.error)
            r1 = _measure_impulse(gid)
            self.assertAlmostEqual(r1[36 * ch], 2.0, places=3)
            self.assertAlmostEqual(r1[20 * ch], 0.0, places=3)

            m_resp = client.set_node_mixer_gains(gid, "mix", [0.25, 0.50])
            self.assertTrue(m_resp.success, m_resp.error)
            r2 = _measure_impulse(gid)
            self.assertAlmostEqual(r2[36 * ch], 0.75, places=3)
            client.destroy_graph(gid)

            # 3. WatchGraphEvents + Auto-Restart on Slice Crash + Manual RestartGraphSlice
            cg2 = client.create_graph(sample_rate=48000, block_size=bs, name="Slice Recovery E2E")
            gid2 = cg2.graph_id
            client.add_node(gid2, "in", "input", io_layout=stereo, slice_hint="sliceA")
            client.add_node(gid2, "g1", "gain", gain_layout=stereo, gain_value=0.5, slice_hint="sliceA")
            client.add_node(gid2, "g2", "gain", gain_layout=stereo, gain_value=0.5, slice_hint="sliceB")
            client.add_node(gid2, "out", "output", io_layout=stereo, slice_hint="sliceB")
            client.connect_nodes(gid2, "in", 0, "g1", 0)
            client.connect_nodes(gid2, "g1", 0, "g2", 0)
            client.connect_nodes(gid2, "g2", 0, "out", 0)

            act2 = client.activate_graph(
                gid2, strategy="default", auto_restart_on_crash=True, max_restarts=2
            )
            self.assertTrue(act2.success, act2.error)
            self.assertEqual(act2.slice_count, 2)

            seen_events: list[str] = []
            ev_cond = threading.Condition()
            watch_call = client.watch_graph_events(gid2)

            def _watch_worker() -> None:
                try:
                    for ev in watch_call:
                        which = ev.WhichOneof("event")
                        with ev_cond:
                            if which:
                                seen_events.append(which)
                                ev_cond.notify_all()
                        if which == "graph_deactivated":
                            break
                except grpc.RpcError:
                    return

            watch_thread = threading.Thread(target=_watch_worker, daemon=True)
            watch_thread.start()
            time.sleep(0.15)  # Allow WatchGraphEvents RPC to register subscription on server

            def _wait_for_event(name: str, min_count: int = 1, timeout: float = 10.0) -> None:
                end = time.monotonic() + timeout
                with ev_cond:
                    while seen_events.count(name) < min_count:
                        rem = end - time.monotonic()
                        if rem <= 0:
                            self.fail(f"Timed out waiting for '{name}' (seen={seen_events})")
                        ev_cond.wait(rem)

            def _measure_steady(target_gid: str) -> float:
                ones = array.array("f", [1.0] * (bs * ch)).tobytes()

                def _gen():
                    for _ in range(4):
                        yield ones

                last = array.array("f")
                for blk in client.stream_graph_audio(target_gid, _gen(), audio_device=""):
                    chunk = array.array("f")
                    chunk.frombytes(blk.audio_data)
                    last = chunk
                self.assertGreater(len(last), 0)
                return float(last[-ch])

            self.assertAlmostEqual(_measure_steady(gid2), 0.25, places=3)

            d_before = GraphDetailModel.from_proto(client.get_graph_detail(gid2))
            slice_a = next(s for s in d_before.slices if "g1" in s.node_ids)
            slice_b = next(s for s in d_before.slices if "g2" in s.node_ids)
            self.assertGreater(slice_a.pid, 0)
            self.assertGreater(slice_b.pid, 0)

            # Kill sliceB externally -> auto-restart recovers sliceB while keeping sliceA intact
            _kill_pid_hard(slice_b.pid)
            _wait_for_event("slice_crashed", 1)
            _wait_for_event("slice_restarting", 1)
            _wait_for_event("slice_restarted", 1)

            d_after = GraphDetailModel.from_proto(client.get_graph_detail(gid2))
            slice_a_after = next(s for s in d_after.slices if s.slice_id == slice_a.slice_id)
            slice_b_after = next(s for s in d_after.slices if s.slice_id == slice_b.slice_id)
            self.assertEqual(slice_a_after.pid, slice_a.pid)
            self.assertGreater(slice_b_after.pid, 0)
            self.assertNotEqual(slice_b_after.pid, slice_b.pid)
            self.assertEqual(slice_b_after.restart_count, 1)
            self.assertAlmostEqual(_measure_steady(gid2), 0.25, places=3)

            # Manual RestartGraphSlice
            rst = client.restart_graph_slice(gid2, slice_b.slice_id)
            self.assertTrue(rst.success, rst.error)
            self.assertGreater(rst.new_pid, 0)
            self.assertNotEqual(rst.new_pid, slice_b_after.pid)
            _wait_for_event("slice_restarted", 2)
            self.assertAlmostEqual(_measure_steady(gid2), 0.25, places=3)

            client.deactivate_graph(gid2)
            _wait_for_event("graph_deactivated", 1)
            watch_thread.join(timeout=3.0)
            client.destroy_graph(gid2)


if __name__ == "__main__":
    unittest.main()
