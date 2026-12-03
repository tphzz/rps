"""Dark developer theme and color tokens for rps_client_gui."""

from PySide6.QtGui import QColor, QFont, QPalette
from PySide6.QtWidgets import QApplication

# Node header colors keyed by RPS NodeType string
NODE_COLORS: dict[str, str] = {
    "input": "#2E7D32",           # Green
    "sidechain_input": "#388E3C", # Mid-green
    "output": "#00796B",          # Teal
    "plugin": "#1565C0",          # Blue (VST3 default)
    "plugin_clap": "#6A1B9A",     # Purple (CLAP)
    "plugin_vst3": "#1565C0",     # Blue (VST3)
    "plugin_au": "#283593",       # Indigo (AU)
    "gain": "#455A64",            # Blue-grey
    "mixer": "#3949AB",           # Deep indigo
    "delay": "#E65100",           # Deep amber/orange
    "channel_router": "#00838F",  # Cyan
    "downmix": "#00695C",         # Dark teal
    "send": "#0277BD",            # Bridge blue
    "receive": "#0277BD",         # Bridge blue
    "pdc": "#B45309",             # Synthetic PDC amber
}

SLICE_COLORS: list[str] = [
    "#38BDF8",  # Sky
    "#A78BFA",  # Violet
    "#34D399",  # Emerald
    "#FB923C",  # Orange
    "#F472B6",  # Pink
    "#FACC15",  # Yellow
]

COLOR_BG_MAIN = "#181A1F"
COLOR_BG_PANEL = "#20232A"
COLOR_BG_CARD = "#262A33"
COLOR_BG_INPUT = "#15171C"
COLOR_BORDER = "#343A46"
COLOR_TEXT = "#E5E7EB"
COLOR_TEXT_DIM = "#9CA3AF"
COLOR_ACCENT = "#3B82F6"
COLOR_PDC_BG = "#D97706"
COLOR_PDC_TEXT = "#FEF3C7"
COLOR_BRIDGE = "#22D3EE"
COLOR_OK = "#22C55E"
COLOR_WARN = "#F59E0B"
COLOR_ERR = "#EF4444"


def node_header_color(node_type: str, plugin_format: str = "", is_pdc: bool = False) -> QColor:
    if is_pdc:
        return QColor(NODE_COLORS["pdc"])
    if node_type == "plugin":
        fmt_key = f"plugin_{plugin_format.lower()}"
        return QColor(NODE_COLORS.get(fmt_key, NODE_COLORS["plugin"]))
    return QColor(NODE_COLORS.get(node_type, "#374151"))


def slice_accent_color(slice_index: int) -> QColor:
    if slice_index < 0:
        return QColor("#64748B")
    return QColor(SLICE_COLORS[slice_index % len(SLICE_COLORS)])


