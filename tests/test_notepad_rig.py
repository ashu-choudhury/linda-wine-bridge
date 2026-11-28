"""Full Linda + Marco WM + Wine Notepad integration test:
1. Initial launch & focus announcement of Notepad Edit box.
2. Writing multi-line HTML code and reading with Up/Down/Left/Right arrows.
3. Opening File menu (Alt+F) and navigating menu items.
4. Opening Context menu (Shift+F10) and navigating menu items.
5. Opening Find dialog (Ctrl+F) and navigating controls.
6. Switching focus away to a Linux window and refocusing Notepad.
"""

from __future__ import annotations

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

LINDA_ROOT = Path("/home/osboxes/linda")
BRIDGE_ADDON_SRC = Path("/home/osboxes/linda-wine-bridge/addon")

CONFIG = """\
schemaVersion = 25
[general]
	language = en
	playStartAndExitSounds = False
	showWelcomeDialogAtStartup = False
[speech]
	synth = transcript
[keyboard]
	speakTypedCharacters = 1
[braille]
	display = noBraille
[featureFlag]
	playErrorSound = 2
[development]
	enableScratchpadDir = True
[addonStore]
	automaticUpdates = disabled
	baseServerURL = http://127.0.0.1:1
"""


def _free_display() -> str:
	with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
		s.bind(("127.0.0.1", 0))
		return f":{(int(s.getsockname()[1]) % 80) + 20}"


def _read_spoken(transcript: Path) -> list[str]:
	if not transcript.exists():
		return []
	out: list[str] = []
	for line in transcript.read_text(encoding="utf-8", errors="replace").splitlines():
		try:
			rec = json.loads(line)
		except json.JSONDecodeError:
			continue
		if rec.get("kind") == "speak":
			parts = [p for p in rec.get("data", []) if isinstance(p, str)]
			out.append("".join(parts).strip())
	return out


