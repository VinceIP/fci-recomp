# fci-recomp

A native Windows port of **Far Cry Instincts** (2005, original Xbox) and **Far Cry Instincts: Evolution** (2006, original Xbox), built by statically recompiling the code from a disc image. Code is translated to C ahead of time and compiled into a Windows program, which runs alongside a reimplementation of the Xbox kernel, Direct3D and audio.

Note: this repository contains no original copyrighted game code, data, assets, or executables. An original game disc is required for the recompilation to run.

DISCORD: https://discord.gg/UhRnapmH2j

### AI Use Disclosure

This project was made using extensive AI assistance and LLM-related tools. A human with a programming background is in the loop throughout development, and I review as much code and documentation as I can.

## Status

**Version 0.4.0** - Current stable release, supports Windows and Steam Deck via Proton. Far Cry Instincts and Far Cry Instincts Evolution are fully playable in single player campaign modes with working map editors, online multiplayer with built-in server browser, offline LAN multiplayer, and split screen multiplayer modes. Both titles are running on a D3D12 renderer with various visual enhancements.

## Features

- 2 recomps in 1; both Far Cry Instincts and its follow-up sequel Far Cry Instincts: Evolution.
- Single player story mode for both games as they were on the original Xbox.
- Online and LAN multiplayer for both games through a server browser in the Multiplayer menu.
- Map editors for both games as they were on the original Xbox. Building them is optional and can be skipped if you aren't interested in making maps. Enhancements to the map editors are planned!
- Import and play on user maps from Far Cry Instincts Predator.
- Quick save (F5) and quick load (F9) in Story Mode.
- Mouse and keyboard support. The mouse manipulates the game camera directly, rather than simply driving a digital analog stick. Keybinds can be changed in fci.ini or the launcher.
- Modern visual enhancements via a modified version of [Xbox XBE Recomp](https://github.com/TGP482/Xbox-XBERecomp) tailored for Far Cry Instincts and Evolution. Anisotropic filtering, anti-aliasing, screen-space ambient occlusion, scalable internal rendering resolution, soft shadows, scalable sun shadow resolution, increased draw distances, adjustable field of view, widescreen and ultrawide, custom water shaders, experimental volumetric fog, and more.
- Mod support: dump and replace textures to make custom texture packs. Support for more kinds of mods is coming soon.

## New in 0.4.0

### Instincts maps in Evolution

Far Cry Instincts launched with 15 multiplayer maps that were omitted from Far Cry Instincts Evolution. As of 0.4.0, Evolution includes these maps by default, as long as you have an Instincts build alongside Evolution. If your Instincts build is somewhere else, set `instincts-maps` in Evolution's `fci.ini` to its folder.

All players in a lobby must have both games built to play Instincts maps in Evolution. Expect errors or crashes otherwise.

### Importing Predator maps

Evolution's map editor now has the same object limits as Far Cry Instincts Predator (Xbox 360), meaning user maps made in Predator can be imported and played in fci-recomp's Evolution build. Over 3600 user-made Predator maps are archived and available for download here: https://archive.org/details/FCIPMaps

1. Put the map files (`.zip` downloads, or the Xbox 360 save packages themselves) in the `PredatorMaps` folder next to `FarCryEvolution.exe`. If it's not there already, create it.
2. Start Evolution (the game or the map editor). Maps placed in the `PredatorMaps` folder will be automatically converted to a format that the Evolution recomp can read. The process is quick, but your game may stall for a second if a large number of maps are present.
3. The new maps should appear in your Multiplayer map selection menu under the "User Maps" tab.

Each map is converted only once. `predator-imports.txt` in your save folder lists what was imported. If you want to store your Predator map imports elsewhere, set `predator-drop-folder` in Evolution's `fci.ini`.

### Visual enhancements

- 0.4.0 adds new water shaders and wave animations. To try the new, experimental water modes, set `gfx-water` in the launcher, your fci.ini, or in the in-game graphics menu. "Enhanced" is the original Xbox water with a second layer of waves, calmer far reflections and a sun glint. "Modern" is an all-new water shader with depth-based color hues, generated waves, foamy shores and water caustics. "Predator" mimics the water found in Far Cry Instincts Predator, which some may like better, but requires your own Predator game disc. In the launcher's Settings, the Browse button beside Predator disc copy takes your Predator disc image (or a folder of its files) and copies the files it needs into a `predator-disc` folder beside the games. Alternatively, set `predator-disc` to a folder holding the disc's `common.fat` and `common.dat`.
- Texture packs can now be used by placing files in `mods\<pack name>\textures\` next to the game. Move a pack out of this folder to disable it. `texture-dump = 1` saves the game's original textures to `mods\dump\` as you play. Textures are matched by a name made from each texture's own pixels, not by file name. To replace one, such as a plant: turn on `texture-dump`, play until it is on screen, find its file in `mods\dump\` (a .dds and a .png, named with 16 letters and digits), edit it, and save it under the same name in `mods\<pack name>\textures\`. It can be larger than the original.

## Roadmap

See our `#roadmap` on the [Discord channel!](https://discord.gg/MupYxBrrQT)

## Requirements

- Windows 10 or 11 64-bit, and a GPU that supports Direct3D 12
- About 10 GB of free space
- Nothing else to install, as of 0.2.4 - the release includes the compiler and the other build tools
- A dump of at least one of the following game discs, as an ISO or extracted files:
  - Far Cry Instincts (original Xbox, title ID `55530008`, version 1)
  - Far Cry Instincts: Evolution (original Xbox, title ID `55530060`, version 3)

## Setup

### With the launcher

1. Download the zip of the latest release and extract it.
2. Start `FCI Launcher.exe`. Windows may warn that it's from an unknown publisher, since the launcher isn't signed. Click "More info", then "Run anyway".
3. Choose your disc image (or drop it on the window), then Build. Tick the map editor box to build it too.
4. Launch your game.

### With BuildGame.cmd

1. Download the zip of the latest release and extract it.
2. Drag your disc image (or the folder with the disc's files) onto `BuildGame.cmd`.
3. Wait for it to finish: expect 5-20 minutes depending on your hardware. Nothing is downloaded or installed. Consider raising an issue if you have any errors during the recompilation/build process.
4. (Optional) Drag your disc image onto `BuildEditor.cmd` to recompile and build the game's map editor if you intend to make maps, which you should, because it's pretty cool.
5. Start `FarCryInstincts\FarCryInstincts.exe`, or `FarCryEvolution\FarCryEvolution.exe`.
6. Repeat the above steps for each title.

Save data and log files are stored in `%APPDATA%\fci-recomp` by default. This directory can be changed by modifying `fci.ini`. Note that there are separate .ini files for each title. If a damaged profile is repaired at startup, the save it set aside is kept in `save-backups` there. The `build` folder contains an object cache meant to keep future updates faster in some cases. It can be deleted safely, but keep it to speed up future updates.

Developers can run the same steps via Python: `python fci-recomp.py setup <disc>` (`--help` lists the options).

A git checkout doesn't include the compiler and toolkit; the first build downloads them once (`python -B tools/toolchain.py fetch` does it ahead of time).

## Steam Deck (experimental)

Both Instincts and Evolution run on the Steam Deck via Proton, but this is experimental. Expect some issues here and there. The FCI Launcher is not supported yet on Steam Deck, nor is building the game in Linux.

1. Build the game (and the map editor, if you want it) on a Windows PC as above.
2. Copy the whole game folder (`FarCryInstincts` or `FarCryEvolution`, with its `game` folder inside) to the Deck.
3. In Desktop Mode, add `FarCryInstincts.exe` or `FarCryEvolution.exe` to Steam as a non-Steam game.
4. In the game's Properties > Compatibility, force Proton 10, Proton stable, or newer.
5. Launch it from Steam.

## Configuration

Adjust game settings under the `Settings` tab in `FCI Launcher`, or in-game under the Options menus. Keybinds must be set up in the launcher or .ini file exclusively, for the moment.

Alternatively - directories, display, graphics, keybinds, and other settings are configured by editing `fci.ini`, found next to the game executable. For more information on what each setting does, read the comments included in the ini. To change a setting, you must remove the preceding semicolon `;` from a line and change values to your desired settings. Save and relaunch the game.

## Known issues

- Crashes may rarely occur during single player mode or elsewhere. Please report any crash and include your crash log to help improve the project.
- Occasional freezes on Steam Deck/Linux under Proton, requiring a force quit.
- Frame rates above 30 are experimental (see `display-frame-rate` in fci.ini). AI and physics may break or cause a game softlock, unless the engine update cap setting is enabled. Multiplayer always runs with the cap. Gameplay may feel a little less "smooth" with the cap enabled.
- Minor visual glitches or performance dips in some areas.
- At a wide field of view, the screen edges can show stale image strips indoors.
- Volumetric fog is a work-in-progress, and may cause crashes or other glitches. Its effects may be more subtle in some levels or maps than others. Try it out and see if you like it. You can toggle it on/off (until the effect is finalized) with F8.
- The Evolution map editor can crash after the Live screens when starting a new map from one of the shipped levels.
- Some users may get an occasional dirty disc error when playing on user-made maps.
- Visual enhancements for water are currently broken on Steam Deck/Proton. Stick to Original for now until a future update fixes this.

Logs of crashed sessions are kept in `%APPDATA%\fci-recomp\logs`. Consider raising an issue and attaching a crash log if your game crashes, or report any other technical issues.

## Legal

This is an unofficial fan project, not affiliated with or endorsed by Ubisoft, Crytek or Microsoft. Far Cry is a trademark of Ubisoft Entertainment; Xbox is a trademark of Microsoft. All trademarks belong to their owners.

The repository contains no code, data or assets from the game, and no Microsoft software. You need a legally obtained copy of the original game. Requests for game copies, or links to them, will be removed.

## License

This project's code is released under the MIT license (LICENSE). Third-party components keep their own licenses: see THIRD_PARTY.md. That includes Xbox XBE Recomp (MIT), xboxrecomp (MIT, with LGPL-2.1 parts from [xemu](https://xemu.app)), and our patches to those LGPL files, which are LGPL-2.1 as well.

## Thanks

[sp00nz](https://github.com/sp00nznet) for xboxrecomp, [TGP482](https://github.com/TGP482) for Xbox XBE Recomp, and the [xemu](https://xemu.app) developers, whose hardware research this builds on.
