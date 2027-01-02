# T7Plus

T7Plus Beta v3.0 release (Tekken 7 - Practice overhaul, Netcode + Latency improvements, Online Instant Rematch + lobby options, rematch with random stage offline).

**[Download here (Beta v3.0)](https://github.com/flawlesslaughter/T7Plus/releases/download/v3.0/T7Plus_Core_v3.0.zip)**

---

### Get the latest builds, test new features early, report bugs and give suggestions.

**[Join the Discord community](https://discord.gg/EBvAEgYqq2)**

[![Join](https://raw.githubusercontent.com/flawlesslaughter/T7Plus/meta/images/discord_join.svg)](https://discord.gg/EBvAEgYqq2)

**[Guide and Overview of T7Plus](https://flawlesslaughter.github.io/T7Plus/)**

What changes have been made and how to use the new practice mode.

**[Try new features and playtest netcode fixes here!](https://github.com/flawlesslaughter/T7Plus-PlayTest)**

### What's new in v3.0
- **Practice Mode:** New T7+ Practice Settings. Change the T7+ binds, choose which prompts are shown, and turn on a Tekken 8 style save state prompt.
  - **Shortcuts you can rebind:** Counter Hit Toggle, Guard All Toggle, Wall Resets, Swap Sides, Last Reset, Save State and Load State.
  - **Punish (Practice mode):** Works after moves with higher pushback, including electric, plus other fixes.
- **Online + Netcode:**
  - One hidden frame of input delay is removed.
  - **One-sided rollback:** Fixed the one-sided rollback the latency change caused.
  - **Online:** Up to 6 rollback frames, adjusted to your connection. Both players need the same version.
  - **Lobby:** Controller Setup in lobby.
  - **Rematch menu:** Return to Lobby now takes the highest priority after a match.
- **Customization:** Unlock all customization items. Paid DLC and a few special items stay locked.
- **Offline:** The same hidden frame of input delay is also removed.

**[See all changes](https://github.com/flawlesslaughter/T7Plus/releases/tag/v3.0)**

### Install
1. Extract the zip into your Tekken 7 folder (next to `TEKKEN 7.exe`):

   ![Tekken 7 install folder](https://raw.githubusercontent.com/flawlesslaughter/T7Plus/meta/images/install_folder.png?v=2)

2. Make sure Steam is running and launch the game with `T7PlusLauncher.exe`:

   ![Launch Tekken 7 Plus](https://raw.githubusercontent.com/flawlesslaughter/T7Plus/meta/images/install_folder_after.png)

3. To update later, close Tekken 7 and run `T7PlusUpdater.exe` (never overwrites your `t7plus.ini` or saves).

Made to work separately from vanilla Tekken 7 — works natively with Tekken 7 mods and does not modify any game files, so you can launch either version anytime.

> **Note:** Updater has not fully been tested yet.

---

### Known Bugs
- **Practice — Savestates:** Loading a savestate after a wall break, floor break, or balcony break may not fully restore the stage.
- **Practice — Repeat Action:** Sometimes doesn't replay a recording until you pause and unpause.
- **Practice — Punish:** Combo counter / health bar may not count properly during combos with Punish enabled.
- **Practice — Wall Reset:** Fast reset doesn't restore a broken balcony; wall alignment on Hammerhead can be slightly off.
- **Online Instant Rematch:** Across repeated rematches on the same stage, floor-break effects and particles can build up over time.

### Upcoming Patches
- Potential netcode improvements
- Faster loading for replays

---

**[Source code](https://github.com/flawlesslaughter/T7Plus/tree/main/source)** (GPL v3)

This is an AI-assisted project.
