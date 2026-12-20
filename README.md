# Resort Map View Tweaks

**Version 1.8.0 - Ski-E-O Resort Map View Tweaks mod**

Resort Map View Tweaks (called Resort Map Bowl Tweaks before v1.4.0) changes how bowls and trail names are shown in the game's Resort Map view. It replaces bowls' outline-based map strokes with calculated downhill centrelines and provides options for line and name-label presentation, including drawing trail names along their trails. It does not modify the resort's world geometry, save data, or trail definitions.

<img width="2560" height="480" alt="image" src="https://github.com/user-attachments/assets/a67850c6-9e96-4511-9047-e8affb8cd3fc" />

Screenshot showing various configurations: `Dashed | Inverted`, `Hidden | Default`, and `Solid | Box`

## Features

- Calculate a downhill centreline from each bowl's three-dimensional boundary geometry. The line follows the midpoints of elevation-slice intersections; results are approximate for complex or strongly concave bowls.
- Show bowl centrelines as dashed lines, solid lines, or hide their map strokes.
- Style bowl name labels with dark/light outlines or a bordered rectangular plate.
- Identify bowl-label widgets using native map geometry indexes and live widget associations, without relying on displayed names. Exact bowl-name matching is available as an alternate mode.
- Leave the choice of which labels to show to the game's Resort Map renderer. A bowl without a displayed game label will not gain a new label.
- Draw all trail names along their trails, bending with them as on a printed piste map, or leave them in the game's positions.
- Show lift closing times, symbols for the facilities at each hub, and the number and length of runs at each difficulty.
- View the map from all four sides, North, East, South and West. The game only offers the sides it thinks your runs face.
- Choose the whole look with one preset, or set every option yourself.
- Controls for style appearance under Settings -> Interface, available from the title screen and during a loaded game.

## Installation

For **easy** installation, please, install through Z's Mod Manager.

For **manual** installation, download the latest released mod download package and extract into Ski-E-O's 'mods' directory. The installed layout is:

```text
skieogame/mods/ResortMapBowlTweaks/
├── mod.ini
├── dlls/
│   └── main.dll
├── Scripts/
│   └── main.lua
├── README.md
└── LICENSE.md
```

Enable Resort Map View Tweaks (folder `ResortMapBowlTweaks`) through your UE4SS mod loader or mod manager i.e., Z's Mod Manager as appropriate for your installation.

The mod creates `ResortMapViewTweaks.ini` on first native load if missing, and creates log files when diagnostic logging is enabled. These generated files are not part of the installation archive.

### Upgrading from Resort Map Bowl Tweaks

The mod was renamed in version 1.4.0, but its folder is still called `ResortMapBowlTweaks` so that Z's Mod Manager can update it. Do not rename the folder. Your settings are copied from `ResortMapBowlTweaks.ini` to `ResortMapViewTweaks.ini` the first time the new version runs.

If you installed version 1.4.0 in a folder called `ResortMapViewTweaks`, remove that folder: only one copy of the mod may be enabled.

## Using the in-game settings

Open Settings -> Interface and look immediately below Trail Rating Style for **Resort map preset**:

- **Painted Map** (the default) uses the mod's own look: the default of every option below.
- **Default** shows the map as it is without the mod. This also covers the parts that have no option of their own: the game's bowl outlines, its own choice of views, and its legend.
- **Custom** shows all the options underneath, to set yourself. They start out like Painted Map. The other two presets hide them but keep your choices, so they are back when you choose Custom again.

If you update from an older version and had changed any option, you start on Custom with your choices. Otherwise you start on Painted Map.

The options under Custom are:

