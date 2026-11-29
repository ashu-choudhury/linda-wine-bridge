"""WineNVDAObject: maps Wine MSAA/UIA/Win32 nodes into Linda NVDAObjects."""

from __future__ import annotations

import os
import time
from typing import TYPE_CHECKING, Any

import appModuleHandler
import controlTypes
import textInfos
import textInfos.offsets
from NVDAObjects import NVDAObject, NVDAObjectTextInfo
from NVDAObjects.behaviors import EditableTextWithAutoSelectDetection

if TYPE_CHECKING:
	from .client import WineBridgeClient


# MSAA role IDs -> Linda Role (from Win32 oleacc.h)
_MSAA_ROLE_MAP: dict[int, controlTypes.Role] = {
	0x02: controlTypes.Role.MENUBAR,
	0x03: controlTypes.Role.SCROLLBAR,
	0x08: controlTypes.Role.ALERT,
	0x09: controlTypes.Role.WINDOW,
	0x0B: controlTypes.Role.POPUPMENU,
	0x0C: controlTypes.Role.MENUITEM,
	0x0D: controlTypes.Role.TOOLTIP,
	0x0E: controlTypes.Role.APPLICATION,
	0x0F: controlTypes.Role.DOCUMENT,
	0x10: controlTypes.Role.PANE,
	0x12: controlTypes.Role.DIALOG,
	0x14: controlTypes.Role.GROUPING,
	0x15: controlTypes.Role.SEPARATOR,
	0x16: controlTypes.Role.TOOLBAR,
	0x17: controlTypes.Role.STATUSBAR,
	0x18: controlTypes.Role.TABLE,
	0x19: controlTypes.Role.TABLECOLUMNHEADER,
	0x1A: controlTypes.Role.TABLEROWHEADER,
	0x1C: controlTypes.Role.TABLEROW,
	0x1D: controlTypes.Role.TABLECELL,
	0x1E: controlTypes.Role.LINK,
	0x21: controlTypes.Role.LIST,
	0x22: controlTypes.Role.LISTITEM,
	0x23: controlTypes.Role.TREEVIEW,
	0x24: controlTypes.Role.TREEVIEWITEM,
	0x25: controlTypes.Role.TAB,
	0x26: controlTypes.Role.PROPERTYPAGE,
	0x28: controlTypes.Role.GRAPHIC,
	0x29: controlTypes.Role.STATICTEXT,
	0x2A: controlTypes.Role.EDITABLETEXT,
	0x2B: controlTypes.Role.BUTTON,
	0x2C: controlTypes.Role.CHECKBOX,
	0x2D: controlTypes.Role.RADIOBUTTON,
	0x2E: controlTypes.Role.COMBOBOX,
	0x2F: controlTypes.Role.COMBOBOX,
	0x30: controlTypes.Role.PROGRESSBAR,
	0x33: controlTypes.Role.SLIDER,
	0x34: controlTypes.Role.SPINBUTTON,
	0x36: controlTypes.Role.ANIMATION,
	0x38: controlTypes.Role.BUTTON,
	0x39: controlTypes.Role.MENUITEM,
	0x3C: controlTypes.Role.TABCONTROL,
	0x3E: controlTypes.Role.SPLITBUTTON,
}

