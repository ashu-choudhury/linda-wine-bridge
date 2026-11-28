"""Full Linda + Marco WM + Wine + wineBridge add-on integration test (isolated Xvfb + D-Bus)."""

from __future__ import annotations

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
			return subprocess.call(["/usr/bin/dbus-run-session", "--config-file=/usr/share/dbus-1/session.conf", "--", sys.executable, __file__], env=env)
		finally:
			if xvfb.poll() is None:
				xvfb.terminate()

	with tempfile.TemporaryDirectory(prefix="linda-wine-rig-") as tmp:
		cfg_dir = Path(tmp) / "config"
		cfg_dir.mkdir()
		(cfg_dir / "nvda.ini").write_text(CONFIG, encoding="utf-8")
		shutil.copytree(LINDA_ROOT / "tests" / "linux" / "synthDrivers", cfg_dir / "scratchpad" / "synthDrivers")
		addon_dst = cfg_dir / "addons" / "wineBridge"
		shutil.copytree(BRIDGE_ADDON_SRC, addon_dst)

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
		env["WINEPREFIX"] = str(Path.home() / ".cache" / "linda-wine-test-prefix")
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
				["/usr/bin/wine", "winecfg.exe"],
				env=env,
				stdout=subprocess.DEVNULL,
				stderr=subprocess.DEVNULL,
			)
			time.sleep(5.0)
			subprocess.run(["/usr/bin/xdotool", "key", "Tab"], env=env, check=False)
			time.sleep(1.5)
			subprocess.run(["/usr/bin/xdotool", "key", "Tab"], env=env, check=False)
			time.sleep(1.5)

			spoken_text = transcript.read_text(encoding="utf-8", errors="replace") if transcript.exists() else ""
			print("=== TRANSCRIPT ===")
			print(spoken_text)
			assert "Wine configuration" in spoken_text, "Expected Linda to speak Wine configuration dialog"
			assert "Add application..." in spoken_text, "Expected Linda to speak Add application... button after Tab"
			assert "Windows 10" in spoken_text, "Expected Linda to speak Windows 10 combo box after Tab"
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
