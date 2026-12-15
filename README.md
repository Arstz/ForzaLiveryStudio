# Forza Livery Studio

I ~hate~ love this name. A standalone C++ QT editor for Forza vinyl groups and liveries. **Does not** modify the game memory in runtime. We are not responsible for any damage done to your groups/liveries, use at your own discretion. Preferred communication is via [Discord Channel](https://discord.gg/s5B2tExv3k), but you can leave the issue here as well.

## Preview

<p align="center">
  <em>Design vinyl groups in 2D, then inspect the finished livery on the car in a live 3D preview.</em>
</p>

<p align="center">
  <img src="docs/Images/Legacy/LiveryInGame.png" alt="Forza Livery Studio main workspace" width="100%">
</p>

<p align="center">
  <img src="docs/Images/Legacy/LiveryEditing2.png" alt="Forza Livery Studio editor preview" width="49%">
  <img src="docs/Images/Legacy/LiveryEditing1.png" alt="Forza Livery Studio livery preview" width="49%">
</p>

<p align="center">
  <img src="docs/Images/Legacy/GroupEdit.png" alt="Forza Livery Studio design tools" width="49%">
  <img src="docs/Images/Legacy/GroupInGame.png" alt="Forza Livery Studio car preview" width="49%">
</p>

## Features

- Import/export to Forza proprietary binary formats.
- Save/load project to .3so - json-like zlib container.
- Full transformations for shapes and groups.
- Custom groups, reusable in multiple projects.
- Add raster or SVG image overlays as guide layers.
- Direct shape parity with the game engine.
- 3D car preview with live livery projection; auto-loads the matching car model.
- Blazingly fast perfomance thanks to C++.
- Livery migration from and to legacy xb360 titles.

## Usage

Download the latest [release](https://github.com/Arstz/ForzaLiveryStudio/releases/latest), launch `ForzaLiveryStudio.exe`. Read [Basic guide](docs/BASICS.html) for a quick brief, all functions are described in [manual](docs/MANUAL.md).

Configure all the windows as you need them, layout will save automatically. If you want to rename the default shapes, go to `assets/vector/shape_names.json`.

All settings as well as custom groups are stored in your QSettings, in the registry `HKEY_CURRENT_USER\Software\ForzaTools\ForzaLiveryStudio`.

## Building

### Windows

Requirements: Qt6 (including Qt SVG) via vcpkg, C++ compiler, zlib.

Run the build script:
```powershell
.\tools\build.ps1
```

See [developer guide](docs/DEV.md) for detailed instructions.

### Linux (Arch)

Requirements: Qt6, zlib, CMake 3.24+, C++20 compiler.

Install dependencies:

```bash
# Arch (SteamOS)
sudo pacman -S qt6-base qt6-tools qt6-svg zlib cmake gcc ninja

# Ubuntu/Debian
sudo apt install qt6-base-dev qt6-tools-dev qt6-svg-dev zlib1g-dev cmake g++ ninja-build

# Fedora
sudo dnf install qt6-qtbase-devel qt6-qttools-devel qt6-qtsvg-devel zlib-devel cmake gcc-c++ ninja-build
```

Configure and build:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Run:

```bash
chmod +x ./build/ForzaLiveryStudio
./build/ForzaLiveryStudio
```

See [developer guide](docs/DEV.md) for detailed build and development instructions.

## Status

Encoder/decoder should be pretty robust now, PGS, WGS and LIV can be read without errors, at least on everything tested so far. Car models can be loaded with some inconsistencies, but UV unwrap should be correct for almost all.

| Version     | Group          | Livery        | Container     |
|-------------|----------------|---------------|---------------| 
| Horizon 6   | Import/Export  | Import/Export | PGS           |
| Motosport 23| Import/Export  | Import/Export | PGS, WGS      |
| Horizon 5   | Import/Export  | Import/Export | PGS, WGS      |
| Horizon 4   | Import/Export  | Import/Export | PGS, WGS      |
| Motosport 7 | Import/Export  | Import/Export | PGS, WGS      |
| Horizon 3   | Import/Export  | Import/Export | PGS, WGS      |
| Motosport 6 | Import/Export  | Import/Export | PGS           |
| Horizon 2   | Import/Export  | Import/Export | PGS           |
| Motosport 5 | Import/Export  | Import/Export | PGS           |
| Horizon 1   | Import/Export  | Import/Export | LIV/LVG       |
| Motosport 4 | Import/Export  | Import/Export | LIV/LVG       |
| Motosport 3 | Import/Export  | Import/Export | LIV/LVG       |
| Motosport 2 | Import/Export  | Import/Export | LIV/LVG       |


## Documentation

- [**User Manual**](docs/MANUAL.md) - keyboard shortcuts, tools, their options, and recommended pipelines.
- [**Developer Guide**](docs/DEV.md) - build steps, repository layout, code map, and core entry points.
- [**C_group Binary Format**](docs/CGROUP.md) - technical reference for the vinyl group binary payload.
- [**C_livery Binary Format**](docs/CLIVERY.md) - technical reference for the livery binary container and embedded groups.
- [**Header File Format**](docs/HEADER.md) - structure of the Forza Horizon header metadata file.
- [**TODO**](docs/TODO.md) - planned features and improvements.

## Q/A

- Did you use AI? - Yes. Initially all of project base has been built in python by hands, but due to performance limitations we decided to port the project to C++. To speed up porting we used AI.
- When `[FeatureName]`? - Tomorrow.
- Can I get banned for this? - No.
- I want `[FeatureName]`, where to request? - in the discord channel "suggestions"
- Why not Rust? -  https://youtu.be/8ue3PXu3W8Q

## Credits

- [Fr4g3z](https://github.com/Fr4g3z) - cool guy, helped a lot, complained a lot, format reversing.
- Mixbob - lazy bastard, tested ingame, usage feedback.
- Mark from Forza Mods - tested exported liveries/groups ingame for older titles.
- [Zloysvin](https://github.com/Zloysvin) - PR Manager / shape renamer.
- [Pengyss](https://github.com/Pengyss) - non-uniform group tranform algorithm.
- Eaterrius - big money man, provided tokens.
- [Doliman100](https://github.com/Doliman100) - reverse engineering Forza file formats and documentation.
- [D3FEKT](https://github.com/D3FEKT) - material hashes from his amazing project [ForzaTechStudio](https://github.com/D3FEKT/ForzaTechStudio).
- All the people's liveries/groups I used to decode the format.
