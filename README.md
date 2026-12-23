# Resort Map View Tweaks

**Version 1.9.1 - Ski-E-O Resort Map View Tweaks mod**

Resort Map View Tweaks makes Ski-E-O's Resort Map look and read more like a printed piste map: a painted landscape, names that bend along their trails, shaded or striped bowls, and more information about lifts, hubs and runs. One preset chooses the whole look, or you can set every part yourself.

It only changes how the Resort Map is shown. Your resort, its trails, the time and weather, and your saves are not changed.

<img width="2560" height="720" alt="RMVT_1_9_0_e" src="https://github.com/user-attachments/assets/f542d266-6a59-48cd-99fd-f1823b49b0b6" />

Screenshot of a resort using the 'Painted Map' preset.

## Features

- **Presets:** Painted Map, the game's own map, or Custom to set every option yourself.
- **Painted landscape:** white snow, pale shadows and grey-green forests under a clear sky, whatever the time and weather in your resort, with a painted blue sky and a soft haze in the distance.
- **Map tilt:** drag with the right mouse button to look flatter across the resort or more steeply down.
- **Distance slider:** hide the furthest trails, lifts, bowls, terrain parks and names with a slider on the map.
- **Morning or afternoon sun:** change which slopes are lit with a button on the painted map.
- **Bowls:** diagonal stripes or a soft tint over the bowl's area, or a solid or dashed line down its middle, instead of the game's outline.
- **Names:** trail and lift names along their lines, with trail names bending like those on a printed map and in their trail's colour.
- **Trail styles:** downhill arrows, a glow on trails open for night skiing, and dots for ungroomed trails.
- **Easiest way down:** point at a hub's name to light up the gentlest way to ski from it.
- **Information:** lift closing times, symbols for what is at each hub, and the number and length of runs at each difficulty.
- **Four views:** North, East, South and West. The game only offers the sides it thinks your runs face.
- **Less clutter:** lines, names and terrain parks behind a mountain are left out.
- **Screenshot mode:** clear the map in three steps with the Hide UI button or the H key.
- **In-game settings** under Settings -> Interface, from the title screen and during a game.

## Installation

The easiest way is to install through Z's Mod Manager.

To install by hand, download the latest release and extract it into Ski-E-O's `mods` folder. The installed layout is:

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

Enable Resort Map View Tweaks (folder `ResortMapBowlTweaks`) in Z's Mod Manager or your UE4SS mod loader.

The mod creates its settings file, `ResortMapViewTweaks.ini`, the first time it runs. Updating keeps your settings. That includes the beige label colour that was standard before version 1.9.0: for the white of a new installation, set `light_color = #FFFFFF` in that file.

### Upgrading from Resort Map Bowl Tweaks

The mod was called Resort Map Bowl Tweaks before version 1.4.0. Its folder is still called `ResortMapBowlTweaks` so that Z's Mod Manager can update it. Do not rename the folder. Your settings are copied from `ResortMapBowlTweaks.ini` to `ResortMapViewTweaks.ini` the first time the new version runs.

## Using the in-game settings

Open Settings -> Interface and look immediately below Trail Rating Style for **Resort map preset**:

- **Painted Map** (the default) uses the mod's own look: the default of every option below.
- **Default** shows the map as it is without the mod. This also covers the parts that have no option of their own: the game's bowl outlines, its hub signs and altitude markers, its own choice of views, and its legend.
- **Custom** shows all the options underneath, to set yourself. They start out like Painted Map. The other two presets hide them but keep your choices, so they are back when you choose Custom again.

If you update from an older version and had changed any option, you start on Custom with your choices. Otherwise you start on Painted Map.

In most of the options under Custom, the value Default means the game's own look. The game's bowl outlines are the exception: they only show with the Default preset. The options are:

| Control | Values | Painted Map value |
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
| Easiest way down | Default, Shown | Shown |
| Lines behind hills | Default, Hidden | Hidden |
| Map look | Default, Bright, Painted | Painted |

The dash controls are disabled unless the bowl style is Dashed, and the bowl area colour unless it is Soft shaded or Hatched. The mod's controls behave like the game's own settings: changing one enables Apply, and pressing Apply saves all of the options to the INI, dims the Apply button and shows the game's applied confirmation. Pressing Back with unapplied changes shows the game's "unapplied settings" prompt; Apply & Exit saves the mod's options too, and Discard reverts them. If the Resort Map is open, close and reopen it to see the changes.

The game draws closed trails as dashed lines, including trails closed for the season or outside opening hours. Closed bowls follow this: with Solid or Dashed selected they use the game's closed-trail dashes, and your chosen style returns when the bowl opens. Hidden, Soft shaded and Hatched still hide the line.

The game's Reset button does not reset the mod's options. Choose the Painted Map preset to go back to the mod's standard look.

