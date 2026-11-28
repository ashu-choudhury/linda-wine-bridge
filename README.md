# linda-wine-bridge

**Accessibility bridge connecting Wine and Proton Windows applications to the Linda screen reader on Linux.**

> **Linux-Only Add-on:** This add-on is designed exclusively for **Linda on Linux**. Do **not** install it on Windows or Windows NVDA.

---

## Overview

Running Windows software on Linux with **Wine** or **Proton** normally leaves screen reader users without feedback: Windows controls, menus, text editors, and speech APIs stay isolated inside the Wine prefix and never reach **Linda**.

**linda-wine-bridge** closes that gap. Whenever you focus a Wine or Proton window on Linux, the add-on automatically starts a lightweight accessibility bridge inside that prefix and translates Win32, MSAA, UI Automation, NVDA Controller, and SAPI 5 speech calls into native Linda speech, Braille, and object navigation.

---

## Capabilities

- **Zero-Configuration Detection**: Automatically detects focused Wine and Proton windows on both **Wayland** and **X11**, inspects their `WINEPREFIX`, and launches the bridge on demand.
- **Standard Windows Controls**: Exposes buttons, checkboxes, radio buttons, edit/rich-edit fields, combo boxes, list views (`SysListView32`), tree views (`SysTreeView32`), tab controls (`SysTabControl32`), sliders, progress bars, spin buttons, status bars, links, and dialogs.
- **Menus, Caret & Typed-Character Echo**: Tracks menu bar and context menu navigation, supports line/word/character navigation in Edit and RichEdit controls, and echoes typed characters (`WM_CHAR`).
- **32-bit & 64-bit Support**: Ships and automatically deploys both **32-bit (WoW64)** and **64-bit** DLLs into your Wine/Proton prefix (`syswow64` and `system32`).
- **NVDA Controller Client (`nvdaControllerClient32/64.dll`)**: Audio games and applications using the NVDA Controller protocol speak and output Braille directly through Linda via `ncalrpc` (`NvdaCtlr`).
- **SAPI 5 Speech Forwarding (`wine-sapi-tts32/64.dll`)**: Registers a SAPI 5 `ISpTTSEngine` COM voice inside the prefix so Windows apps using SAPI 5 speak through Linda.
- **Local Socket IPC**: Communicates exclusively over a per-prefix Linux `AF_UNIX` socket (`$XDG_RUNTIME_DIR/linda-wine-*.sock`) — no TCP/UDP ports are opened.

---

## Limitations

- **Linux Only**: Not compatible with Windows.
- **Owner-Drawn / GPU-Only UIs**: Applications or games that render custom graphics via DirectX, OpenGL, Vulkan, or custom canvases without exposing MSAA, UI Automation, NVDA Controller, or SAPI 5 cannot be read.
- **Embedded Web Views**: Complex Chromium/WebView2/CEF panes inside Wine depend on Wine's `uiautomationcore` implementation and may have incomplete tree exposure.
- **32-bit In-Process Menu Hook**: While 32-bit apps work with `SetWinEventHook`, `nvdaControllerClient32.dll`, and `wine-sapi-tts32.dll`, the optional in-process `WH_CALLWNDPROC` / `WH_GETMESSAGE` hook DLL (`wine-a11y-hook.dll`) is 64-bit.

---

## Wine vs. Proton

- **Wine** is the open-source compatibility layer that runs Windows `.exe` applications on Linux by translating Windows API calls into POSIX/Linux calls.
- **Proton** is Valve's gaming-focused distribution of Wine (used in Steam, Lutris, Heroic, etc.) that adds extra patches, DirectX-to-Vulkan translation (DXVK/VKD3D-Proton), and isolated per-game prefix directories.

**linda-wine-bridge** supports both Wine and Proton prefixes automatically.

---

## Wine Quick Setup (Latest 64-bit & 32-bit)

Install the latest **Wine** with full **64-bit and 32-bit (WoW64)** support, `winetricks`, and `xprop`:

### Ubuntu / Debian (Official WineHQ Repository)

