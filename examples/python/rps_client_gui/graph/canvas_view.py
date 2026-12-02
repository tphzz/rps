"""QGraphicsView with smooth zoom, pan, developer grid, and palette drag-and-drop."""

from __future__ import annotations

import json

from PySide6.QtCore import QPoint, QPointF, Qt, Signal
from PySide6.QtGui import QColor, QKeyEvent, QMouseEvent, QPainter, QPen, QWheelEvent
from PySide6.QtWidgets import QGraphicsView, QMenu

from rps_client_gui.graph.canvas_scene import GraphScene

MIME_RPS_NODE = "application/x-rps-node"


class GraphView(QGraphicsView):
    """Interactive zoomable/pannable viewport for GraphScene."""

    palette_item_dropped = Signal(dict, QPointF)  # (payload dict, scene_pos)

    def __init__(self, scene: GraphScene, parent=None):
        super().__init__(scene, parent)
        self._scene = scene
        self._panning = False
        self._space_held = False
        self._pan_start = QPoint()
        self._zoom = 1.0

        self.setRenderHints(
            QPainter.RenderHint.Antialiasing
            | QPainter.RenderHint.TextAntialiasing
            | QPainter.RenderHint.SmoothPixmapTransform
        )
        self.setViewportUpdateMode(QGraphicsView.ViewportUpdateMode.FullViewportUpdate)
        self.setTransformationAnchor(QGraphicsView.ViewportAnchor.AnchorUnderMouse)
        self.setResizeAnchor(QGraphicsView.ViewportAnchor.AnchorViewCenter)
        self.setDragMode(QGraphicsView.DragMode.RubberBandDrag)
        self.setAcceptDrops(True)
        self.setBackgroundBrush(QColor("#14171D"))
        self.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)
        self.customContextMenuRequested.connect(self._show_context_menu)

    def reset_zoom(self) -> None:
        self.resetTransform()
        self._zoom = 1.0

    def fit_graph(self) -> None:
        rect = self._scene.itemsBoundingRect()
        if rect.isNull():
            self.reset_zoom()
            return
        self.fitInView(rect.adjusted(-60.0, -60.0, 60.0, 60.0), Qt.AspectRatioMode.KeepAspectRatio)
        self._zoom = self.transform().m11()

    def drawBackground(self, painter: QPainter, rect) -> None:
        super().drawBackground(painter, rect)
        minor = 20
        major = 100
        left = int(rect.left()) - (int(rect.left()) % minor)
        top = int(rect.top()) - (int(rect.top()) % minor)
        right = int(rect.right())
        bottom = int(rect.bottom())

        minor_pen = QPen(QColor("#1D212B"), 1.0)
        major_pen = QPen(QColor("#262C38"), 1.0)

        painter.setPen(minor_pen)
        for x in range(left, right, minor):
            if x % major != 0:
                painter.drawLine(x, top, x, bottom)
        for y in range(top, bottom, minor):
            if y % major != 0:
                painter.drawLine(left, y, right, y)

        painter.setPen(major_pen)
        for x in range(left, right, minor):
            if x % major == 0:
                painter.drawLine(x, top, x, bottom)
        for y in range(top, bottom, minor):
            if y % major == 0:
                painter.drawLine(left, y, right, y)

    def wheelEvent(self, event: QWheelEvent) -> None:
        delta = event.angleDelta().y()
        if delta == 0:
            return
        factor = 1.15 if delta > 0 else 1.0 / 1.15
        new_zoom = self._zoom * factor
        if 0.2 <= new_zoom <= 2.5:
            self.scale(factor, factor)
            self._zoom = new_zoom
        event.accept()

    def keyPressEvent(self, event: QKeyEvent) -> None:
        if event.key() == Qt.Key.Key_Space and not event.isAutoRepeat():
            self._space_held = True
            self.setCursor(Qt.CursorShape.OpenHandCursor)
            event.accept()
            return
        if event.key() in (Qt.Key.Key_Delete, Qt.Key.Key_Backspace):
            self._scene.delete_selected_items()
            event.accept()
            return
        if event.key() == Qt.Key.Key_F and not event.modifiers():
            self.fit_graph()
            event.accept()
            return
        super().keyPressEvent(event)

    def keyReleaseEvent(self, event: QKeyEvent) -> None:
        if event.key() == Qt.Key.Key_Space and not event.isAutoRepeat():
            self._space_held = False
            if not self._panning:
                self.unsetCursor()
            event.accept()
            return
        super().keyReleaseEvent(event)

    def mousePressEvent(self, event: QMouseEvent) -> None:
        if event.button() == Qt.MouseButton.MiddleButton or (
            event.button() == Qt.MouseButton.LeftButton and self._space_held
        ):
            self._panning = True
            self._pan_start = event.pos()
            self.setCursor(Qt.CursorShape.ClosedHandCursor)
            event.accept()
            return
        super().mousePressEvent(event)

    def mouseMoveEvent(self, event: QMouseEvent) -> None:
        if self._panning:
            delta = event.pos() - self._pan_start
            self._pan_start = event.pos()
            self.horizontalScrollBar().setValue(self.horizontalScrollBar().value() - delta.x())
            self.verticalScrollBar().setValue(self.verticalScrollBar().value() - delta.y())
            event.accept()
            return
        super().mouseMoveEvent(event)

    def mouseReleaseEvent(self, event: QMouseEvent) -> None:
        if self._panning and event.button() in (
            Qt.MouseButton.MiddleButton,
            Qt.MouseButton.LeftButton,
        ):
            self._panning = False
            self.setCursor(Qt.CursorShape.OpenHandCursor if self._space_held else Qt.CursorShape.ArrowCursor)
            event.accept()
            return
        super().mouseReleaseEvent(event)

    def dragEnterEvent(self, event) -> None:
        if event.mimeData().hasFormat(MIME_RPS_NODE):
            event.acceptProposedAction()
        else:
            super().dragEnterEvent(event)

    def dragMoveEvent(self, event) -> None:
        if event.mimeData().hasFormat(MIME_RPS_NODE):
            event.acceptProposedAction()
        else:
            super().dragMoveEvent(event)

    def dropEvent(self, event) -> None:
        if event.mimeData().hasFormat(MIME_RPS_NODE):
            raw = bytes(event.mimeData().data(MIME_RPS_NODE)).decode("utf-8")
            payload = json.loads(raw)
            scene_pos = self.mapToScene(event.position().toPoint())
            self.palette_item_dropped.emit(payload, scene_pos)
            event.acceptProposedAction()
            return
        super().dropEvent(event)

    def _show_context_menu(self, pos: QPoint) -> None:
        menu = QMenu(self)
        act_layout = menu.addAction("Auto-Layout Graph")
        act_fit = menu.addAction("Fit View (F)")
        act_reset = menu.addAction("Reset Zoom (100%)")
        menu.addSeparator()
        act_del = menu.addAction("Delete Selected (Del)")
        act_del.setEnabled(bool(self._scene.selectedItems()))
        chosen = menu.exec(self.mapToGlobal(pos))
        if chosen == act_layout:
            self._scene.auto_layout()
            self.fit_graph()
        elif chosen == act_fit:
            self.fit_graph()
        elif chosen == act_reset:
            self.reset_zoom()
        elif chosen == act_del:
            self._scene.delete_selected_items()
