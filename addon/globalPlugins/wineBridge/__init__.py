"""Linda GlobalPlugin for bridging Wine / Proton application accessibility."""

from __future__ import annotations

import os
import shutil
import signal
import subprocess
import threading
import time
from typing import Any

import api
import braille
import controlTypes
import eventHandler
import globalPluginHandler
import queueHandler
import speech
from logHandler import log

from .bridge_version import BRIDGE_VERSION
from .client import WineBridgeClient
from .objects import WineNVDAObject
from .wine_env import WineProcessInfo, inspect_wine_process, is_wine_process, sock_for_prefix

_AGENT_EXE = os.path.join(os.path.dirname(__file__), "wine-a11y-bridge.exe")
_SOCK_BIN = os.path.join(os.path.dirname(__file__), "wine-a11y-sock")
_CTRL64_DLL = os.path.join(os.path.dirname(__file__), "nvdaControllerClient64.dll")
_CTRL32_DLL = os.path.join(os.path.dirname(__file__), "nvdaControllerClient32.dll")
_SAPI64_DLL = os.path.join(os.path.dirname(__file__), "wine-sapi-tts64.dll")
_SAPI32_DLL = os.path.join(os.path.dirname(__file__), "wine-sapi-tts32.dll")
_HOOK64_DLL = os.path.join(os.path.dirname(__file__), "wine-a11y-hook.dll")
_HOOK32_DLL = os.path.join(os.path.dirname(__file__), "wine-a11y-hook32.dll")


