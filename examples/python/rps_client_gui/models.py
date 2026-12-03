"""Typed UI models mirroring RPS gRPC graph, latency, PDC, slice, and plugin data."""

from __future__ import annotations

import os
import re
from dataclasses import dataclass, field

PLUGIN_CATEGORY_FILTERS: tuple[tuple[str, str], ...] = (
    ("all", "All Categories"),
    ("effect", "Effect"),
    ("instrument", "Instrument"),
    ("eq", "EQ"),
    ("dynamics", "Dynamics"),
    ("reverb", "Reverb"),
    ("delay", "Delay"),
    ("distortion", "Distortion"),
    ("modulation", "Modulation"),
    ("filter", "Filter"),
    ("spatial", "Spatial / Stereo"),
    ("mastering", "Mastering"),
    ("pitch_vocals", "Pitch / Vocals"),
    ("analyzer", "Analyzer"),
    ("restoration", "Restoration"),
    ("tools", "Tools / Utility"),
    ("note_effect", "MIDI / Note Effect"),
    ("generator", "Generator"),
    ("uncategorized", "Uncategorized"),
)

PLUGIN_LATENCY_FILTERS: tuple[tuple[str, str], ...] = (
    ("all", "All Latencies"),
    ("zero", "Zero (0 smp)"),
    ("low", "Low (≤ 64 smp, ~1.3 ms)"),
    ("tracking", "Tracking (≤ 256 smp, ~5.3 ms)"),
    ("high", "High (> 256 smp)"),
    ("unknown", "Unknown"),
)

_CAT_SPLIT_RE = re.compile(r"[|,/;]+")
_WORD_RE = re.compile(r"[a-z0-9]+(?:-[a-z0-9]+)*")


def format_plugin_version(version: str) -> str:
    """Format a plugin version string concisely (e.g. '1.2.3' -> 'v1.2.3', '' -> '')."""
    v = (version or "").strip()
    if not v:
        return ""
    if v[0] in ("v", "V") and len(v) > 1 and v[1].isdigit():
        return f"v{v[1:]}"
    return f"v{v}" if v[0].isdigit() else v


def format_plugin_latency(
    latency_samples: int,
    sample_rate: int = 48000,
    *,
    compact: bool = False,
) -> str:
    """Format a persisted plugin latency value (-1 = unknown, 0 = zero, >0 = samples)."""
    if latency_samples < 0:
        return "—"
    if latency_samples == 0:
        return "0 smp"
    if compact:
        return f"{latency_samples} smp"
    sr = sample_rate if sample_rate > 0 else 48000
    ms = samples_to_ms(latency_samples, sr)
    return f"{latency_samples} smp ({ms:.1f} ms)"


def plugin_matches_latency(
    latency_samples: int,
    filter_key: str,
    sample_rate: int = 48000,
) -> bool:
    """Return True if *latency_samples* matches a tracking preset in PLUGIN_LATENCY_FILTERS.

    Non-48 kHz sample rates are normalized to 48 kHz-equivalent samples so tracking
    thresholds remain consistent in milliseconds across sample rates.
    """
    key = (filter_key or "all").strip().lower()
    if not key or key == "all":
        return True
    if key == "unknown":
        return latency_samples < 0
    if latency_samples < 0:
        return False
    if key == "zero":
        return latency_samples == 0

    sr = sample_rate if sample_rate > 0 else 48000
    eff_48k = latency_samples if sr == 48000 else round(latency_samples * 48000.0 / float(sr))
    if key == "low":
        return eff_48k <= 64
    if key == "tracking":
        return eff_48k <= 256
    if key == "high":
        return eff_48k > 256
    return True


def unique_plugin_vendors(plugins: list[PluginEntry]) -> list[str]:
    """Return sorted unique non-empty developer/vendor names from *plugins*."""
    by_lower: dict[str, str] = {}
    for p in plugins:
        v = (p.vendor or "").strip()
        if v:
            by_lower.setdefault(v.lower(), v)
    return sorted(by_lower.values(), key=str.lower)