```bash
# 1. Enable 32-bit architecture support
sudo dpkg --add-architecture i386

# 2. Add the WineHQ signing key and repository
sudo mkdir -pm755 /etc/apt/keyrings
wget -O - https://dl.winehq.org/wine-builds/winehq.key | sudo gpg --dearmor -o /etc/apt/keyrings/winehq-archive.gpg
sudo wget -NP /etc/apt/sources.list.d/ "https://dl.winehq.org/wine-builds/ubuntu/dists/$(lsb_release -cs)/winehq-$(lsb_release -cs).sources"

# 3. Install the latest Wine Stable (64-bit + 32-bit), winetricks, and xprop
sudo apt update
sudo apt install --install-recommends -y winehq-stable winetricks x11-utils

# 4. Initialize your default 64-bit + 32-bit Wine prefix
wineboot -u
```

> **Note:** On Debian, replace `ubuntu` with `debian` in the WineHQ URL, or install your distro's packages directly:
> ```bash
> sudo dpkg --add-architecture i386 && sudo apt update && sudo apt install -y wine wine64 wine32 winetricks x11-utils && wineboot -u
> ```

### Fedora

```bash
sudo dnf install -y wine wine-core wine-wow64 winetricks xprop
wineboot -u
```

### Arch Linux

Ensure `[multilib]` is enabled in `/etc/pacman.conf`, then run:

```bash
sudo pacman -Syu --needed wine wine-mono wine-gecko winetricks xorg-xprop
wineboot -u
```

---

## Optional: Launch `.exe` Files Directly from Your File Manager

To double-click (or press Enter on) any `.exe` or `.msi` file anywhere in your Linux file manager and launch it straight into Wine:

```bash
mkdir -p ~/.local/share/applications
cat << 'EOF' > ~/.local/share/applications/wine.desktop
[Desktop Entry]
Type=Application
Name=Wine Windows Program Loader
Exec=wine %f
MimeType=application/x-ms-dos-executable;application/x-msi;application/x-ms-shortcut;
NoDisplay=false
StartupNotify=true
EOF
update-desktop-database ~/.local/share/applications
xdg-mime default wine.desktop application/x-ms-dos-executable
xdg-mime default wine.desktop application/x-msi
```

Once configured, opening any `.exe` from your file manager or with `xdg-open app.exe` launches it in Wine, and **linda-wine-bridge** attaches automatically.

---

## Installing the Add-on

1. Download `linda-wine-bridge.nvda-addon` from the [Latest Release](../../releases/latest).
2. Open the file in **Linda** on Linux (or install it via Linda's Add-on Manager).
3. Restart Linda.

---

## Building from Source

<details>
<summary>Included binaries and developer build instructions</summary>

### Included Binaries

| Binary | Target | Role |
| --- | --- | --- |
| `wine-a11y-bridge.exe` | Windows x86-64 (`PE32+`) | MSAA / UIA / WinEvent / `ncalrpc` bridge agent |
| `wine-a11y-hook.dll` | Windows x86-64 (`PE32+`) | Lock-free shared-memory ring menu & message hook |
| `nvdaControllerClient64.dll` | Windows x86-64 (`PE32+`) | 64-bit NVDA Controller Client (`system32`) |
| `nvdaControllerClient32.dll` | Windows i386 (`PE32`) | 32-bit NVDA Controller Client (`syswow64`) |
| `wine-sapi-tts64.dll` | Windows x86-64 (`PE32+`) | 64-bit SAPI 5 `ISpTTSEngine` COM DLL (`system32`) |
| `wine-sapi-tts32.dll` | Windows i386 (`PE32`) | 32-bit SAPI 5 `ISpTTSEngine` COM DLL (`syswow64`) |
| `wine-a11y-sock` | Linux x86-64 (`ELF`) | Single-instance `AF_UNIX` `.sock` supervisor |

### Build & Test Commands

```bash
# Ubuntu / Debian build dependencies
sudo apt install -y gcc gcc-mingw-w64-x86-64 gcc-mingw-w64-i686 zip

./build.sh build    # Compile 64-bit, 32-bit, and Linux binaries
./build.sh package  # Create linda-wine-bridge.nvda-addon
./build.sh install  # Install into ~/.config/linda/addons/wineBridge
./build.sh test     # Run end-to-end tests (requires wine and xvfb-run)
./build.sh clean    # Remove generated binaries and packages
```

</details>
