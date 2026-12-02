"""Typed UI models mirroring RPS gRPC graph, latency, PDC, slice, and plugin data."""

from __future__ import annotations

import os
from dataclasses import dataclass, field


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

    @classmethod
    def from_proto(cls, p) -> PluginEntry:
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
        )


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
    delay_samples: int = 0
    mixer_input_gains: list[float] = field(default_factory=list)
    is_pdc_node: bool = False
    gui_open: bool = False

    @property
    def display_title(self) -> str:
        if self.is_pdc_node:
            return f"PDC +{self.delay_samples} smp"
        if self.node_type == "plugin" and self.plugin_path:
            return os.path.splitext(os.path.basename(self.plugin_path))[0]
        return self.node_id

    @classmethod
    def from_proto(cls, n) -> NodeModel:
        return cls(
            node_id=n.node_id,
            node_type=n.type,
            plugin_path=n.plugin_path,
            plugin_format=n.format,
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
            gain_bypass=bool(n.gain_bypass),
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

    @classmethod
    def from_proto(cls, s) -> SliceModel:
        return cls(
            slice_index=int(s.slice_index),
            slice_id=s.slice_id,
            state=s.state,
            pid=int(s.pid),
            node_ids=list(s.node_ids),
            recent_stderr=s.recent_stderr,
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
