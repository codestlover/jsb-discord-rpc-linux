# Changelog

All notable changes to this project are documented in this file.
Versions are date-stamped (`YYYYMMDD`) and track the supported Just Shapes & Beats Steam build.

## [20260430] — Initial release

First public release of the in-process Discord RPC bridge for the Proton version of Just Shapes & Beats. The release ships as **source code** — no binary is included; the DLL is built with `make all`.

### Supported game version

- Steam AppID `531510`, Build ID `20286503`.
- `jsbproxy.il2cpp-map.json` is locked to the SHA-256 of the game's `GameAssembly.dll` and `global-metadata.dat` for that Steam build. If Steam updates the game and those hashes change, the current map will not be applied — a new bridge/map release is required.

### Release contents

- `source/Makefile` — builds the proxy DLL, `make deploy` installs into the game folder, with built-in download of pinned dependencies.
- `source/jsbproxy.cpp` — Discord Game SDK proxy and IL2CPP hooks.
- `source/inproc_sidecar/` — in-process Discord RPC transport (`jsb_inproc_sidecar.cpp` / `.h`).
- `source/include/` — project headers (`discord_game_sdk.h`, `jsb_rpc_ipc.h`).
- `source/discord_game_sdk.def` — export whitelist for the proxy DLL.
- `source/jsbproxy.il2cpp-map.json` — IL2CPP target map for Steam build `20286503`; used both by the built DLL at runtime and by `make deploy`.

### Discord Rich Presence behavior

- Correct statuses: `Main Menu`, `Playlist` (with the current track name), `Story Mode`, `Party Mode`, `Challenge` (including `Local Challenge`).
- Returns to `Main Menu` after leaving any mode.
- Hero mini icon shown only in challenge-related states.
- The activity timer does not reset when the status changes.

### Architecture

- In-process Discord RPC transport: the external `jsb_rpc_sidecar.exe` is not needed and not used.
- Runtime logging is disabled in the release build — `discord_game_sdk.proxy.log`, `jsb_rpc_sidecar.log`, and similar files are not created.
- Proxy DLL exports are controlled by a single whitelist file, `discord_game_sdk.def`. The Makefile passes `-Wl,--exclude-all-symbols` to explicitly forbid auto-export of internal symbols.
- Dependencies (`discord-rpc`, `RapidJSON`) are downloaded by pinned commit hash on the first build into a local `source/third_party/`. They are not committed to the repository or shipped in the release.

### License

The bridge code is distributed under the MIT License (see `LICENSE`). When built, the DLL statically links `discord-rpc` (©2017 Discord, Inc., MIT) and `RapidJSON` (©2015 THL A29 Limited / Milo Yip, MIT) — the full texts of their upstream licenses are reproduced in `THIRD_PARTY_NOTICES.md`.
