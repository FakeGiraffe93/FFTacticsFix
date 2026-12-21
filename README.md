# FFTacticsFix
A plugin that aims to provide additional options and fix issues with Final Fantasy Tactics: The Ivalice Chronicles on PC.

## Features
- [x] Remove grain filter
- [x] Play animated cutscene videos in place of the in-game cutscenes
- [x] Increased rendering resolution
- [x] Ultrawide support, including game version 1.5 (21:9, 32:9 and others)
- [x] HUD at the edges of an ultrawide screen, in battle and on the world map
- [x] Change the resolution without restarting the game
- [ ] Increase framerate
      
## Installation
1. [Download](https://github.com/cipherxof/FFTacticsFix/releases) the original release and extract the zip to the root of your game directory.
2. Release 0.1.1 and older don't have the ultrawide fix for game version 1.5. To get it, [build this fork](#building) and replace `scripts/FFTacticsFix.asi` in your game directory with your build.
 
<img width="905" height="352" alt="image" src="https://github.com/user-attachments/assets/6b576ce9-44c6-4a45-821a-d6674286312d" />

## Configuration

scripts/FFTacticsFix.ini

```ini
[Settings]
RenderScale = 4 # 4 is the default. 10 is 4k
PreferMovies = 1 # Play movies instead of cutscenes
DisableFilter = 1 # Disable the grain filter
HudAtEdges = 1 # Move the HUD in battle and on the world map to the edges of an ultrawide screen. 0 keeps it within 16:9
```

The file is created with the default settings the first time you start the game. If yours is from an older version, add `HudAtEdges` yourself to change it. It is on by default.

## Ultrawide

Use borderless windowed mode with your ultrawide resolution. You can change the resolution while the game is running.

Some things still stay within 16:9:
- The title screen and full screen menus, such as the unit list
- The "Enemy encountered!" banner

If you change the resolution on the world map, there can be black next to the map until you move the cursor.

## Building

You need Visual Studio 2022 with the C++ desktop tools. Run this in a Developer Command Prompt:

```bat
git clone --recursive https://github.com/FakeGiraffe93/FFTacticsFix.git
cd FFTacticsFix
msbuild FFTacticsFix.sln /p:Configuration=Release /p:Platform=x64
```

The plugin is then in `x64/Release/FFTacticsFix.asi`.

## Steam Deck / Linux

Use the following launch options

```bash
 `WINEDLLOVERRIDES="wininet,winhttp=n,b" %command%` 
 ```
 
## Before/After (Filter Removed/Increased Resolution/Ultrawide)

![ultrawide](https://github.com/user-attachments/assets/4ff92e18-cf6e-4ef3-84ad-164fa4f05638)

