"""Searchable autocomplete dropdown for filtering plugins by developer/vendor."""

from __future__ import annotations

from PySide6.QtCore import QEvent, QObject, QStringListModel, Qt, Signal
from PySide6.QtGui import QKeyEvent
from PySide6.QtWidgets import QComboBox, QCompleter, QWidget

from rps_client_gui.models import (
    PluginEntry,
    plugin_matches_vendor,
    unique_plugin_vendors,
)


class VendorFilterCombo(QComboBox):
    """Editable QComboBox with case-insensitive substring QCompleter for developers.

    - Displays gray ``"All Developers"`` placeholder when unfiltered so typing
      immediately filters without clearing placeholder text.
    - Clicking the dropdown arrow shows ``"All Developers"`` followed by all
      sorted developers; typing opens a substring-matching autocomplete popup
      backed purely by developer names.
    - Typing filters plugins live by substring; selecting a developer from the
      dropdown or autocomplete popup switches to an exact developer match.
    """

    vendorChanged = Signal(str)

    def __init__(
        self,
        parent: QWidget | None = None,
        *,
        min_contents_length: int = 14,
    ) -> None:
        super().__init__(parent)
        self._updating = False
        self._exact_selection = False
        self._vendors: list[str] = []

        self.setEditable(True)
        self.setInsertPolicy(QComboBox.InsertPolicy.NoInsert)
        self.setSizeAdjustPolicy(
            QComboBox.SizeAdjustPolicy.AdjustToMinimumContentsLengthWithIcon
        )
        self.setMinimumContentsLength(min_contents_length)

        line_edit = self.lineEdit()
        if line_edit is not None:
            line_edit.setPlaceholderText("All Developers")
            line_edit.setClearButtonEnabled(True)
            line_edit.textChanged.connect(self._on_text_changed)
            line_edit.installEventFilter(self)

        self._completer_model = QStringListModel(self)
        self._completer = QCompleter(self._completer_model, self)
        self._completer.setCaseSensitivity(Qt.CaseSensitivity.CaseInsensitive)
        self._completer.setFilterMode(Qt.MatchFlag.MatchContains)
        self._completer.setCompletionMode(QCompleter.CompletionMode.PopupCompletion)
        self._completer.setMaxVisibleItems(12)
        self._completer.activated[str].connect(self._on_completer_activated)
        self.setCompleter(self._completer)

        self.addItem("All Developers", "all")
        self._clear_line_edit_silently()

        self.activated.connect(self._on_activated)
        self.currentIndexChanged.connect(self._on_index_changed)

    def eventFilter(self, watched: QObject, event: QEvent) -> bool:
        if (
            watched is self.lineEdit()
            and event.type() == QEvent.Type.KeyPress
            and isinstance(event, QKeyEvent)
            and event.key() in (Qt.Key.Key_Return, Qt.Key.Key_Enter)
        ):
            # Commit matching autocomplete suggestion without submitting parent QDialogs.
            popup = self._completer.popup()
            if popup is not None and popup.isVisible():
                cur = popup.currentIndex()
                chosen = str(cur.data() or "") if cur.isValid() else ""
                if not chosen:
                    chosen = self._completer.currentCompletion()
                popup.hide()
                if chosen:
                    self._apply_exact_vendor(chosen)
            else:
                text = self.currentText().strip()
                if text:
                    idx = self.findText(text, Qt.MatchFlag.MatchFixedString)
                    if idx > 0:
                        self._apply_exact_vendor(self.itemText(idx))
                    elif self._completer.completionCount() == 1:
                        self._apply_exact_vendor(self._completer.currentCompletion())
            return True
        return super().eventFilter(watched, event)

    def _clear_line_edit_silently(self) -> None:
        line_edit = self.lineEdit()
        if line_edit is not None:
            prev = line_edit.blockSignals(True)
            line_edit.clear()
            line_edit.blockSignals(prev)

    def _apply_exact_vendor(self, vendor_name: str) -> None:
        idx = self.findText(vendor_name, Qt.MatchFlag.MatchFixedString)
        self._updating = True
        try:
            if idx > 0:
                self.setCurrentIndex(idx)
                self._exact_selection = True
                line_edit = self.lineEdit()
                if line_edit is not None:
                    line_edit.setText(self.itemText(idx))
            else:
                self._exact_selection = False
        finally:
            self._updating = False
        self.vendorChanged.emit(self.selected_vendor())

    def _on_text_changed(self, text: str) -> None:
        if self._updating:
            return
        if text == "All Developers" and self.currentIndex() == 0:
            return
        self._exact_selection = False
        if not text.strip():
            self._updating = True
            try:
                self.setCurrentIndex(0)
                self._clear_line_edit_silently()
            finally:
                self._updating = False
        self.vendorChanged.emit(self.selected_vendor())

    def _on_completer_activated(self, text: str) -> None:
        if self._updating:
            return
        self._apply_exact_vendor(text)

    def _on_activated(self, index: int) -> None:
        if self._updating:
            return
        self._sync_for_index(index)
        self.vendorChanged.emit(self.selected_vendor())

    def _on_index_changed(self, index: int) -> None:
        if self._updating:
            return
        self._sync_for_index(index)
        self.vendorChanged.emit(self.selected_vendor())

    def _sync_for_index(self, index: int) -> None:
        self._updating = True
        try:
            if index <= 0 or str(self.itemData(index) or "") == "all":
                self._exact_selection = False
                self._clear_line_edit_silently()
            else:
                self._exact_selection = True
                line_edit = self.lineEdit()
                if line_edit is not None:
                    line_edit.setText(self.itemText(index))
        finally:
            self._updating = False

    def populate_vendors(self, plugins: list[PluginEntry]) -> None:
        """Rebuild the developer dropdown & autocomplete list while preserving user filter."""
        prev_text = self.currentText().strip()
        prev_exact = self._exact_selection
        vendors = unique_plugin_vendors(plugins)
        self._vendors = vendors

        self._updating = True
        self.blockSignals(True)
        try:
            self.clear()
            self.addItem("All Developers", "all")
            for v in vendors:
                self.addItem(v, v)
            self._completer_model.setStringList(vendors)

            if not prev_text or prev_text.lower() == "all developers":
                self.setCurrentIndex(0)
                self._exact_selection = False
                self._clear_line_edit_silently()
            else:
                idx = self.findText(prev_text, Qt.MatchFlag.MatchFixedString)
                if idx > 0 and prev_exact:
                    self.setCurrentIndex(idx)
                    self._exact_selection = True
                    line_edit = self.lineEdit()
                    if line_edit is not None:
                        line_edit.setText(self.itemText(idx))
                else:
                    self.setCurrentIndex(-1)
                    self._exact_selection = False
                    line_edit = self.lineEdit()
                    if line_edit is not None:
                        line_edit.setText(prev_text)
        finally:
            self.blockSignals(False)
            self._updating = False

    def reset(self) -> None:
        """Reset back to 'All Developers' (empty text with placeholder)."""
        self._updating = True
        try:
            self.setCurrentIndex(0)
            self._exact_selection = False
            self._clear_line_edit_silently()
        finally:
            self._updating = False
        self.vendorChanged.emit("all")

    def selected_vendor(self) -> str:
        """Return effective developer filter: ``'all'`` when empty, else vendor/query text."""
        text = self.currentText().strip()
        if not text or text.lower() == "all developers":
            return "all"
        if self._exact_selection:
            idx = self.findText(text, Qt.MatchFlag.MatchFixedString)
            if idx > 0:
                return str(self.itemData(idx) or text)
        return text

    def matches(self, vendor: str) -> bool:
        """Return True if *vendor* passes this dropdown's current filter."""
        return plugin_matches_vendor(
            vendor,
            self.selected_vendor(),
            exact=self._exact_selection,
        )
