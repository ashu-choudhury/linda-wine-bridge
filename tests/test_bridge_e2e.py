"""End-to-end test for wine-a11y-bridge.exe + WineBridgeClient under Xvfb."""

from __future__ import annotations

import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "addon", "globalPlugins", "wineBridge"))

from client import WineBridgeClient  # noqa: E402
from wine_env import port_for_prefix  # noqa: E402


def _free_port() -> int:
	with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
		s.bind(("127.0.0.1", 0))
		return int(s.getsockname()[1])


def main() -> int:
	agent_exe = os.path.join(ROOT, "addon", "globalPlugins", "wineBridge", "wine-a11y-bridge.exe")
	assert os.path.isfile(agent_exe), f"Missing {agent_exe}; run ./build.sh build first"
	assert shutil.which("Xvfb"), "Xvfb is required"
	assert shutil.which("wine"), "wine is required"

	assert port_for_prefix("/tmp/a") != port_for_prefix("/tmp/b")

	port = _free_port()
	display = f":{(port % 80) + 20}"

	xvfb = subprocess.Popen(
		["Xvfb", display, "-screen", "0", "1024x768x24"],
		stdout=subprocess.DEVNULL,
		stderr=subprocess.DEVNULL,
	)
	env = os.environ.copy()
	env["DISPLAY"] = display

	agent = None
	app = None
	client = None
	try:
		time.sleep(0.5)
		agent = subprocess.Popen(
			["wine", agent_exe, "--port", str(port)],
			env=env,
			stdout=subprocess.PIPE,
			stderr=subprocess.STDOUT,
		)

		events: list[dict] = []
		client = WineBridgeClient(port=port, on_event=events.append)
		for _ in range(40):
			try:
				client.connect(timeout=0.5)
				if client.ping():
					break
				client.close()
			except OSError:
				time.sleep(0.15)
		assert client.connected and client.ping(), "Failed to connect/ping wine-a11y-bridge.exe"

		app = subprocess.Popen(
			["wine", "winecfg.exe"],
			env=env,
			stdout=subprocess.DEVNULL,
			stderr=subprocess.DEVNULL,
		)

		focus_node = None
		for _ in range(80):
			node = client.get_focus()
			if node and node.get("className") not in ("", "#32769"):
				focus_node = node
				break
			time.sleep(0.15)

		assert focus_node is not None, f"No focused Wine control returned (events={len(events)}, sample={events[:3]})"
		print("Focused node:", focus_node)

		children = client.get_children(focus_node["hwnd"])
		parent = client.get_parent(focus_node["hwnd"])
		if not children and parent:
			children = client.get_children(parent["hwnd"])
		assert len(children) > 0, "Expected child controls in winecfg dialog"
		assert len(events) > 0, "Expected async WinEvents from winecfg"
		print(f"Found {len(children)} sibling/child controls; received {len(events)} async WinEvents")
		return 0
	finally:
		if client is not None:
			client.close()
		if app is not None and app.poll() is None:
			app.terminate()
		if agent is not None and agent.poll() is None:
			agent.terminate()
		if xvfb.poll() is None:
			xvfb.terminate()


if __name__ == "__main__":
	raise SystemExit(main())
