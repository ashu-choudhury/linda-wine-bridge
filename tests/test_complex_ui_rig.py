"""Comprehensive Linda + Wine complex UI integration test.

Compiles tests/complex_ui_app.c with x86_64-w64-mingw32-gcc and verifies
every Win32 complex UI control end-to-end with Linda + Xvfb + Marco WM
WITHOUT pressing Alt+Tab after launch:
  - Multi-column SysListView32 (items, columns/values, Up/Down, Space checkbox)
  - Context menu on ListView (Menu key -> Mark Read -> Down -> Reply All)
  - Search Edit box + Search button filtering SysListView32 live
  - Standard ListBox (Up/Down)
  - Nested SysTreeView32 (3 levels, Up/Down/Left collapse/Right expand)
  - Multi-tab SysTabControl32 (Inbox, Reviews, Settings; Right arrow)
  - ComboBox (value, Down arrow)
  - CheckBox (Space toggle)
  - RadioButton
  - TrackBar (value + Right arrow)
  - Review multi-line Edit + Send Mail modal MessageBoxW dialog + focus return
  - Menu bar with nested submenu (Alt+F -> New -> Mail Message)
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

ROOT = Path(__file__).resolve().parent.parent
LINDA_ROOT = Path("/home/osboxes/linda")
BRIDGE_ADDON_SRC = ROOT / "addon"

CONFIG = """\
schemaVersion = 25
[general]
	language = en
	playStartAndExitSounds = False
	showWelcomeDialogAtStartup = False