def plugin_matches_vendor(
    vendor: str,
    selected_vendor: str,
    *,
    exact: bool = False,
) -> bool:
    """Return True if *vendor* matches *selected_vendor*.

    Empty text, ``'all'``, or ``'All Developers'`` matches everything. When
    *exact* is True (e.g. chosen from the dropdown/completer), matches the
    developer name case-insensitively as a whole string; otherwise performs a
    case-insensitive substring match for live autocomplete typing.
    """
    sel = (selected_vendor or "").strip().lower()
    if not sel or sel in ("all", "all developers"):
        return True
    v = (vendor or "").strip().lower()
    if exact:
        return v == sel
    return sel in v


def plugin_matches_category(category: str, filter_key: str) -> bool:
    """Return True if a scanned plugin's raw category string matches *filter_key*.

    Normalizes across VST3 (``Fx|Reverb``), CLAP (``audio-effect, reverb, stereo``),
    AU (``Effect`` / ``Instrument``), LV2, LADSPA, VST2, and empty/uncategorized entries.
    """
    key = (filter_key or "all").strip().lower()
    if not key or key == "all":
        return True

    raw = (category or "").strip().lower()
    if key == "uncategorized":
        return not raw
    if not raw:
        return False

    tokens = {t.strip() for t in _CAT_SPLIT_RE.split(raw) if t.strip()}
    words = set(_WORD_RE.findall(raw))

    if key == "effect":
        return bool(
            tokens & {
                "fx",
                "audio-effect",
                "effect",
                "effects",
                "roomfx",
                "surroundfx",
                "spacializer",
                "multi-effects",
            }
        )
    if key == "instrument":
        return any(
            kw in t
            for t in tokens
            for kw in ("instrument", "synth", "sampler", "drum", "piano", "organ", "aumu")
        )
    if key == "eq":
        return "eq" in words or "equalizer" in words
    if key == "dynamics":
        return bool(
            words & {"dynamics", "compressor", "limiter", "gate", "expander"}
        ) or any("channel strip" in t for t in tokens)
    if key == "reverb":
        return "reverb" in words or "roomfx" in tokens
    if key == "delay":
        return "delay" in words or "time" in tokens
    if key == "distortion":
        return bool(
            words & {"distortion", "saturation", "bitcrusher", "tape", "lo-fi", "harmonic", "guitar"}
        )
    if key == "modulation":
        return bool(words & {"modulation", "chorus", "flanger", "phaser", "rotary"})
    if key == "filter":
        return bool(words & {"filter", "resonator"})
    if key == "spatial":
        if words & {"spatial", "spacializer", "surround", "surroundfx", "ambisonics", "up-downmix"}:
            return True
        # Match VST3's explicit "Fx|Stereo" category without matching CLAP's generic "stereo" I/O tag
        return "|" in raw and "stereo" in tokens
    if key == "mastering":
        return "mastering" in words
    if key == "pitch_vocals":
        return bool(words & {"pitch", "pitch-shifter", "vocals", "vocoder"}) or any(
            "pitch shift" in t for t in tokens
        )
    if key == "analyzer":
        return bool(words & {"analyzer", "analysis"})
    if key == "restoration":
        return "restoration" in words
    if key == "tools":
        return bool(words & {"tools", "utility"})
    if key == "note_effect":
        return "note-effect" in tokens or "midi" in words
    if key == "generator":
        return "generator" in words
    return key in raw


def samples_to_ms(samples: int, sample_rate: int) -> float:
    if sample_rate <= 0:
        return 0.0
    return (samples * 1000.0) / float(sample_rate)


def format_latency(samples: int, sample_rate: int) -> str:
    ms = samples_to_ms(samples, sample_rate)
    return f"{samples} smp ({ms:.2f} ms)"