| Control | Values | Default |
| --- | --- | --- |
| Bowl style | Dashed, Solid, Hidden, Soft shaded, Hatched | Hatched |
| Dash length | 3–30 | 7 |
| Dash spacing | 4–60 | 15 |
| Bowl area colour | Lemon, Sand, Violet, Pink, Teal, White, Match difficulty | Lemon |
| Bowl name label style | Default, Inverted, Box | Default |
| Trail name position | Default, Along trail, Curved | Curved |
| Trail name colour | Default, Match trail | Match trail |
| Trail markers | Default, Arrows, None | Arrows |
| Night skiing trails | Default, Glow | Glow |
| Ungroomed trails | Default, Dotted | Default |
| Lift name position | Default, Along lift | Along lift |
| Last lift time | Default, Shown | Shown |
| Hub facility symbols | Default, Shown | Shown |
| Hub/lift names | Default, Always shown | Default |
| Easiest way down | Default, Shown | Shown |
| Lines behind hills | Default, Hidden | Hidden |
| Map look | Default, Bright, Painted | Painted |

The dash controls are disabled unless the bowl style is Dashed, and the bowl area colour unless it is Soft shaded or Hatched. The mod's controls behave like the game's own settings: changing one enables Apply, and pressing Apply saves all of the options to the INI, dims the Apply button and shows the game's applied confirmation. Pressing Back with unapplied changes shows the game's "unapplied settings" prompt; Apply & Exit saves the mod's options too, and Discard reverts them. To see new map styling, open or rebuild Resort Map after applying.

The game draws closed trails as dashed lines, including trails closed for the season or outside opening hours. Closed bowls follow this: with Solid or Dashed selected they use the game's closed-trail dashes, and your chosen style returns when the bowl opens. Hidden, Soft shaded and Hatched still hide the line.

The game's Reset button does not currently reset the mod's settings; change them using the controls and press Apply.

Trail name position applies to every trail, not only bowls. Along trail rotates each name onto a straight part of its trail and leaves a gap in the line for it. Curved does the same, but also bends names with their trail, so more of them fit. Names on a Box plate and names in scripts whose letters join up stay straight. When the bowl style hides the line, bowl names still follow the hidden centreline and keep their coloured difficulty dot. Names that do not fit on their trail keep the game's normal label, and place names are not changed.

While they are switched on, dotted ungroomed trails, the night-skiing glow and shaded or hatched bowls each have their own row at the bottom of the map's legend. Like the game's rows, pointing at one highlights the trails it stands for.

The other piste-map options are:

- **Bowl style: Soft shaded** leaves out the bowl's line and tints its area with edges that fade out, as on many printed piste maps. Choose the colour with Bowl area colour: one colour for all bowls, or Match difficulty for each bowl's own difficulty colour.
- **Bowl style: Hatched** is like Soft shaded, but fills the bowls with diagonal stripes in the same choice of colours.
- Both lie on the snow, so trees, lifts and buildings show in front of them. The stripes stay straight from wherever you look, so they shift a little over the ground while the camera moves.
- **Trail name colour: Match trail** prints every trail name in its trail's difficulty colour.
- **Trail markers: Arrows** replaces the difficulty symbols along trails with double chevrons pointing downhill. None leaves them out.
- **Night skiing trails: Glow** puts a warm glow under trails that are open for night skiing.
- **Ungroomed trails: Dotted** draws trails that are not set to be groomed as dots. Bowls keep their own style.
- **Lift name position: Along lift** turns each lift's name plate onto the lift's line.
- **Last lift time: Shown** adds each lift's closing time after its name, in the clock format chosen in the game's settings. Lifts that run day and night have none. Like the game's lift symbols, the times are left out when you zoom far out.
- **Hub facility symbols: Shown** adds symbols after each hub's altitude for the buildings there: tickets, ski rental, ski school, ski patrol, food, après-ski, lodging and shops. A building counts even while it is closed. Like the game's lift symbols, they are left out when you zoom far out.
- **Hub/lift names: Always shown** shows hub and lift names from all sides of the resort. Default leaves the choice to the game, which only names those it lists for the current side, even if others are in plain view.
- **Easiest way down: Shown** lights up the gentlest way to ski from a hub when you point at its name, and fades the other trails. It goes to a hub with a ticket office, or the lowest hub you can ski to if there is none. Open trails come before closed ones, and the hardest trails are avoided first, however much longer that makes the way. Nothing is lit for a hub that has a ticket office itself.
- **Lines behind hills: Hidden** leaves out the parts of trails and lifts that are behind a mountain, and hides the names of trails, lifts and hubs there, also with Hub/lift names: Always shown. Very short stretches stay faint, so that a small bump does not break a line. Default draws all of them faintly and keeps the names, as the game does.
- **Map look: Painted** gives the landscape the colours of a printed piste map while the map is open: white snow, pale shadows and grey-green forests, always under a clear late-morning sky whatever the real time and weather. Your resort's clock and weather are not changed. **Bright** only makes the colours lighter, and Default leaves the map as it is in the game: both still show the night and the weather. The rest of the game keeps its own colours.