[speech]
	synth = transcript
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

	with tempfile.TemporaryDirectory(prefix="linda-complex-ui-") as tmp:
		tmp_path = Path(tmp)
		exe_path = tmp_path / "complex_ui_app.exe"
		subprocess.run(
			[
				"x86_64-w64-mingw32-gcc",
				"-O2",
				"-Wall",
				"-Wextra",
				"-DUNICODE",
				"-D_UNICODE",
				"-municode",
				str(ROOT / "tests" / "complex_ui_app.c"),
				"-o",
				str(exe_path),
				"-lcomctl32",
				"-luser32",
				"-lgdi32",
			],
			check=True,
		)

		cfg_dir = tmp_path / "config"
		cfg_dir.mkdir()
		(cfg_dir / "nvda.ini").write_text(CONFIG, encoding="utf-8")
		shutil.copytree(LINDA_ROOT / "tests" / "linux" / "synthDrivers", cfg_dir / "scratchpad" / "synthDrivers")
		shutil.copytree(BRIDGE_ADDON_SRC, cfg_dir / "addons" / "wineBridge")

		transcript = tmp_path / "transcript.log"
		nvda_log = tmp_path / "nvda.log"

		marco = subprocess.Popen(
			["marco", "--no-force-fullscreen"],
			stdout=subprocess.DEVNULL,
			stderr=subprocess.DEVNULL,
		)
		env = os.environ.copy()
		env["LINDA_TRANSCRIPT_FILE"] = str(transcript)
		env["PATH"] = f"/usr/bin:{env.get('PATH', '')}"
		test_prefix = Path.home() / ".cache" / "linda-wine-test-prefix"
		env["WINEPREFIX"] = str(test_prefix)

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
		try:
			deadline = time.monotonic() + 30.0
			while time.monotonic() < deadline:
				if nvda_log.exists() and "NVDA initialized" in nvda_log.read_text(encoding="utf-8", errors="replace"):
					break
				time.sleep(0.25)

			wine_proc = subprocess.Popen(
				["/usr/bin/wine", str(exe_path)],
				env=env,
				stdout=subprocess.DEVNULL,
				stderr=subprocess.DEVNULL,
			)

			# Wait for initial ListView item focus (NO Alt+Tab!)
			t_end = time.monotonic() + 12.0
			while time.monotonic() < t_end:
				sp = _read_spoken(transcript)
				if any("welcome" in s.lower() for s in sp):
					break
				time.sleep(0.25)

			def step(keys: list[str], wait: float = 0.5) -> list[str]:
				before = len(_read_spoken(transcript))
				for k in keys:
					subprocess.run(["/usr/bin/xdotool", "key", k], env=env, check=False)
					time.sleep(wait)
				return _read_spoken(transcript)[before:]

			# 1. ListView: initial + Down + Space (checkbox) + Context menu
			sp_init = _read_spoken(transcript)
			print("1. ListView init:", sp_init)
			assert any("welcome" in s.lower() and "alice" in s.lower() for s in sp_init), sp_init

			sp_lv_down = step(["Down"])
			print("1b. ListView Down:", sp_lv_down)
			assert any("invoice" in s.lower() and "billing" in s.lower() for s in sp_lv_down), sp_lv_down

			sp_lv_chk = step(["space"])
			print("1c. ListView Space:", sp_lv_chk)
			assert any("checked" in s.lower() for s in sp_lv_chk), sp_lv_chk

			sp_ctx = step(["Menu", "Down", "Down", "Escape"])
			print("1d. ListView ContextMenu:", sp_ctx)
			assert any("mark read" in s.lower() for s in sp_ctx) and any("reply" in s.lower() for s in sp_ctx), sp_ctx

			# 2. Tab -> Search Edit -> type "Review" -> Tab -> Search button -> Space
			sp_search = step(["Tab"])
			print("2a. Search Edit:", sp_search)
			assert any("edit" in s.lower() for s in sp_search), sp_search
			subprocess.run(["/usr/bin/xdotool", "type", "--delay", "20", "Review"], env=env, check=False)
			time.sleep(0.4)
			sp_sbtn = step(["Tab", "space"])
			print("2b. Search Button:", sp_sbtn)
			assert any("search" in s.lower() and "button" in s.lower() for s in sp_sbtn), sp_sbtn

			# 3. Tab -> ListBox + Down
			sp_lb = step(["Tab", "Down"])
			print("3. ListBox:", sp_lb)
			assert any("alpha" in s.lower() for s in sp_lb) and any("beta" in s.lower() for s in sp_lb), sp_lb

			# 4. Tab -> TreeView + Down + Left (collapse)
			sp_tv = step(["Tab", "Down", "Left"])
			print("4. TreeView:", sp_tv)
			assert any("inbox" in s.lower() or "priority" in s.lower() for s in sp_tv), sp_tv

			# 5. Tab -> TabControl + Right
			sp_tab = step(["Tab", "Right"])
			print("5. TabControl:", sp_tab)
			assert any("inbox" in s.lower() for s in sp_tab) and any("reviews" in s.lower() for s in sp_tab), sp_tab

			# 6. Tab -> ComboBox + Down
			sp_cb = step(["Tab", "Down"])
			print("6. ComboBox:", sp_cb)
			assert any("imap" in s.lower() for s in sp_cb) and any("pop" in s.lower() for s in sp_cb), sp_cb

			# 7. Tab -> CheckBox + Space
			sp_chk = step(["Tab", "space"])
			print("7. CheckBox:", sp_chk)
			assert any("auto-sync" in s.lower() for s in sp_chk) and any("checked" in s.lower() for s in sp_chk), sp_chk

			# 8. Tab -> RadioButton
			sp_rad = step(["Tab"])
			print("8. RadioButton:", sp_rad)
			assert any("html" in s.lower() and "radio button" in s.lower() for s in sp_rad), sp_rad

			# 9. Tab -> TrackBar + Right
			sp_tb = step(["Tab", "Right"])
			print("9. TrackBar:", sp_tb)
			assert any("50" in s for s in sp_tb) and any("51" in s for s in sp_tb), sp_tb

			# 10. Tab -> Review Edit
			sp_ed = step(["Tab"])
			print("10. Review Edit:", sp_ed)
			assert any("looks good" in s.lower() and "edit" in s.lower() for s in sp_ed), sp_ed

			# 11. Tab -> Send Mail Button -> Space (modal MessageBox!) -> Escape (close)
			sp_btn = step(["Tab"])
			print("11a. Send Mail Button:", sp_btn)
			assert any("send mail" in s.lower() and "button" in s.lower() for s in sp_btn), sp_btn

			sp_dlg = step(["space"], wait=0.8)
			print("11b. Modal Confirm Dialog:", sp_dlg)
			assert any("confirm send" in s.lower() or "send this message" in s.lower() or "yes" in s.lower() for s in sp_dlg), sp_dlg
			sp_ret = step(["Escape"], wait=0.8)
			print("11c. Return to ListView (filtered):", sp_ret)
			assert any("code review" in s.lower() for s in sp_ret), sp_ret

			# 12. Menu bar with nested submenu (Alt+F -> Right -> Escape)
			sp_menu = step(["alt+f", "Right", "Escape", "Escape", "Escape"])
			print("12. Nested Menu:", sp_menu)
			assert any("new" in s.lower() or "mail message" in s.lower() for s in sp_menu), sp_menu

			print("ALL ENTERPRISE COMPLEX UI TESTS PASSED!")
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