# Win32 className fallback (used when Wine's oleacc returns generic ROLE_SYSTEM_CLIENT = 0x0A)
_CLASS_ROLE_MAP: dict[str, controlTypes.Role] = {
	"button": controlTypes.Role.BUTTON,
	"edit": controlTypes.Role.EDITABLETEXT,
	"richedit20w": controlTypes.Role.EDITABLETEXT,
	"richedit20a": controlTypes.Role.EDITABLETEXT,
	"richedit50w": controlTypes.Role.EDITABLETEXT,
	"richedit50a": controlTypes.Role.EDITABLETEXT,
	"richedit60w": controlTypes.Role.EDITABLETEXT,
	"static": controlTypes.Role.STATICTEXT,
	"combobox": controlTypes.Role.COMBOBOX,
	"listbox": controlTypes.Role.LIST,
	"syslistview32": controlTypes.Role.LIST,
	"systreeview32": controlTypes.Role.TREEVIEW,
	"systabcontrol32": controlTypes.Role.TABCONTROL,
	"msctls_statusbar32": controlTypes.Role.STATUSBAR,
	"msctls_trackbar32": controlTypes.Role.SLIDER,
	"msctls_progress32": controlTypes.Role.PROGRESSBAR,
	"msctls_updown32": controlTypes.Role.SPINBUTTON,
	"syslink": controlTypes.Role.LINK,
	"toolbarwindow32": controlTypes.Role.TOOLBAR,
	"rebarwindow32": controlTypes.Role.TOOLBAR,
	"sysheader32": controlTypes.Role.TABLECOLUMNHEADER,
	"sysdatetimepick32": controlTypes.Role.COMBOBOX,
	"sysmonthcal32": controlTypes.Role.CALENDAR,
	"sysipaddress32": controlTypes.Role.EDITABLETEXT,
	"msctls_hotkey32": controlTypes.Role.EDITABLETEXT,
	"msctls_netaddress": controlTypes.Role.EDITABLETEXT,
	"comboboxex32": controlTypes.Role.COMBOBOX,
	"sysanimate32": controlTypes.Role.ANIMATION,
	"scrollbar": controlTypes.Role.SCROLLBAR,
	"tooltips_class32": controlTypes.Role.TOOLTIP,
	"#32770": controlTypes.Role.DIALOG,
	"#32768": controlTypes.Role.POPUPMENU,
}

# UIA ControlTypeId fallback
_UIA_ROLE_MAP: dict[int, controlTypes.Role] = {
	50000: controlTypes.Role.BUTTON,
	50001: controlTypes.Role.CALENDAR,
	50002: controlTypes.Role.CHECKBOX,
	50003: controlTypes.Role.COMBOBOX,
	50004: controlTypes.Role.EDITABLETEXT,
	50005: controlTypes.Role.LINK,
	50006: controlTypes.Role.GRAPHIC,
	50007: controlTypes.Role.LISTITEM,
	50008: controlTypes.Role.LIST,
	50009: controlTypes.Role.MENUBAR,
	50010: controlTypes.Role.MENUITEM,
	50011: controlTypes.Role.POPUPMENU,
	50012: controlTypes.Role.PROGRESSBAR,
	50013: controlTypes.Role.RADIOBUTTON,
	50014: controlTypes.Role.SCROLLBAR,
	50015: controlTypes.Role.SLIDER,
	50016: controlTypes.Role.SPINBUTTON,
	50017: controlTypes.Role.STATUSBAR,
	50018: controlTypes.Role.TABCONTROL,
	50019: controlTypes.Role.TAB,
	50020: controlTypes.Role.STATICTEXT,
	50021: controlTypes.Role.TOOLBAR,
	50022: controlTypes.Role.TOOLTIP,
	50023: controlTypes.Role.TREEVIEW,
	50024: controlTypes.Role.TREEVIEWITEM,
	50025: controlTypes.Role.UNKNOWN,
	50026: controlTypes.Role.GROUPING,
	50027: controlTypes.Role.THUMB,
	50028: controlTypes.Role.TABLE,
	50029: controlTypes.Role.DATAITEM,
	50030: controlTypes.Role.DOCUMENT,
	50031: controlTypes.Role.SPLITBUTTON,
	50032: controlTypes.Role.WINDOW,
	50033: controlTypes.Role.PANE,
	50034: controlTypes.Role.TABLECOLUMNHEADER,
	50035: controlTypes.Role.TABLECOLUMNHEADER,
	50036: controlTypes.Role.TABLE,
	50037: controlTypes.Role.TITLEBAR,
	50038: controlTypes.Role.SEPARATOR,
	50040: controlTypes.Role.TOOLBAR,
}

# MSAA state bitmask -> Linda State
_MSAA_STATE_MAP: list[tuple[int, controlTypes.State]] = [
	(0x00000001, controlTypes.State.UNAVAILABLE),
	(0x00000002, controlTypes.State.SELECTED),
	(0x00000004, controlTypes.State.FOCUSED),
	(0x00000008, controlTypes.State.PRESSED),
	(0x00000010, controlTypes.State.CHECKED),
	(0x00000020, controlTypes.State.HALFCHECKED),
	(0x00000040, controlTypes.State.READONLY),
	(0x00000200, controlTypes.State.EXPANDED),
	(0x00000400, controlTypes.State.COLLAPSED),
]


