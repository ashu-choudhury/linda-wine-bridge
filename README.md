# linda-wine-bridge

> **LINUX-ONLY ADD-ON FOR LINDA**
> This add-on is built **only for the Linda screen reader on Linux**. **Do NOT try to install this on Windows** or on Windows NVDA — it will not work on Windows.

---

## The Problem We Are Solving

If you use the **Linda** screen reader on Linux and try to open a Windows app, utility, or audio game through **Wine** or **Proton**, Linda normally cannot read it. Windows applications run inside an isolated Wine/Proton environment, so their buttons, text boxes, menus, lists, and Windows speech calls (like SAPI 5 or NVDA Controller) never reach Linda.

**linda-wine-bridge** solves this problem. It automatically connects Wine and Proton applications to Linda on Linux so you can navigate Windows apps and hear their speech and Braille output just like native apps.

---

## What This Add-on Can Do

- **Works automatically**: As soon as you switch to a Wine or Proton window, the bridge detects it and starts working — no manual setup per app.
- **Reads standard Windows controls**: Buttons, checkboxes, radio buttons, text boxes, combo boxes, lists, trees, tabs, sliders, progress bars, status bars, and dialogs.
- **Full menu & typing support**: Reads menu bars and context menus as you arrow through them, echoes typed characters, and supports caret/line/word navigation in text editors (like Notepad and RichEdit).
- **Supports both 32-bit and 64-bit Windows apps**: Automatically installs and registers both 32-bit and 64-bit helper DLLs inside your Wine/Proton prefix.
- **Supports Audio Games & NVDA Controller apps**: Apps and games that use `nvdaControllerClient` (`nvdaControllerClient32.dll` / `nvdaControllerClient64.dll`) speak and send Braille directly through Linda.
- **Supports Windows SAPI 5 Speech**: Apps that use Windows SAPI 5 voices automatically speak through Linda via our built-in SAPI 5 voice bridge (`wine-sapi-tts32.dll` / `wine-sapi-tts64.dll`).
- **Works on both X11 and Wayland**: Detects Wine/Proton windows via Linux process inspection (`event_gainFocus` / `/proc`) on Wayland and X11, plus XWayland/`xprop` on X11.
- **Secure by design**: Uses a local Linux `AF_UNIX` socket file instead of opening any network/TCP ports.

---

## What This Add-on Can't Do

- **Cannot run on Windows**: This is strictly a Linux add-on for Linda. Do not install it on Windows.
- **Cannot read custom graphics-only UIs**: Games or apps that draw their own buttons and text directly with DirectX, OpenGL, Vulkan, or custom canvases without exposing Windows accessibility (MSAA/UIA), NVDA Controller, or SAPI 5 cannot be read.
- **Complex embedded web views**: Apps that embed Chromium/WebView2 inside Wine depend on Wine's own UI Automation support and may only be partially readable.
- **32-bit in-process menu hook**: While 32-bit apps work with WinEvents, NVDA Controller, and SAPI 5, the extra in-process `WH_CALLWNDPROC` menu hook DLL is 64-bit.

---

## Wine vs. Proton — What's the Difference?

- **Wine** is the core open-source compatibility layer that lets Windows programs run on Linux by translating Windows system calls into Linux calls.
- **Proton** is Valve's gaming-focused version of Wine (used by Steam, Lutris, Heroic, etc.). It includes Wine plus extra patches, DirectX-to-Vulkan translation (DXVK/VKD3D), and separate per-game prefix folders.

**linda-wine-bridge works with both Wine and Proton** automatically.

---

## Quick Install Wine (Copy-Paste Commands)

To run both **64-bit** and **32-bit** Windows applications cleanly on Linux, install Wine (8+ / 9+), `winetricks`, and `xprop`:

### Ubuntu / Debian (WineHQ — Wine 8+ / 9+ with 64-bit & 32-bit)

```bash
# 1. Enable 32-bit architecture (required for 32-bit Windows apps)
sudo dpkg --add-architecture i386

# 2. Add the official WineHQ repository key and source
sudo mkdir -pm755 /etc/apt/keyrings
wget -O - https://dl.winehq.org/wine-builds/winehq.key | sudo gpg --dearmor -o /etc/apt/keyrings/winehq-archive.gpg
sudo wget -NP /etc/apt/sources.list.d/ "https://dl.winehq.org/wine-builds/ubuntu/dists/$(lsb_release -cs)/winehq-$(lsb_release -cs).sources"

# 3. Install Wine Stable (64-bit + 32-bit), winetricks, and xprop
sudo apt update
sudo apt install --install-recommends -y winehq-stable winetricks x11-utils

# 4. Initialize your Wine prefix
wineboot -u
```

> **Alternative (Distro packages):** On Debian/Ubuntu, if you prefer your distro's built-in packages:
> ```bash
> sudo dpkg --add-architecture i386 && sudo apt update && sudo apt install -y wine wine64 wine32 winetricks x11-utils && wineboot -u
> ```

### Fedora

```bash
sudo dnf install -y wine wine-core wine-wow64 winetricks xprop
wineboot -u
```

### Arch Linux

Enable `[multilib]` in `/etc/pacman.conf` (for 32-bit support), then run:

```bash
sudo pacman -Syu --needed wine wine-mono wine-gecko winetricks xorg-xprop
wineboot -u
```

---

## Installing the Add-on

1. Download `linda-wine-bridge.nvda-addon` from the [GitHub Releases](../../releases/latest) page.
2. Open it with **Linda** on Linux (or install it from Linda's Add-on Manager).
3. Restart Linda.

---

## Technical Details & Building from Source

<details>
<summary>Architecture, Included Binaries & Build Commands (for developers)</summary>

### Included Binaries (32-bit, 64-bit & Linux)

| Binary | Target | Purpose |
| --- | --- | --- |
| `wine-a11y-bridge.exe` | Windows x86-64 (`PE32+`) | Wine-side MSAA / UIA / WinEvent / `ncalrpc` RPC agent |
| `wine-a11y-hook.dll` | Windows x86-64 (`PE32+`) | Lock-free shared-memory ring menu & message hook |
| `nvdaControllerClient64.dll` | Windows x86-64 (`PE32+`) | 64-bit NVDA Controller Client (`system32`) |
| `nvdaControllerClient32.dll` | Windows i386 (`PE32`) | 32-bit NVDA Controller Client (`syswow64`) |
| `wine-sapi-tts64.dll` | Windows x86-64 (`PE32+`) | 64-bit SAPI 5 `ISpTTSEngine` COM DLL (`system32`) |
| `wine-sapi-tts32.dll` | Windows i386 (`PE32`) | 32-bit SAPI 5 `ISpTTSEngine` COM DLL (`syswow64`) |
| `wine-a11y-sock` | Linux x86-64 (`ELF`) | Single-instance `AF_UNIX` `.sock` supervisor |

### Build from Source

```bash
# Ubuntu / Debian build dependencies
sudo apt install -y gcc gcc-mingw-w64-x86-64 gcc-mingw-w64-i686 zip

./build.sh build    # Compile 64-bit, 32-bit, and Linux binaries
./build.sh package  # Build linda-wine-bridge.nvda-addon
./build.sh install  # Install into ~/.config/linda/addons/wineBridge
./build.sh test     # Run end-to-end test (requires wine + xvfb-run)
./build.sh clean    # Remove generated binaries and packages
```

</details>
