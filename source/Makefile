CXX := x86_64-w64-mingw32-g++
CXXSTD ?= -std=gnu++20
WARNFLAGS ?= -Wall -Wextra -Wpedantic -Wno-unused-parameter
COMMON_CXXFLAGS ?= -O2 $(CXXSTD) -static-libstdc++ -static-libgcc $(WARNFLAGS)
DEPS_DIR := third_party
DEPS_STAMP := third_party/.deps.stamp
DEPS_LOCK := third_party/.deps.lock
BUILD_DIR := build
DISCORD_RPC_REF := e6390c8c4190b59f1cc98bcec688e0037b84974d
RAPIDJSON_REF := 24b5e7a8b27f42fa16b96fc70aade9106cf7102f
DISCORD_RPC_URL := https://github.com/discord/discord-rpc/archive/$(DISCORD_RPC_REF).tar.gz
RAPIDJSON_URL := https://github.com/Tencent/rapidjson/archive/$(RAPIDJSON_REF).tar.gz

DISCORD_RPC_INCLUDE := -Ithird_party/discord-rpc/include
RAPIDJSON_INCLUDE := -Ithird_party/rapidjson/include
SIDECAR_INCLUDES := $(DISCORD_RPC_INCLUDE) $(RAPIDJSON_INCLUDE)

DISCORD_RPC_SRCS := \
	third_party/discord-rpc/src/discord_rpc.cpp \
	third_party/discord-rpc/src/rpc_connection.cpp \
	third_party/discord-rpc/src/serialization.cpp \
	third_party/discord-rpc/src/connection_win.cpp \
	third_party/discord-rpc/src/discord_register_win.cpp

GAME_PLUGIN_DIR ?=

.PHONY: all deps deploy clean clean-deps

all: $(BUILD_DIR)/discord_game_sdk.dll

deps: $(DEPS_STAMP)

$(DEPS_STAMP): Makefile
	@set -eu; \
	mkdir -p "$(DEPS_DIR)"; \
	if [ -f "$(DEPS_LOCK)" ] && \
	   [ -f "$(DEPS_DIR)/discord-rpc/src/discord_rpc.cpp" ] && \
	   [ -f "$(DEPS_DIR)/rapidjson/include/rapidjson/document.h" ] && \
	   grep -q "discord-rpc $(DISCORD_RPC_REF)" "$(DEPS_LOCK)" && \
	   grep -q "rapidjson $(RAPIDJSON_REF)" "$(DEPS_LOCK)"; then \
		touch "$(DEPS_STAMP)"; \
		exit 0; \
	fi; \
	command -v curl >/dev/null 2>&1 || { echo "missing required tool: curl" >&2; exit 2; }; \
	command -v tar >/dev/null 2>&1 || { echo "missing required tool: tar" >&2; exit 2; }; \
	tmp="$${TMPDIR:-/tmp}/jsb-rpc-deps.$$$$"; \
	trap 'rm -rf "$$tmp"' EXIT INT TERM; \
	rm -rf "$$tmp"; \
	mkdir -p "$$tmp/discord-rpc" "$$tmp/rapidjson"; \
	echo "Fetching discord-rpc $(DISCORD_RPC_REF)"; \
	curl -fsSL "$(DISCORD_RPC_URL)" | tar -xz -C "$$tmp/discord-rpc" --strip-components=1; \
	echo "Fetching RapidJSON $(RAPIDJSON_REF)"; \
	curl -fsSL "$(RAPIDJSON_URL)" | tar -xz -C "$$tmp/rapidjson" --strip-components=1; \
	rm -rf "$(DEPS_DIR)/discord-rpc" "$(DEPS_DIR)/rapidjson"; \
	mkdir -p "$(DEPS_DIR)/discord-rpc/include" "$(DEPS_DIR)/discord-rpc/src" "$(DEPS_DIR)/rapidjson/include"; \
	cp "$$tmp/discord-rpc/LICENSE" "$(DEPS_DIR)/discord-rpc/LICENSE"; \
	cp "$$tmp/discord-rpc/include/discord_register.h" "$(DEPS_DIR)/discord-rpc/include/discord_register.h"; \
	cp "$$tmp/discord-rpc/include/discord_rpc.h" "$(DEPS_DIR)/discord-rpc/include/discord_rpc.h"; \
	for file in backoff.h connection.h connection_win.cpp discord_register_win.cpp discord_rpc.cpp msg_queue.h rpc_connection.cpp rpc_connection.h serialization.cpp serialization.h; do \
		cp "$$tmp/discord-rpc/src/$$file" "$(DEPS_DIR)/discord-rpc/src/$$file"; \
	done; \
	cp "$$tmp/rapidjson/license.txt" "$(DEPS_DIR)/rapidjson/LICENSE"; \
	cp -R "$$tmp/rapidjson/include/rapidjson" "$(DEPS_DIR)/rapidjson/include/rapidjson"; \
	printf '%s\n%s\n' \
		"discord-rpc $(DISCORD_RPC_REF) $(DISCORD_RPC_URL)" \
		"rapidjson $(RAPIDJSON_REF) $(RAPIDJSON_URL)" > "$(DEPS_LOCK)"; \
	date -u +"%Y-%m-%dT%H:%M:%SZ" > "$(DEPS_STAMP)"

PROJECT_INCLUDES := -Iinclude -Iinproc_sidecar

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/discord_game_sdk.dll: jsbproxy.cpp inproc_sidecar/jsb_inproc_sidecar.cpp inproc_sidecar/jsb_inproc_sidecar.h include/jsb_rpc_ipc.h include/discord_game_sdk.h discord_game_sdk.def $(DEPS_STAMP) | $(BUILD_DIR)
	$(CXX) -shared -Wl,--exclude-all-symbols $(COMMON_CXXFLAGS) $(PROJECT_INCLUDES) $(SIDECAR_INCLUDES) -o $@ jsbproxy.cpp inproc_sidecar/jsb_inproc_sidecar.cpp $(DISCORD_RPC_SRCS) discord_game_sdk.def -lpsapi

deploy: all
	@if [ -z "$(GAME_PLUGIN_DIR)" ]; then \
		echo "Set GAME_PLUGIN_DIR to the game's JSB_Data/Plugins/x86_64 directory."; \
		exit 2; \
	fi
	cp $(BUILD_DIR)/discord_game_sdk.dll "$(GAME_PLUGIN_DIR)/discord_game_sdk.dll"
	cp jsbproxy.il2cpp-map.json "$(GAME_PLUGIN_DIR)/jsbproxy.il2cpp-map.json"
	rm -f "$(GAME_PLUGIN_DIR)/jsb_rpc_sidecar.exe"
	find "$(GAME_PLUGIN_DIR)" -maxdepth 1 \( -name 'discord_game_sdk.proxy.log*' -o -name 'jsb_rpc_sidecar.log' -o -name 'discord_game_sdk.dll.bak-*' \) -delete

clean:
	rm -rf $(BUILD_DIR)

clean-deps:
	rm -rf "$(DEPS_DIR)"