Except with the Default preset, the map always has four views: North, East, South and West. It opens on the view the game would have chosen, and the game's camera rotation keys (Q and E by default) go round all four in either direction. The views the game makes itself keep its camera angle. The others look straight from their side and take in the whole resort, and name the trails and lifts that can be seen from there.

Except with the Default preset, the legend always shows the number and total length of runs beside each difficulty, in the game's units. A bowl is measured down its middle, so the lengths are approximate. The total length at the top of the legend is replaced with the sum of these, because the game measures bowls differently. With imperial units the game shows skiable acres there instead, which are left alone.

Closed trails always keep the game's dashes, without dots, arrows or glow.

## Requirements and compatibility

**Build compatibility requirements**
- Ski-E-O on Windows (64-bit), with the game executable named 'skieogame.exe'.
- A compatible **RE-UE4SS** native C++ mod environment, including **MinHook**, for compiling this source.
- A configured CMake project exposing the 'BowlMapDiagnostic' target (or an equivalent project configured to build this source).

The mod searches the running executable's code sections for unique native-function signatures and checks twelve machine-instruction layout invariants before installing hooks. It also checks selected native record data at runtime. These precautions reduce dependence on fixed function addresses, but they do not guarantee compatibility with a future game update. The mod can deliberately decline to install hooks if code signatures or layout evidence differ. The Unreal Engine widget layouts used for label styling are read from the game's reflection data at startup, and label styling turns itself off (leaving the map lines working) if they do not match what it expects. The game's own native map structures still require a compatible build.

**Tested game build:** CL10036 (v1.1.0 supported CL8239)

## Build from source

This is a source-only archive. It does not contain the game executable, the RE-UE4SS SDK, the complete CMake project, or a prebuilt mod DLL.

1. Copy 'src/dllmain.cpp' into 'BowlMapDiagnostic/dllmain.cpp' in a configured RE-UE4SS C++ mod project.
2. From the project root, build with the project's normal Windows toolchain. For the project layout used during development:

   ```powershell
   cmake --build build --config Game__Shipping__Win64 --target BowlMapDiagnostic -- /p:VcpkgEnabled=false
   ```

3. Install the resulting mod DLL as 'mods/ResortMapBowlTweaks/dlls/main.dll' under the Ski-E-O game directory.
4. Install 'config/ResortMapViewTweaks.ini' at 'mods/ResortMapBowlTweaks/ResortMapViewTweaks.ini'.
5. Restart the game to load the DLL and configuration.

The exact output name and build directory can vary with your CMake setup; rename the compiled DLL to 'main.dll' if necessary.

## Configuration

Edit 'ResortMapViewTweaks.ini' and restart the game. An option that is missing, for example because the INI is from an older version, uses its default.