Trail name position applies to every trail, not only bowls. Along trail rotates each name onto a straight part of its trail and leaves a gap in the line for it. Curved does the same, but also bends names with their trail, so more of them fit. Names on a Box plate and names in scripts whose letters join up stay straight. When the bowl style hides the line, bowl names still follow the hidden centreline and keep their coloured difficulty dot. Names that do not fit on their trail keep the game's normal label.

While they are switched on, dotted ungroomed trails, the night-skiing glow and shaded or hatched bowls each have their own row in the map's legend. Like the game's rows, pointing at one highlights the trails it stands for.

The options in more detail:

- **Bowl style: Solid** and **Dashed** draw one line down the middle of the bowl, worked out from its shape, so it is approximate for bowls with a complicated outline. **Hidden** shows only the bowl's name.
- **Bowl style: Soft shaded** leaves out the bowl's line and tints its area with edges that fade out, as on many printed piste maps. Choose the colour with Bowl area colour: one colour for all bowls, or Match difficulty for each bowl's own difficulty colour.
- **Bowl style: Hatched** is like Soft shaded, but fills the bowls with diagonal stripes in the same choice of colours.
- Both lie on the snow, so trees, lifts and buildings show in front of them. The stripes stay straight from wherever you look, so they shift a little over the ground while the camera moves.
- **Bowl name label style** sets how bowl names are printed: Default is dark letters with a light outline, Inverted is light letters with a dark outline, and Box is dark letters on a light plate.
- **Trail name colour: Match trail** prints every trail name in its trail's difficulty colour.
- **Trail markers: Arrows** replaces the difficulty symbols along trails with double chevrons pointing downhill. None leaves them out.
- **Night skiing trails: Glow** puts a warm glow under trails that are open for night skiing.
- **Ungroomed trails: Dotted** draws trails that are not set to be groomed as dots. Bowls keep their own style.
- **Lift name position: Along lift** turns each lift's name plate onto the lift's line.
- **Last lift time: Shown** adds each lift's closing time after its name, in the clock format chosen in the game's settings. Lifts that run day and night have none. Like the game's lift symbols, the times are left out when you zoom far out.
- **Hub facility symbols: Shown** adds symbols after each hub's altitude for the buildings there: tickets, ski rental, ski school, ski patrol, food, après-ski, lodging and shops. A building counts even while it is closed. Like the game's lift symbols, they are left out when you zoom far out.
- **Easiest way down: Shown** lights up the gentlest way to ski from a hub when you point at its name, and fades the other trails. A panel in the top right corner says which hub it ends at, how long it is and how hard its hardest trail is. It goes to a hub with a ticket office, or the lowest hub you can ski to if there is none. If you can ski to several hubs with a ticket office, the easiest way to each is shown in turn, for four seconds each and starting with the gentlest. Open trails come before closed ones, and the hardest trails are avoided first, however much longer that makes the way. Nothing is lit for a hub that has a ticket office itself.
- **Lines behind hills: Hidden** leaves out the parts of trails and lifts that are behind a mountain, and hides the names of trails, lifts and hubs there. The sign of a hub with a ticket office goes when most of the hub is out of sight. A terrain park's area goes when most of it is behind a mountain, and fades where a little of it is. Very short stretches stay faint, so that a small bump does not break a line. Trails you can only just see over a ridge, on a slope that faces away from you, fade so that they do not look like part of the near side. Default draws all of them faintly and keeps the names, as the game does.
- **Map look: Painted** gives the landscape the colours of a printed piste map while the map is open: white snow, pale shadows, grey-green forests and grey rock with clear edges, always under a clear sky whatever the real time and weather. The sun is where it is at 10 am, or at 2 pm if you click the **Sun** button under the distance slider; it is back to Morning when you restart the game. Behind the land, a painted sky runs from pale at the horizon to deep blue overhead, and the distance fades into a light blue haze, so a tilted view shows sky rather than the empty space around the map. Your resort's clock and weather are not changed. **Bright** only makes the colours lighter, and Default leaves the map as it is in the game: both still show the night and the weather. The rest of the game keeps its own colours.

Except with the Default preset, hubs with a ticket office have a dark sign with light text, like those of lifts. Other hubs show their name, altitude and symbols as dark text with a light edge, so the places to start from stand out. If a lift ends there, on a summit or ridge, that text sits just above the hub, clear of the lifts and trails that start there, and hides any names it would still cover, but never the sign of a hub with a ticket office. Signs and text use the same two colours as bowl names. The game's small light altitude markers on peaks are left out, as hubs show their altitude. The Default preset keeps those markers and the game's brown sign for every hub.

Except with the Default preset, you can tilt the map camera by dragging with the right mouse button: up to look flatter, towards the tops of the slopes, and down to look more steeply down. Each view starts at the game's angle, and the tilt goes back to it when you change view.

Except with the Default preset, there is a distance slider in the top right corner of the map. Move it left to hide trails, lifts, bowls, terrain parks and names from the far side of the resort forwards; lines and areas fade out where the limit is. It goes by how deep into the resort something is, seen from the current side, so zooming and moving the map do not change what shows. It is back at All each time you open the map.

