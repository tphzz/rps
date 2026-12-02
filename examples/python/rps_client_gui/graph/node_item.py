"""Visual node card and port socket items for the RPS node graph canvas."""

from __future__ import annotations

import math
from collections.abc import Callable

from PySide6.QtCore import QPointF, QRectF, Qt
from PySide6.QtGui import QBrush, QColor, QFont, QPainter, QPainterPath, QPen
from PySide6.QtWidgets import (
    QGraphicsEllipseItem,
    QGraphicsItem,
    QStyleOptionGraphicsItem,
    QWidget,
)

from rps_client_gui.models import NodeModel, samples_to_ms
from rps_client_gui.theme import (
    COLOR_BG_CARD,
    COLOR_BORDER,
    COLOR_ERR,
    COLOR_OK,
    COLOR_PDC_BG,
    COLOR_PDC_TEXT,
    COLOR_TEXT,
    COLOR_TEXT_DIM,
    node_header_color,
    slice_accent_color,
)


class PortSocketItem(QGraphicsEllipseItem):
    """Interactive input or output port circle attached to a GraphNodeItem."""

    RADIUS = 6.5

    def __init__(
        self,
        node_item: GraphNodeItem,
        direction: str,  # "in" | "out"
        port_index: int,
        channels: int,
    ):
        r = self.RADIUS
        super().__init__(-r, -r, 2 * r, 2 * r, node_item)
        self.node_item = node_item
        self.direction = direction
        self.port_index = port_index
        self.channels = channels
        self._hovered = False
        self._highlight_valid = False

        self.setAcceptHoverEvents(True)
        self.setZValue(5)
        self.setToolTip(
            f"{node_item.model.node_id} — {'Input' if direction == 'in' else 'Output'} "
            f"port {port_index} ({channels}ch)"
        )
        self._update_style()

    def scene_center(self) -> QPointF:
        return self.mapToScene(QPointF(0.0, 0.0))

    def set_drop_highlight(self, active: bool) -> None:
        self._highlight_valid = active
        self._update_style()

    def _update_style(self) -> None:
        if self._highlight_valid:
            self.setBrush(QBrush(QColor("#22C55E")))
            self.setPen(QPen(QColor("#DCFCE7"), 2.0))
        elif self._hovered:
            self.setBrush(QBrush(QColor("#60A5FA")))
            self.setPen(QPen(QColor("#FFFFFF"), 1.8))
        else:
            fill = QColor("#38BDF8") if self.direction == "out" else QColor("#A3E635")
            self.setBrush(QBrush(fill))
            self.setPen(QPen(QColor("#0F172A"), 1.5))

    def hoverEnterEvent(self, event) -> None:
        self._hovered = True
        self._update_style()
        super().hoverEnterEvent(event)

    def hoverLeaveEvent(self, event) -> None:
        self._hovered = False
        self._update_style()
        super().hoverLeaveEvent(event)


