"""Thread-safe newline-delimited JSON TCP client for wine-a11y-bridge.exe."""

from __future__ import annotations

import json
import socket
import threading
from collections.abc import Callable
from typing import Any


class WineBridgeClient:
	"""Connects to wine-a11y-bridge.exe on 127.0.0.1:<port>."""

	def __init__(
		self,
		host: str = "127.0.0.1",
		port: int = 47110,
		on_event: Callable[[dict[str, Any]], None] | None = None,
	) -> None:
		self.host = host
		self.port = port
		self.on_event = on_event
		self._sock: socket.socket | None = None
		self._send_lock = threading.Lock()
		self._pending_lock = threading.Lock()
		self._pending: dict[int, tuple[threading.Event, dict[str, Any] | None]] = {}
		self._next_id = 1
		self._reader_thread: threading.Thread | None = None
		self._closed = False

	@property
	def connected(self) -> bool:
		return self._sock is not None and not self._closed

	def connect(self, timeout: float = 2.0) -> None:
		sock = socket.create_connection((self.host, self.port), timeout=timeout)
		sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
		sock.settimeout(None)
		self._sock = sock
		self._closed = False
		self._reader_thread = threading.Thread(
			target=self._reader_loop,
			name=f"WineBridgeReader-{self.port}",
			daemon=True,
		)
		self._reader_thread.start()

	def close(self) -> None:
		self._closed = True
		sock = self._sock
		self._sock = None
		if sock is not None:
			try:
				sock.shutdown(socket.SHUT_RDWR)
			except OSError:
				pass
			try:
				sock.close()
			except OSError:
				pass
		with self._pending_lock:
			for ev, _ in self._pending.values():
				ev.set()
			self._pending.clear()

	def _reader_loop(self) -> None:
		sock = self._sock
		if sock is None:
			return
		buf = b""
		while not self._closed:
			try:
				chunk = sock.recv(4096)
			except OSError:
				break
			if not chunk:
				break
			buf += chunk
			while b"\n" in buf:
				line, buf = buf.split(b"\n", 1)
				line = line.strip()
				if not line:
					continue
				try:
					msg = json.loads(line.decode("utf-8", "replace"))
				except json.JSONDecodeError:
					continue
				self._dispatch(msg)
		self._closed = True

	def _dispatch(self, msg: dict[str, Any]) -> None:
		if "id" in msg:
			req_id = msg["id"]
			with self._pending_lock:
				entry = self._pending.get(req_id)
				if entry is not None:
					ev, _ = entry
					self._pending[req_id] = (ev, msg)
					ev.set()
			return
		if msg.get("type") == "event" and self.on_event is not None:
			try:
				self.on_event(msg)
			except Exception:
				pass

	def request(self, cmd: str, timeout: float = 1.5, **kwargs: Any) -> dict[str, Any] | None:
		if not self.connected or self._sock is None:
			return None
		ev = threading.Event()
		with self._pending_lock:
			req_id = self._next_id
			self._next_id += 1
			self._pending[req_id] = (ev, None)

		payload = json.dumps({"id": req_id, "cmd": cmd, **kwargs}, separators=(",", ":")).encode("utf-8") + b"\n"
		try:
			with self._send_lock:
				if self._sock is None:
					return None
				self._sock.sendall(payload)
		except OSError:
			with self._pending_lock:
				self._pending.pop(req_id, None)
			return None

		if not ev.wait(timeout):
			with self._pending_lock:
				self._pending.pop(req_id, None)
			return None

		with self._pending_lock:
			_, resp = self._pending.pop(req_id, (ev, None))
		return resp

	def ping(self) -> bool:
		resp = self.request("ping", timeout=1.0)
		return bool(resp and resp.get("ok"))

	def get_focus(self) -> dict[str, Any] | None:
		resp = self.request("getFocus")
		return resp.get("node") if resp and resp.get("ok") else None

	def get_node(self, hwnd: str) -> dict[str, Any] | None:
		resp = self.request("getNode", hwnd=hwnd)
		return resp.get("node") if resp and resp.get("ok") else None

	def get_parent(self, hwnd: str) -> dict[str, Any] | None:
		resp = self.request("getParent", hwnd=hwnd)
		return resp.get("node") if resp and resp.get("ok") else None

	def get_children(self, hwnd: str) -> list[dict[str, Any]]:
		resp = self.request("getChildren", hwnd=hwnd)
		return resp.get("nodes", []) if resp and resp.get("ok") else []

	def do_action(self, hwnd: str) -> bool:
		resp = self.request("doAction", hwnd=hwnd)
		return bool(resp and resp.get("ok"))