Except with the Default preset, the **Hide UI** button in the top right corner, or the H key, clears the map for a screenshot in three steps. The first hides the controls in that corner and leaves a plainer legend without the rows for busy lines, the second hides the title and the legend, and the third hides all names and signs as well. The next press brings everything back, and so does changing view or opening the map again. While something is hidden, point at the top right corner to use the controls there. The key is always H, even if you give the game's own Hide UI action another key. The game's **Hide labels** button is left out of the legend, but its key (X by default) still works.

Except with the Default preset, the map always has four views: North, East, South and West. It opens on the view the game would have chosen, and the game's camera rotation keys (Q and E by default) go round all four in either direction. The views the game makes itself keep its camera angle. The others look straight from their side and take in the whole resort, and name the trails and lifts that can be seen from there.

Except with the Default preset, the legend always shows the number and total length of runs beside each difficulty, in the game's units. A bowl is measured down its middle, so the lengths are approximate. The total length at the top of the legend is replaced with the sum of these, because the game measures bowls differently. With imperial units the game shows skiable acres there instead, which are left alone.

Closed trails always keep the game's dashes, without dots, arrows or glow.

## Requirements and compatibility

- Ski-E-O on 64-bit Windows.
- RE-UE4SS, the mod loader that Z's Mod Manager uses.

**Tested game build:** CL10101

When the game starts, the mod looks for the parts of the game it works with and checks that they are what it expects. After a game update it may therefore switch off one feature, or all of them, until the mod is updated. These checks lower the risk but cannot guarantee that the mod works with a future version of the game.

## Build from source

The repository holds the mod's own source. It does not include the game, the RE-UE4SS SDK, a complete CMake project or a built DLL. You need a working RE-UE4SS C++ mod project, with MinHook and a target named `BowlMapDiagnostic` (or your own equivalent).

1. Copy `src/dllmain.cpp` to `BowlMapDiagnostic/dllmain.cpp` in that project.
2. Build from the project's root folder:

   ```powershell
   cmake --build build --config Game__Shipping__Win64 --target BowlMapDiagnostic -- /p:VcpkgEnabled=false
   ```

3. Copy the built DLL to `mods/ResortMapBowlTweaks/dlls/main.dll` in the game's folder.
4. Copy `scripts/main.lua` to `mods/ResortMapBowlTweaks/Scripts/main.lua`, and `mod.ini` to `mods/ResortMapBowlTweaks/mod.ini`.
5. Restart the game.

`config/ResortMapViewTweaks.ini` is the settings file the mod creates by itself, so it does not have to be copied.

## Configuration

Everything up to `map_look` can be changed in the game's settings; the last four options are only here. To edit them, close the game and open `mods/ResortMapBowlTweaks/ResortMapViewTweaks.ini`. An option that is missing, for example because the INI is from an older version, uses its default.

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
| `easiest_way_down` | `default`, `shown` | `shown` | Light up the gentlest way down from the hub under the mouse. |
| `covered_lines` | `default`, `hidden` | `hidden` | Parts of trails and lifts behind a mountain, names there, and terrain parks mostly behind one. |
| `map_look` | `default`, `bright`, `painted` | `painted` | Colours of the landscape while the map is open; `painted` also paints the sky and the haze. |
| `light_color` | `#RRGGBB` | `#FFFFFF` | Light label colour, with the Painted Map and Custom presets. |
| `dark_color` | `#RRGGBB` | `#26262B` | Dark label colour, with the Painted Map and Custom presets. |
| `id_label_style` | `true`, `false` | `true` | How the mod finds the labels of bowls: by their place in the map's data, or by their exact name when false. Leave it on unless bowl names are styled wrongly. |
| `debug` | `true`, `false` | `false` | Write log files, for troubleshooting. |

Colours are sRGB hex values.

## Troubleshooting

If something does not show as it should, first check which preset is chosen, then close and reopen the Resort Map.

To report a problem, set `debug = true` in the INI, restart the game and open the Resort Map. The logs are written to `mods/ResortMapBowlTweaks/logs/`: `ResortMapViewTweaks.log` for the map and `ResortMapViewTweaks_UI.log` for the settings.

## Known issues

- After a future game update, the mod's settings may appear gold on the title screen instead of blue. This is cosmetic.
- After using the game's Settings -> Apply, opening Resort Map can sometimes require a second click. This has been reproduced with the mod disabled and is a vanilla Ski-E-O issue; the mod does not work around it.
- Bowls drawn with the Solid, Dashed or Hidden style have no row of their own in the map's legend.

## License

Resort Map View Tweaks is released under the Zero-Clause BSD Licence (0BSD).

You are free to use, modify, redistribute, incorporate or otherwise reuse this project's original code for any purpose, including commercial purposes, without seeking permission or providing attribution.

This software is provided as is, without warranty of any kind. The author provides no guarantee of compatibility with future Ski-E-O versions and undertakes no obligation to maintain, update or support the project.

See [LICENSE.md](LICENSE.md) for the full licence terms.
