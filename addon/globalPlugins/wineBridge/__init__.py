"""Linda GlobalPlugin for bridging Wine / Proton application accessibility."""

from __future__ import annotations

import os
import shutil
import socket
import subprocess
import threading
import time
from typing import Any

import api
import controlTypes
import eventHandler
import globalPluginHandler
import queueHandler
from logHandler import log

from .client import WineBridgeClient
from .objects import WineNVDAObject
from .wine_env import WineProcessInfo, inspect_wine_process, is_wine_process

_AGENT_EXE = os.path.join(os.path.dirname(__file__), "wine-a11y-bridge.exe")


def _get_x11_active_window_info() -> tuple[str | None, int, str]:
	"""Return (window_id_hex, pid, wm_class) of the active X11 window via xprop."""
	if not os.environ.get("DISPLAY") or not shutil.which("xprop"):
		return (None, 0, "")
	try:
		out = subprocess.check_output(
			["xprop", "-root", "_NET_ACTIVE_WINDOW"],
			stderr=subprocess.DEVNULL,
			timeout=1.0,
		).decode("utf-8", "replace")
	except (OSError, subprocess.SubprocessError):
		return (None, 0, "")
	if "window id #" not in out:
		return (None, 0, "")
	wid = out.split("window id #", 1)[1].strip().split()[0].rstrip(",")
	if not wid or wid == "0x0":
		return (None, 0, "")

	pid = 0
	wm_class = ""
	try:
		props = subprocess.check_output(
			["xprop", "-id", wid, "_NET_WM_PID", "WM_CLASS"],
			stderr=subprocess.DEVNULL,
			timeout=1.0,
		).decode("utf-8", "replace")
		for line in props.splitlines():
			if line.startswith("_NET_WM_PID") and "=" in line:
				try:
					pid = int(line.split("=", 1)[1].strip())
				except ValueError:
					pass
			elif line.startswith("WM_CLASS") and "=" in line:
				wm_class = line.split("=", 1)[1].strip()
	except (OSError, subprocess.SubprocessError):
		pass
	return (wid, pid, wm_class)


def _is_x11_wine_window(pid: int, wm_class: str) -> bool:
	if pid > 0 and is_wine_process(pid, wm_class):
		return True
	lower_cls = wm_class.lower()
	return '"wine"' in lower_cls or ".exe" in lower_cls