class WineEditTextInfo(textInfos.offsets.OffsetsTextInfo):
	"""TextInfo for Win32 Edit/RichEdit controls backed by Wine WM_GETTEXT + EM_GETSEL."""

	locationText = None
	encoding = None

	def __init__(self, obj: WineNVDAObject, position: Any) -> None:
		if position in (textInfos.POSITION_CARET, textInfos.POSITION_SELECTION):
			now = time.monotonic()
			if now - obj._last_refresh_ts > 0.020:
				fresh = obj.client.get_node(obj.hwnd)
				if fresh:
					obj._node = fresh
				obj._last_refresh_ts = time.monotonic()
		super().__init__(obj, position)

	def _getStoryText(self) -> str:
		val = self.obj._node.get("value")
		return str(val) if val is not None else ""

	def _getStoryLength(self) -> int:
		return len(self._getStoryText())

	def _getCaretOffset(self) -> int:
		caret = self.obj._node.get("caret")
		if isinstance(caret, list) and len(caret) >= 1:
			offset = int(caret[0])
			return max(0, min(offset, len(self._getStoryText())))
		return 0

	def _getSelectionOffsets(self) -> tuple[int, int]:
		caret = self.obj._node.get("caret")
		text_len = len(self._getStoryText())
		if isinstance(caret, list) and len(caret) >= 2:
			start = max(0, min(int(caret[0]), text_len))
			end = max(0, min(int(caret[1]), text_len))
			return (start, end)
		return (0, 0)

	def _setCaretOffset(self, offset: int) -> None:
		self.obj.client.set_sel(self.obj.hwnd, offset, offset)

	def _setSelectionOffsets(self, start: int, end: int) -> None:
		self.obj.client.set_sel(self.obj.hwnd, start, end)

	def allowMoveToUnitOffsetPastEnd(self, unit: str) -> bool:
		return True