| Option | Values | Default | Effect |
| --- | --- | --- | --- |
| `preset` | `painted map`, `default`, `custom` | `painted map` | The options from here to `map_look` only count with `custom`. If there is no `preset`, it is `custom` when any of those options differs from its default, and `painted map` otherwise. |
| `lines` | `dashed`, `solid`, `hidden`, `soft shaded`, `hatched` | `hatched` | Bowl style in Settings: a centreline, no line or a tinted area. |
| `dash_length` | 3–30 | `7` | Ink-segment length in dashed mode. Decimals are allowed here; Settings shows the nearest whole number. |
| `gap_length` | 4–60 | `15` | Gap length in dashed mode. Decimals are allowed here; Settings shows the nearest whole number. |
| `bowl_area_colour` | `lemon`, `sand`, `violet`, `pink`, `teal`, `white`, `match difficulty` | `lemon` | Tint for `lines = soft shaded` and `lines = hatched`. |
| `trail_name_text` | `default`, `inverted`, `box` | `default` | Bowl name-label style. |
| `trail_name_position` | `default`, `along trail`, `curved` | `curved` | Position of all trail names. |
| `trail_name_colour` | `default`, `match trail` | `match trail` | Colour of all trail names. |
| `trail_markers` | `default`, `arrows`, `none` | `arrows` | Markers along trails. |
| `night_skiing` | `default`, `glow` | `glow` | Highlight for trails open for night skiing. |
| `ungroomed_trails` | `default`, `dotted` | `default` | Line style of trails not set to be groomed. |
| `lift_name_position` | `default`, `along lift` | `along lift` | Position of lift names. |
| `last_lift_times` | `default`, `shown` | `shown` | Closing time beside each lift's name. |
| `hub_facilities` | `default`, `shown` | `shown` | Symbols beside hub altitudes for what is there. |
| `hub_lift_names` | `default`, `always shown` | `default` | Which hub and lift names show. |
| `easiest_way_down` | `default`, `shown` | `shown` | Light up the gentlest way down from the hub under the mouse. |
| `covered_lines` | `default`, `hidden` | `hidden` | Parts of trails and lifts behind a mountain, and names there. |
| `map_look` | `default`, `bright`, `painted` | `painted` | Colours of the landscape while the map is open. |
| `light_color` | `#RRGGBB` | `#EFE7D4` | Light label colour. |
| `dark_color` | `#RRGGBB` | `#26262B` | Dark label colour. |
| `id_label_style` | `true`, `false` | `true` | Native index/widget matching when true; exact name matching when false. |
| `debug` | `true`, `false` | `false` | Enable diagnostic logging. |

The text styles are:

- **default:** dark letters with a light glyph outline.
- **inverted:** light letters with a dark glyph outline.
- **box:** dark letters on a light rectangular plate, edged in dark colour.

Colours are sRGB hex values. In 'hidden', 'soft shaded' and 'hatched' line modes, bowl strokes are suppressed after the game has used their geometry to place the labels.

## Troubleshooting

To inspect a compatibility or styling problem, set 'debug = true', restart the game, and open the Resort Map. The log is written to:

'mods/ResortMapBowlTweaks/logs/ResortMapViewTweaks.log'

## Known issues

- The inserted spinners are styled by the game's own spinner-style routine (blue on the title screen, gold in-game). If a future game update changes that routine, the mod falls back to copying styles and the spinners may appear gold on the title screen. This is cosmetic.
- After using the game's Settings -> Apply, opening Resort Map can sometimes require a second click. This has been reproduced with the mod disabled and is a vanilla Ski-E-O issue; ResortMapViewTweaks does not modify the map button to work around it.
- The Settings UI reads the inserted spinners a few times a second while Settings is open, rather than reacting to each change instantly. Back and Apply read them again first, so no change is missed.
- The game's Reset button resets only the vanilla settings on the current tab, not the mod's options.

## Distribution

This source archive includes only the mod implementation, configuration template, and documentation. It contains no game binaries, SDK files, or third-party libraries.

## License

Resort Map View Tweaks is released under the Zero-Clause BSD Licence (0BSD).

You are free to use, modify, redistribute, incorporate or otherwise reuse this project's original code for any purpose, including commercial purposes, without seeking permission or providing attribution.

This software is provided as is, without warranty of any kind. The author provides no guarantee of compatibility with future Ski-E-O versions and undertakes no obligation to maintain, update or support the project.

See the LICENSE file for the full licence terms.
