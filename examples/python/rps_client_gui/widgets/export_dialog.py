"""Shared save-dialog helper for exporting filtered plugin lists to XLSX or CSV."""

from __future__ import annotations

from collections.abc import Callable
from pathlib import Path

from PySide6.QtCore import QSettings
from PySide6.QtWidgets import QFileDialog, QMessageBox, QWidget

from rps_client_gui.models import PluginEntry, write_plugins_csv, write_plugins_xlsx

_SETTINGS_ORG = "RPS"
_SETTINGS_APP = "RpsDeveloperWorkbench"
_SETTINGS_EXPORT_DIR_KEY = "export/last_dir"


def export_plugins_dialog(
    parent: QWidget,
    plugins: list[PluginEntry],
    suggested_filename: str = "rps_plugins.xlsx",
    on_log: Callable[[str, str], None] | None = None,
) -> str:
    """Prompt for a save path and export *plugins* to ``.xlsx`` (default) or ``.csv``.

    Returns the saved path on success, or ``""`` if cancelled or empty.
    """
    if not plugins:
        QMessageBox.information(
            parent,
            "Export Plugins",
            "No plugins match the current filters.",
        )
        return ""

    settings = QSettings(_SETTINGS_ORG, _SETTINGS_APP)
    last_dir = str(settings.value(_SETTINGS_EXPORT_DIR_KEY, "") or "")
    initial_path = (
        str(Path(last_dir) / suggested_filename)
        if last_dir and Path(last_dir).is_dir()
        else suggested_filename
    )

    save_path, selected_filter = QFileDialog.getSaveFileName(
        parent,
        "Export Filtered Plugins",
        initial_path,
        "Excel Workbook (*.xlsx);;CSV Files (*.csv);;All Files (*)",
    )
    if not save_path:
        return ""

    dest = Path(save_path)
    if not dest.suffix:
        dest = dest.with_suffix(".csv" if "csv" in selected_filter.lower() else ".xlsx")

    try:
        if dest.suffix.lower() == ".csv":
            count = write_plugins_csv(str(dest), plugins)
        else:
            count = write_plugins_xlsx(str(dest), plugins)
    except OSError as exc:
        QMessageBox.critical(parent, "Export Failed", f"Could not write export file:\n{exc}")
        if on_log is not None:
            on_log("err", f"Plugin export failed: {exc}")
        return ""

    settings.setValue(_SETTINGS_EXPORT_DIR_KEY, str(dest.parent))
    msg = f"Exported {count} plugin(s) → {dest}"
    if on_log is not None:
        on_log("ok", msg)
    QMessageBox.information(parent, "Export Complete", msg)
    return str(dest)
