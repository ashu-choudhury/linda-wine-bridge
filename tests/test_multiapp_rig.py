"""Multi-application Linda + Wine integration test (winecfg, regedit, taskmgr)."""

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

	with tempfile.TemporaryDirectory(prefix="linda-multiapp-rig-") as tmp:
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
		try:
			deadline = time.monotonic() + 30.0
			while time.monotonic() < deadline:
				if nvda_log.exists() and "NVDA initialized" in nvda_log.read_text(encoding="utf-8", errors="replace"):
					break
				time.sleep(0.25)

			apps = [
				("winecfg.exe", ["Tab"], "Default Settings"),
				("regedit.exe", ["Down", "Tab"], "HKEY CLASSES ROOT"),
				("taskmgr.exe", ["ctrl+Tab", "Tab"], "New Task"),
				("C:\\Program Files\\Windows NT\\Accessories\\wordpad.exe", ["a", "b", "c"], "Document"),
				("control.exe", ["Down"], "Wine Control Panel"),
				("winefile.exe", ["Tab"], "list item"),
			]
			for exe, keys, expected in apps:
				before = len(_read_spoken(transcript))
				p = subprocess.Popen(
					["/usr/bin/wine", exe],
					env=env,
					stdout=subprocess.DEVNULL,
					stderr=subprocess.DEVNULL,
				)
				try:
					t_end = time.monotonic() + 8.0
					spoken: list[str] = []
					while time.monotonic() < t_end:
						spoken = _read_spoken(transcript)[before:]
						if any(expected.lower() in s.lower() for s in spoken):
							break
						time.sleep(0.25)
					for k in keys:
						subprocess.run(["/usr/bin/xdotool", "key", k], env=env, check=False)
						time.sleep(0.6)
					spoken = _read_spoken(transcript)[before:]
					print(f"[{exe}] spoken:", spoken)
					assert len(spoken) > 0, f"No speech for {exe}"
					assert any(expected.lower() in s.lower() for s in spoken), (
						f"Expected {expected!r} in {exe} speech, got {spoken}"
					)
				finally:
					if p.poll() is None:
						p.terminate()
						try:
							p.wait(timeout=3)
						except subprocess.TimeoutExpired:
							p.kill()
					time.sleep(0.5)

			print("ALL MULTI-APP RIG TESTS PASSED")
			return 0
		finally:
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
