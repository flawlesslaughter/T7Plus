# T7Plus source code

The source code of T7Plus Beta v3.0, a mod for Tekken 7 on Steam: practice overhaul, netcode and latency improvements, instant online rematch and more.

**Just want to play? [Download T7Plus here](https://github.com/flawlesslaughter/T7Plus)**, and see the [guide](https://flawlesslaughter.github.io/T7Plus/) for what everything does.

## How it works

`T7PlusLauncher.exe` starts Tekken 7 and loads `t7plus.dll` into it. The dll changes what the game does while it runs, by hooking some of its functions. None of the game's own files are changed.

Online, T7Plus first asks the other player's game if it has T7Plus too. If there's no answer, the match plays like normal Tekken 7.

## Where to find things

Start with `src/dllmain.cpp`. Every feature has its own file, with a short explanation at the top.

| File | What it does |
|---|---|
| `dllmain.cpp` | Starts everything |
| `t7plus_common.cpp` | Settings, log, input delay, rollback, resetting the stage |
| **Practice** | |
| `savestate.cpp` | Save and load states |
| `wall_reset.cpp` | Restarts at the wall, swap sides, Guard All and Counter Hit toggles, bottom button bar |
| `punish_core.cpp` | Punish: recordings and slots |
| `punish_game.cpp` | Punish: controls the practice dummy |
| `punish_menu.cpp` | Our rows and pages in the practice menu |
| `practice_binds.cpp` | Practice Mode Binds |
| `save_prompt.cpp` | "Save State?" box |
| **Online** | |
| `steam_p2p.cpp` | Talks to the other player's T7Plus |
| `online_rematch.cpp` | Instant rematch and the rematch menus |
| `lobby_controls.cpp` | Controller Setup in the lobby |
| **Menus** | |
| `boot_and_menu.cpp` | Fast startup, main menu, loading screens |
| `customize_unlock.cpp` | Unlock Customization |
| **Programs** | |
| `launcher.cpp` | `T7PlusLauncher.exe` |
| `updater.cpp`, `updater_ui.cpp` | `T7PlusUpdater.exe` |

## Building

You need Windows, Visual Studio 2022 with "Desktop development with C++", and CMake.

```
cmake -S . -B build
cmake --build build --config Release
```

The files end up in `build\Release`. Put them in your Tekken 7 folder, next to `TEKKEN 7.exe`.

A launcher you build yourself never looks for updates, so your build isn't replaced by a release.

## Good to know when reading the code

- Numbers like `0x0026281B` are places inside the game's exe. They only fit the current Steam version (TimeDateStamp `0x63EB1C19`).
- Names starting with `RVA_` are those places, names starting with `Hook_` are our versions of the game's functions.
- There's no Tekken 7 source code or game data in here. How the game works was figured out by looking at it while it runs.

## License

Copyright (C) 2026-2027 flawlesslaughter. T7Plus is free software under the [GNU General Public License v3.0](LICENSE).

You can use, change and share this code. If you share your own version, you have to share its source code under the same license and keep the credit. It comes without any warranty.

## Used in this project

- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu, for hooking functions
- [miniz](https://github.com/richgel999/miniz), for the updater's zip files

They have their own licenses, see the `licenses` folder.

This is an AI assisted project. T7Plus is a fan project and isn't connected to Bandai Namco.
