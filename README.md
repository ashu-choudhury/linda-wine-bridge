# linda-wine-bridge

Accessibility bridge connecting **Wine / Proton** Windows applications to the **Linda** Linux screen reader via a Wine-side Win32/MSAA/UIA agent and a Linda `GlobalPlugin` add-on.

## Architecture

1. **Wine-side agent (`wine-agent/wine_a11y_bridge.c` → `wine-a11y-bridge.exe`)**
   - Runs inside the target `WINEPREFIX` alongside the Windows application.
   - Installs a cross-process `SetWinEventHook(WINEVENT_OUTOFCONTEXT)` listener.
   - Queries MSAA (`oleacc.dll`), UI Automation (`uiautomationcore.dll`), and Win32 window properties (`GetClassNameW`, `GetWindowTextW`, `GetGUIThreadInfo`).
   - Serves newline-delimited JSON events and object-tree queries over `127.0.0.1:<port>`.

2. **Linda add-on (`addon/globalPlugins/wineBridge/`)**
   - `wine_env.py`: Inspects `/proc/<pid>/environ` to detect Wine/Proton windows and locate `WINEPREFIX`, `DISPLAY`, and loader binary.
   - `client.py`: Thread-safe `WineBridgeClient` for async events and synchronous tree/action queries.
   - `objects.py`: `WineNVDAObject` mapping MSAA/UIA/Win32 class roles and states to Linda `controlTypes`.
   - `__init__.py`: `GlobalPlugin` that auto-launches `wine-a11y-bridge.exe` for focused Wine prefixes and relays events to `eventHandler.queueEvent`.

## Build, Test, and Install

```bash
chmod +x build.sh
./build.sh build    # Compile wine-a11y-bridge.exe with x86_64-w64-mingw32-gcc
./build.sh test     # Run end-to-end test with winecfg.exe under Xvfb
./build.sh install  # Install add-on to ~/.config/linda/addons/wineBridge
```
