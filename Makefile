CC = x86_64-w64-mingw32-gcc
CFLAGS = -O2 -Wall -Wextra -DUNICODE -D_UNICODE
LDFLAGS = -lole32 -loleaut32 -loleacc -luuid -luiautomationcore -lws2_32

AGENT_SRC = wine-agent/wine_a11y_bridge.c
AGENT_BIN = addon/globalPlugins/wineBridge/wine-a11y-bridge.exe
ADDON_PKG = linda-wine-bridge.nvda-addon
ADDON_DIR = $(HOME)/.config/linda/addons/wineBridge

.PHONY: all agent package install test clean

all: agent

agent: $(AGENT_BIN)

$(AGENT_BIN): $(AGENT_SRC)
	@mkdir -p $(dir $(AGENT_BIN))
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

package: agent
	@rm -f $(ADDON_PKG)
	cd addon && zip -r ../$(ADDON_PKG) . -x "*/__pycache__/*" "*.pyc"

install: agent
	@mkdir -p $(ADDON_DIR)
	cp -r addon/* $(ADDON_DIR)/
	@echo "Installed wineBridge add-on to $(ADDON_DIR)"

test: agent
	python3 tests/test_bridge_e2e.py

clean:
	rm -f $(AGENT_BIN) $(ADDON_PKG)
