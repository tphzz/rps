"""Translucent process-slice grouping container rendered behind member nodes."""

from __future__ import annotations

from PySide6.QtCore import QRectF, Qt
from PySide6.QtGui import QBrush, QColor, QFont, QPainter, QPen
from PySide6.QtWidgets import QGraphicsItem, QStyleOptionGraphicsItem, QWidget

from rps_client_gui.models import SliceModel
from rps_client_gui.theme import COLOR_ERR, COLOR_OK, slice_accent_color


class SliceGroupItem(QGraphicsItem):
    """Rounded swimlane container enclosing all nodes owned by one ProcessSlice."""

    PAD_X = 24.0
    PAD_TOP = 34.0
    PAD_BOTTOM = 20.0

    def __init__(self, model: SliceModel, member_items: list[QGraphicsItem]):
        super().__init__()
        self.model = model
        self.member_items = member_items
        self._rect = QRectF(0.0, 0.0, 100.0, 100.0)

        self.setFlag(QGraphicsItem.GraphicsItemFlag.ItemIsSelectable, True)
        self.setZValue(-10)
        self.recompute_bounds()
        self._update_tooltip()

    def recompute_bounds(self) -> None:
        if not self.member_items:
            self.prepareGeometryChange()
            self._rect = QRectF()
            return
        union = QRectF()
        for item in self.member_items:
            r = item.mapRectToScene(item.boundingRect())
            union = r if union.isNull() else union.united(r)
        self.prepareGeometryChange()
        self._rect = union.adjusted(-self.PAD_X, -self.PAD_TOP, self.PAD_X, self.PAD_BOTTOM)
        self.update()

    def _update_tooltip(self) -> None:
        m = self.model
        lines = [
            f"Slice {m.slice_index}: {m.slice_id}",
            f"State: {m.state.upper()}",
            f"PID: {m.pid if m.pid > 0 else 'n/a'}",
            f"Nodes ({len(m.node_ids)}): {', '.join(m.node_ids)}",
        ]
        if m.recent_stderr:
            lines.append(f"Recent stderr:\n{m.recent_stderr[:400]}")
        self.setToolTip("\n".join(lines))

    def boundingRect(self) -> QRectF:
        return self._rect.adjusted(-4.0, -4.0, 4.0, 4.0)

    def paint(self, painter: QPainter, option: QStyleOptionGraphicsItem, widget: QWidget | None = None) -> None:
        if self._rect.isNull():
            return
        painter.setRenderHint(QPainter.RenderHint.Antialiasing, True)
        m = self.model
        is_crashed = m.state == "crashed"
        is_running = m.state == "running"

        accent = QColor(COLOR_ERR) if is_crashed else slice_accent_color(m.slice_index)
        fill = QColor(accent)
        fill.setAlpha(34 if is_crashed else (24 if is_running else 14))

        pen_style = Qt.PenStyle.SolidLine if (is_running or is_crashed) else Qt.PenStyle.DashLine
        pen_w = 2.4 if self.isSelected() else (2.0 if is_crashed else 1.4)
        pen = QPen(accent.lighter(120) if self.isSelected() else accent, pen_w, pen_style)

        painter.setBrush(QBrush(fill))
        painter.setPen(pen)
        painter.drawRoundedRect(self._rect, 10.0, 10.0)

        # Top-left slice header badge
        pid_part = f" • PID {m.pid}" if m.pid > 0 else ""
        label = f"Slice {m.slice_index}{pid_part} • {m.state.upper()}"
        font = QFont("Consolas", 8.2, QFont.Weight.Bold)
        painter.setFont(font)
        fm = painter.fontMetrics()
        badge_w = fm.horizontalAdvance(label) + 18.0
        badge_rect = QRectF(self._rect.left() + 10.0, self._rect.top() + 6.0, badge_w, 20.0)

        badge_bg = QColor("#7F1D1D") if is_crashed else (QColor("#0F2A1E") if is_running else QColor("#1E2430"))
        badge_fg = QColor("#FCA5A5") if is_crashed else (QColor(COLOR_OK) if is_running else accent.lighter(130))
        painter.setBrush(QBrush(badge_bg))
        painter.setPen(QPen(accent, 1.0))
        painter.drawRoundedRect(badge_rect, 4.0, 4.0)
        painter.setPen(badge_fg)
        painter.drawText(badge_rect, Qt.AlignmentFlag.AlignCenter, label)
