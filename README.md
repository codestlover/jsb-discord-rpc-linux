# JS&B Discord RPC Bridge

> Restores Discord Rich Presence for **Just Shapes & Beats** running under Proton / Wine on Linux — so it behaves exactly like the native Windows build.

![Platform](https://img.shields.io/badge/platform-Linux%20%2B%20Proton-1793D1)
![Architecture](https://img.shields.io/badge/arch-x86__64-555555)
![License](https://img.shields.io/badge/license-MIT-success)
![JS&B Steam build](https://img.shields.io/badge/JS%26B%20Steam%20build-20286503-5865F2)

| | |
|---|---|
| **Release** | `20260430` |
| **Supported game build** | Just Shapes & Beats Steam build `20286503` (AppID `531510`) |
| **Platform** | Linux + Proton / Wine |
| **Architecture** | x86_64 |
| **Artifact type** | source code (the DLL is built locally) |

---

## Contents

- [Why this bridge exists](#why-this-bridge-exists)
- [Build](#build)
- [Install](#install)
- [Uninstall](#uninstall)
- [What's in this release](#whats-in-this-release)
- [Compatibility](#compatibility)
- [Changelog](#changelog)
- [License](#license)

---

## Why this bridge exists

This package targets **only the Proton version** of Just Shapes & Beats — the game's Windows build run through Proton / Wine on Linux. Just Shapes & Beats *does* have a native Linux build, but this bridge does not target it: the bridge is a Windows `discord_game_sdk.dll` proxy, so it only applies to the Windows build. On the native Linux build this approach isn't possible — and isn't needed either, since running the Windows build through Proton is the practical route for Linux players who want working Discord Rich Presence.

In the Proton / Wine environment, the game's stock Discord Game SDK cannot reach the host's Discord client correctly: Rich Presence either never appears or behaves incorrectly.

The goal of the bridge is to **restore Discord Rich Presence to behave exactly as Windows players see it**, but when the game is launched from Linux through Proton. It is neither needed nor intended for a native Windows launch.

Technically, it is a proxy DLL that replaces the game's `discord_game_sdk.dll`, keeps access to the original library through `discord_game_sdk.real.dll`, extracts game state via IL2CPP and the Discord SDK, and then publishes the correct Discord status through an in-process RPC transport inside the game process. No external sidecar process is used.

### What Discord should show after install

- `Main Menu` on game launch and after leaving any mode.
- `Playlist` with the current track name.
- `Challenge`, including `Local Challenge`.
- `Story Mode` and `Party Mode`.
- Hero mini icon — only in challenge-related states.
- An activity timer that does not reset when the status changes.

> [!NOTE]
> The release build deliberately produces no runtime logs (`discord_game_sdk.proxy.log`, `jsb_rpc_sidecar.log`, and similar).

---

## Build

**Requirements**

- Linux.
- `make`, `curl`, `tar`, and a MinGW-w64 GCC toolchain that provides `x86_64-w64-mingw32-g++`.
- Internet access on the first build — to download the pinned versions of `discord-rpc` and `RapidJSON` into the local `source/third_party/` folder.

**Install the build tools** — pick the command for your distribution:

**Debian / Ubuntu / Linux Mint / Pop!_OS**

```sh
sudo apt install make curl tar mingw-w64
```

**Fedora**

```sh
sudo dnf install make curl tar mingw64-gcc-c++
```

**RHEL / CentOS / Rocky / AlmaLinux** — the MinGW packages come from EPEL:

```sh
sudo dnf install epel-release
sudo dnf install make curl tar mingw64-gcc-c++
```

**Arch / Manjaro / EndeavourOS**

```sh
sudo pacman -S make curl tar mingw-w64-gcc
```

**Alpine** — the `community` repository must be enabled:

```sh
sudo apk add make curl tar mingw-w64-gcc
```

> [!NOTE]
> On any other distribution, install `make`, `curl`, `tar`, and your distribution's MinGW-w64 GCC package — whichever one provides the `x86_64-w64-mingw32-g++` command. Confirm it works with `x86_64-w64-mingw32-g++ --version`.

**Build**

```sh
cd source
make clean
make all
```

After a successful build, `discord_game_sdk.dll` appears in `source/build/`. `make clean` removes the entire `build/` folder.

---

## Install

### Via `make deploy` (recommended)

Close Just Shapes & Beats, then from `source/`:

```sh
make deploy GAME_PLUGIN_DIR="<SteamLibrary>/steamapps/common/Just Shapes & Beats/JSB_Data/Plugins/x86_64"
```

`make deploy` builds the proxy DLL (if it is not built yet), copies it together with `jsbproxy.il2cpp-map.json` into the game folder, and removes leftovers of old test builds (`jsb_rpc_sidecar.exe`, `discord_game_sdk.proxy.log*`, `jsb_rpc_sidecar.log`, and similar).

> [!IMPORTANT]
> If the game folder does not yet contain `discord_game_sdk.real.dll`, rename the original `discord_game_sdk.dll` to `discord_game_sdk.real.dll` before the first deploy. This preserves the game's stock Discord SDK as the bridge's fallback.

Then launch the game through Steam.

### Manually

After `make all`:

1. Close Just Shapes & Beats.
2. Open the game's plugin folder:

   ```text
   <SteamLibrary>/steamapps/common/Just Shapes & Beats/JSB_Data/Plugins/x86_64
   ```

3. If `discord_game_sdk.real.dll` is not there yet, rename the current `discord_game_sdk.dll` to `discord_game_sdk.real.dll`.
4. Copy into the same folder:

   ```text
   source/build/discord_game_sdk.dll
   source/jsbproxy.il2cpp-map.json
   ```

5. Launch the game through Steam.

---

## Uninstall

1. Close the game.
2. In `JSB_Data/Plugins/x86_64`, delete:

   ```text
   discord_game_sdk.dll
   jsbproxy.il2cpp-map.json
   ```

3. Rename `discord_game_sdk.real.dll` back to `discord_game_sdk.dll`.

The game then returns to its stock Discord SDK behavior.

---

## What's in this release

```text
jsb-proxy/
├── README.md                      — this file
├── CHANGELOG.md                   — what's in this release
├── LICENSE                        — project license (MIT)
├── THIRD_PARTY_NOTICES.md         — licenses of libraries linked into the DLL
└── source/
    ├── Makefile                   — build + `make deploy` into the game folder
    ├── jsbproxy.cpp               — Discord Game SDK proxy + IL2CPP hooks
    ├── jsbproxy.il2cpp-map.json   — IL2CPP map for Steam build 20286503
    ├── discord_game_sdk.def       — export whitelist for the proxy DLL
    ├── include/
    │   ├── discord_game_sdk.h     — public Discord Game SDK header
    │   └── jsb_rpc_ipc.h          — internal in-process RPC interface
    └── inproc_sidecar/
        ├── jsb_inproc_sidecar.cpp — in-process Discord RPC transport
        └── jsb_inproc_sidecar.h
```

`source/build/` and `source/third_party/` are created during the build and are **not** part of the release: `build/` holds the compiled DLL (`make clean` removes it), and `third_party/` holds the pinned build-time dependencies downloaded by fixed commit hash.

---

## Compatibility

This release is locked to a specific Steam build of Just Shapes & Beats:

- Steam AppID: `531510`
- Steam build ID: `20286503`

> [!WARNING]
> The same information is recorded in `source/jsbproxy.il2cpp-map.json` and is verified against the SHA-256 of the game's `GameAssembly.dll` and `global-metadata.dat`. If Steam updates the game and those hashes change, the current map will not be applied — this is a deliberate guard against patching wrong IL2CPP addresses into a new game version. A new bridge/map release is required for a new Steam build.

---

## Changelog

See [`CHANGELOG.md`](CHANGELOG.md).

---

## License

The bridge code is distributed under the MIT License — see [`LICENSE`](LICENSE).

When built, `discord_game_sdk.dll` statically links `discord-rpc` and `RapidJSON`, both under MIT. The full texts of their upstream licenses are reproduced in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

> [!NOTE]
> This project is not affiliated with Discord Inc., Steam, Berzerk Studio, or the authors of Just Shapes & Beats. All mentioned names belong to their respective owners.