def _deploy_controller_dlls(wine_prefix: str, wine_bin: str = "wine") -> None:
	"""Ensure nvdaControllerClient, SAPI5 TTS, and hook DLLs are deployed & registered in the prefix."""
	targets = [
		(_CTRL64_DLL, os.path.join(wine_prefix, "drive_c", "windows", "system32", "nvdaControllerClient64.dll")),
		(_CTRL32_DLL, os.path.join(wine_prefix, "drive_c", "windows", "syswow64", "nvdaControllerClient32.dll")),
		(_SAPI64_DLL, os.path.join(wine_prefix, "drive_c", "windows", "system32", "wine-sapi-tts64.dll")),
		(_SAPI32_DLL, os.path.join(wine_prefix, "drive_c", "windows", "syswow64", "wine-sapi-tts32.dll")),
		(_HOOK64_DLL, os.path.join(wine_prefix, "drive_c", "windows", "system32", "wine-a11y-hook.dll")),
		(_HOOK32_DLL, os.path.join(wine_prefix, "drive_c", "windows", "syswow64", "wine-a11y-hook32.dll")),
	]
	sapi_updated = False
	for src, dst in targets:
		if not os.path.isfile(src):
			continue
		dst_dir = os.path.dirname(dst)
		if not os.path.isdir(dst_dir):
			continue
		try:
			if not os.path.exists(dst) or os.path.getsize(dst) != os.path.getsize(src):
				shutil.copy2(src, dst)
				if "wine-sapi-tts" in dst:
					sapi_updated = True
		except OSError:
			pass
	if sapi_updated:
		env = os.environ.copy()
		env["WINEPREFIX"] = wine_prefix
		reg_cmds = [
			(os.path.join(wine_prefix, "drive_c", "windows", "system32", "wine-sapi-tts64.dll"), [wine_bin, "regsvr32", "/s", "wine-sapi-tts64.dll"]),
			(os.path.join(wine_prefix, "drive_c", "windows", "syswow64", "wine-sapi-tts32.dll"), [wine_bin, "C:\\windows\\syswow64\\regsvr32.exe", "/s", "C:\\windows\\syswow64\\wine-sapi-tts32.dll"]),
		]
		for dll_path, cmd in reg_cmds:
			if os.path.isfile(dll_path):
				try:
					subprocess.Popen(
						cmd,
						env=env,
						stdout=subprocess.DEVNULL,
						stderr=subprocess.DEVNULL,
					)
				except OSError:
					pass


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
				if pid > 0:
					info = inspect_wine_process(pid)
				else:
					prefix = os.environ.get("WINEPREFIX") or os.path.expanduser("~/.wine")
					info = WineProcessInfo(
						pid=0,
						wine_prefix=prefix,
						display=os.environ.get("DISPLAY"),
						wayland_display=os.environ.get("WAYLAND_DISPLAY"),
						wine_bin=shutil.which("wine") or "/usr/bin/wine",
						sock_path=sock_for_prefix(prefix),
					)
				if info is not None:
					self._activate_wine_prefix(info)
			elif pid > 0 or wm_class:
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
				self._active_linux_pid = pid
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
			wid, x_pid, x_cls = _get_x11_active_window_info()
			if _is_x11_wine_window(x_pid, x_cls):
				return
			if self._active_prefix is not None and wid is not None and x_pid == 0 and not x_cls:
				return
			self._active_prefix = None

		nextHandler()

	def _kill_outdated_bridge(
		self,
		sock_path: str,
		client: WineBridgeClient | None,
		peer_pid: int | None,
	) -> None:
		if client is not None:
			try:
				client.quit(timeout=0.3)
			except Exception:
				pass
			client.close()
		if peer_pid and peer_pid > 0:
			try:
				os.kill(peer_pid, signal.SIGTERM)
			except OSError:
				pass
			deadline = time.monotonic() + 1.0
			while time.monotonic() < deadline:
				try:
					os.kill(peer_pid, 0)
					time.sleep(0.05)
				except OSError:
					break
			else:
				try:
					os.kill(peer_pid, signal.SIGKILL)
				except OSError:
					pass
		for path in (sock_path, f"{sock_path}.lock"):
			try:
				if os.path.exists(path):
					os.unlink(path)
			except OSError:
				pass

	def _ensure_client(self, info: WineProcessInfo) -> WineBridgeClient | None:
		_deploy_controller_dlls(info.wine_prefix, info.wine_bin)
		existing = self._clients.get(info.wine_prefix)
		if existing is not None and existing.connected:
			resp = existing.ping_info()
			if resp and resp.get("ok") and resp.get("version") == BRIDGE_VERSION:
				return existing
			log.warning(
				"wineBridge: cached bridge on %s is outdated or dead (got=%r expected=%s); replacing",
				info.sock_path,
				resp.get("version") if resp else None,
				BRIDGE_VERSION,
			)
			self._clients.pop(info.wine_prefix, None)
			self._kill_outdated_bridge(info.sock_path, existing, existing.peer_pid())

		if not os.path.isfile(_AGENT_EXE) or not os.path.isfile(_SOCK_BIN):
			log.warning("wineBridge: agent binaries missing (%s, %s)", _AGENT_EXE, _SOCK_BIN)
			return None

		# Probe an already-running single-instance bridge on this prefix's .sock file
		if os.path.exists(info.sock_path):
			probe_client = WineBridgeClient(
				sock_path=info.sock_path,
				on_event=lambda msg, p=info.wine_prefix: self._on_wine_event(p, msg),
			)
			try:
				probe_client.connect(timeout=0.3)
				peer_pid = probe_client.peer_pid()
				resp = probe_client.ping_info(timeout=0.8)
				if resp and resp.get("ok") and resp.get("version") == BRIDGE_VERSION:
					self._clients[info.wine_prefix] = probe_client
					log.info(
						"wineBridge: connected to existing up-to-date agent on %s (version=%s pid=%s)",
						info.sock_path,
						BRIDGE_VERSION,
						peer_pid,
					)
					return probe_client
				log.warning(
					"wineBridge: running agent on %s is outdated (got=%r expected=%s pid=%s); killing",
					info.sock_path,
					resp.get("version") if resp else None,
					BRIDGE_VERSION,
					peer_pid,
				)
				self._kill_outdated_bridge(info.sock_path, probe_client, peer_pid)
			except OSError:
				self._kill_outdated_bridge(info.sock_path, None, None)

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
					[
						_SOCK_BIN,
						"--sock",
						info.sock_path,
						"--wine",
						info.wine_bin,
						"--agent",
						_AGENT_EXE,
					],
					env=env,
					stdout=subprocess.DEVNULL,
					stderr=subprocess.DEVNULL,
				)
				self._procs[info.wine_prefix] = proc
				log.info("wineBridge: launched sock supervisor pid=%s on %s", proc.pid, info.sock_path)
			except OSError as e:
				log.warning("wineBridge: failed to launch sock supervisor: %s", e)
				return None

		client = WineBridgeClient(
			sock_path=info.sock_path,
			on_event=lambda msg, p=info.wine_prefix: self._on_wine_event(p, msg),
		)
		for _ in range(40):
			if os.path.exists(info.sock_path):
				try:
					client.connect(timeout=0.5)
					resp = client.ping_info(timeout=1.0)
					if resp and resp.get("ok") and resp.get("version") == BRIDGE_VERSION:
						self._clients[info.wine_prefix] = client
						log.info(
							"wineBridge: connected to agent on %s (version=%s)",
							info.sock_path,
							BRIDGE_VERSION,
						)
						return client
					client.close()
				except OSError:
					pass
			time.sleep(0.15)
		log.warning("wineBridge: timed out waiting for agent on %s", info.sock_path)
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

		if ev == "controllerSpeak":
			text = msg.get("text")
			if isinstance(text, str) and text:
				queueHandler.queueFunction(queueHandler.eventQueue, speech.speakText, text)
			return
		if ev == "controllerCancel":
			queueHandler.queueFunction(queueHandler.eventQueue, speech.cancelSpeech)
			return
		if ev == "controllerBraille":
			text = msg.get("text")
			if isinstance(text, str) and text:
				queueHandler.queueFunction(queueHandler.eventQueue, braille.handler.message, text)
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

		if ev in ("valueChange", "stateChange", "nameChange", "caret"):
			focus = api.getFocusObject()
			if (
				isinstance(focus, WineNVDAObject)
				and focus.hwnd == node.get("hwnd")
				and focus.idChild == int(node.get("idChild") or 0)
				and focus.itemHandle == str(node.get("itemHandle") or "0x0")
			):
				focus._node = node
				focus._last_refresh_ts = time.monotonic()
				wine_obj = focus
			else:
				wine_obj = WineNVDAObject(client=client, node=node, linux_pid=self._active_linux_pid)
		else:
			wine_obj = WineNVDAObject(client=client, node=node, linux_pid=self._active_linux_pid)
		nvda_ev = {
			"focus": "gainFocus",
			"foreground": "foreground",
			"nameChange": "nameChange",
			"valueChange": "valueChange",
			"stateChange": "stateChange",
			"caret": "caret",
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
