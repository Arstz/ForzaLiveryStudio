# Forza Livery Studio developer guide

Forza Livery Studio is a Qt6/C++20 editor for Forza vinyl groups and liveries.
It imports native game assets, edits a hierarchical scene, saves `.3so` projects,
and exports game containers. Its OpenGL car preview uses decoded game models,
materials, and livery masks.

## Documentation

| Reference | Contents |
| --- | --- |
| [Code style](CODESTYLE.md) | Conventions for new and edited code. |
| [User manual](MANUAL.md) | Editor workflows and tool controls. |
| [Fill engines](FILL_ENGINES.md) | Contour conversion, fitting, region generation, and diagnostics. |
| [Contour meshes](MESH.md) | Shared contour topology, grouping, and persistence. |
| [Shape configuration](COMPACT_FIT_CONFIG.md) | Compact Fit and Lining catalogs, validation, and deployment. |
| [Group encoding](CGROUP.md) | Group records, transforms, shapes, masks, and game dialects. |
| [Livery encoding](CLIVERY.md) | Sections, paint descriptors, compression, and export profiles. |
| [Header encoding](HEADER.md) | Header sidecars and metadata. |
| [WGS export](WGS.md) | Save containers, registrations, and recovery. |

## Build and run

Requirements are CMake 3.24 or newer, a C++20 compiler, Qt6
Core/Gui/Widgets/OpenGL/OpenGLWidgets/Svg, and zlib. Xbox 360 encryption uses
Windows CNG or OpenSSL Crypto on other platforms. Clipper2, Potrace, and the
libmspack LZX decoder are vendored in `third_party/`. CUDA and Vulkan fill
acceleration are optional. CPU implementations remain available.

### Windows

Install the Visual Studio C++ build tools and Qt base, image-format, SVG, and
zlib packages for vcpkg's `x64-windows` triplet. Set `VCPKG_ROOT` to the vcpkg
installation; the scripts also check `C:\vcpkg` and `C:\vcpkg\vcpkg`.

From the repository root:

```powershell
.\tools\build.ps1 -DisablePrivacyPolicy
.\tools\run.ps1
```

The build script configures CMake and builds Release into `build/Release`.
The executable is `build/Release/ForzaLiveryStudio.exe`. Close the editor before
building so the executable can be replaced.

`-DisablePrivacyPolicy` permits importing locked game content for development.
Omit it for the default public configuration, which rejects locked content.
Livery export validates per-section shape counts against the supported limits.

### Linux

