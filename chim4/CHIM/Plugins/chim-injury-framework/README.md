# CHIM Injury Framework for CHIM (server half)

The server half of CHIM Injury Framework for **CHIM** (CHIM 4.0.0 Beta and newer, plugin API 1.0). Its game half is the
CHIM build of `CHIMInjury.dll` in [`../../../SkyrimPlugin`](../../../SkyrimPlugin) (see [`chim4/README.md`](../../../README.md)).
The CHIM (Legacy) version in the repository root is unchanged.

## What it does

| CHIM (Legacy) | CHIM (this folder) |
|---|---|
| `plugins.chim_injury_settings` (settings, last report, command queue) | Settings in `plugin.json` (Server Plugins and the in-game Plugins window). Last report in the plugin's global store; counters, reaction times and page command ids in the table `counter` (`migrations/0002_create_counter.sql`), changed atomically. |
| `plugins.chim_injury_log` | Table `log` in the schema `plugin_chim_injury_framework` (`migrations/0001_create_log.sql`) |
| `index.php` plugin page | **Injuries** page (`web/index.php`): status, wounds, commands, diagnostic file, log |
| `context_pre.php` + `chimRegisterPromptInjection` (`character_bottom`, `prompt_bottom`) | Prompt sections `injuries_self` (after `character`) and `injuries_nearby` (after `nearby_actors`) |
| `info_injury` events through `AIAgentFunctions.logMessage` + `prerequest.php` | Event type `plugin.chim-injury-framework.wound` (role `wounded`), sent with `CHIM_API` `sendContextEvent` |
| `[chim_injury react=...]` instruction + `api/decide.php` | Turns the game asks for with `CHIM_API` `requestTurn` on the same event type, answered in `plugin.turn.requested` (chance, cooldown, gap, word limit, instruction texts) |
| `GET api/config.php` (settings) | `CHIM_API` `pluginSetting*()` with the same keys, and the `SettingsChanged` push |
| `GET api/config.php` (`cmd=` lines) | Mod event `CHIM_Plugin_chim_injury_framework_command` with `{"id", "action", "actor", "key"}` |
| `POST api/status.php` | `POST /api/v1/plugin/chim-injury-framework/status` through `CHIM_API` `callRoute` (game only), same JSON |

`GET /api/v1/plugin/chim-injury-framework/wounds` returns the last wound report.

## Game plugin contract

`CHIMInjury.ini` defaults, the textures and the optional `CHIMInjury_Animations.esp` are the same as for CHIM (Legacy);
the textures are packed from the repository's `Textures/` folder, not copied here. The CHIM build of `CHIMInjury.dll`
(`chim4/SkyrimPlugin`) takes the `ChimApiV1` table from SKSE sender `"CHIM"` and opens no HTTP connection of its own:

| Job | CHIM call |
|---|---|
| Read settings | `pluginSettingBool/Int/Float("chim-injury-framework", key, default)` for every key of `Injuries::GAME_KEYS`, with the `CHIMInjury.ini` values as defaults. `notify_min_severity`, `log_min_severity` and `anim_min_severity` are enums `"1"` to `"3"`, read with `pluginSetting()` as text. Read again on the `MOD_EVENT` `SettingsChanged` and with every status report. |
| Wound event | `sendContextEventById("plugin.chim-injury-framework.wound", {actor}, {"wounded"}, {"text": "<sentence>", "event": "new", "severity": 2})`. `event` is `new`, `worse`, `treated` or `rested`. Only while the plugin is enabled in CHIM. |
| Spoken reaction | `requestTurnById(npc, "plugin.chim-injury-framework.wound", {"kind": "combat", "details": "<details>", "combat": true}, inCombat, callback)`. `kind` is `combat`, `after_fight` or `heal`. The server decides chance and cooldown. On result 0 with the server's reason (`min_gap`, `cooldown`, `chance`, `disabled`, ...) or on -1 the next follower is not asked; on another skip (`busy`, `no_speaker`, ...) the next of up to 3 followers is. |
| Status report | `callRoute("chim-injury-framework", "POST", "status", "", <status.php JSON>, callback)` every 15 s, or 2 s after the wounds changed, one at a time, at most 60 KiB (fewer `log_lines`; without `state` if the wounds alone are too large). `plugin` is `"chim-injury-framework"`. |
| Page commands | `addPushListener("chim-injury-framework", ...)`: `MOD_EVENT` with name `command` (the Papyrus mod event `CHIM_Plugin_chim_injury_framework_command`). Its json is `{"str_arg": "<command>", "num_arg": <id>}`, and `<command>` is the JSON text `{"id", "action", "actor", "key"}`, the fields of a `cmd=` line. Each id runs once, only while a save is loaded. |

## Differences from CHIM (Legacy)

- Page commands go to the game at once while a save is loaded. With no game connected the page says so;
  nothing waits in a queue.
- A loaded save drops the mirrored wound report, so no wounds from another save show in prompts. The game
  plugin reports the loaded save's wounds on its next status report.
- Reaction word limits go up to 60 words, the longest short line CHIM writes. 0 uses 60.
- Settings and defaults are on Server Plugins and in the in-game Plugins window, not on the page.

## Version

`plugin.json` `version` follows the release number. Bump it together with the files listed in `AGENTS.md` and the
chim4 build files (`chim4/SkyrimPlugin/CMakeLists.txt`, `vcpkg.json`, `kPluginVersion` in `src/main.cpp`).
`scripts/build_packages.py --chim-dll` refuses to pack when they differ; `--check-only` does not check them yet.