class GlobalPlugin(globalPluginHandler.GlobalPlugin):
	"""Detects focused Wine windows, launches wine-a11y-bridge.exe, and relays focus/UI events."""

	def __init__(self) -> None:
		super().__init__()
		self._clients: dict[str, WineBridgeClient] = {}
		self._procs: dict[str, subprocess.Popen[bytes]] = {}
		self._ports: dict[str, int] = {}
		self._active_prefix: str | None = None
		self._active_linux_pid: int = 0
		self._last_wid: str | None = None
		self._stop_event = threading.Event()
		self._watcher_thread = threading.Thread(
			target=self._watch_foreground_loop,
			name="WineBridgeWatcher",
			daemon=True,
		)
		self._watcher_thread.start()
		log.info("wineBridge: GlobalPlugin initialized (agent=%s)", _AGENT_EXE)

	def terminate(self) -> None:
		self._stop_event.set()
		spy = getattr(self, "_spy_proc", None)
		if spy is not None and spy.poll() is None:
			spy.terminate()
		for client in self._clients.values():
			client.close()
		self._clients.clear()
		for proc in self._procs.values():
			if proc.poll() is None:
				proc.terminate()
		self._procs.clear()
		super().terminate()

	def _handle_active_wid(self, wid: str | None) -> None:
		if not wid or wid == "0x0":
			return
		pid = 0
		wm_class = ""
		try:
			props = subprocess.check_output(
				["xprop", "-id", wid, "_NET_WM_PID", "WM_CLASS"],
				stderr=subprocess.DEVNULL,
				timeout=1.0,
			).decode("utf-8", "replace")
			for line in props.splitlines():
				if line.startswith("_NET_WM_PID") and "=" in line:
					try:
						pid = int(line.split("=", 1)[1].strip())
					except ValueError:
						pass
				elif line.startswith("WM_CLASS") and "=" in line:
					wm_class = line.split("=", 1)[1].strip()
		except (OSError, subprocess.SubprocessError):
			return

		is_wine = _is_x11_wine_window(pid, wm_class)
		if wid != self._last_wid or (is_wine and self._active_prefix is None):
			log.info(
				"wineBridge: X11 active changed wid=%s->%s pid=%s cls=%r is_wine=%s",
				self._last_wid,
				wid,
				pid,
				wm_class,
				is_wine,
			)
			self._last_wid = wid
			if is_wine:
				info = inspect_wine_process(pid) if pid > 0 else WineProcessInfo(
					pid=0,
					wine_prefix=os.environ.get("WINEPREFIX") or os.path.expanduser("~/.wine"),
					display=os.environ.get("DISPLAY"),
					wayland_display=os.environ.get("WAYLAND_DISPLAY"),
					wine_bin=shutil.which("wine") or "/usr/bin/wine",
					port=47110,
				)
				if info is not None:
					self._activate_wine_prefix(info)
			else:
				self._active_prefix = None

	def _watch_foreground_loop(self) -> None:
		self._spy_proc: subprocess.Popen[bytes] | None = None
		while not self._stop_event.is_set():
			if os.environ.get("DISPLAY") and shutil.which("xprop"):
				try:
					self._spy_proc = subprocess.Popen(
						["xprop", "-root", "-spy", "_NET_ACTIVE_WINDOW"],
						stdout=subprocess.PIPE,
						stderr=subprocess.DEVNULL,
					)
					assert self._spy_proc.stdout is not None
					for raw_line in self._spy_proc.stdout:
						if self._stop_event.is_set():
							break
						line = raw_line.decode("utf-8", "replace")
						if "window id #" in line:
							wid = line.split("window id #", 1)[1].strip().split()[0].rstrip(",")
							self._handle_active_wid(wid)
				except Exception as e:
					log.warning("wineBridge: xprop -spy error: %s", e)
				finally:
					if self._spy_proc is not None and self._spy_proc.poll() is None:
						self._spy_proc.terminate()
					self._spy_proc = None
				self._stop_event.wait(0.25)
			else:
				self._stop_event.wait(0.5)

	def _activate_wine_prefix(self, info: WineProcessInfo) -> None:
		self._active_prefix = info.wine_prefix
		self._active_linux_pid = info.pid
		client = self._ensure_client(info)
		if client is None:
			return
		focus_node = client.get_focus()
		if focus_node:
			wine_obj = WineNVDAObject(client=client, node=focus_node, linux_pid=self._active_linux_pid)
			log.info(
				"wineBridge: focus hwnd=%s cls=%r role=%s name=%r",
				wine_obj.hwnd,
				wine_obj.windowClassName,
				wine_obj.role,
				wine_obj.name,
			)
			queueHandler.queueFunction(
				queueHandler.eventQueue,
				eventHandler.queueEvent,
				"gainFocus",
				wine_obj,
			)

	def event_gainFocus(self, obj: Any, nextHandler: Any) -> None:
		if isinstance(obj, WineNVDAObject):
			nextHandler()
			return

		pid = getattr(obj, "processID", 0) or 0
		app_name = ""
		app_mod = getattr(obj, "appModule", None)
		if app_mod is not None:
			app_name = getattr(app_mod, "appName", "") or ""

		if is_wine_process(pid, app_name):
			info = inspect_wine_process(pid)
			if info is not None:
				self._active_prefix = info.wine_prefix
				client = self._ensure_client(info)
				if client is not None:
					focus_node = client.get_focus()
					if focus_node:
						wine_obj = WineNVDAObject(client=client, node=focus_node, linux_pid=pid)
						eventHandler.queueEvent("gainFocus", wine_obj)
						return
		else:
			# If a Wine window is genuinely active on X11, suppress stray AtSpi
			# focus events (such as "Desktop") from stealing focus away from Wine.
			_, x_pid, x_cls = _get_x11_active_window_info()
			if _is_x11_wine_window(x_pid, x_cls):
				return
			self._active_prefix = None

		nextHandler()

	def _ensure_client(self, info: WineProcessInfo) -> WineBridgeClient | None:
		existing = self._clients.get(info.wine_prefix)
		if existing is not None and existing.connected and existing.ping():
			return existing

		if not os.path.isfile(_AGENT_EXE):
			log.warning("wineBridge: agent binary not found at %s", _AGENT_EXE)
			return None

		# Try reconnecting to an already-running agent on this prefix's port first
		port = self._ports.get(info.wine_prefix, info.port)
		probe_client = WineBridgeClient(
			port=port,
			on_event=lambda msg, p=info.wine_prefix: self._on_wine_event(p, msg),
		)
		try:
			probe_client.connect(timeout=0.3)
			if probe_client.ping():
				self._clients[info.wine_prefix] = probe_client
				log.info("wineBridge: reconnected to existing agent on port %d", port)
				return probe_client
			probe_client.close()
		except OSError:
			pass

		# Pick a guaranteed-free ephemeral port so stale Wine sockets never cause bind() failures
		with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
			s.bind(("127.0.0.1", 0))
			port = int(s.getsockname()[1])
		self._ports[info.wine_prefix] = port

		proc = self._procs.get(info.wine_prefix)
		if proc is None or proc.poll() is not None:
			env = os.environ.copy()
			env["WINEPREFIX"] = info.wine_prefix
			if info.display:
				env["DISPLAY"] = info.display
			if info.wayland_display:
				env["WAYLAND_DISPLAY"] = info.wayland_display
			try:
				proc = subprocess.Popen(
					[info.wine_bin, _AGENT_EXE, "--port", str(port)],
					env=env,
					stdout=subprocess.DEVNULL,
					stderr=subprocess.DEVNULL,
				)
				self._procs[info.wine_prefix] = proc
				log.info("wineBridge: launched agent pid=%s on port %d", proc.pid, port)
			except OSError as e:
				log.warning("wineBridge: failed to launch agent: %s", e)
				return None

		client = WineBridgeClient(
			port=port,
			on_event=lambda msg, p=info.wine_prefix: self._on_wine_event(p, msg),
		)
		for _ in range(30):
			try:
				client.connect(timeout=0.5)
				if client.ping():
					self._clients[info.wine_prefix] = client
					log.info("wineBridge: connected to agent on port %d", port)
					return client
				client.close()
			except OSError:
				time.sleep(0.15)
		log.warning("wineBridge: timed out waiting for agent on port %d", port)
		return None

	def _on_wine_event(self, prefix: str, msg: dict[str, Any]) -> None:
		ev = msg.get("event")
		if prefix != self._active_prefix:
			if ev in ("focus", "foreground"):
				_, x_pid, x_cls = _get_x11_active_window_info()
				if _is_x11_wine_window(x_pid, x_cls):
					self._active_prefix = prefix
				else:
					return
			else:
				return

		if ev == "typedCharacter":
			ch = msg.get("ch")
			if isinstance(ch, str) and ch:
				focus = api.getFocusObject()
				if isinstance(focus, WineNVDAObject):
					queueHandler.queueFunction(
						queueHandler.eventQueue,
						eventHandler.queueEvent,
						"typedCharacter",
						focus,
						ch=ch,
					)
			return

		client = self._clients.get(prefix)
		node = msg.get("node")
		if client is None or not isinstance(node, dict):
			return

		if ev == "valueChange":
			focus = api.getFocusObject()
			if isinstance(focus, WineNVDAObject) and focus.hwnd == node.get("hwnd"):
				focus._node = node
				focus._last_refresh_ts = time.monotonic()

		wine_obj = WineNVDAObject(client=client, node=node, linux_pid=self._active_linux_pid)
		nvda_ev = {
			"focus": "gainFocus",
			"foreground": "foreground",
			"nameChange": "nameChange",
			"valueChange": "valueChange",
			"stateChange": "stateChange",
			"menuStart": "menuStart",
			"menuEnd": "menuEnd",
		}.get(ev)
		if nvda_ev is None and ev == "selection" and wine_obj.role in (
			controlTypes.Role.MENUITEM,
			controlTypes.Role.POPUPMENU,
			controlTypes.Role.LISTITEM,
			controlTypes.Role.TREEVIEWITEM,
			controlTypes.Role.TAB,
		):
			nvda_ev = "gainFocus"
		if nvda_ev is None:
			return
		queueHandler.queueFunction(queueHandler.eventQueue, eventHandler.queueEvent, nvda_ev, wine_obj)