class WineNVDAObject(NVDAObject):
	"""An NVDAObject backed by a remote Win32/MSAA/UIA node in Wine."""

	def __init__(self, client: WineBridgeClient, node: dict[str, Any], linux_pid: int = 0) -> None:
		self.client = client
		self._node = node
		self._linux_pid = linux_pid
		self._last_refresh_ts: float = time.monotonic()
		self.hwnd: str = node.get("hwnd", "0x0")
		self.idChild: int = int(node.get("idChild") or 0)
		self.itemHandle: str = str(node.get("itemHandle") or "0x0")
		super().__init__()

	def _isEqual(self, other: Any) -> bool:
		if not isinstance(other, WineNVDAObject):
			return False
		return (
			self.hwnd == other.hwnd
			and self.idChild == other.idChild
			and self.itemHandle == other.itemHandle
		)

	def findOverlayClasses(self, clsList: list[type[NVDAObject]]) -> None:
		if self.role == controlTypes.Role.EDITABLETEXT:
			clsList.append(EditableTextWithAutoSelectDetection)
		clsList.append(WineNVDAObject)

	def _get_TextInfo(self):
		if self.role == controlTypes.Role.EDITABLETEXT:
			return WineEditTextInfo
		return NVDAObjectTextInfo

	def _get_isInForeground(self) -> bool:
		return True

	def _get_processID(self) -> int:
		return self._linux_pid or os.getpid()

	def _get_windowClassName(self) -> str:
		return str(self._node.get("className") or "")

	def _get_name(self) -> str:
		return str(self._node.get("name") or "")

	def _get_value(self) -> str:
		val = self._node.get("value")
		return str(val) if val is not None else ""

	def _get_description(self) -> str:
		desc = self._node.get("description")
		return str(desc) if desc is not None else ""

	def _get_keyboardShortcut(self) -> str:
		sc = self._node.get("shortcut")
		return str(sc) if sc is not None else ""

	def _get_rowNumber(self) -> int | None:
		tbl = self._node.get("table")
		if isinstance(tbl, dict) and tbl.get("row"):
			return int(tbl["row"])
		return None

	def _get_columnNumber(self) -> int | None:
		tbl = self._node.get("table")
		if isinstance(tbl, dict) and tbl.get("col"):
			return int(tbl["col"])
		return None

	def _get_rowSpan(self) -> int | None:
		tbl = self._node.get("table")
		if isinstance(tbl, dict) and tbl.get("rowSpan"):
			return int(tbl["rowSpan"])
		return None

	def _get_columnSpan(self) -> int | None:
		tbl = self._node.get("table")
		if isinstance(tbl, dict) and tbl.get("colSpan"):
			return int(tbl["colSpan"])
		return None

	def _get_positionInfo(self) -> dict[str, int]:
		pos = self._node.get("pos")
		if isinstance(pos, list) and len(pos) >= 2:
			idx = int(pos[0])
			total = int(pos[1])
			level = int(pos[2]) if len(pos) >= 3 else 0
			info: dict[str, int] = {}
			if idx > 0 and total > 0:
				info["indexInGroup"] = idx
				info["similarItemsInGroup"] = total
			if level > 0:
				info["level"] = level
			return info
		return {}

	def _get_role(self) -> controlTypes.Role:
		msaa_role = int(self._node.get("role") or 0)
		if msaa_role in _MSAA_ROLE_MAP:
			return _MSAA_ROLE_MAP[msaa_role]
		cls = self.windowClassName.lower()
		if self.idChild > 0 or self.itemHandle not in ("", "0x0"):
			if cls in ("listbox", "combolbox", "syslistview32"):
				return controlTypes.Role.LISTITEM
			if cls == "systreeview32":
				return controlTypes.Role.TREEVIEWITEM
			if cls == "systabcontrol32":
				return controlTypes.Role.TAB
			if cls == "toolbarwindow32":
				return controlTypes.Role.BUTTON
			if cls == "sysheader32":
				return controlTypes.Role.TABLECOLUMNHEADER
		if cls in _CLASS_ROLE_MAP:
			return _CLASS_ROLE_MAP[cls]
		uia_type = int(self._node.get("uiaControlType") or 0)
		if uia_type in _UIA_ROLE_MAP:
			return _UIA_ROLE_MAP[uia_type]
		return controlTypes.Role.WINDOW

	def _get_states(self) -> set[controlTypes.State]:
		bits = int(self._node.get("states") or 0)
		states = {st for mask, st in _MSAA_STATE_MAP if bits & mask}
		if bits & 0x00100000:  # STATE_SYSTEM_FOCUSABLE
			states.add(controlTypes.State.FOCUSABLE)
		return states

	def _get_location(self):
		rect = self._node.get("rect")
		if isinstance(rect, list) and len(rect) == 4:
			return tuple(int(x) for x in rect)
		return None

	def _get_parent(self) -> NVDAObject | None:
		pnode = self.client.get_parent(self.hwnd, self.idChild, self.itemHandle)
		if pnode:
			return WineNVDAObject(client=self.client, node=pnode, linux_pid=self._linux_pid)
		return None

	def _get_children(self) -> list[NVDAObject]:
		return [
			WineNVDAObject(client=self.client, node=n, linux_pid=self._linux_pid)
			for n in self.client.get_children(self.hwnd, self.idChild)
		]

	def _get_firstChild(self) -> NVDAObject | None:
		ch = self.children
		return ch[0] if ch else None

	def _sibling(self, delta: int) -> NVDAObject | None:
		pnode = self.client.get_parent(self.hwnd, self.idChild, self.itemHandle)
		if not pnode:
			return None
		siblings = self.client.get_children(pnode.get("hwnd", "0x0"), int(pnode.get("idChild") or 0))
		for idx, n in enumerate(siblings):
			if (
				n.get("hwnd") == self.hwnd
				and int(n.get("idChild") or 0) == self.idChild
				and str(n.get("itemHandle") or "0x0") == self.itemHandle
			):
				target = idx + delta
				if 0 <= target < len(siblings):
					return WineNVDAObject(client=self.client, node=siblings[target], linux_pid=self._linux_pid)
				return None
		return None

	def _get_next(self) -> NVDAObject | None:
		return self._sibling(1)

	def _get_previous(self) -> NVDAObject | None:
		return self._sibling(-1)

	def doAction(self, index: int | None = None) -> None:
		self.client.do_action(self.hwnd, self.idChild, self.itemHandle)

	def setValue(self, value: str) -> None:
		self.client.set_value(self.hwnd, value, self.idChild)
