<p align="center">
  <img src="docs/Images/FLS_title.png" alt="Forza Livery Studio" width="100%">
</p>

<p align="center">
  <em>The best and only vinyl editor for Forza game series</em>
</p>

Forza Livery Studio (FLS) is a standalone editor for **Forza vinyl groups and car liveries**. It turns hand-drawn curves, images, and SVG artwork into editable Forza shapes. A live 3D preview shows how the design wraps around the car as you work.

FLS is built with C++ and Qt 6. It reads and writes game files without modifying the running game's memory.

[Download the latest release](https://github.com/Arstz/ForzaLiveryStudio/releases/latest) · [Feature showcase](#feature-showcase) · [Game support](#game-support) · [Getting started](#getting-started) · [Discord](https://discord.gg/s5B2tExv3k)

<p align="center">
  <img src="docs/Images/Legacy/LiveryEditing2.png" alt="Editing a car livery in Forza Livery Studio" width="49%">
  <img src="docs/Images/Legacy/LiveryEditing1.png" alt="Previewing the livery on the car in 3D" width="49%">
</p>

## Feature showcase

### Transform

<!-- ![Stretching and skewing a tilted logo to fit a door panel](docs/Images/Transform.gif) -->

Transform moves, rotates, scales, and skews entire vinyl groups as one. With Relative Transform, a tilted logo stretches along its own axes and stays aligned with the door panel.

### Pen

<!-- ![Drawing a curved emblem with a cutout and filling it with Forza shapes](docs/Images/Pen.gif) -->

Pen combines sharp corners, Bézier curves, and cutouts in a single design. The [fill engine](docs/FILL_ENGINES.md) recreates it with Forza shapes while saved paths remain editable.

### Bucket

<!-- ![Tracing a multicolor logo one region at a time and revealing the vinyl groups](docs/Images/Bucket.gif) -->

Bucket turns a logo into editable outlines one color at a time. A live preview shows how the traced region expands or shrinks as the color tolerance changes.

### Lining

<!-- ![Shaping a pinstripe along a wheel arch and adjusting its width](docs/Images/Lining.gif) -->

A single path defines the center of a pinstripe. Lining fits vinyl shapes along the curve, so the stripe can grow wider or narrower without redrawing either edge.

### SVG artwork

![Working with SVG artwork in Forza Livery Studio](docs/Images/gifs/gif_svg.gif)

For supported SVG objects, Bucket reads the original curves directly. FLS also exports vinyl groups and full liveries as SVGs, preserving shape placement and masks for further work in a vector editor.

### Live 3D preview

<!-- ![Moving a stripe across a panel seam in 2D while the 3D car updates](docs/Images/Preview3D.gif) -->

A stripe moves across the fender and door in 3D as it slides over the UV map in 2D. Paint finishes and body kits update live, too.

## Game support

FLS imports and exports **vinyl groups and liveries** across **ALL** Forza titles, including the Xbox 360 games. Cross-game remapping lets older designs use equivalent shapes from the destination game's catalogue.

<p align="center">
  <a href="docs/Images/FH6.png"><img src="docs/Images/Gallery/FH6.png" alt="Livery in Forza Horizon 6" width="48.5%" align="top" hspace="2" vspace="2"></a><a href="docs/Images/FM2023.png"><img src="docs/Images/Gallery/FM2023.png" alt="Livery in Forza Motorsport (2023)" width="48.5%" align="top" hspace="2" vspace="2"></a><br>
  <a href="docs/Images/fh5.png"><img src="docs/Images/Gallery/fh5.png" alt="Livery in Forza Horizon 5" width="48.5%" align="top" hspace="2" vspace="2"></a><a href="docs/Images/fh4.png"><img src="docs/Images/Gallery/fh4.png" alt="Livery in Forza Horizon 4" width="48.5%" align="top" hspace="2" vspace="2"></a><br>
  <a href="docs/Images/fh3.png"><img src="docs/Images/Gallery/fh3.png" alt="Livery in Forza Horizon 3" width="48.5%" align="top" hspace="2" vspace="2"></a><a href="docs/Images/fh2.png"><img src="docs/Images/Gallery/fh2.png" alt="Livery in Forza Horizon 2" width="48.5%" align="top" hspace="2" vspace="2"></a>
</p>

| Game | Export options |
| --- | --- |
| Forza Horizon 6 | PGS asset folder |
| Forza Horizon 3, 4, and 5 | PGS asset folder or WGS save profile |
| Forza Horizon 2 | PGS asset folder |
| Forza Horizon | Xbox 360 files (`.liv` and `.lvg`) |
| Forza Motorsport (2023) | PGS asset folder or WGS via Forza Horizon 5 |
| Forza Motorsport 7 | PGS asset folder or WGS save profile |
| Forza Motorsport 5 and 6 | PGS asset folder |
| Forza Motorsport 2, 3, and 4 | Xbox 360 files (`.liv` and `.lvg`) |

For **Motorsport (2023)**, WGS support relies on the game's built-in import from a Horizon 5 profile.

> **Back up your saves before exporting.** 

## Getting started

[**Download for Windows**](https://github.com/Arstz/ForzaLiveryStudio/releases/latest) · [Illustrated Basics guide](docs/BASICS.html) · [User manual](docs/MANUAL.md) · [Import and export](docs/MANUAL.md#import-and-export-choices) · [Developer guide](docs/DEV.md)

Extract the Windows release and launch `ForzaLiveryStudio.exe` with the `assets` folder beside it. The illustrated guide opens locally in a browser after download.

<details>
<summary><strong>Build from source on Windows or Linux</strong></summary>

You'll need CMake 3.24 or newer, a C++20 compiler, Qt 6 with Widgets, OpenGL, OpenGLWidgets and SVG, and zlib. CUDA and Vulkan acceleration are optional.

```sh
git clone https://github.com/Arstz/ForzaLiveryStudio.git
cd ForzaLiveryStudio
```

**Windows** — Install the Visual Studio C++ build tools and vcpkg. Set `VCPKG_ROOT` to your vcpkg installation, then run these commands in PowerShell.

```powershell
& "$env:VCPKG_ROOT\vcpkg.exe" install qtbase:x64-windows qtimageformats:x64-windows qtsvg:x64-windows zlib:x64-windows
.\tools\build.ps1
.\tools\run.ps1
```

**Linux** — Install the development packages for Qt 6, zlib, and OpenSSL, plus the Qt 6 WebP image plugin. From the repository root, run the following commands.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/ForzaLiveryStudio
```

See the [developer guide](docs/DEV.md#build-and-run) for build options, asset deployment, and the source layout.

</details>

## FAQ

### Can I keep editing a design after export?

Yes. The `.3so` project keeps the layers, reference images, and saved paths together. The game gets a separate copy of the visible vinyl artwork.

### Can I move a design between games?

Yes. FLS flags incompatible shapes, logos, masks, and cars before export. You can preview replacement shapes without changing the original project.

### Do I need a game installation to design vinyls?

Vinyl groups can be created entirely in FLS. The 3D preview needs a car model, which FLS can load automatically from a [configured game folder](docs/MANUAL.md#general).

### Can I import locked designs?

The public build accepts unlocked designs only.

### Can I get banned for using FLS?

The project can't guarantee how a game or online service will treat edited files. Check the rules for your game before using or sharing an exported design online.

### Was AI used to develop FLS?

Yes. The original editor was written by hand in Python. The team used AI to help port it to C++ for better performance.

### Where can I report a bug or suggest a feature?

Open a [GitHub issue](https://github.com/Arstz/ForzaLiveryStudio/issues) or join [Discord](https://discord.gg/s5B2tExv3k). For bugs, include the FLS version, game, file format, and steps to reproduce the problem. For feature requests, use the **suggestions** channel on Discord.

## Credits

- [Fr4g3z](https://github.com/Fr4g3z) and [Doliman100](https://github.com/Doliman100) — file format reverse engineering and documentation
- Mixbob and Mark from Forza Mods — in-game testing and feedback across titles
- [Zloysvin](https://github.com/Zloysvin) — pull request management and shape names
- [Pengyss](https://github.com/Pengyss) — non-uniform group transform algorithm
- Eaterrius — funding for AI tokens
- [D3FEKT](https://github.com/D3FEKT) — material hashes from [ForzaTechStudio](https://github.com/D3FEKT/ForzaTechStudio)

Thanks also to everyone whose liveries and groups helped us understand the formats.