APP_QSS = f"""
QMainWindow, QWidget {{
    background-color: {COLOR_BG_MAIN};
    color: {COLOR_TEXT};
    font-family: "Segoe UI", "Inter", sans-serif;
    font-size: 9.5pt;
}}
QTabWidget::pane {{
    border: 1px solid {COLOR_BORDER};
    background: {COLOR_BG_MAIN};
}}
QTabBar::tab {{
    background: {COLOR_BG_PANEL};
    color: {COLOR_TEXT_DIM};
    padding: 7px 16px;
    border: 1px solid {COLOR_BORDER};
    border-bottom: none;
    border-top-left-radius: 4px;
    border-top-right-radius: 4px;
    margin-right: 2px;
    font-weight: 600;
}}
QTabBar::tab:selected {{
    background: {COLOR_BG_CARD};
    color: {COLOR_TEXT};
    border-bottom: 2px solid {COLOR_ACCENT};
}}
QTabBar::tab:hover:!selected {{
    color: {COLOR_TEXT};
    background: #252932;
}}
QDockWidget::title {{
    background: {COLOR_BG_PANEL};
    padding: 6px 8px;
    border-bottom: 1px solid {COLOR_BORDER};
    font-weight: 600;
}}
QGroupBox {{
    border: 1px solid {COLOR_BORDER};
    border-radius: 5px;
    margin-top: 10px;
    padding-top: 8px;
    font-weight: 600;
    color: {COLOR_TEXT_DIM};
}}
QGroupBox::title {{
    subcontrol-origin: margin;
    left: 10px;
    padding: 0 4px;
}}
QPushButton {{
    background-color: {COLOR_BG_CARD};
    color: {COLOR_TEXT};
    border: 1px solid {COLOR_BORDER};
    border-radius: 4px;
    padding: 5px 10px;
    min-height: 20px;
}}
QPushButton:hover {{
    background-color: #303643;
    border-color: #4B5563;
}}
QPushButton:pressed {{
    background-color: #1F242D;
}}
QPushButton:disabled {{
    color: #6B7280;
    background-color: #1B1E24;
    border-color: #262A33;
}}
QPushButton[accent="primary"] {{
    background-color: #2563EB;
    border-color: #3B82F6;
    color: #FFFFFF;
    font-weight: 600;
}}
QPushButton[accent="primary"]:hover {{
    background-color: #1D4ED8;
}}
QPushButton[accent="success"] {{
    background-color: #15803D;
    border-color: #22C55E;
    color: #FFFFFF;
    font-weight: 600;
}}
QPushButton[accent="success"]:hover {{
    background-color: #166534;
}}
QPushButton[accent="danger"] {{
    background-color: #991B1B;
    border-color: #EF4444;
    color: #FFFFFF;
    font-weight: 600;
}}
QPushButton[accent="danger"]:hover {{
    background-color: #7F1D1D;
}}
QPushButton[accent="warn"] {{
    background-color: #B45309;
    border-color: #F59E0B;
    color: #FFFFFF;
    font-weight: 600;
}}
QLineEdit, QSpinBox, QDoubleSpinBox, QComboBox, QPlainTextEdit, QTextEdit {{
    background-color: {COLOR_BG_INPUT};
    color: {COLOR_TEXT};
    border: 1px solid {COLOR_BORDER};
    border-radius: 4px;
    padding: 4px 6px;
}}
QLineEdit:focus, QSpinBox:focus, QDoubleSpinBox:focus, QComboBox:focus {{
    border-color: {COLOR_ACCENT};
}}
QComboBox QLineEdit {{
    border: none;
    padding: 0px;
    background: transparent;
}}
QComboBox QAbstractItemView, QListView {{
    background-color: {COLOR_BG_PANEL};
    color: {COLOR_TEXT};
    border: 1px solid {COLOR_BORDER};
    selection-background-color: #1E3A5F;
    selection-color: #FFFFFF;
    outline: 0;
}}
QTableWidget, QTreeWidget, QListWidget {{
    background-color: {COLOR_BG_INPUT};
    alternate-background-color: #1C1F26;
    border: 1px solid {COLOR_BORDER};
    gridline-color: #262A33;
    selection-background-color: #1E3A5F;
    selection-color: #FFFFFF;
}}
QHeaderView::section {{
    background-color: {COLOR_BG_PANEL};
    color: {COLOR_TEXT_DIM};
    padding: 5px 8px;
    border: none;
    border-right: 1px solid {COLOR_BORDER};
    border-bottom: 1px solid {COLOR_BORDER};
    font-weight: 600;
}}
QProgressBar {{
    border: 1px solid {COLOR_BORDER};
    border-radius: 3px;
    background-color: {COLOR_BG_INPUT};
    text-align: center;
    color: {COLOR_TEXT};
    min-height: 16px;
}}
QProgressBar::chunk {{
    background-color: {COLOR_ACCENT};
    border-radius: 2px;
}}
QToolBar {{
    background: {COLOR_BG_PANEL};
    border-bottom: 1px solid {COLOR_BORDER};
    spacing: 6px;
    padding: 4px;
}}
QStatusBar {{
    background: {COLOR_BG_PANEL};
    border-top: 1px solid {COLOR_BORDER};
}}
QSplitter::handle {{
    background: {COLOR_BORDER};
}}
QScrollBar:vertical {{
    background: {COLOR_BG_MAIN};
    width: 10px;
}}
QScrollBar::handle:vertical {{
    background: #3B4252;
    border-radius: 4px;
    min-height: 24px;
}}
QScrollBar:horizontal {{
    background: {COLOR_BG_MAIN};
    height: 10px;
}}
QScrollBar::handle:horizontal {{
    background: #3B4252;
    border-radius: 4px;
    min-width: 24px;
}}
QMenu {{
    background-color: {COLOR_BG_PANEL};
    border: 1px solid {COLOR_BORDER};
    padding: 4px;
}}
QMenu::item {{
    padding: 5px 18px;
    border-radius: 3px;
}}
QMenu::item:selected {{
    background-color: #2563EB;
    color: #FFFFFF;
}}
"""


def apply_dark_theme(app: QApplication) -> None:
    app.setStyle("Fusion")
    pal = QPalette()
    pal.setColor(QPalette.ColorRole.Window, QColor(COLOR_BG_MAIN))
    pal.setColor(QPalette.ColorRole.WindowText, QColor(COLOR_TEXT))
    pal.setColor(QPalette.ColorRole.Base, QColor(COLOR_BG_INPUT))
    pal.setColor(QPalette.ColorRole.AlternateBase, QColor("#1C1F26"))
    pal.setColor(QPalette.ColorRole.ToolTipBase, QColor(COLOR_BG_CARD))
    pal.setColor(QPalette.ColorRole.ToolTipText, QColor(COLOR_TEXT))
    pal.setColor(QPalette.ColorRole.Text, QColor(COLOR_TEXT))
    pal.setColor(QPalette.ColorRole.Button, QColor(COLOR_BG_CARD))
    pal.setColor(QPalette.ColorRole.ButtonText, QColor(COLOR_TEXT))
    pal.setColor(QPalette.ColorRole.Highlight, QColor(COLOR_ACCENT))
    pal.setColor(QPalette.ColorRole.HighlightedText, QColor("#FFFFFF"))
    app.setPalette(pal)
    app.setStyleSheet(APP_QSS)


def mono_font(size_pt: float = 8.5) -> QFont:
    font = QFont("Consolas")
    font.setStyleHint(QFont.StyleHint.Monospace)
    font.setPointSizeF(size_pt)
    return font