class GraphNodeItem(QGraphicsItem):
    """Visual card representing one RPS graph node (or expanded synthetic PDC node)."""

    WIDTH = 228.0
    HEADER_H = 28.0
    PORT_ROW_H = 22.0
    FOOTER_H = 28.0
    BODY_PAD = 8.0

    def __init__(
        self,
        model: NodeModel,
        sample_rate: int,
        on_moved: Callable[[GraphNodeItem], None] | None = None,
        on_gui_toggle: Callable[[str], None] | None = None,
    ):
        super().__init__()
        self.model = model
        self.sample_rate = sample_rate
        self._on_moved = on_moved
        self._on_gui_toggle = on_gui_toggle
        self._validation_error = ""
        self.input_ports: list[PortSocketItem] = []
        self.output_ports: list[PortSocketItem] = []

        self.setFlags(
            QGraphicsItem.GraphicsItemFlag.ItemIsMovable
            | QGraphicsItem.GraphicsItemFlag.ItemIsSelectable
            | QGraphicsItem.GraphicsItemFlag.ItemSendsGeometryChanges
        )
        self.setCacheMode(QGraphicsItem.CacheMode.DeviceCoordinateCache)
        self.setZValue(2)

        self._height = self._compute_height()
        self._gui_btn_rect = QRectF(self.WIDTH - 46.0, 5.0, 38.0, 18.0)
        self._build_ports()
        self._update_tooltip()

    def _compute_height(self) -> float:
        port_rows = max(self.model.input_port_count, self.model.output_port_count, 1)
        extra_detail = 18.0 if self._subtitle_text() else 0.0
        return self.HEADER_H + self.BODY_PAD + extra_detail + port_rows * self.PORT_ROW_H + self.FOOTER_H + 6.0

    def _subtitle_text(self) -> str:
        m = self.model
        if m.is_pdc_node:
            ms = samples_to_ms(m.delay_samples, self.sample_rate)
            return f"Compensating delay • +{ms:.2f} ms"
        if m.node_type == "plugin":
            return f"{m.node_id}  [{m.plugin_format.upper()}]"
        if m.node_type == "gain":
            db = "-inf" if m.gain_value <= 1e-6 else f"{20.0 * math.log10(m.gain_value):+.1f} dB"
            flags = []
            if m.gain_mute:
                flags.append("MUTE")
            if m.gain_bypass:
                flags.append("BYPASS")
            flag_str = f"  [{','.join(flags)}]" if flags else ""
            return f"Gain: {db} ({m.gain_value:.2f}x){flag_str}"
        if m.node_type == "delay":
            ms = samples_to_ms(m.delay_samples, self.sample_rate)
            return f"Delay: {m.delay_samples} smp ({ms:.2f} ms)"
        if m.node_type == "mixer":
            return f"Mixer • {m.input_port_count} in → {m.channel_format}"
        if m.node_type in ("input", "output", "sidechain_input"):
            return f"{m.channel_format} ({m.output_channels or m.input_channels}ch)"
        return m.channel_format

    def _build_ports(self) -> None:
        extra_detail = 18.0 if self._subtitle_text() else 0.0
        top_y = self.HEADER_H + self.BODY_PAD + extra_detail + self.PORT_ROW_H * 0.5
        for idx in range(self.model.input_port_count):
            sock = PortSocketItem(self, "in", idx, self.model.input_channels)
            sock.setPos(0.0, top_y + idx * self.PORT_ROW_H)
            self.input_ports.append(sock)
        for idx in range(self.model.output_port_count):
            sock = PortSocketItem(self, "out", idx, self.model.output_channels)
            sock.setPos(self.WIDTH, top_y + idx * self.PORT_ROW_H)
            self.output_ports.append(sock)

    def get_port_socket(self, direction: str, port_index: int) -> PortSocketItem | None:
        ports = self.input_ports if direction == "in" else self.output_ports
        if 0 <= port_index < len(ports):
            return ports[port_index]
        return ports[0] if ports else None

    def update_model(self, model: NodeModel, sample_rate: int) -> None:
        self.sample_rate = sample_rate
        ports_changed = (
            model.input_port_count != self.model.input_port_count
            or model.output_port_count != self.model.output_port_count
        )
        self.model = model
        if ports_changed:
            self.prepareGeometryChange()
            for p in self.input_ports + self.output_ports:
                if p.scene():
                    p.scene().removeItem(p)
            self.input_ports.clear()
            self.output_ports.clear()
            self._height = self._compute_height()
            self._build_ports()
        self._update_tooltip()
        self.update()

    def set_validation_error(self, msg: str) -> None:
        self._validation_error = msg
        self._update_tooltip()
        self.update()

    def _update_tooltip(self) -> None:
        m = self.model
        own_ms = samples_to_ms(m.latency_samples, self.sample_rate)
        cum_ms = samples_to_ms(m.cumulative_latency_samples, self.sample_rate)
        lines = [
            f"Node: {m.node_id} ({m.node_type})",
            f"Own Latency: {m.latency_samples} smp ({own_ms:.2f} ms)",
            f"Cumulative Latency: {m.cumulative_latency_samples} smp ({cum_ms:.2f} ms)",
        ]
        if m.slice_index >= 0:
            lines.append(f"Slice: S{m.slice_index}" + (f" (hint: {m.slice_hint})" if m.slice_hint else ""))
        elif m.slice_hint:
            lines.append(f"Slice Hint: {m.slice_hint}")
        if m.plugin_path:
            lines.append(f"Plugin: {m.plugin_path}")
        if self._validation_error:
            lines.append(f"VALIDATION ERROR: {self._validation_error}")
        self.setToolTip("\n".join(lines))

    def boundingRect(self) -> QRectF:
        return QRectF(-8.0, -4.0, self.WIDTH + 16.0, self._height + 8.0)

    def paint(self, painter: QPainter, option: QStyleOptionGraphicsItem, widget: QWidget | None = None) -> None:
        painter.setRenderHint(QPainter.RenderHint.Antialiasing, True)
        m = self.model
        rect = QRectF(0.0, 0.0, self.WIDTH, self._height)

        # Card shadow + background
        body_path = QPainterPath()
        body_path.addRoundedRect(rect, 7.0, 7.0)
        bg = QColor("#2C2214") if m.is_pdc_node else QColor(COLOR_BG_CARD)
        painter.fillPath(body_path, QBrush(bg))

        # Header band
        hdr_path = QPainterPath()
        hdr_path.addRoundedRect(QRectF(0.0, 0.0, self.WIDTH, self.HEADER_H), 7.0, 7.0)
        hdr_clip = QPainterPath()
        hdr_clip.addRect(QRectF(0.0, 0.0, self.WIDTH, self.HEADER_H))
        hdr_color = node_header_color(m.node_type, m.plugin_format, m.is_pdc_node)
        painter.fillPath(hdr_path.intersected(hdr_clip), QBrush(hdr_color))
        # Square off bottom of header band
        painter.fillRect(QRectF(0.0, self.HEADER_H - 6.0, self.WIDTH, 6.0), QBrush(hdr_color))

        # Slice tag pill in top-left or right of header
        title_right = self.WIDTH - 8.0
        if m.node_type == "plugin":
            # Inline GUI toggle button
            btn_bg = QColor(COLOR_OK) if m.gui_open else QColor("#1E293B")
            painter.setPen(QPen(QColor("#94A3B8"), 1.0))
            painter.setBrush(QBrush(btn_bg))
            painter.drawRoundedRect(self._gui_btn_rect, 3.0, 3.0)
            gui_font = QFont("Segoe UI", 7.5, QFont.Weight.Bold)
            painter.setFont(gui_font)
            painter.setPen(QColor("#0F172A" if m.gui_open else "#E2E8F0"))
            painter.drawText(self._gui_btn_rect, Qt.AlignmentFlag.AlignCenter, "GUI")
            title_right = self._gui_btn_rect.left() - 6.0

        # Slice index badge next to title
        if m.slice_index >= 0 and not m.is_pdc_node:
            slice_rect = QRectF(title_right - 26.0, 5.0, 24.0, 18.0)
            s_col = slice_accent_color(m.slice_index)
            painter.setPen(QPen(s_col, 1.0))
            s_fill = QColor(s_col)
            s_fill.setAlpha(45)
            painter.setBrush(QBrush(s_fill))
            painter.drawRoundedRect(slice_rect, 3.0, 3.0)
            painter.setFont(QFont("Consolas", 7.5, QFont.Weight.Bold))
            painter.setPen(s_col.lighter(130))
            painter.drawText(slice_rect, Qt.AlignmentFlag.AlignCenter, f"S{m.slice_index}")
            title_right = slice_rect.left() - 4.0

        # Header title
        title_font = QFont("Segoe UI", 9.0, QFont.Weight.Bold)
        painter.setFont(title_font)
        painter.setPen(QColor("#FFFFFF"))
        title_rect = QRectF(8.0, 0.0, max(20.0, title_right - 8.0), self.HEADER_H)
        fm = painter.fontMetrics()
        elided_title = fm.elidedText(m.display_title, Qt.TextElideMode.ElideRight, int(title_rect.width()))
        painter.drawText(title_rect, Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft, elided_title)

        # Subtitle
        sub = self._subtitle_text()
        if sub:
            painter.setFont(QFont("Consolas", 7.8))
            painter.setPen(QColor(COLOR_PDC_TEXT if m.is_pdc_node else COLOR_TEXT_DIM))
            sub_rect = QRectF(10.0, self.HEADER_H + 4.0, self.WIDTH - 20.0, 16.0)
            painter.drawText(
                sub_rect,
                Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                painter.fontMetrics().elidedText(sub, Qt.TextElideMode.ElideRight, int(sub_rect.width())),
            )

        # Port labels
        port_font = QFont("Consolas", 7.8)
        painter.setFont(port_font)
        painter.setPen(QColor(COLOR_TEXT))
        for p in self.input_ports:
            py = p.pos().y()
            painter.drawText(
                QRectF(12.0, py - 9.0, self.WIDTH * 0.45, 18.0),
                Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                f"in{p.port_index} ({p.channels}ch)",
            )
        for p in self.output_ports:
            py = p.pos().y()
            painter.drawText(
                QRectF(self.WIDTH * 0.5, py - 9.0, self.WIDTH * 0.5 - 12.0, 18.0),
                Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignRight,
                f"out{p.port_index} ({p.channels}ch)",
            )

        # Developer Latency Footer Bar
        footer_y = self._height - self.FOOTER_H
        painter.setPen(QPen(QColor("#333946"), 1.0))
        painter.drawLine(QPointF(1.0, footer_y), QPointF(self.WIDTH - 1.0, footer_y))

        own_ms = samples_to_ms(m.latency_samples, self.sample_rate)
        own_text = f"lat {m.latency_samples} smp ({own_ms:.2f}ms)" if m.latency_samples > 0 else "lat 0 smp"
        cum_text = f"Σ {m.cumulative_latency_samples} smp"

        lat_font = QFont("Consolas", 7.5, QFont.Weight.Bold if m.latency_samples > 0 else QFont.Weight.Normal)
        painter.setFont(lat_font)

        # Own latency pill
        own_rect = QRectF(7.0, footer_y + 5.0, self.WIDTH - 86.0, 18.0)
        if m.latency_samples > 0:
            painter.setPen(Qt.PenStyle.NoPen)
            painter.setBrush(QBrush(QColor(COLOR_PDC_BG if m.is_pdc_node else "#78350F")))
            painter.drawRoundedRect(own_rect, 3.0, 3.0)
            painter.setPen(QColor("#FDE68A"))
        else:
            painter.setPen(QColor("#6B7280"))
        painter.drawText(
            own_rect.adjusted(4, 0, -2, 0),
            Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
            own_text,
        )

        # Cumulative latency pill
        cum_rect = QRectF(self.WIDTH - 75.0, footer_y + 5.0, 68.0, 18.0)
        painter.setPen(QPen(QColor("#334155"), 1.0))
        painter.setBrush(QBrush(QColor("#1E293B")))
        painter.drawRoundedRect(cum_rect, 3.0, 3.0)
        painter.setPen(QColor("#93C5FD" if m.cumulative_latency_samples > 0 else "#6B7280"))
        painter.drawText(cum_rect, Qt.AlignmentFlag.AlignCenter, cum_text)

        # Card outline (error / selected / PDC dashed / default)
        if self._validation_error:
            pen = QPen(QColor(COLOR_ERR), 2.4)
        elif self.isSelected():
            pen = QPen(QColor("#60A5FA"), 2.2)
        elif m.is_pdc_node:
            pen = QPen(QColor("#F59E0B"), 1.8, Qt.PenStyle.DashLine)
        else:
            pen = QPen(QColor(COLOR_BORDER), 1.2)
        painter.setPen(pen)
        painter.setBrush(Qt.BrushStyle.NoBrush)
        painter.drawPath(body_path)

    def mousePressEvent(self, event) -> None:
        if (
            self.model.node_type == "plugin"
            and event.button() == Qt.MouseButton.LeftButton
            and self._gui_btn_rect.contains(event.pos())
        ):
            if self._on_gui_toggle:
                self._on_gui_toggle(self.model.node_id)
            event.accept()
            return
        super().mousePressEvent(event)

    def mouseDoubleClickEvent(self, event) -> None:
        if self.model.node_type == "plugin" and self._on_gui_toggle:
            self._on_gui_toggle(self.model.node_id)
            event.accept()
            return
        super().mouseDoubleClickEvent(event)

    def itemChange(self, change: QGraphicsItem.GraphicsItemChange, value):
        if change == QGraphicsItem.GraphicsItemChange.ItemPositionHasChanged and self._on_moved:
            self._on_moved(self)
        return super().itemChange(change, value)
