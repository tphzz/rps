"""QGraphicsScene managing RPS visual nodes, edges, PDC expansion, and slice containers."""

from __future__ import annotations

from PySide6.QtCore import QPointF, Qt, Signal
from PySide6.QtWidgets import QGraphicsScene, QGraphicsSceneMouseEvent

from rps_client_gui.graph.edge_item import GraphEdgeItem
from rps_client_gui.graph.layout import compute_layered_layout
from rps_client_gui.graph.node_item import GraphNodeItem, PortSocketItem
from rps_client_gui.graph.slice_item import SliceGroupItem
from rps_client_gui.models import EdgeModel, GraphDetailModel, NodeModel


class GraphScene(QGraphicsScene):
    """Scene hosting GraphNodeItem, GraphEdgeItem, and SliceGroupItem elements."""

    node_selected = Signal(object)       # NodeModel | None
    edge_selected = Signal(object)       # EdgeModel | None
    slice_selected = Signal(object)      # SliceModel | None
    connection_requested = Signal(str, int, str, int, bool)  # src_node, src_port, dst_node, dst_port, replace_existing
    node_gui_toggled = Signal(str)       # node_id
    node_bypass_toggled = Signal(str, bool)  # (node_id, new_bypassed)
    delete_requested = Signal(list, list, bool)  # (node_ids, edge_ids, heal_bypass)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setSceneRect(-4000.0, -3000.0, 8000.0, 6000.0)

        self._graph: GraphDetailModel | None = None
        self._node_items: dict[str, GraphNodeItem] = {}
        self._edge_items: dict[str, GraphEdgeItem] = {}
        self._slice_items: list[SliceGroupItem] = []
        self._saved_positions: dict[str, tuple[float, float]] = {}
        self._open_gui_nodes: set[str] = set()
        self._validation_errors: dict[str, str] = {}

        self.show_slices = True
        self.show_expanded_pdc = False
        self.snap_to_grid = True
        self.grid_step = 20.0

        # Interactive wire-drag & drop-on-wire state
        self._drag_source_socket: PortSocketItem | None = None
        self._drag_temp_edge: GraphEdgeItem | None = None
        self._drag_hover_target: PortSocketItem | None = None
        self._drag_hover_mode: str = ""
        self._drop_highlight_edge_id: str | None = None

        self.selectionChanged.connect(self._on_selection_changed)

    @property
    def current_graph(self) -> GraphDetailModel | None:
        return self._graph

    @property
    def node_items(self) -> dict[str, GraphNodeItem]:
        return self._node_items

    @property
    def edge_items(self) -> dict[str, GraphEdgeItem]:
        return self._edge_items

    @property
    def slice_items(self) -> list[SliceGroupItem]:
        return self._slice_items

    def set_open_gui_nodes(self, node_ids: set[str]) -> None:
        self._open_gui_nodes = set(node_ids)
        for nid, item in self._node_items.items():
            if not item.model.is_pdc_node:
                item.model.gui_open = nid in self._open_gui_nodes
                item.update()

    def set_validation_errors(self, errors: dict[str, str]) -> None:
        self._validation_errors = dict(errors)
        for nid, item in self._node_items.items():
            item.set_validation_error(self._validation_errors.get(nid, ""))

    def set_show_slices(self, enabled: bool) -> None:
        self.show_slices = enabled
        for s_item in self._slice_items:
            s_item.setVisible(enabled)

    def set_show_expanded_pdc(self, expanded: bool) -> None:
        if self.show_expanded_pdc == expanded:
            return
        self.show_expanded_pdc = expanded
        if self._graph is not None:
            self.load_graph(self._graph, reset_positions=False)

    def record_drop_position(self, node_id: str, scene_pos: QPointF) -> None:
        x, y = self._maybe_snap(scene_pos.x(), scene_pos.y())
        self._saved_positions[node_id] = (x, y)

    def clear_graph(self) -> None:
        self._cancel_wire_drag()
        self._drop_highlight_edge_id = None
        self._graph = None
        self._node_items.clear()
        self._edge_items.clear()
        self._slice_items.clear()
        self._saved_positions.clear()
        self._validation_errors.clear()
        self.clear()

    def load_graph(self, graph: GraphDetailModel, reset_positions: bool = False) -> None:
        """Render GraphDetailModel onto the scene, preserving user-dragged positions."""
        self._cancel_wire_drag()
        self._drop_highlight_edge_id = None
        prev_graph_id = self._graph.graph_id if self._graph else None
        if reset_positions or prev_graph_id != graph.graph_id:
            self._saved_positions.clear()
        else:
            for nid, item in self._node_items.items():
                p = item.pos()
                self._saved_positions[nid] = (p.x(), p.y())

        # Preserve selection across periodic telemetry refreshes
        sel_nodes = {nid for nid, it in self._node_items.items() if it.isSelected()}
        sel_edges = {eid for eid, it in self._edge_items.items() if it.isSelected()}

        self._graph = graph
        self._node_items.clear()
        self._edge_items.clear()
        self._slice_items.clear()
        self.blockSignals(True)
        self.clear()

        # Build visual nodes & edges (either logical+PDC badges OR expanded inline __pdc_* cards)
        vis_nodes: list[NodeModel] = []
        for n in graph.nodes:
            n_copy = NodeModel(**n.__dict__)
            n_copy.gui_open = n.node_id in self._open_gui_nodes
            vis_nodes.append(n_copy)

        vis_edges: list[EdgeModel] = []
        pdc_slice_lookup: dict[str, int] = {p.pdc_node_id: p.slice_index for p in graph.pdc_nodes}
        node_by_id = {n.node_id: n for n in vis_nodes}

        if self.show_expanded_pdc:
            for e in graph.edges:
                if e.pdc_delay_samples > 0:
                    pdc_id = e.pdc_node_id or f"__pdc_{e.edge_id}"
                    src_node = node_by_id.get(e.source_node_id)
                    ch = src_node.output_channels if src_node and src_node.output_channels > 0 else 2
                    src_cum = src_node.cumulative_latency_samples if src_node else 0
                    s_idx = pdc_slice_lookup.get(pdc_id, src_node.slice_index if src_node else -1)
                    pdc_node = NodeModel(
                        node_id=pdc_id,
                        node_type="delay",
                        input_channels=ch,
                        output_channels=ch,
                        input_port_count=1,
                        output_port_count=1,
                        latency_samples=e.pdc_delay_samples,
                        cumulative_latency_samples=src_cum + e.pdc_delay_samples,
                        slice_index=s_idx,
                        channel_format="stereo" if ch == 2 else f"{ch}ch",
                        delay_samples=e.pdc_delay_samples,
                        is_pdc_node=True,
                    )
                    vis_nodes.append(pdc_node)
                    # Split logical edge into (src -> pdc) and (pdc -> dst)
                    vis_edges.append(
                        EdgeModel(
                            edge_id=f"{e.edge_id}__pre",
                            source_node_id=e.source_node_id,
                            source_port=e.source_port,
                            dest_node_id=pdc_id,
                            dest_port=0,
                            is_cross_slice=e.is_cross_slice,
                            bridge_shm_name=e.bridge_shm_name,
                            bridge_latency_samples=e.bridge_latency_samples,
                        )
                    )
                    vis_edges.append(
                        EdgeModel(
                            edge_id=f"{e.edge_id}__post",
                            source_node_id=pdc_id,
                            source_port=0,
                            dest_node_id=e.dest_node_id,
                            dest_port=e.dest_port,
                        )
                    )
                else:
                    vis_edges.append(e)
        else:
            vis_edges = list(graph.edges)

        # Compute automatic layered layout for any nodes lacking saved coordinates
        all_ids = [n.node_id for n in vis_nodes]
        edge_pairs = [(e.source_node_id, e.dest_node_id) for e in vis_edges]
        type_map = {n.node_id: n.node_type for n in vis_nodes}
        auto_pos = compute_layered_layout(all_ids, edge_pairs, node_types=type_map)

        connected_dest_nodes = {e.dest_node_id for e in graph.edges}
        incoming_counts: dict[tuple[str, int], int] = {}
        for e in graph.edges:
            key = (e.dest_node_id, e.dest_port)
            incoming_counts[key] = incoming_counts.get(key, 0) + 1
        is_active = graph.state == "active"

        for n in vis_nodes:
            item = GraphNodeItem(
                n,
                sample_rate=graph.sample_rate,
                on_moved=self._on_node_moved,
                on_gui_toggle=lambda nid: self.node_gui_toggled.emit(nid),
                on_bypass_toggle=lambda nid, byp: self.node_bypass_toggled.emit(nid, byp),
            )
            if not n.is_pdc_node:
                for sock in item.input_ports:
                    sock.set_incoming_count(incoming_counts.get((n.node_id, sock.port_index), 0))
            if n.node_id in self._saved_positions:
                px, py = self._saved_positions[n.node_id]
            else:
                px, py = auto_pos.get(n.node_id, (0.0, 0.0))
                self._saved_positions[n.node_id] = (px, py)
            item.setPos(px, py)
            if (
                is_active
                and not n.is_pdc_node
                and n.node_type not in ("input", "sidechain_input", "receive")
                and n.input_port_count > 0
                and n.node_id not in connected_dest_nodes
            ):
                item.set_dormant(True)
            if n.node_id in self._validation_errors:
                item.set_validation_error(self._validation_errors[n.node_id])
            if n.node_id in sel_nodes:
                item.setSelected(True)
            self.addItem(item)
            self._node_items[n.node_id] = item

        # Create edges
        for e in vis_edges:
            src_item = self._node_items.get(e.source_node_id)
            dst_item = self._node_items.get(e.dest_node_id)
            if not src_item or not dst_item:
                continue
            src_sock = src_item.get_port_socket("out", e.source_port)
            dst_sock = dst_item.get_port_socket("in", e.dest_port)
            if not src_sock or not dst_sock:
                continue
            edge_item = GraphEdgeItem(
                e,
                sample_rate=graph.sample_rate,
                source_socket=src_sock,
                dest_socket=dst_sock,
                show_pdc_badge=not self.show_expanded_pdc,
            )
            if e.edge_id in sel_edges:
                edge_item.setSelected(True)
            self.addItem(edge_item)
            self._edge_items[e.edge_id] = edge_item

        # Create process-slice swimlane frames behind member nodes
        for s_model in graph.slices:
            members: list[GraphNodeItem] = []
            for nid in s_model.node_ids:
                if nid in self._node_items:
                    members.append(self._node_items[nid])
            if self.show_expanded_pdc:
                for nid, n_item in self._node_items.items():
                    if n_item.model.is_pdc_node and n_item.model.slice_index == s_model.slice_index:
                        members.append(n_item)
            if not members:
                continue
            s_item = SliceGroupItem(s_model, members)
            s_item.setVisible(self.show_slices)
            self.addItem(s_item)
            self._slice_items.append(s_item)

        self.blockSignals(False)

    def auto_layout(self) -> None:
        if self._graph is not None:
            self.load_graph(self._graph, reset_positions=True)

    def _maybe_snap(self, x: float, y: float) -> tuple[float, float]:
        if not self.snap_to_grid:
            return x, y
        g = self.grid_step
        return round(x / g) * g, round(y / g) * g

    def _on_node_moved(self, node_item: GraphNodeItem) -> None:
        p = node_item.pos()
        self._saved_positions[node_item.model.node_id] = (p.x(), p.y())
        for edge in self._edge_items.values():
            if edge.source_socket and edge.source_socket.node_item is node_item or edge.dest_socket and edge.dest_socket.node_item is node_item:
                edge.update_path()
        for s_item in self._slice_items:
            if node_item in s_item.member_items:
                s_item.recompute_bounds()

    def _on_selection_changed(self) -> None:
        selected = self.selectedItems()
        for it in selected:
            if isinstance(it, GraphNodeItem):
                self.node_selected.emit(it.model)
                return
        for it in selected:
            if isinstance(it, GraphEdgeItem) and it.model is not None:
                self.edge_selected.emit(it.model)
                return
        for it in selected:
            if isinstance(it, SliceGroupItem):
                self.slice_selected.emit(it.model)
                return
        self.node_selected.emit(None)

    @staticmethod
    def normalize_edge_id(edge_id: str) -> str:
        """Map expanded PDC split edge IDs (__pre / __post) back to their logical edge ID."""
        if edge_id.endswith("__pre"):
            return edge_id[:-5]
        if edge_id.endswith("__post"):
            return edge_id[:-6]
        return edge_id

    def edge_near(self, scene_pos: QPointF, radius: float = 20.0) -> str | None:
        """Find the nearest logical edge_id within @p radius scene pixels of @p scene_pos."""
        best_dist = radius
        best_edge_id: str | None = None
        for eid, edge_item in self._edge_items.items():
            if edge_item.model is None:
                continue
            d = edge_item.distance_to_point(scene_pos)
            if d <= best_dist:
                best_dist = d
                best_edge_id = self.normalize_edge_id(eid)
        return best_edge_id

    def set_drop_highlight_edge(self, logical_edge_id: str | None) -> None:
        """Highlight (or clear) candidate wire for drag-and-drop inline node insertion."""
        if self._drop_highlight_edge_id == logical_edge_id:
            return
        self._drop_highlight_edge_id = logical_edge_id
        for eid, edge_item in self._edge_items.items():
            matched = logical_edge_id is not None and self.normalize_edge_id(eid) == logical_edge_id
            edge_item.set_drop_highlight(matched)

    def set_node_bypass_visual(self, node_id: str, bypassed: bool) -> None:
        """Update a node card's bypass state immediately for responsive optimistic feedback."""
        item = self._node_items.get(node_id)
        if item is None or item.model.is_pdc_node:
            return
        item.model.bypassed = bypassed
        if bypassed:
            item.model.delta = False
        if item.model.node_type == "gain":
            item.model.gain_bypass = bypassed
        item._update_tooltip()
        item.update()

    def set_node_delta_visual(self, node_id: str, delta: bool) -> None:
        """Update a plugin node card's session-only delta state immediately."""
        item = self._node_items.get(node_id)
        if item is None or item.model.is_pdc_node:
            return
        item.model.delta = delta
        if delta:
            item.model.bypassed = False
        item._update_tooltip()
        item.update()

    def has_selected_bypassable_node(self) -> bool:
        return any(
            isinstance(it, GraphNodeItem) and it.model.supports_bypass
            for it in self.selectedItems()
        )

    def toggle_bypass_selected_items(self) -> None:
        """Toggle bypass on all selected bypassable nodes."""
        for it in self.selectedItems():
            if isinstance(it, GraphNodeItem) and it.model.supports_bypass:
                self.node_bypass_toggled.emit(it.model.node_id, not it.model.bypassed)

    def delete_selected_items(self, heal_bypass: bool = True) -> None:
        node_ids: list[str] = []
        edge_ids: list[str] = []
        for it in self.selectedItems():
            if isinstance(it, GraphNodeItem) and not it.model.is_pdc_node:
                node_ids.append(it.model.node_id)
            elif isinstance(it, GraphEdgeItem) and it.model is not None:
                eid = self.normalize_edge_id(it.model.edge_id)
                if eid not in edge_ids:
                    edge_ids.append(eid)
        if node_ids or edge_ids:
            self.delete_requested.emit(node_ids, edge_ids, heal_bypass)

    # --- Interactive wire dragging from PortSocketItem ---

    def _socket_at(self, scene_pos: QPointF) -> PortSocketItem | None:
        for item in self.items(scene_pos):
            if isinstance(item, PortSocketItem):
                return item
        return None

    def _edge_already_exists(
        self, src_node: str, src_port: int, dst_node: str, dst_port: int
    ) -> bool:
        if self._graph is None:
            return False
        return any(
            e.source_node_id == src_node
            and e.source_port == src_port
            and e.dest_node_id == dst_node
            and e.dest_port == dst_port
            for e in self._graph.edges
        )

    def _cancel_wire_drag(self) -> None:
        if self._drag_hover_target:
            self._drag_hover_target.set_drop_highlight(False)
            self._drag_hover_target = None
        self._drag_hover_mode = ""
        if self._drag_temp_edge:
            if self._drag_temp_edge.scene() is self:
                self.removeItem(self._drag_temp_edge)
            self._drag_temp_edge = None
        self._drag_source_socket = None

    def mousePressEvent(self, event: QGraphicsSceneMouseEvent) -> None:
        if event.button() == Qt.MouseButton.LeftButton:
            sock = self._socket_at(event.scenePos())
            if sock is not None and not sock.node_item.model.is_pdc_node:
                self._drag_source_socket = sock
                self._drag_temp_edge = GraphEdgeItem(None, source_socket=sock)
                self._drag_temp_edge.set_temp_end(event.scenePos())
                self.addItem(self._drag_temp_edge)
                event.accept()
                return
        super().mousePressEvent(event)

    def mouseMoveEvent(self, event: QGraphicsSceneMouseEvent) -> None:
        if self._drag_temp_edge is not None and self._drag_source_socket is not None:
            self._drag_temp_edge.set_temp_end(event.scenePos())
            cand = self._socket_at(event.scenePos())
            replace_mode = bool(event.modifiers() & Qt.KeyboardModifier.ShiftModifier)
            valid_target: PortSocketItem | None = None
            target_mode = ""
            if (
                cand is not None
                and cand.direction != self._drag_source_socket.direction
                and cand.node_item is not self._drag_source_socket.node_item
                and not cand.node_item.model.is_pdc_node
            ):
                if self._drag_source_socket.direction == "out":
                    out_sock, in_sock = self._drag_source_socket, cand
                else:
                    out_sock, in_sock = cand, self._drag_source_socket
                is_dup = self._edge_already_exists(
                    out_sock.node_item.model.node_id,
                    out_sock.port_index,
                    in_sock.node_item.model.node_id,
                    in_sock.port_index,
                )
                if replace_mode or not is_dup:
                    valid_target = cand
                    if in_sock.incoming_count >= 1:
                        target_mode = "replace" if replace_mode else "sum"
                    else:
                        target_mode = "connect"
            if self._drag_hover_target is not valid_target or self._drag_hover_mode != target_mode:
                if self._drag_hover_target:
                    self._drag_hover_target.set_drop_highlight(False)
                self._drag_hover_target = valid_target
                self._drag_hover_mode = target_mode
                if self._drag_hover_target:
                    self._drag_hover_target.set_drop_highlight(True, mode=target_mode)
            event.accept()
            return
        super().mouseMoveEvent(event)

    def mouseReleaseEvent(self, event: QGraphicsSceneMouseEvent) -> None:
        if self._drag_temp_edge is not None and self._drag_source_socket is not None:
            src = self._drag_source_socket
            dst = self._drag_hover_target or self._socket_at(event.scenePos())
            replace_existing = bool(event.modifiers() & Qt.KeyboardModifier.ShiftModifier)
            self._cancel_wire_drag()
            if (
                dst is not None
                and dst.direction != src.direction
                and dst.node_item is not src.node_item
                and not dst.node_item.model.is_pdc_node
            ):
                if src.direction == "out":
                    out_sock, in_sock = src, dst
                else:
                    out_sock, in_sock = dst, src
                out_nid = out_sock.node_item.model.node_id
                in_nid = in_sock.node_item.model.node_id
                if replace_existing or not self._edge_already_exists(
                    out_nid, out_sock.port_index, in_nid, in_sock.port_index
                ):
                    self.connection_requested.emit(
                        out_nid,
                        out_sock.port_index,
                        in_nid,
                        in_sock.port_index,
                        replace_existing,
                    )
            event.accept()
            return
        super().mouseReleaseEvent(event)