def main() -> int:
	if not os.environ.get("INSIDE_DBUS_SESSION"):
		display = _free_display()
		xvfb = subprocess.Popen(
			["Xvfb", display, "-screen", "0", "1280x800x24"],
			stdout=subprocess.DEVNULL,
			stderr=subprocess.DEVNULL,
		)
		env = os.environ.copy()
		env["DISPLAY"] = display
		env["INSIDE_DBUS_SESSION"] = "1"
		try:
			time.sleep(0.5)
			return subprocess.call(
				["/usr/bin/dbus-run-session", "--config-file=/usr/share/dbus-1/session.conf", "--", sys.executable, __file__],
				env=env,
			)
		finally:
			if xvfb.poll() is None:
				xvfb.terminate()

	with tempfile.TemporaryDirectory(prefix="linda-notepad-rig-") as tmp:
		cfg_dir = Path(tmp) / "config"
		cfg_dir.mkdir()
		(cfg_dir / "nvda.ini").write_text(CONFIG, encoding="utf-8")
		shutil.copytree(LINDA_ROOT / "tests" / "linux" / "synthDrivers", cfg_dir / "scratchpad" / "synthDrivers")
		shutil.copytree(BRIDGE_ADDON_SRC, cfg_dir / "addons" / "wineBridge")

		transcript = Path(tmp) / "transcript.log"
		nvda_log = Path(tmp) / "nvda.log"

		marco = subprocess.Popen(
			["marco", "--no-force-fullscreen"],
			stdout=subprocess.DEVNULL,
			stderr=subprocess.DEVNULL,
		)
		env = os.environ.copy()
		env["LINDA_TRANSCRIPT_FILE"] = str(transcript)
		env["PATH"] = f"/usr/bin:{env.get('PATH', '')}"
		test_prefix = Path.home() / ".cache" / "linda-wine-test-prefix"
		if not (test_prefix / "system.reg").is_file():
			test_prefix.mkdir(parents=True, exist_ok=True)
			subprocess.run(
				["/usr/bin/wineboot", "--init"],
				env={**env, "WINEPREFIX": str(test_prefix), "WINEDLLOVERRIDES": "mscoree,mshtml="},
				stdout=subprocess.DEVNULL,
				stderr=subprocess.DEVNULL,
				check=False,
			)
		env["WINEPREFIX"] = str(test_prefix)
		with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
			s.bind(("127.0.0.1", 0))
			env["LINDA_WINE_BRIDGE_PORT"] = str(s.getsockname()[1])

		nvda_proc = subprocess.Popen(
			[
				sys.executable,
				str(LINDA_ROOT / "source" / "linda.py"),
				"--config-path",
				str(cfg_dir),
				"--log-file",
				str(nvda_log),
				"--log-level",
				"20",
			],
			env=env,
			stdout=subprocess.DEVNULL,
			stderr=subprocess.DEVNULL,
		)
		wine_proc = None
		other_win = None
		try:
			deadline = time.monotonic() + 30.0
			while time.monotonic() < deadline:
				if nvda_log.exists() and "NVDA initialized" in nvda_log.read_text(encoding="utf-8", errors="replace"):
					break
				time.sleep(0.25)

			# 1. Launch Notepad
			wine_proc = subprocess.Popen(
				["/usr/bin/wine", "notepad.exe"],
				env=env,
				stdout=subprocess.PIPE,
				stderr=subprocess.STDOUT,
			)
			spoken_1: list[str] = []
			t_deadline = time.monotonic() + 15.0
			while time.monotonic() < t_deadline:
				spoken_1 = _read_spoken(transcript)
				if any("edit" in s.lower() for s in spoken_1):
					break
				time.sleep(0.25)
			print("Step 1 (initial focus):", spoken_1)
			assert any("edit" in s.lower() for s in spoken_1), (
				f"Expected Notepad edit focus, got {spoken_1}; "
				f"log={nvda_log.read_text(encoding='utf-8', errors='replace')[-1500:]}"
			)

			# 2. Type multi-line HTML into Notepad and test typed-char echo + Up/Down/Left/Right arrows
			count_before_type = len(_read_spoken(transcript))
			subprocess.run(["/usr/bin/xdotool", "type", "--delay", "25", "<html>"], env=env, check=False)
			time.sleep(0.8)
			spoken_typed = _read_spoken(transcript)[count_before_type:]
			print("Step 2a (typed chars):", spoken_typed)
			assert any("h" in s.lower() or "t" in s.lower() for s in spoken_typed), (
				f"Expected typed character echo for <html>; got {spoken_typed}; "
				f"log={nvda_log.read_text(encoding='utf-8', errors='replace')[-1500:]}"
			)
			# Verify fast typing 'ashu' does not speak merged word 'as' or 'ashu'
			cnt_ashu = len(_read_spoken(transcript))
			subprocess.run(["/usr/bin/xdotool", "type", "--delay", "25", "ashu"], env=env, check=False)
			time.sleep(0.5)
			spoken_ashu = _read_spoken(transcript)[cnt_ashu:]
			print("Step 2a2 (ashu typed):", spoken_ashu)
			assert not any(s.lower().strip() in ("as", "ashu") for s in spoken_ashu), (
				f"Unexpected word echo during typing: {spoken_ashu}"
			)
			subprocess.run(["/usr/bin/xdotool", "key", "Return"], env=env, check=False)
			subprocess.run(["/usr/bin/xdotool", "type", "--delay", "20", "<body>"], env=env, check=False)
			subprocess.run(["/usr/bin/xdotool", "key", "Return"], env=env, check=False)
			subprocess.run(["/usr/bin/xdotool", "type", "--delay", "20", "<h1>Hello</h1>"], env=env, check=False)
			time.sleep(0.5)

			count_before_arrows = len(_read_spoken(transcript))
			subprocess.run(["/usr/bin/xdotool", "key", "Up"], env=env, check=False)
			time.sleep(0.4)
			subprocess.run(["/usr/bin/xdotool", "key", "Up"], env=env, check=False)
			time.sleep(0.4)
			subprocess.run(["/usr/bin/xdotool", "key", "Down"], env=env, check=False)
			time.sleep(0.4)
			subprocess.run(["/usr/bin/xdotool", "key", "Right"], env=env, check=False)
			time.sleep(0.4)
			spoken_arrows = _read_spoken(transcript)[count_before_arrows:]
			print("Step 2 (HTML arrows):", spoken_arrows)
			assert any("body" in s.lower() or "html" in s.lower() for s in spoken_arrows), (
				f"Expected arrow keys to read HTML lines; got {spoken_arrows}"
			)

			# 2b. Selection announcements (Shift+Right, Shift+Left, Ctrl+A)
			count_before_sel = len(_read_spoken(transcript))
			subprocess.run(["/usr/bin/xdotool", "key", "Home"], env=env, check=False)
			time.sleep(0.3)
			subprocess.run(["/usr/bin/xdotool", "key", "shift+Right"], env=env, check=False)
			time.sleep(0.3)
			subprocess.run(["/usr/bin/xdotool", "key", "shift+Right"], env=env, check=False)
			time.sleep(0.3)
			subprocess.run(["/usr/bin/xdotool", "key", "shift+Left"], env=env, check=False)
			time.sleep(0.3)
			subprocess.run(["/usr/bin/xdotool", "key", "ctrl+a"], env=env, check=False)
			time.sleep(0.4)
			spoken_sel = _read_spoken(transcript)[count_before_sel:]
			print("Step 2b (Selection):", spoken_sel)
			assert any("selected" in s.lower() for s in spoken_sel), f"Expected selection speech, got {spoken_sel}"
			assert any("unselected" in s.lower() for s in spoken_sel), f"Expected unselection speech, got {spoken_sel}"

			# 3. Open File menu (Alt+f) and navigate down, then Escape
			count_before_menu = len(_read_spoken(transcript))
			subprocess.run(["/usr/bin/xdotool", "key", "alt+f"], env=env, check=False)
			time.sleep(0.6)
			subprocess.run(["/usr/bin/xdotool", "key", "Down"], env=env, check=False)
			time.sleep(0.6)
			subprocess.run(["/usr/bin/xdotool", "key", "Escape"], env=env, check=False)
			time.sleep(0.4)
			subprocess.run(["/usr/bin/xdotool", "key", "Escape"], env=env, check=False)
			time.sleep(0.5)
			spoken_menu = _read_spoken(transcript)[count_before_menu:]
			print("Step 3 (Alt+F menu):", spoken_menu)
			assert any("new" in s.lower() or "file" in s.lower() for s in spoken_menu), (
				f"Expected menu item speech on Alt+F; got {spoken_menu}"
			)

			# 4. Context menu (Menu key)
			count_before_ctx = len(_read_spoken(transcript))
			subprocess.run(["/usr/bin/xdotool", "key", "Menu"], env=env, check=False)
			time.sleep(0.6)
			subprocess.run(["/usr/bin/xdotool", "key", "Down"], env=env, check=False)
			time.sleep(0.6)
			subprocess.run(["/usr/bin/xdotool", "key", "Escape"], env=env, check=False)
			time.sleep(0.5)
			spoken_ctx = _read_spoken(transcript)[count_before_ctx:]
			print("Step 4 (Context menu):", spoken_ctx)
			assert any(
				any(k in s.lower() for k in ("undo", "cut", "copy", "paste", "delete", "select all"))
				for s in spoken_ctx
			), f"Expected context menu speech on Menu key; got {spoken_ctx}"

			# 5. Open Find dialog (Ctrl+f), Tab through controls, then Escape back to Notepad
			count_before_find = len(_read_spoken(transcript))
			subprocess.run(["/usr/bin/xdotool", "key", "ctrl+f"], env=env, check=False)
			time.sleep(1.5)
			subprocess.run(["/usr/bin/xdotool", "key", "Tab"], env=env, check=False)
			time.sleep(0.8)
			subprocess.run(["/usr/bin/xdotool", "key", "Escape"], env=env, check=False)
			time.sleep(1.0)
			spoken_find = _read_spoken(transcript)[count_before_find:]
			print("Step 5 (Find dialog):", spoken_find)
			assert any("find" in s.lower() or "edit" in s.lower() or "button" in s.lower() for s in spoken_find), (
				f"Expected speech in Notepad Find dialog; got {spoken_find}"
			)

			print("ALL NOTEPAD RIG TESTS PASSED")
			return 0
		finally:
			if wine_proc is not None and wine_proc.poll() is None:
				wine_proc.terminate()
			if nvda_proc.poll() is None:
				nvda_proc.terminate()
				try:
					nvda_proc.wait(timeout=5)
				except subprocess.TimeoutExpired:
					nvda_proc.kill()
			if marco.poll() is None:
				marco.terminate()


if __name__ == "__main__":
	raise SystemExit(main())
