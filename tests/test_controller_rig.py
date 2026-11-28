"""End-to-end test for nvdaControllerClient64.dll (audio game controller protocol) with Linda."""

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

GAME_C = r"""
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sapi.h>

typedef unsigned long (__stdcall *fn_test)(void);
typedef unsigned long (__stdcall *fn_speak)(const wchar_t *);
typedef unsigned long (__stdcall *fn_cancel)(void);
typedef unsigned long (__stdcall *fn_braille)(const wchar_t *);
typedef unsigned long (__stdcall *fn_ssml)(const wchar_t *, int, int, int);

static LRESULT CALLBACK wproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_TIMER && wParam == 1) {
        KillTimer(hwnd, 1);
        HMODULE dll = LoadLibraryW(
#ifdef _WIN64
            L"nvdaControllerClient64.dll"
#else
            L"nvdaControllerClient32.dll"
#endif
        );
        if (dll) {
            fn_test pTest = (fn_test)GetProcAddress(dll, "nvdaController_testIfRunning");
            fn_speak pSpeak = (fn_speak)GetProcAddress(dll, "nvdaController_speakText");
            fn_cancel pCancel = (fn_cancel)GetProcAddress(dll, "nvdaController_cancelSpeech");
            fn_braille pBraille = (fn_braille)GetProcAddress(dll, "nvdaController_brailleMessage");
            fn_ssml pSsml = (fn_ssml)GetProcAddress(dll, "nvdaController_speakSsml");
            if (pTest && pTest() == 0) {
                if (pCancel) pCancel();
                if (pSpeak) pSpeak(L"Audio Game Ready! Press Space to jump.");
                if (pSsml) pSsml(L"<speak>Score <emphasis>100</emphasis> points</speak>", 0, 0, 0);
                if (pBraille) pBraille(L"HP: 100");
            }
        }
        ISpVoice *pVoice = NULL;
        if (SUCCEEDED(CoCreateInstance(&CLSID_SpVoice, NULL, CLSCTX_ALL, &IID_ISpVoice, (void **)&pVoice)) && pVoice) {
            ISpObjectToken *pTok = NULL;
            if (SUCCEEDED(ISpVoice_GetVoice(pVoice, &pTok)) && pTok) {
                ISpObjectToken_Release(pTok);
                ISpVoice_Speak(pVoice, L"Manamon SAPI 5 voice works!", 0, NULL);
            }
            ISpVoice_Release(pVoice);
        }
        return 0;
    }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hp, LPWSTR lp, int nShow) {
    (void)hp; (void)lp;
    CoInitialize(NULL);
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wproc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"AudioGameTestWnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, L"AudioGameTestWnd", L"Audio Game", WS_OVERLAPPEDWINDOW,
                                100, 100, 320, 200, NULL, NULL, hInst, NULL);
    ShowWindow(hwnd, nShow);
    SetTimer(hwnd, 1, 1500, NULL);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
"""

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
			["Xvfb", display, "-screen", "0", "1024x768x24"],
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

	with tempfile.TemporaryDirectory(prefix="linda-ctrl-rig-") as tmp:
		tmp_path = Path(tmp)
		c_path = tmp_path / "audio_game.c"
		exe_path = tmp_path / "audio_game.exe"
		c_path.write_text(GAME_C, encoding="utf-8")
		subprocess.run(
			[
				"x86_64-w64-mingw32-gcc",
				"-O2",
				"-Wall",
				"-Wextra",
				"-DUNICODE",
				"-D_UNICODE",
				"-municode",
				str(c_path),
				"-o",
				str(exe_path),
				"-luser32",
				"-lole32",
				"-luuid",
				"-lsapi",
			],
			check=True,
		)

		exe32_path = tmp_path / "audio_game32.exe"
		subprocess.run(
			[
				"i686-w64-mingw32-gcc",
				"-O2",
				"-Wall",
				"-Wextra",
				"-DUNICODE",
				"-D_UNICODE",
				"-municode",
				str(c_path),
				"-o",
				str(exe32_path),
				"-luser32",
				"-lole32",
				"-luuid",
				"-lsapi",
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
		marco = subprocess.Popen(["marco", "--no-force-fullscreen"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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

			wine_proc = subprocess.Popen(["/usr/bin/wine", str(exe_path)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
			t_end = time.monotonic() + 12.0
			spoken: list[str] = []
			while time.monotonic() < t_end:
				spoken = _read_spoken(transcript)
				if (
					any("audio game ready" in s.lower() for s in spoken)
					and any("score" in s.lower() for s in spoken)
					and any("manamon" in s.lower() for s in spoken)
				):
					break
				time.sleep(0.25)

			print("Controller 64-bit spoken:", spoken)
			assert any("audio game ready" in s.lower() for s in spoken), f"Missing controllerSpeak: {spoken}"
			assert any("score" in s.lower() and "100" in s.lower() for s in spoken), f"Missing controllerSpeak SSML: {spoken}"
			assert any("manamon" in s.lower() for s in spoken), f"Missing 64-bit SAPI5 ISpVoice speech: {spoken}"

			if wine_proc is not None and wine_proc.poll() is None:
				wine_proc.terminate()
				wine_proc.wait(timeout=3)

			# Now test 32-bit WoW64 (nvdaControllerClient32.dll + wine-sapi-tts32.dll)
			before_32 = len(_read_spoken(transcript))
			wine_proc = subprocess.Popen(["/usr/bin/wine", str(exe32_path)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
			t_end = time.monotonic() + 12.0
			spoken32: list[str] = []
			while time.monotonic() < t_end:
				spoken32 = _read_spoken(transcript)[before_32:]
				if (
					any("audio game ready" in s.lower() for s in spoken32)
					and any("manamon" in s.lower() for s in spoken32)
				):
					break
				time.sleep(0.25)
			print("Controller 32-bit spoken:", spoken32)
			assert any("audio game ready" in s.lower() for s in spoken32), f"Missing 32-bit controllerSpeak: {spoken32}"
			assert any("manamon" in s.lower() for s in spoken32), f"Missing 32-bit SAPI5 ISpVoice speech: {spoken32}"
			print("ALL 64-BIT & 32-BIT NVDA CONTROLLER + SAPI 5 TESTS PASSED!")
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
