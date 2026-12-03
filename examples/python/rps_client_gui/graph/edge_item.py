"""Bezier audio edge items with PDC compensation badges and cross-slice bridge visuals."""

from __future__ import annotations

import math

from PySide6.QtCore import QPointF, QRectF, Qt
from PySide6.QtGui import (
    QBrush,
    QColor,
    QFont,
    QPainter,
    QPainterPath,
    QPainterPathStroker,
    QPen,
    QPolygonF,
)
from PySide6.QtWidgets import (
    QGraphicsItem,
    QGraphicsPathItem,
    QStyleOptionGraphicsItem,
    QWidget,
)

from rps_client_gui.models import EdgeModel, samples_to_ms
from rps_client_gui.theme import COLOR_BRIDGE, COLOR_PDC_BG, COLOR_PDC_TEXT


class GraphEdgeItem(QGraphicsPathItem):
    """Cubic Bezier wire between two PortSocketItems (or rubber-band drag wire)."""

    def __init__(
        self,
        edge_model: EdgeModel | None,
        sample_rate: int = 48000,
        source_socket=None,
        dest_socket=None,
        show_pdc_badge: bool = True,
    ):
        super().__init__()
        self.model = edge_model
        self.sample_rate = sample_rate
        self.source_socket = source_socket
        self.dest_socket = dest_socket
        self.show_pdc_badge = show_pdc_badge
        self._temp_end: QPointF | None = None
        self._hovered = False
        self._drop_highlighted = False

        self.setZValue(1)
        if edge_model is not None:
            self.setFlag(QGraphicsItem.GraphicsItemFlag.ItemIsSelectable, True)
            self.setAcceptHoverEvents(True)
            self._update_tooltip()
        self.update_path()

    def set_drop_highlight(self, active: bool) -> None:
        if self._drop_highlighted != active:
            self._drop_highlighted = active
            self.prepareGeometryChange()
            self.update()

    def distance_to_point(self, scene_pos: QPointF, samples: int = 24) -> float:
        """Compute minimum Euclidean distance from scene_pos to the Bezier curve."""
        path = self.path()
        if path.isEmpty():
            return float("inf")
        best = float("inf")
        for i in range(samples + 1):
            pt = path.pointAtPercent(i / float(samples))
            d = math.hypot(pt.x() - scene_pos.x(), pt.y() - scene_pos.y())
            best = min(best, d)
        return best

    def set_temp_end(self, scene_pos: QPointF) -> None:
        self._temp_end = scene_pos
        self.update_path()

    def _endpoints(self) -> tuple[QPointF, QPointF]:
        p0 = self.source_socket.scene_center() if self.source_socket else QPointF(0.0, 0.0)
        if self.dest_socket is not None:
            p1 = self.dest_socket.scene_center()
        elif self._temp_end is not None:
            p1 = self._temp_end
        else:
            p1 = p0 + QPointF(60.0, 0.0)
        return p0, p1

    def update_path(self) -> None:
        p0, p1 = self._endpoints()
        dx = max(abs(p1.x() - p0.x()) * 0.5, 55.0)
        c1 = QPointF(p0.x() + dx, p0.y())
        c2 = QPointF(p1.x() - dx, p1.y())
        path = QPainterPath(p0)
        path.cubicTo(c1, c2, p1)
        self.prepareGeometryChange()
        self.setPath(path)

    def _update_tooltip(self) -> None:
        m = self.model
        if m is None:
            return
        lines = [
            f"Edge: {m.edge_id}",
            f"{m.source_node_id}:{m.source_port} → {m.dest_node_id}:{m.dest_port}",
        ]
        if m.pdc_delay_samples > 0:
            ms = samples_to_ms(m.pdc_delay_samples, self.sample_rate)
            lines.append(
                f"PDC Compensation: +{m.pdc_delay_samples} smp (+{ms:.2f} ms)"
                + (f" [{m.pdc_node_id}]" if m.pdc_node_id else "")
            )
        if m.is_cross_slice:
            ms = samples_to_ms(m.bridge_latency_samples, self.sample_rate)
            lines.append(f"Cross-Slice SHM Bridge: {m.bridge_shm_name}")
            lines.append(f"Bridge Latency: {m.bridge_latency_samples} smp ({ms:.2f} ms)")
        self.setToolTip("\n".join(lines))

    def shape(self) -> QPainterPath:
        stroker = QPainterPathStroker()
        stroker.setWidth(14.0)
        base = stroker.createStroke(self.path())
        badge_rect = self._badge_rect()
        if not badge_rect.isNull():
            base.addRect(badge_rect)
        return base

    def boundingRect(self) -> QRectF:
        rect = super().boundingRect().adjusted(-14.0, -14.0, 14.0, 14.0)
        badge_rect = self._badge_rect()
        if not badge_rect.isNull():
            rect = rect.united(badge_rect.adjusted(-4.0, -4.0, 4.0, 4.0))
        return rect

    def _badge_texts(self) -> tuple[str, str]:
        """Return (pdc_badge_text, bridge_badge_text)."""
        m = self.model
        if m is None:
            return "", ""
        pdc_txt = ""
        if self.show_pdc_badge and m.pdc_delay_samples > 0:
            ms = samples_to_ms(m.pdc_delay_samples, self.sample_rate)
            pdc_txt = f"PDC +{m.pdc_delay_samples} smp (+{ms:.2f}ms)"
        br_txt = ""
        if m.is_cross_slice:
            br_txt = f"SHM • {m.bridge_latency_samples} smp"
        return pdc_txt, br_txt

    def _badge_rect(self) -> QRectF:
        pdc_txt, br_txt = self._badge_texts()
        if not pdc_txt and not br_txt:
            return QRectF()
        mid = self.path().pointAtPercent(0.5)
        w = max(len(pdc_txt), len(br_txt)) * 6.8 + 18.0
        h = 20.0 if (bool(pdc_txt) ^ bool(br_txt)) else 40.0
        return QRectF(mid.x() - w * 0.5, mid.y() - h * 0.5, w, h)

    def paint(self, painter: QPainter, option: QStyleOptionGraphicsItem, widget: QWidget | None = None) -> None:
        painter.setRenderHint(QPainter.RenderHint.Antialiasing, True)
        m = self.model

        # Choose wire color and line style
        is_cross = bool(m and m.is_cross_slice)
        has_pdc = bool(m and self.show_pdc_badge and m.pdc_delay_samples > 0)

        if m is None:
            pen = QPen(QColor("#60A5FA"), 2.2, Qt.PenStyle.DashLine)
        elif self._drop_highlighted:
            halo = QPen(QColor(16, 185, 129, 100), 9.0, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap)
            painter.setPen(halo)
            painter.setBrush(Qt.BrushStyle.NoBrush)
            painter.drawPath(self.path())
            pen = QPen(QColor("#34D399"), 3.4, Qt.PenStyle.SolidLine)
        elif self.isSelected():
            pen = QPen(QColor("#60A5FA"), 3.0, Qt.PenStyle.DashLine if is_cross else Qt.PenStyle.SolidLine)
        elif self._hovered:
            pen = QPen(QColor("#E2E8F0"), 2.8, Qt.PenStyle.DashLine if is_cross else Qt.PenStyle.SolidLine)
        elif has_pdc:
            pen = QPen(QColor("#F59E0B"), 2.4, Qt.PenStyle.DashLine if is_cross else Qt.PenStyle.SolidLine)
        elif is_cross:
            pen = QPen(QColor(COLOR_BRIDGE), 2.3, Qt.PenStyle.DashLine)
        else:
            pen = QPen(QColor("#94A3B8"), 2.0)

        painter.setPen(pen)
        painter.setBrush(Qt.BrushStyle.NoBrush)
        painter.drawPath(self.path())

        # Directional arrowhead near destination port
        _, p1 = self._endpoints()
        pre = self.path().pointAtPercent(0.96)
        angle = math.atan2(p1.y() - pre.y(), p1.x() - pre.x())
        arrow_len = 7.5
        a1 = p1 - QPointF(math.cos(angle - 0.45) * arrow_len, math.sin(angle - 0.45) * arrow_len)
        a2 = p1 - QPointF(math.cos(angle + 0.45) * arrow_len, math.sin(angle + 0.45) * arrow_len)
        painter.setBrush(QBrush(pen.color()))
        painter.setPen(Qt.PenStyle.NoPen)
        painter.drawPolygon(QPolygonF([p1, a1, a2]))

        # Draw midpoint drop-on-wire cue if actively highlighted
        if self._drop_highlighted:
            mid = self.path().pointAtPercent(0.5)
            cue_font = QFont("Consolas", 7.8, QFont.Weight.Bold)
            painter.setFont(cue_font)
            cue_txt = "DROP TO INSERT"
            pw = painter.fontMetrics().horizontalAdvance(cue_txt) + 14.0
            rect = QRectF(mid.x() - pw * 0.5, mid.y() - 10.0, pw, 20.0)
            painter.setBrush(QBrush(QColor("#064E3B")))
            painter.setPen(QPen(QColor("#34D399"), 1.5))
            painter.drawRoundedRect(rect, 4.0, 4.0)
            painter.setPen(QColor("#D1FAE5"))
            painter.drawText(rect, Qt.AlignmentFlag.AlignCenter, cue_txt)
            return

        # Draw midpoint PDC & Bridge developer badges
        pdc_txt, br_txt = self._badge_texts()
        if not pdc_txt and not br_txt:
            return

        mid = self.path().pointAtPercent(0.5)
        badge_font = QFont("Consolas", 7.6, QFont.Weight.Bold)
        painter.setFont(badge_font)
        fm = painter.fontMetrics()

        pills: list[tuple[str, QColor, QColor, QColor]] = []
        if pdc_txt:
            pills.append((pdc_txt, QColor(COLOR_PDC_BG), QColor("#FDE68A"), QColor(COLOR_PDC_TEXT)))
        if br_txt:
            pills.append((br_txt, QColor("#0E4F5C"), QColor(COLOR_BRIDGE), QColor("#CFFAFE")))

        pill_h = 18.0
        gap = 3.0
        total_h = len(pills) * pill_h + (len(pills) - 1) * gap
        y_cursor = mid.y() - total_h * 0.5
        for text, fill, border, fg in pills:
            pw = fm.horizontalAdvance(text) + 14.0
            rect = QRectF(mid.x() - pw * 0.5, y_cursor, pw, pill_h)
            painter.setBrush(QBrush(fill))
            painter.setPen(QPen(border, 1.2))
            painter.drawRoundedRect(rect, 4.0, 4.0)
            painter.setPen(fg)
            painter.drawText(rect, Qt.AlignmentFlag.AlignCenter, text)
            y_cursor += pill_h + gap

    def hoverEnterEvent(self, event) -> None:
        self._hovered = True
        self.update()
        super().hoverEnterEvent(event)

    def hoverLeaveEvent(self, event) -> None:
        self._hovered = False
        self.update()
        super().hoverLeaveEvent(event)
