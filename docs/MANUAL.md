# Forza Livery Studio user manual

Use the [Basics guide](BASICS.html) for your first project. This manual explains
the editor's settings, tool options, and controls for changing how it behaves.

- [Settings](#settings)
- [Options menu](#options-menu)
- [Tool Settings](#tool-settings)
- [Layer and property controls](#layer-and-property-controls)
- [Car preview and paint controls](#car-preview-and-paint-controls)
- [Import and export choices](#import-and-export-choices)

## Settings

Open **Window → Settings** with `Ctrl+K`. Defaults below are for a fresh
setup. Use **OK** to apply your changes.

### General

| Setting | What it does |
| --- | --- |
| **Game folder** | Set this for each game whose models you want to load. Choose the install folder or its `media` folder. FLS checks the standard `Cars` and `pcfamily/Cars` locations under `media`. In the car chooser, a check mark means a model was found and a tilde marks a supported car whose model is missing. |
| **Autosave interval** | Saves changes back to the current `.3so` file every five minutes by default. Increase the interval for fewer automatic saves, or choose **Disabled** to control when the file is written. Crash recovery runs separately and also covers projects you have yet to save. |

### Theme

| Setting | What it does |
| --- | --- |
| **Theme** | Switches the editor's overall appearance. The theme and UI color changes are previewed while Settings is open. **Cancel** restores the previous appearance. |
| **Canvas** | Choose **Theme default** or **Custom**. Set a custom background that gives your artwork enough contrast while you work. |
| **UI color** | Selects a group of interface elements that share a color. Hover over the field to see which elements belong to the group. |
| **Color override** | Changes the selected UI color group. **Reset color** restores that group's defaults. **Reset theme colors** clears all UI color overrides for the selected theme. |
| **Buffer background** | Changes the background behind the clipboard preview. |
| **Layer background** | Sets the same background options for the thumbnails in **Layers**. |
| **Guideline color** | Changes the color and transparency of ruler guidelines. |

### Tools

| Setting | What it does |
| --- | --- |
| **Arrow nudge small step** | Distance moved by an arrow key (`Left`, `Right`, `Up`, `Down`) in **Move** or **Transform**. The default is **0.1** canvas units. |
| **Arrow nudge big step** | Distance moved with `Shift` plus an arrow key (`Shift+Left`, `Shift+Right`, `Shift+Up`, `Shift+Down`) in those tools. The default is **1.0** canvas units. |
| **Toolbar view** | Choose **Horizontal with labels** to see tool names across the top, or **Vertical icons only** to keep the toolbar on the left. |
| **Separate Select and Marquee tools** | Moves drag selection from **Select** to a dedicated **Marquee** tool. |
| **Separate opacity and skew tools** | Adds dedicated **Opacity** and **Skew** buttons and moves skewing out of **Transform**. |

### Editor

| Setting | What it does |
| --- | --- |
| **Show visibility borders** | Draws a centered reference for the in-game viewing area at the selected **Border resolution**. |
| **Border resolution** | Included common screen sizes: **1920×1080**, **2560×1440**, or **3840×2160**. |
| **Generate previews with transformations applied** | Shows rotation and skew in **Layers** thumbnails when enabled and the original shape outlines when disabled. |
| **3D livery texture scale** | Sets the preview artwork texture scale from **1×** to **8×**, with **4×** as the default. Texture scale will affect performance. |
| **Edit values with mouse wheel** | Lets the mouse wheel change numeric fields in **Properties**. |
| **Paste copied selection in place** | Pastes (`Ctrl+V`) at the copied coordinates when enabled and at the center of the current view when disabled. |
| **Discard current model on livery open** | Clears the preview model when another livery opens and keeps it across projects when disabled. |
| **Load car textures** | Loads native textures for more surface detail in **3D Preview**, which can increase loading times. |
| **Shapes catalogue** | Chooses which set of vinyl shapes appears in the browser. Pick the catalogue for the game you plan to export to when the game uses an older set. The default is **Xbox One / PC**. Changing the setting will not replace shapes already in canvas. Export will notify you if the shapes are incompatible. |

### Keybinds

Click a shortcut field and press the keys you want. An empty field means
that command has no key assigned. If two commands use the same shortcut,
Settings marks their fields and asks you to resolve the conflict before
applying. Use **Reset** to restore one command's default or **Reset All**
to restore the full list.

This page is also where you can assign keys to options such as **Show
Car UV Unwrap** and **Show Section Wireframe**, and give the **Analytical**
and **Compact** fill modes their own shortcuts.

### System

- **Icon pack** changes the application and project-file icons. Choose
  **Light** or **Dark**. The new set takes effect on restart.
- **File association** lets your Windows user open `.3so` files in FLS
  by double-clicking them in Explorer. If you move the executable and
  Settings offers to repair the association, apply Settings from the new
  location.

## Options menu

### Shape placement and editing

| Option | What it does |
| --- | --- |
| **Use Last Selected Color for New Shapes** | Gives new shapes the last selected shape's color. |
| **Use Last Selected Shape Scale for New Shapes** | Copies the last selected shape's horizontal and vertical scale to new shapes. |
| **Show Property Debug** | Displays source shape information or guide image details in **Properties**. |
| **Hover shape outline** | Outlines the shape under the pointer before you click. |
| **Auto adjust new pen handles** | Uses click-drag curve handles like Adobe's Pen tool when enabled and click-only point placement like osu! sliders when disabled. |

### Guides

A guide layer is a reference image. A guideline is a ruler line you
can snap to. **Options → Guides** has separate controls for each.
To place guideline click on the rulers with `Alt` held, to remove - right click.

| Option | What it does |
| --- | --- |
| **Show Guide Layers** | Controls guide visibility for the whole canvas, while the eye icons in **Layers** control it for individual guides. |
| **Show Guide Layers On Top** (`` ` ``) | Draws guides above the vinyl stack when enabled and below it when disabled. |
| **Show Guidelines** (`Ctrl+;`) | Shows ruler lines and makes them available for automatic snapping. |
| **Lock Guidelines** (`Ctrl+Alt+;`) | Keeps ruler lines in place while leaving visible lines available for snapping. |
| **Delete All Guidelines** (`Ctrl+Alt+Shift+;`) | Clears the project's ruler lines in one undoable edit (`Ctrl+Z`). |

### Car overlays

- **Show Car UV Unwrap** shows how the loaded car maps onto the 2D canvas
  when a UV layout is available for the current section.
- **Wireframe → Show Section Wireframe** draws the section's geometry.
- **Wireframe in 2D canvas only** limits the wireframe to the canvas,
  leaving **3D Preview** clear.

## Tool Settings

The **Tool Settings** strip changes when you pick a tool.

### Select, Marquee, Move, and Transform

| Tool | Option | What it does |
| --- | --- | --- |
| Select (`S`) and Marquee (`F`) | **Selection Flash** (`\`) | Briefly flashes the selected artwork as in Forza's in-game editor. |
| Select and Marquee | **Pick by bounding box** | Picks shapes by their bounding boxes when enabled and by the area they cover when disabled. |
| Select and Marquee | **Selected outlines** | Shows a persistent outline around selected artwork. |
| Move (`V`) | **Auto Select** | Picks artwork when you click or start a drag, or moves the existing selection from anywhere on the canvas when disabled. |
| Move and Transform | **Automatic snapping** | Lines up artwork with visible ruler guides and neighboring shapes, as in Figma. |
| Transform (`T`) | **Relative Transform** | Uses the selection's axes like Forza's editor when enabled and the canvas axes when disabled. |
| Transform | **Show handles while dragging** | Keeps the transform handles visible during a drag. |

### Pen and Bucket

**Mode** in the Pen (`P`) settings applies to the next filled boundary
(`Enter`), including one created by Bucket (`B`).

| Option | What it does |
| --- | --- |
| **Mode → Analytical** | Generally not recommended to use, unless the region is especially blocky. |
| **Mode → Compact** | A good algorithm overall but can struggle on smaller regions. The fill dialog asks for **Outward allowance**, the distance the generated shapes may extend beyond the contour. Keep it small for a close edge or increase it where some overlap is acceptable. If you still want to fill smaller contours automatically, pick a higher allowance or you might get a lot of random small shapes. |
| **Always on top** | Places Pen fills and saved Pen figures at the top of the layer stack when enabled and at the selection's insertion point when disabled. |
| **Color-aware snapping** | Snaps new Pen points to nearby color boundaries. |
| **Tolerance** (Bucket) | Raise it to join more neighboring shades into a single region. Lower it when the highlight spreads into areas you meant to leave out. Adjust it in the strip or with the mouse wheel. Hold `Alt` with the wheel to zoom instead. |

**Leeway** gives a Compact fill room to extend under other artwork. With a
closed Pen boundary in **Compact** mode, `Alt`-click a group in **Layers**
to use its covered area as leeway. `Alt`-click it again to clear the choice.
Turn off **Always on top** so the group covers the extra vinyl.

Bucket can trace either pixels or vector artwork. On a raster guide,
`Shift`-click keeps the outer boundary and drops the holes. On an SVG
guide, the normal click uses the original curves of the filled object
where possible. Hold `Shift` to switch to pixel tracing and use
**Tolerance**. FLS also uses pixel tracing when the SVG artwork cannot
provide the outline directly.

### Saved paths, Lining, and Pipette

- **Save Path** keeps new paths as editable figures and is set separately
  for **Pen** and **Lining**. For a single path, use **Edit → Save Pen or
  Lining Path as Figure**. Select the figure later to edit its points or
  change its **Color** for the next fill.
- **Width** in **Lining** (`L`) is the stroke thickness in canvas units. Set it
  before filling (`Enter`), or adjust it with the wheel and use `Alt` with the
  wheel for zoom. Width changes to a saved line can be undone (`Ctrl+Z`).
- **Auto Return** in **Pipette** (`I`) switches back to the previous tool after
  a successful sample.

## Layer and property controls

- **Edit several layer flags together.** Click the eye, mask, or lock
  on a selected row in **Layers** to apply the switch to the selection.
  Clicking the icon on an unselected row changes just that row. Mask is
  available for vinyl artwork.
- **Enter arithmetic in Properties.** The decimal fields can evaluate
  addition, subtraction, multiplication, division, and parentheses.
  When editing several objects, the transform fields can describe the
  selection box. A position change then moves the selection together
  and preserves the spacing between the layers.
- **Switch geometry by ID.** Enter a hexadecimal **Shape ID** in
  **Properties** to swap the geometry while keeping the current
  transform. Use **Shapes** and right-click a replacement tile when
  you want FLS to fit the new geometry to the old bounds. Shape tiles
  show the ID in their tooltips.
- **Align edges or space gaps.** **Edit → Align** lines up matching
  edges or centers and needs at least two items. **Edit → Distribute**
  needs at least three and evens out the gaps along the chosen axis.

  - **Align Top** (`Ctrl+Shift+Up`), **Align Bottom** (`Ctrl+Shift+Down`),
    **Align Left** (`Ctrl+Shift+Left`), **Align Right** (`Ctrl+Shift+Right`),
    **Align Horizontal Centre** (`Ctrl+Shift+C`), **Align Vertical Centre** (`Ctrl+Shift+D`).
  - **Distribute Vertical** (`Ctrl+Shift+V`), **Distribute Horizontal** (`Ctrl+Shift+H`).
- **Stamp a copy.** **Edit → Stamp (Duplicate in Place)** (`Y`) duplicates
  the selection at the original coordinates, regardless of the Paste
  setting.
- **Flatten a group or fold its row.** **Ungroup Flat** (`Ctrl+Shift+G`) removes nested
  groups from a selection. **Fold All Groups** (`Ctrl+Shift+E`) collapses the rows in
  **Layers** so you can see the stack without changing its structure.
- **Change the view around the selection.** **Center View on Selection**
  (`F1`) brings the selection into view. **Fit View to Visible Area**
  (`Ctrl+0`) frames all visible content. Use **Window → Reset Layout**
  to restore the default panel arrangement.

## Car preview and paint controls

- **Paint slots.** The loaded model and selected parts determine which slots
  appear. Surfaces that share a slot change together. Wheel slots inherit
  their group or shared rim paint until you edit them individually. If the
  destination game combines several slots, give them the same finish and
  colors before exporting.
- **Paint finish and color.** Use **Manufacturer / default** or **Tint**
  in the material list for the standard finish on that slot. Open
  **Special** for additional finishes. Finishes with two editable colors
  show **Primary** and **Secondary** buttons. The picker accepts
  hex, RGB, and HSV, and offers manufacturer colors and project
  swatches. Changes appear live. **Done** or clicking outside commits
  the color change as one undo step (`Ctrl+Z`). **Cancel** or `Esc` restores the
  original color.
- **Parts and full body kits.** Hold a part hotspot to open its round
  selector. Scroll while holding to see more choices (`PageUp` or `PageDown`).
  Use `Left` or `Right` to highlight a choice and `Space` to apply it.
  Release in the center, release outside, or press `Esc` to cancel. A full body kit
  applies its own part setup. Choose an individual part or the stock body
  to return to editing individual parts. The preview, paint slots, and
  unwrap update together.
- **Wheels.** Use **Wheel sizing** in **Parts** to set the available rim
  diameters and tire widths by axle. Rim style and tire compound are
  picked on the car's hotspots. The project saves preview parts and
  wheel choices for the matching model.

## Import and export choices

- **Import filters.** Search by name, creator, description, car model,
  or manufacturer, and use the **Livery** or **Group** filter to narrow
  the results. **Show generic forza folders** includes generic save
  entries like garages, tunings, etc...
- **Destination compatibility.** In **Export**, review warnings for
  shapes, logos, masks, and the car. **Discard** leaves the affected
  layers out of the export. For incompatible shapes, **Remap → Select
  remappings** shows source and destination previews. Use a preselected
  verified match, choose a different target shape, or discard the shape
  there. Remapping is applied to the exported copy. Where **Keep** can
  export an unsupported mask as ordinary vinyl, the dialog shows that
  behavior in the option's tooltip.
- **WGS profiles.** **WGS / add new container** registers an asset in the
  save profile whose `containers.index` you select. To use WGS export, keep
  the game closed, or you might get your save corrupted. Each game has a native
  container option but FM2023, use a FH5 bridge and import in-game or any other
  wgs version it supports.
- **File and folder exports.** **PGS / asset folder** writes the artwork
  files to an asset folder and reports its path in the status bar.
  For supported Azimuth titles, enable **Export to an Azimuth save profile**
  and select the profile folder. Each export writes a new revision and preserves
  earlier revisions. Close Azimuth before exporting to the save profile.
  **Xbox 360 plaintext file** writes an unencrypted native file.
  **Xbox 360 encrypted file** is available for supported games and asset
  types and asks for profile details. Write encrypted for a console-compatible
  asset, some recomps may use unique keys, hmacs or none at all.
- **SVG export.** Use **File → Export project to SVG** to take the vector
  artwork into another editor. FLS writes shapes with their final
  placement and masks. For a livery, load a car model with a UV layout
  for the sections being exported so the SVG uses that map.