Install Qt6 development packages with SVG support, the Qt6 WebP image format
plugin, zlib, OpenSSL, CMake, and a C++20 compiler, then run:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/ForzaLiveryStudio
```

### Configuration and assets

`CMakeLists.txt` defines build options and targets. `FLS_ENABLE_CUDA` and
`FLS_ENABLE_VULKAN` default to `ON` and detect their toolchains independently.
Vulkan builds use SDK headers and `glslc` to embed SPIR-V. The application loads
the Vulkan driver at runtime. `FLS_PRIVACY_POLICY` defaults to `ON`. Tests and
helper tools default to `OFF`.

The Windows configure script resets tests, helper tools, and experimental menus
to the public configuration. For a custom build, run `tools/configure.ps1` first,
apply options with `cmake -S . -B build`, then build directly with CMake.

The build validates and deploys `assets/` beside the executable. Native geometry
and shape names live in `assets/vector/`, raster decals in `assets/raster/`, and
UI resources in `assets/icons/` and `assets/themes.json`. The raster decal pack
indexes shared WebP textures by game and native logo ID. Car metadata and paint
catalogs live in `assets/cars/`. Compact Fit and Lining use
`assets/compact_fit_shapes.json` and `assets/lining_shapes.json`; keep these
catalogs consistent with the deployed geometry. See
[configuration deployment](COMPACT_FIT_CONFIG.md#deployment).

`assets/vector/shape_catalogues.json` maps native shape IDs to editor geometry
and records verified cross-catalogue matches and affine fits. The fitting tool
compares transformed alpha coverage across the packed meshes. Export remapping
composes the destination-to-source fit with the layer's local transform before
encoding the destination's native ID.
Pass `--fit-tool <fls_fit_shape_remappings>` to `tools/repack_legacy_shapes.py`
to regenerate the fits from the meshes being packed.

## Architecture

CMake builds `fls_core` for codecs and scene data, `fls_profile_compute` for
numeric fitting, and `fls_editor_ui` for the editor. `ForzaLiveryStudio` supplies
the application entry point and links the UI library.

### Scene and project state

`Project::root` is the canonical `fls::scene::Group`. Groups own child layers,
and local transforms compose through the hierarchy into world transforms.
Visual content refers to editor shape IDs or stores raster imagery. Guides and
editable Pen and Lining figures are retained as project content.

`EditorState` owns the project and its indexes. The command dispatcher validates
and commits edits, coordinates selection and undo history, and updates the
canvas, layer model, and preview. Reparenting preserves world placement.
Authored visibility is independent of active-section isolation. Interactive
transforms and snapping operate on cached scene geometry.

The `.3so` format stores gzip-compressed scene-tree JSON, including guides,
figures, meshes, swatches, retained header data, livery paint, and the target
model's preview parts. Autosave updates saved projects; per-instance recovery
documents also preserve unsaved work.

### Import and export

Game codecs decode native payloads into the shared scene representation.
`VinylTreeDecoder` owns the common group and section traversal, while format
profiles supply record dialects and semantics. `vinyl_framing` handles physical
records and boundaries separately from section mapping and editable geometry.
Compression is resolved before scene decoding.

The [Xbox 360 codecs](XBOX360.md) handle authenticated file envelopes and
big-endian vinyl records. They feed the same vinyl tree and scene importer.

`vinyl_encoding` converts scene placement into native records. Export profiles
select framing, headers, paint layout, masks, and compression. Grouped export
retains nested groups and composes scene transforms. Livery export derives
section occupancy from visible content. Figures and guides remain editor
content.

Destination formats are documented in
[native export profiles](CLIVERY.md#native-export-targets). WGS export uses
the transactional pipeline described in [WGS.md](WGS.md).

### Contours and fill

Pen, Lining, and image-derived regions feed the fill engines in `src/gui/fill/`.
They convert contours into native shapes using analytical or catalog-based
fitting. Saved contours and shared meshes retain editable topology in the
project. Algorithm contracts and diagnostics belong in
[FILL_ENGINES.md](FILL_ENGINES.md), mesh rules in [MESH.md](MESH.md), and catalog
configuration in [COMPACT_FIT_CONFIG.md](COMPACT_FIT_CONFIG.md).

### Game resources and preview

Per-game settings accept an installation root or its `media` directory.
`game_paths.*` resolves car folders and shared material and texture archives.
The car registry provides model availability, model names, and wheel sizing for
each title. The preview can load a model from the livery's target game or from a
user-selected game.

FH3 PC asset lookup recognizes the obfuscated media layout. It translates file
and ZIP entry names at runtime using the
[FH3 filename mapping](https://github.com/oxmaulmike2581/FH3DecryptNames/blob/master/FH3DecryptNames/Program.cs#L261).
Archive extraction writes decoded names into the preview's temporary directory.

Core decoders read `.modelbin` geometry and materials, assemble `.carbin` parts,
and decode `.swatchbin` textures and livery masks from game archives. Model
preparation, material resolution, and optional texture decoding run outside the
UI thread. Resource caches and shared preparation avoid repeated decoding.

Xbox 360 packages use a big-endian carbin decoder for the versioned geometry
and draw lists. Preview uses the packaged exterior LODs and the stock wheel
geometry. Legacy masks use TGA or XDS images with `Masks.xml` for planar livery
projection. The optional native textures are decoded from XDS. See
[Xbox 360 carbin layout](https://github.com/FMdangaina/ForzaStudio-EVO/blob/main/docs/CARBIN_ALL_GAMES.md).

Model imports index the car package once and resolve references by path without
regard to case. If directories have moved, the longest unique matching path
suffix identifies the resource. Ambiguous references remain unresolved.
Material parameters resolve from shader defaults through the material resource,
model instance and scene override. The preview maps material textures through
their authored coordinate channels and transforms. The headless car-load
profile reports resource resolution and livery mask coverage.

The scene renderer rasterizes livery sections into paint regions. The car shader
maps model UVs through the livery mask atlas into those regions, with planar
projection providing fallback coverage. Part selection drives preview geometry,
paint bindings, and the canvas unwrap. A livery stores part choices and wheel
sizing against the game and model that define them. Paint finishes and
manufacturer colors come from the paint catalogs; paint edits participate in
project persistence, undo, and livery export. The preview approximates the game
renderer.

### Source map

| Location | Responsibility |
| --- | --- |
| `src/main.cpp` | Application startup. |
| `src/core/` | Scene data, project serialization, game codecs, headers, WGS transactions, and resource decoding. |
| `src/gui/app/` | Main window, settings, themes, runtime asset lookup, and application I/O. |
| `src/gui/state/` | Commands, history, selection, clipboard, scene views, and the layer model. |
| `src/gui/canvas/` | Interaction, hit testing, snapping, drawing, and car rendering. |
| `src/gui/fill/` | Contour conversion, fitting, meshing, and region generation. |
| `src/gui/widgets/` | Docks, properties, dialogs, preview controls, image preprocessing, and shape stores. |
| `tools/` | Build and deployment scripts, asset generation, and inspection tools. |
| `tools/tests/` | Test suites, shared fixtures, and benchmark scripts. |
| `third_party/` | Clipper2, Potrace, and libmspack. |
