# CHIM Injury Framework for CHIM

This folder is an **optional** version of CHIM Injury Framework for [CHIM](https://github.com/Dwemer-Dynamics/CHIM)
(CHIM 4.0.0 Beta and later, plugin API 1.0). The rest of the repository is the CHIM (Legacy) version
(HerikaServer extension + `SkyrimPlugin/`). Nothing outside `chim4/` changes for it, except the opt-in
`--chim-dll` option of `scripts/build_packages.py`.

It does the same as the CHIM (Legacy) version: wounds on the player and followers, drawn on the body with RaceMenu,
healed by time, magic and rest, saved in CHIM's memory, shown in NPC prompts, spoken reactions, and the Injuries
page with its commands.

## Layout

```text
chim4/
  CHIM/Plugins/chim-injury-framework/   server half: CHIM uploads and installs it on connect
    plugin.json                         settings, event type, page
    src/                                PHP: ChimInjuryFrameworkPlugin (hooks, routes), Injuries (report, policy, log)
    migrations/                         own tables "log" (diagnostics) and "counter" (counters, reaction times)
    web/                                Injuries page: status, wounds, commands, diagnostics
  SkyrimPlugin/                         CHIMInjury.dll for CHIM (CommonLibSSE-NG), talks to CHIM only through CHIM_API
    src/main.cpp                        copy of ../SkyrimPlugin/src/main.cpp with the CHIM transport
    package/SKSE/Plugins/CHIMInjury.ini fallback settings (no [Server] section)
```

`src/main.cpp` is a copy of the CHIM (Legacy) source: wounds, overlays, animations, healing, the co-save records and the
status JSON are the same code. Only the transport differs:

| CHIM (Legacy) | CHIM |
|---|---|
| `AIAgentFunctions.logMessage(text, "info_injury")` with an `[injury ...]` marker | `CHIM_API` `sendContextEventById("plugin.chim-injury-framework.wound")`, actor in role `wounded`, fields `event` and `severity` |
| `GET api/decide.php`, then `requestMessageForEligibleActor(..., "instruction", npc)` | `CHIM_API` `requestTurnById(npc, "plugin.chim-injury-framework.wound", {"kind", "details", "combat"}, inCombat)`; the server's `plugin.turn.requested` filter decides and writes the instruction |
| `GET api/config.php` settings every 15 s | `CHIM_API` `pluginSettingBool/Int/Float` and the `SettingsChanged` push |
| `GET api/config.php` `cmd=` lines | Push listener, mod event `command` |
| `POST api/status.php` | `CHIM_API` `callRoute("chim-injury-framework", "POST", "status")` |
| Server discovery (`CHIMInjury.ini [Server]`, `AIAgent.ini`, `/discover`) and WinHTTP | Not needed: `chim.dll` owns the connection |

The full contract is in [`CHIM/Plugins/chim-injury-framework/README.md`](CHIM/Plugins/chim-injury-framework/README.md#game-plugin-contract).

## Install

No release holds the CHIM build yet: the zips on the Releases page are CHIM (Legacy) only, and their `CHIMInjury.dll`
never reports to CHIM. Until a release ships the CHIM build, install it from this folder:

1. Build the DLL and the mod zip as in [Build](#build). That makes `dist/CHIM-Injury-Framework-CHIM-<version>.zip`
   (`SKSE/Plugins/CHIMInjury.dll`, `CHIMInjury.ini`, the textures and `CHIM/Plugins/chim-injury-framework/`).
2. Install that zip as **one** MO2 or Vortex mod. Do not install the CHIM (Legacy) `CHIM-Injury-Framework.zip` in the
   same profile: both ship `CHIMInjury.dll`.
3. Start the game. CHIM uploads and enables the `chim-injury-framework` plugin on connect.
4. Settings: CHIM menu > **Plugins** in game, or **Server Plugins** > CHIM Injury Framework > **Settings** in the CHIM
   web UI. Status, wounds, commands and the diagnostic file: **Server Plugins** > CHIM Injury Framework > **Open**.

CHIM's **Server Plugins** page reads this repository's releases (`homepage` in `plugin.json`). Until a release ships
the CHIM build, it may offer the latest CHIM (Legacy) release as an update; do not install that one over the CHIM build.

Without CHIM, or while the plugin is not enabled in CHIM, the DLL still tracks, draws and heals wounds with the
`CHIMInjury.ini` settings; nothing reaches CHIM then.

## Build

Windows, Visual Studio 2022, CMake, Ninja, vcpkg with `VCPKG_ROOT` set, and the `SkyrimPlugin/extern/CommonLibSSE-NG`
submodule checked out (`git submodule update --init --recursive`). The CHIM build uses the same pinned
CommonLibSSE-NG v15.4.0 as the CHIM (Legacy) build:

```powershell
cd chim4/SkyrimPlugin
cmake --preset release
cmake --build --preset release
cd ../..
python scripts/build_packages.py --chim-dll chim4/SkyrimPlugin/build/release/CHIMInjury.dll
```

`--chim-dll` adds `dist/CHIM-Injury-Framework-CHIM-<version>.zip` (add `--dll <CHIM (Legacy) CHIMInjury.dll>` to build
the CHIM (Legacy) zip in the same run); without it the script builds exactly what it built before. `CHIM_API.h`
belongs to CHIM (GPL-3.0), so it is not kept here. The configure step downloads a pinned copy
(commit and SHA-256 in `SkyrimPlugin/CMakeLists.txt`). To use the one the CHIM mod ships in `Source/CHIM`, pass
`-DCHIM_API_DIR=<that folder>`.

Check the server half with CHIM's author kit, in the DwemerDistro WSL distro:

```text
php /opt/chim/bin/plugins.php pack <repo>/chim4/CHIM/Plugins/chim-injury-framework
```

`.github/workflows/build.yml` does not build `chim4/` yet.
