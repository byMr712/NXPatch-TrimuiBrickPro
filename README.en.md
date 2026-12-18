> **Language:** [Русский](README.md) · English

# NX Redux Patch

![Platform](https://img.shields.io/badge/Platform-TrimUI_Brick_Pro-blue.svg)
![NX Redux](https://img.shields.io/badge/NX_Redux-2.5.1-blue.svg)
![Interface RU](https://img.shields.io/badge/Interface-Russian-blue.svg)
![Interface EN](https://img.shields.io/badge/Interface-English-blue.svg)
![Patch](https://img.shields.io/badge/Patch-1.3-blue.svg)
![License](https://img.shields.io/badge/License-Apache_2.0-blue.svg)

A patch for **NX Redux on the TrimUI Brick Pro** that replaces the boot logo, adds a few menu improvements and comes in two builds: **RU** translates the interface into Russian, **EN** keeps the original English interface. The patch is applied on the fly to the already installed `nextui.elf` / `settings.elf` and can be removed just as easily.

| Patcher menu | Main screen |
| :---: | :---: |
| ![Patcher](images/patch-menu.webp) | ![Main screen](images/main-ui.webp) |

## Two Builds

The release contains two archives with the same features:

| Archive | Interface | Notes |
| :--- | :--- | :--- |
| `NXPatch_v1.3_for_Trimui_Brick_Pro_RU.zip` | Russian | Translates `nextui.elf`, `settings.elf` and `minarch.elf`, Russian tool names, **«Патчер NX Redux»** card. |
| `NXPatch_v1.3_for_Trimui_Brick_Pro_EN.zip` | English | Same features with the original English `nextui.elf`, `settings.elf` and `minarch.elf`; no Russian translation tables, **NX Redux Patcher** card. |

The build language is stored in `Tools/.nxredux/lang`. The updater reads it and downloads only the matching archive (`…_RU.zip` or `…_EN.zip`), so an update never switches the interface language. To switch languages, install the other build's archive over the current one.

## What's new in 1.3

- The constant faint hiss from the speaker at idle is gone. On the Brick Pro the amplifier stayed powered while nothing was playing, exposing the analog noise floor. A small `spkguard` daemon (installed into `.system/bin/` and started from `auto.sh`) mutes the amplifier about 0.7 s after audio stops and unmutes it only while real (non-silent) audio is playing.
- After wake from sleep the amplifier stays muted even though `nextui` reopens its audio stream and keeps feeding digital silence, so the hiss does not return after suspend. The guard reads the mixed buffer of the ALSA `dmix` stream (and falls back to the PCM pointer for direct `hw` playback) to tell real sound from silence. Silent streams and short clicks are handled correctly, and real playback unmutes within a few tens of milliseconds.
- Raising the volume from zero while idle now re-mutes the amplifier immediately (no 0.7 s grace period), so the hiss does not come back. The post-playback grace period remains to avoid clicks between tracks.
- Added reconciliation of the PCM state against the kernel (fallback for missed `inotify` events and queue overflows), so the guard can no longer get stuck thinking audio is still playing.
- When no stream is open, `spkguard` does not poll on a timer; it waits for events (`inotify` on the PCM device and the mute node): zero wakeups, ~110 KB RAM, one thread. While a silent stream stays open, it scans the shared ring buffer at a low rate.
- A user mute (volume 0) is never overridden. Removing the patch restores the original `auto.sh` and deletes the daemon and binary.

## What's new in 1.2

- The release ships two builds: **RU** with the Russian translation and **EN** with the same features and the original English interface. The install, removal and exit screens also follow the build language.
- The patcher checks the firmware version. On anything other than NX Redux 2.5.1
  it shows "This patch does not match this firmware" with **Check for updates**
  and **Cancel** buttons instead of installing.
- On launch the patcher checks for updates silently. When a newer version exists,
  a window with **Download and install** and **Cancel** opens immediately; with no
  update or no internet you just get the menu, with no messages.
- The **Check for updates** menu item does the same on demand. The screen shows
  stages `[===>        ]`; when the download finishes the patch is applied at once.
- The patcher no longer depends on `options.elf`: its own menu draws every dialog,
  and updates are fetched and unpacked with tools already present in NX Redux
  (`wget`, `7zzs`).
- The patcher starts from the **NX Redux Patcher** card in **Tools** (RU build:
  **«Патчер NX Redux»**); there is no Settings row any more.
- The first row of a console list (the recent game with the arrow) no longer
  resumes by default: **A** starts the game from the beginning, **Y** continues,
  just like any other game.
- After quitting a game the list stays on the item you launched it from instead
  of jumping back to the "Continue" row at the top. If the game was launched
  from the "Continue" row, the cursor stays on that row.
- Entering a console normally always puts the cursor on the first row
  ("Continue"); the selection no longer drifts on repeated visits.

## What Does This Patch Do

- Boot logo changed.
- In the **RU** build, the firmware is translated into Russian; the **EN** build keeps the original English interface.
- The on-screen keyboard gets button control for Space (L1) and Confirm (R1); the labels follow the build language.
- Search within a specific console's game list: in a game list press **MENU** and choose **"Search games in console"** (RU build: **«Поиск игр по консоли»**).
- Continue where you left off on each console. The first row in a game list is the game you played last on that console.
- The Tools list scrolls through the top and bottom edges (wrap-around).
- Update checker: in the patcher menu and in the unsupported-firmware dialog.
- Speaker silence at idle: the Brick Pro amplifier is muted while nothing plays and unmuted when audio starts.

## Screenshots

### Main screen and tools

| Main screen | Artwork Manager |
| :---: | :---: |
| ![Main screen](images/main-ui.webp) | ![Artwork Manager](images/tools-artwork.webp) |

| Device Sync | Game menu |
| :---: | :---: |
| ![Device Sync](images/tools-sync.webp) | ![Game menu](images/game-menu-ru.webp) |

The Tools, Consoles and Collections grids wrap: down on the last row goes to the first, up on the first row goes to the last.

### Search within a console

| Keyboard | Results |
| :---: | :---: |
| ![Search keyboard](images/search-keyboard.webp) | ![Search results](images/search-results.webp) |

### Continue row

![Continue row](images/continue-row.webp)

### Updates

| Unsupported firmware | Update stages |
| :---: | :---: |
| ![Update dialog](images/patch-badver.webp) | ![Update stages](images/patch-progress.webp) |

### In-game menu

| Main menu | Options |
| :---: | :---: |
| ![In-game menu](images/in-game-menu.webp) | ![Options](images/in-game-options.webp) |

| Frontend | Shortcuts |
| :---: | :---: |
| ![Frontend](images/in-game-frontend.webp) | ![Shortcuts](images/in-game-shortcuts.webp) |

### Settings

| Settings | Layouts |
| :---: | :---: |
| ![Settings](images/settings-ru.webp) | ![Layouts](images/settings-layouts.webp) |

### Boot logo and patcher

| Boot logo | Patcher menu |
| :---: | :---: |
| ![Boot logo](images/bootlogo.webp) | ![Patcher](images/patch-menu.webp) |

## Compatibility

- Device: **TrimUI Brick Pro**.
- Firmware: **NX Redux 2.5.1**. On any other version the patch refuses to install and offers to check for updates.

## Installation

The release contains two archives: **`NXPatch_v1.3_for_Trimui_Brick_Pro_RU.zip`** with the Russian translation and **`NXPatch_v1.3_for_Trimui_Brick_Pro_EN.zip`** with the same features but the original English interface. The updater downloads the archive matching the installed build, so install and update the one you already use.

1. Extract the folders from the [downloaded archive](https://github.com/byMr712/NXPatch-TrimuiBrickPro/releases) into the **Tools** folder on the card with NX Redux — next to `PortMaster.pak` you get:
   ```
   NX Redux Patch.pak/   the "NX Redux Patcher" card in Tools (RU build: «Патчер NX Redux»)
   .nxredux/             the patcher itself
   ```
   The archive also contains `Инструкция_Manual.txt` with the same note.
2. Insert the card into the console and power it on.
3. Open **Tools → NX Redux Patcher** (RU build: **Патчер NX Redux**), choose **Install patch** and confirm.
4. Wait for "Done" — the console reboots by itself.

The patcher stays in **Tools** as the **NX Redux Patcher** card (RU build: **«Патчер NX Redux»**). There is no Settings row; the card stays after installing and after removing the translation, so the patch can be reinstalled at any time.

> In Simple Mode the Tools tab is hidden — turn Simple Mode off first.
> A firmware update replaces the system files and the patch stops working, but the **NX Redux Patcher** card in **Tools** (RU build: **«Патчер NX Redux»**) and the `Tools/.nxredux` folder stay: start the patcher and install the patch again — the rollback copies are refreshed automatically. Games, saves, settings, collections and `Tools/.nxredux` are not touched by the update; pressing Remove patch after an update is safe — the old backups are never written over the new firmware.
> If the previous Ports-based version is still on the card, its files are cleaned up on the first install — the backups are carried over into the pak.

Safety: the installation stores `nextui.elf.before`, `settings.elf.before` and `minarch.elf.before`; the rollback uses them.

## Updates

On launch the patcher checks the latest release silently. If a newer version
exists, a window with **Download and install** and **Cancel** opens immediately;
with no update or no internet the menu opens with no messages.

The **Check for updates** menu item does the same on demand. The screen shows
stages: `[=>          ]` download, `[===>        ]` verify,
`[======>     ]` unpack, `[=========>  ]` install files,
`[============]` done. When it finishes the patch is applied immediately, without
a separate install dialog. On a firmware other than 2.5.1 the same dialog opens
automatically when you try to install — the patch will not touch mismatched files.

If the patch is already installed, updating it does not remove the Tools card:
it stays in place.

## Removal

1. Open **Tools → NX Redux Patcher** (RU build: **Патчер NX Redux**).
2. Choose **Remove patch**.
3. Reboot.

Everything the patch adds is rolled back: the official `nextui.elf`, `settings.elf` and `minarch.elf`, the original boot logo, the tool names the patch writes (`Tools/map.txt` goes back to your own file or is deleted) and the logo the patch added to the Settings list. The **NX Redux Patcher** card in Tools (RU build: **«Патчер NX Redux»**) stays, so the patch can be installed again from there.

## How It Works (For Developers)

The patch does not rebuild NX Redux; it edits machine code inside the ELF files.

### String relocation

`nxpatch` (AArch64, static) finds the original string in `.rodata` by content, copies the translation into a new RX segment (the "cave") and rewrites every reference:

- `ADRP + ADD` pairs (including chained `ADD`s and non-chained `add Xd, Xbase, #imm`);
- eight-byte pointers in string tables.

The original strings stay in the file, which is why English labels are still visible in `strings`, while in the **RU** build the interface already uses the Russian ones. Patched files are marked with `Mr712RU`; applying the patch twice returns code 2 ("already patched").

### Tool names

The Tools tab names are not compiled into the binary: NX Redux reads them from `Tools/map.txt` on the card. The installer appends rows for the stock paks (`Artwork Manager.pak` → `Менеджер обложек`, etc.), keeping the original file as `map.txt.bak`; removal restores it (or deletes the file if it did not exist). This works on a clean card and on top of your own renames.

### In-game menu (`minarch.elf`)

The MENU overlay is drawn by the shared frontend `minarch.elf` in `.system/bin`, not by NX Redux. The patch translates its strings with the same `nxpatch` (a separate `minarch.tsv`), keeping the original as `minarch.elf.before`; removal restores it.

In the **RU** build, the Frontend, Shaders, Controls and Shortcuts submenus are translated inside; the **EN** build leaves them in English. For strings that double as config keys, a separate `minarch_display.tsv` table swaps only the display pointers (`labels`, shortcut names, `button_labels`); the stored values stay English, so settings and button bindings keep working and a stock build can read the configs after removal. "Core Options" is the exception: only its title is translated, the items and values come from the core. The Controls button names (A Button, A Turbo, ...) also come from the core and stay as reported.

### Relative dates ("Today", "Yesterday")

With LTO, GCC turns `snprintf(dst, 64, "Today")` into a fixed `strlen+1` copy, so a longer Russian string would be cut to "Сег". `nxpatch` finds the five sites (`Today`, `Yesterday`, `Last week`, `Last month`, `Last year`) by signature and replaces the copy with a call to a NUL-terminating helper; the report says `date copies 5`.

### Truncated menu labels

The compiler expands `snprintf(dst, 64, "%s", "literal")` into a fixed-length copy of `strlen(literal)+1` bytes. After replacing the literal with a longer Russian string, the label was cut in the middle of a UTF-8 sequence. `nxpatch` recognizes such copies by their shape (coverage exactly `strlen+1`, the item `id` stored at offset `0x40`) and replaces them with a call to a small helper in the cave that copies up to NUL.

### Grid wrap-around

The grid input handler contains two "stop" branches (up on the first row and down on the last row). Both are redirected to cave stubs that compute the new index and return into the common selection path. The site is found by a ten-instruction signature; on a mismatch the step is skipped.

### Console search and the "Continue" row

Both live in the same cave and are wired in through hooks on the list handler:

- **search** — a game-menu item opens the keyboard; the matches are collected
  into a regular `Directory`. Back from the results returns to the search
  prompt with the previous query; back again returns to the game list.
  Details and addresses: [docs/console_search.md](docs/console_search.md);
- **"Continue"** — the first row of a console list: that console's newest game
  from Recents. A launches it from the beginning; Y continues from the save
  state when there is one. Details, measurements and pitfalls:
  [docs/continue_row.md](docs/continue_row.md).

Screenshots of the keyboard and results are in the [Screenshots](#screenshots) section.

### Patcher menu

`mr712menu` is a small SDL2 application that draws pre-rendered BMP frames. The button layout and hint labels are read from `minuisettings.txt` (`buttonlayout`, `hintlabels`), so the menu follows the system settings instead of assuming an Xbox pad.

### Update checker

`update.sh` fetches `releases/latest` with the `wget` shipped by NX Redux (and its CA bundle), takes the version from the release title ("Релиз 1.3"), compares it with the `version` file in the pack, downloads the zip asset, verifies its sha256 and unpacks it with `7zzs.aarch64` into a staging folder. After installation the release title version is written to `version`, so the title is authoritative. Files are copied after an explicit `rm`, so the running scripts and menu keep working. `options.elf` and `show2.elf` are no longer used.

## Limitations

- Code patches (grid wrap, console search, the "Continue" row) are tied to a specific NX Redux build. After a firmware update, run the patch again: if the signature does not match, that step is skipped without any side effects (the log shows `grid wrap 0`, `console search 0`).
- The translation and the artwork are version independent and apply to any suitable binary.
- The patch does not touch saves, game lists, collections or user settings.
- The update check needs internet access. Without a network the dialog reports an error and the files on the card stay untouched.

## Repository Layout

```
port/    ready-to-use set for the SD card: Tools/NX Redux Patch.pak + Tools/.nxredux
tools/   sources: nxpatch.c, mr712menu.c, translation tables, helper scripts
docs/    technical notes and plans
images/  screenshots used by the READMEs
```

The tools are cross-compiled for `aarch64-linux-musl`; the ready binary `nxpatch` is already inside `port`. `build.bat` produces both archives (`_RU` and `_EN`) in `builds` and copies them to the Downloads folder.

## Credits

The original interface and firmware belong to the [NX Redux](https://github.com/nx-redux/nx-handheld) project. This repository contains none of its binaries and changes nothing on the card without an explicit user command.

## License

The project's own code (nxpatch, mr712menu, scripts, menu artwork) is licensed under **Apache-2.0** — see [LICENSE](LICENSE).

The patch ships no NX Redux code or binaries: it edits the files already on the user's card. NX Redux itself ([nx-redux/nx-handheld](https://github.com/nx-redux/nx-handheld)) is **GPL-3.0**, and the binaries modified on the device stay under that license. The English labels in the translation tables (`*.tsv`, `*_strings.json`) are the program's own menu strings used as keys; the Russian text is written for this project.
