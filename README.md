<div align="center">
  <img src="res/moon.png" width="76" alt="slsteam-moon">
  <h1>slsteam-moon</h1>
  <p>
    <a href="https://github.com/swwayps/slsteam-moon/releases/latest"><img src="https://img.shields.io/github/v/release/swwayps/slsteam-moon?style=flat-square&amp;label=version&amp;color=2563eb" alt="version"></a>
    <a href="https://github.com/swwayps/slsteam-moon/releases/latest"><img src="https://img.shields.io/badge/platform-Linux%20(x86__64)-2ECF5F?style=flat-square&amp;logo=linux&amp;logoColor=white" alt="platform"></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/license-AGPL--3.0-64748b?style=flat-square" alt="license"></a>
  </p>
</div>

A fork of [SLSsteam](https://github.com/AceSLS/SLSsteam) focused on native Lua and manifest management for Steam on Linux, with additional protocol handlers and integrated SteamStub support.

For installation, see below. To build from source, see [`docs/BUILDING.md`](docs/BUILDING.md).

## Install

slsteam-moon is designed to work together with [swwayps/luatools-moon](https://github.com/swwayps/luatools-moon). The complete and recommended installation is provided by that project, although slsteam-moon can also be installed manually as a standalone component.

For a standalone installation:

1. Download the latest archive from the [releases page](https://github.com/swwayps/slsteam-moon/releases/latest).
2. Extract the archive and open a terminal inside the extracted directory.
3. Run `./setup.sh install`.

The installer deploys slsteam-moon, creates the Steam wrapper at `~/.local/share/SLSsteam/path/steam`, and configures launch coverage. On every supported distribution, it creates and maintains per-user Steam desktop entries. On mutable systems, it additionally attempts to install a shim for eligible distribution launchers, commonly `/usr/bin/steam` or `/usr/games/steam`; user-local desktop coverage remains available as a fallback. On immutable systems, `/usr` is left untouched and only user-local desktop coverage is used.

After installation, launch Steam normally. A notification stating that slsteam-moon loaded successfully should appear. If it does not, verify that the shortcut used to start Steam resolves to `~/.local/share/SLSsteam/path/steam`.

## Credits

Upstream:

- [AceSLS](https://github.com/AceSLS) and contributors — the hook framework, protobuf plumbing, ownership patches, family-share support, and the broader feature set this branch builds on.

Reference material:

- [SteamDatabase / SteamAppInfo](https://github.com/SteamDatabase/SteamAppInfo) — `appinfo.vdf` v41 format documentation.
- [atom0s / Steamless](https://github.com/atom0s/Steamless) — invoked by the wrapper-integration helper.
- [Midrags / SFF / LumaCore](https://github.com/Midrags/SFF) — Windows reference port for the `LoadPackage` patch logic.
- [OpenSteamTool](https://github.com/OpenSteam001/OpenSteamTool) — some features were ported from or inspired by this project. Full credit to its author.

## Support

Open an issue: https://github.com/swwayps/slsteam-moon/issues