@dataclass
class PluginEntry:
    id: int
    format: str
    path: str
    name: str
    uid: str
    vendor: str
    version: str
    category: str
    num_inputs: int
    num_outputs: int
    latency_samples: int = -1
    latency_sample_rate: int = 0
    description: str = ""
    url: str = ""
    status: str = "SUCCESS"
    error_message: str = ""
    scan_time_ms: int = 0
    file_mtime: str = ""
    file_hash: str = ""
    factory_email: str = ""
    factory_flags: int = 0
    architecture: str = ""
    last_scanned: str = ""
    parameter_count: int = 0
    class_index: int = -1
    class_category: str = ""
    sub_categories: str = ""
    sdk_version: str = ""
    class_flags: int = 0
    cardinality: int = 0

    @property
    def identity_key(self) -> tuple[str, str]:
        """Stable key distinguishing sub-plugins inside multi-class shells (e.g. WaveShell)."""
        return (self.path, (self.uid or "").lower())

    @property
    def latency_ms(self) -> float | None:
        if self.latency_samples < 0:
            return None
        sr = self.latency_sample_rate if self.latency_sample_rate > 0 else 48000
        return round(samples_to_ms(self.latency_samples, sr), 3)

    @classmethod
    def from_proto(cls, p) -> PluginEntry:
        lat = int(getattr(p, "latency_samples", -1))
        lat_sr = int(getattr(p, "latency_sample_rate", 0))
        return cls(
            id=int(p.id),
            format=p.format,
            path=p.path,
            name=p.name or os.path.basename(p.path),
            uid=p.uid,
            vendor=p.vendor,
            version=p.version,
            category=p.category,
            num_inputs=int(p.num_inputs),
            num_outputs=int(p.num_outputs),
            latency_samples=lat,
            latency_sample_rate=lat_sr,
            description=str(getattr(p, "description", "")),
            url=str(getattr(p, "url", "")),
            status=str(getattr(p, "status", "SUCCESS") or "SUCCESS"),
            error_message=str(getattr(p, "error_message", "")),
            scan_time_ms=int(getattr(p, "scan_time_ms", 0)),
            file_mtime=str(getattr(p, "file_mtime", "")),
            file_hash=str(getattr(p, "file_hash", "")),
            factory_email=str(getattr(p, "factory_email", "")),
            factory_flags=int(getattr(p, "factory_flags", 0)),
            architecture=str(getattr(p, "architecture", "")),
            last_scanned=str(getattr(p, "last_scanned", "")),
            parameter_count=int(getattr(p, "parameter_count", 0)),
            class_index=int(getattr(p, "class_index", -1)),
            class_category=str(getattr(p, "class_category", "")),
            sub_categories=str(getattr(p, "sub_categories", "")),
            sdk_version=str(getattr(p, "sdk_version", "")),
            class_flags=int(getattr(p, "class_flags", 0)),
            cardinality=int(getattr(p, "cardinality", 0)),
        )


PLUGIN_EXPORT_COLUMNS: list[str] = [
    "id",
    "format",
    "name",
    "vendor",
    "version",
    "uid",
    "category",
    "latency_samples",
    "latency_sample_rate",
    "latency_ms",
    "num_inputs",
    "num_outputs",
    "parameter_count",
    "architecture",
    "status",
    "error_message",
    "scan_time_ms",
    "last_scanned",
    "path",
    "description",
    "url",
    "factory_email",
    "factory_flags",
    "file_mtime",
    "file_hash",
    "class_index",
    "class_category",
    "sub_categories",
    "sdk_version",
    "class_flags",
    "cardinality",
]

_INT_EXPORT_COLS = {
    "id",
    "latency_samples",
    "latency_sample_rate",
    "num_inputs",
    "num_outputs",
    "parameter_count",
    "scan_time_ms",
    "factory_flags",
    "class_index",
    "class_flags",
    "cardinality",
}


