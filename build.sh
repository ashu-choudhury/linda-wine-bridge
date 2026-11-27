#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

AGENT_SRC="wine-agent/wine_a11y_bridge.c"
AGENT_BIN="addon/globalPlugins/wineBridge/wine-a11y-bridge.exe"
HOOK_SRC="wine-agent/wine_a11y_hook.c"
HOOK_BIN="addon/globalPlugins/wineBridge/wine-a11y-hook.dll"
ADDON_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/linda/addons/wineBridge"

cmd="${1:-build}"

build_agent() {
	mkdir -p "$(dirname "$AGENT_BIN")"
	x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -DUNICODE -D_UNICODE \
		"$HOOK_SRC" -shared -o "$HOOK_BIN"
	x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -DUNICODE -D_UNICODE \
		"$AGENT_SRC" -o "$AGENT_BIN" \
		-lole32 -loleaut32 -loleacc -luuid -luiautomationcore -lws2_32
	echo "Built $HOOK_BIN and $AGENT_BIN"
}

case "$cmd" in
	build)
		build_agent
		;;
	install)
		build_agent
		mkdir -p "$ADDON_DIR"
		cp -r addon/* "$ADDON_DIR/"
		echo "Installed wineBridge add-on to $ADDON_DIR"
		;;
	test)
		build_agent
		python3 tests/test_bridge_e2e.py
		;;
	package)
		build_agent
		rm -f linda-wine-bridge.nvda-addon
		(cd addon && zip -r ../linda-wine-bridge.nvda-addon . -x "*/__pycache__/*" "*.pyc")
		echo "Packaged linda-wine-bridge.nvda-addon"
		;;
	*)
		echo "Usage: $0 {build|install|test|package}" >&2
		exit 1
		;;
esac