def _plugin_export_row(p: PluginEntry, *, for_xlsx: bool) -> list[object]:
    lat_ms = p.latency_ms
    class_idx: int | str | None = p.class_index if p.class_index >= 0 else (None if for_xlsx else "")
    lat_ms_val: float | str | None = lat_ms if lat_ms is not None else (None if for_xlsx else "")
    return [
        p.id,
        p.format,
        p.name,
        p.vendor,
        p.version,
        p.uid,
        p.category,
        p.latency_samples,
        p.latency_sample_rate,
        lat_ms_val,
        p.num_inputs,
        p.num_outputs,
        p.parameter_count,
        p.architecture,
        p.status,
        p.error_message,
        p.scan_time_ms,
        p.last_scanned,
        p.path,
        p.description,
        p.url,
        p.factory_email,
        p.factory_flags,
        p.file_mtime,
        p.file_hash,
        class_idx,
        p.class_category,
        p.sub_categories,
        p.sdk_version,
        p.class_flags,
        p.cardinality,
    ]


def write_plugins_xlsx(file_path: str, plugins: list[PluginEntry]) -> int:
    """Export *plugins* with all SQLite metadata and measured latency to an Excel ``.xlsx`` workbook."""
    from openpyxl import Workbook
    from openpyxl.styles import Alignment, Font, PatternFill
    from openpyxl.utils import get_column_letter

    wb = Workbook()
    ws = wb.active
    assert ws is not None
    ws.title = "Plugins"

    header_font = Font(bold=True, color="FFFFFF")
    header_fill = PatternFill(start_color="1F2937", end_color="1F2937", fill_type="solid")
    header_align = Alignment(vertical="center")

    ws.append(PLUGIN_EXPORT_COLUMNS)
    col_widths = [len(h) for h in PLUGIN_EXPORT_COLUMNS]
    for col_idx in range(1, len(PLUGIN_EXPORT_COLUMNS) + 1):
        cell = ws.cell(row=1, column=col_idx)
        cell.font = header_font
        cell.fill = header_fill
        cell.alignment = header_align

    for row_num, p in enumerate(plugins, start=2):
        values = _plugin_export_row(p, for_xlsx=True)
        for col_idx, (col_name, val) in enumerate(zip(PLUGIN_EXPORT_COLUMNS, values, strict=True), start=1):
            cell = ws.cell(row=row_num, column=col_idx, value=val)
            if col_name == "latency_ms" and val is not None:
                cell.number_format = "0.000"
            elif col_name in _INT_EXPORT_COLS and val is not None:
                cell.number_format = "#,##0"
            elif isinstance(val, str):
                # Force explicit text format so Excel won't coerce version strings ("1.2") to dates
                # or strip leading zeros on hex UIDs / CRC hashes.
                cell.number_format = "@"
            if val is not None:
                col_widths[col_idx - 1] = max(col_widths[col_idx - 1], len(str(val)))

    ws.freeze_panes = "A2"
    ws.auto_filter.ref = f"A1:{get_column_letter(len(PLUGIN_EXPORT_COLUMNS))}{max(len(plugins) + 1, 1)}"
    for col_idx, width in enumerate(col_widths, start=1):
        ws.column_dimensions[get_column_letter(col_idx)].width = min(max(width + 3, 10), 54)

    wb.save(file_path)
    return len(plugins)


def write_plugins_csv(file_path: str, plugins: list[PluginEntry]) -> int:
    """Export *plugins* with all SQLite metadata and measured latency to UTF-8-BOM CSV."""
    import csv

    with open(file_path, "w", encoding="utf-8-sig", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(PLUGIN_EXPORT_COLUMNS)
        for p in plugins:
            writer.writerow(_plugin_export_row(p, for_xlsx=False))
    return len(plugins)


@dataclass
class GraphSummary:
    graph_id: str
    name: str
    state: str
    node_count: int
    edge_count: int
    slice_count: int
    strategy: str

    @classmethod
    def from_proto(cls, g) -> GraphSummary:
        return cls(
            graph_id=g.graph_id,
            name=g.name,
            state=g.state or "inactive",
            node_count=int(g.node_count),
            edge_count=int(g.edge_count),
            slice_count=int(g.slice_count),
            strategy=g.strategy or "performance",
        )

    def display_label(self) -> str:
        prefix = f"{self.name} ({self.graph_id})" if self.name else self.graph_id
        return f"{prefix} [{self.state}]"


@dataclass
class NodeModel:
    node_id: str
    node_type: str
    plugin_path: str = ""
    plugin_format: str = ""
    plugin_uid: str = ""
    plugin_name: str = ""
    input_channels: int = 0
    output_channels: int = 0
    input_port_count: int = 0
    output_port_count: int = 0
    latency_samples: int = 0
    cumulative_latency_samples: int = 0
    slice_hint: str = ""
    slice_index: int = -1
    channel_format: str = "stereo"
    shm_name: str = ""
    gain_value: float = 1.0
    gain_mute: bool = False
    gain_bypass: bool = False
    bypassed: bool = False
    delta: bool = False
    delay_samples: int = 0
    mixer_input_gains: list[float] = field(default_factory=list)
    is_pdc_node: bool = False
    gui_open: bool = False

    @property
    def supports_bypass(self) -> bool:
        return (
            not self.is_pdc_node
            and not self.node_id.startswith("__pdc_")
            and self.node_type in ("plugin", "gain", "delay", "channel_router")
            and self.input_port_count == 1
            and self.output_port_count == 1
            and self.input_channels > 0
            and self.input_channels == self.output_channels
        )

    @property
    def supports_delta(self) -> bool:
        return self.node_type == "plugin" and self.supports_bypass

    @property
    def display_title(self) -> str:
        if self.is_pdc_node:
            return f"PDC +{self.delay_samples} smp"
        if self.node_type == "plugin":
            if self.plugin_name:
                return self.plugin_name
            if self.plugin_path:
                return os.path.splitext(os.path.basename(self.plugin_path))[0]
        return self.node_id

    @classmethod
    def from_proto(cls, n) -> NodeModel:
        bypassed = bool(getattr(n, "bypassed", False)) or bool(n.gain_bypass)
        delta = bool(getattr(n, "delta", False)) and not bypassed
        return cls(
            node_id=n.node_id,
            node_type=n.type,
            plugin_path=n.plugin_path,
            plugin_format=n.format,
            plugin_uid=str(getattr(n, "plugin_uid", "")),
            input_channels=int(n.input_channels),
            output_channels=int(n.output_channels),
            input_port_count=int(n.input_port_count),
            output_port_count=int(n.output_port_count),
            latency_samples=int(n.latency_samples),
            cumulative_latency_samples=int(n.cumulative_latency_samples),
            slice_hint=n.slice_hint,
            slice_index=int(n.slice_index),
            channel_format=n.channel_format or "stereo",
            shm_name=n.shm_name,
            gain_value=float(n.gain_value),
            gain_mute=bool(n.gain_mute),
            gain_bypass=bypassed if n.type == "gain" else bool(n.gain_bypass),
            bypassed=bypassed,
            delta=delta,
            delay_samples=int(n.delay_samples),
            mixer_input_gains=list(n.mixer_input_gains),
        )


@dataclass
class EdgeModel:
    edge_id: str
    source_node_id: str
    source_port: int
    dest_node_id: str
    dest_port: int
    pdc_delay_samples: int = 0
    pdc_node_id: str = ""
    is_cross_slice: bool = False
    bridge_shm_name: str = ""
    bridge_latency_samples: int = 0

    @classmethod
    def from_proto(cls, e) -> EdgeModel:
        return cls(
            edge_id=e.edge_id,
            source_node_id=e.source_node_id,
            source_port=int(e.source_port),
            dest_node_id=e.dest_node_id,
            dest_port=int(e.dest_port),
            pdc_delay_samples=int(e.pdc_delay_samples),
            pdc_node_id=e.pdc_node_id,
            is_cross_slice=bool(e.is_cross_slice),
            bridge_shm_name=e.bridge_shm_name,
            bridge_latency_samples=int(e.bridge_latency_samples),
        )


@dataclass
class SliceModel:
    slice_index: int
    slice_id: str
    state: str
    pid: int
    node_ids: list[str]
    recent_stderr: str
    restart_count: int = 0

    @classmethod
    def from_proto(cls, s) -> SliceModel:
        return cls(
            slice_index=int(s.slice_index),
            slice_id=s.slice_id,
            state=s.state,
            pid=int(s.pid),
            node_ids=list(s.node_ids),
            recent_stderr=s.recent_stderr,
            restart_count=int(getattr(s, "restart_count", 0)),
        )


@dataclass
class BridgeModel:
    shm_name: str
    source_slice_index: int
    dest_slice_index: int
    source_node_id: str
    source_port: int
    dest_node_id: str
    dest_port: int
    channel_count: int
    latency_samples: int

    @classmethod
    def from_proto(cls, b) -> BridgeModel:
        return cls(
            shm_name=b.shm_name,
            source_slice_index=int(b.source_slice_index),
            dest_slice_index=int(b.dest_slice_index),
            source_node_id=b.source_node_id,
            source_port=int(b.source_port),
            dest_node_id=b.dest_node_id,
            dest_port=int(b.dest_port),
            channel_count=int(b.channel_count),
            latency_samples=int(b.latency_samples),
        )


@dataclass
class PdcNodeModel:
    pdc_node_id: str
    delay_samples: int
    source_node_id: str
    source_port: int
    dest_node_id: str
    dest_port: int
    slice_index: int

    @classmethod
    def from_proto(cls, p) -> PdcNodeModel:
        return cls(
            pdc_node_id=p.pdc_node_id,
            delay_samples=int(p.delay_samples),
            source_node_id=p.source_node_id,
            source_port=int(p.source_port),
            dest_node_id=p.dest_node_id,
            dest_port=int(p.dest_port),
            slice_index=int(p.slice_index),
        )


@dataclass
class GraphDetailModel:
    graph_id: str
    name: str
    state: str
    strategy: str
    sample_rate: int = 48000
    block_size: int = 128
    total_output_latency_samples: int = 0
    audio_shm_name: str = ""
    telemetry_generation: int = 0
    nodes: list[NodeModel] = field(default_factory=list)
    edges: list[EdgeModel] = field(default_factory=list)
    slices: list[SliceModel] = field(default_factory=list)
    bridges: list[BridgeModel] = field(default_factory=list)
    pdc_nodes: list[PdcNodeModel] = field(default_factory=list)

    def node_map(self) -> dict[str, NodeModel]:
        return {n.node_id: n for n in self.nodes}

    def edge_map(self) -> dict[str, EdgeModel]:
        return {e.edge_id: e for e in self.edges}

    @classmethod
    def from_proto(cls, resp) -> GraphDetailModel:
        return cls(
            graph_id=resp.graph_id,
            name=resp.name,
            state=resp.state or "inactive",
            strategy=resp.strategy or "performance",
            sample_rate=int(resp.sample_rate) or 48000,
            block_size=int(resp.block_size) or 128,
            total_output_latency_samples=int(resp.total_output_latency_samples),
            audio_shm_name=resp.audio_shm_name,
            telemetry_generation=int(resp.telemetry_generation),
            nodes=[NodeModel.from_proto(n) for n in resp.nodes],
            edges=[EdgeModel.from_proto(e) for e in resp.edges],
            slices=[SliceModel.from_proto(s) for s in resp.slices],
            bridges=[BridgeModel.from_proto(b) for b in resp.bridges],
            pdc_nodes=[PdcNodeModel.from_proto(p) for p in resp.pdc_nodes],
        )
