# Header strip tokens

The in-window strip above the chart. Values live in `HeaderTokens.qml`; this is the one sheet.

## Colour

| Token | Hex | Use |
|---|---|---|
| `bg0` | `#0F1114` | plot background; the 3 px gutter under the strip; the open search field |
| `bg1` | `#0D0F12` | the strip (as dark as the plot) |
| `bg2` | `#111418` | pop-ups (search results, every menu) |
| `hover` | `#262C34` | control fill on hover / open |
| `press` | `#363E49` | control fill, or a menu row, while pressed; search-field selection |
| `line` | `#1C2026` | group dividers inside the strip |
| `stripEdge` | `#5E6670` | the 1 px line under the strip, the only edge between strip and chart |
| `popupLine` | `#3A424C` | pop-up border |
| `menuHover` | `#252B33` | hovered or current pop-up row |
| `text` | `#E6EDF3` | symbol, values, checked choices, menu entries and their check marks |
| `text2` | `#9AA5B1` | timeframes that are off, icons, chevrons, a menu row's current value, the range's handles |
| `text3` | `#8A94A0` | tags, menu check boxes, disabled menu entries and headings |
| `textOff` | `#4A525B` | disabled only (a disabled menu check box, a disabled checked menu icon's underline) |
| `onLayerMark` | `#C58A1E` | every on layer's underline, a checked menu icon's underline; the liquidity range's selected span |
| `onChoiceMark` | `#0E9EB4` | the current timeframe's underline |
| `markOff` | `#2A2F36` | the liquidity range's track outside the range |
| `accent` | `#00AAFF` | focus ring (a menu row's too, while the keyboard moves it) and caret only; never a fill |
| `warn` | `#E6C07B` | veiled-tick mark, "!" on the Heatmap chevron |

Amber layer and teal timeframe marks are 2 px underlines; amber also marks the range span. None is a fill.

## Type

Roboto Mono (bundled), native text rendering. All sizes sit on one baseline.

| Role | Size | Weight | Colour |
|---|---|---|---|
| Symbol | 15 px | Medium | `text` |
| Control | 13 px | Regular; Medium when on | see States |
| Tag | 11 px | Regular | `text3` |

The strip has no captions: the values they named (tick, candle style, liquidity range) are in the
layer menus.

## Spacing and shape

| Token | Value |
|---|---|
| Strip height | 40 px + 1 px `stripEdge`, then a 3 px `bg0` gutter before the plot |
| Control height | 28 px (6 px above and below) |
| Radius | 4 px controls, 6 px pop-ups |
| Text button padding | 10 px left/right; segments (timeframes, layers) 8 px |
| Icon button | 28 x 28 px, 16 px icon from straight lines on the pixel grid; stroke 1 px at 1x, 1.5 px on HiDPI |
| Layer button | 28 x 28 px, 20 px layer icon (4 px each side) |
| Disabled icon | `iconOffOpacity` 0.35: a disabled layer or menu icon keeps its colours, dimmed |
| Chevron | 9 x 5 px, 1.5 px stroke; `text2` at rest, `text` on hover and while its menu is open (it then points up), `textOff` disabled |
| Layer chevron | 21 x 28 px, text-free, right after its layer icon (2 px gap); a warning adds an 11 px bold "!" over its top right, no width |
| Range slider (Heatmap menu) | 130 px; 2 px `markOff` track, `onLayerMark` span, 12 px `text2` handles with a 1 px `bg2` ring |
| Gap inside a group | 2 px |
| Group divider | 1 x 16 px `line`, 8 px each side |
| Strip side padding | 8 px |
| Underline | 2 px, under the text, its bottom on the strip's bottom edge |

## States

| State | Look |
|---|---|
| Layer off | its colour icon, no underline (Layer icons below) |
| Timeframe off | `text2`, Regular |
| Layer on | its colour icon, `onLayerMark` underline |
| Current timeframe | `text`, Medium, `onChoiceMark` underline |
| Hover / pressed | fill `hover` / `press`; a layer, timeframe or icon keeps its ink, so hover never looks like on |
| Menu open | the control that opened it keeps the `hover` fill; its chevron points up |
| Disabled | `textOff` (a layer: its colour icon at `iconOffOpacity`), no underline, no hover |
| Keyboard focus | 1 px `accent` ring |

There are no boxes for "on". Motion: hover fill fades 80 ms. Nothing else moves.

## Layer icons

The layer buttons (Candles, Heatmap, Footprint, MP) are icons, not words: the owner's SVG set in
`resources/icons/header/color` (24 x 24 viewBox, drawn at 20 px and rasterised at device pixels by
`HeaderSvgIcon`). The old word is the tooltip and the accessible name. Icons are always in their
own colours, in the strip and in the menus: the amber underline alone says on.

| State | Icon |
|---|---|
| On | colour icon, `onLayerMark` underline |
| Off | colour icon, no underline |
| Disabled | colour icon at `iconOffOpacity` (0.35), no underline |

The Candles icon shows the candle style: `candles` (Candle), `candles-hollow` (Hollow),
`candles-line` (Line). `candles-hollow` and `candles-line` are conductor placeholders drawn in the
owner's style (24-unit grid, 1.5-unit strokes, the set's red `#F6465D` and green `#2EBD85`); the
owner may replace them. MP's options menu shows the set's colour icons on its Squares, Session and
Naked levels headings.

A choice whose name has an icon in the set shows the icon instead of the name (owner 2026-12-09):
`addIconChoice` (`HeaderSvgIcon.hpp`) makes a combo item icon-only at 16 px, with the name as its
tooltip and accessible text and, while current, as the closed combo's accessible name. Without the
SVG the item is the name, so adding the file is the whole change. Settings > Chart > Candles >
Style uses it for Candle, Hollow and Line.

## Layer menus

Each layer's chevron opens its options as a native QMenu under the chevron, live while the layer
is off (only a detached chart turns them off):

| Layer | Menu |
|---|---|
| Candles | Candle, Hollow, Line (one of three, each with its icon) |
| Heatmap | Extend to price axis (checkable, the extend icon); Tick size >; the liquidity range (Auto fit or Fixed, slider and value); Palette > |
| Footprint | Numbers, Tick size >; Fill >, Brightness scale >, Candle >, Dust threshold > |
| MP | Measure, Squares, Session, Naked levels (sections) |

Each ends with its settings entry ("Heatmap settings…"; Candles has Candle and Volume settings),
which opens that section of the chart settings and stays live without a chart.

Heatmap sets the resting order grid. Footprint has its own Tick size submenu for Adaptive
grouping or a manual price per row. Both show the active value on the parent entry.

Tick and Palette have no icon yet. To give one an icon, add its SVG as
`resources/icons/header/color/tick.svg` or `palette.svg`: 24 x 24 viewBox, in colour, drawn like
the set (the menu shows it at 16 px). That file is the whole change: the build takes it when it
exists (`libs/gui/CMakeLists.txt`, the optional icons) and the entry shows it. The veiled-tick warning is the Heatmap chevron's "!" and the last line of its
tooltip.

The **Chart menu** button sits immediately to the right of **Fullscreen**. Its menu
groups settings and their sections, order flow panes, overlays and labels with their
parameters, then Layouts, Utilities and Diagnostics.
The complete menu (Shift+F10) holds all of it, the layer menus included.

## Menus

Every QMenu in the app is the header's pop-up, through one Qt stylesheet
(`libs/gui/themes/HeaderMenuStyle.cpp`, part of the shell theme). Keyboard and focus stay Qt's.

| Part | Look | Token |
|---|---|---|
| Pop-up | fill, 1 px border, 6 px radius, 4 px padding | `bg2`, `popupLine`, `popupRadius` |
| Entry | 6 px above and below, text at 30 px; 4 px radius fill when current, `press` while the button is held | `text`, `menuHover`, `press`, `radius` |
| Keyboard focus | 1 px ring on the current entry once a key moves it, gone when the pointer does (header menus) | `accent` |
| Current value | on a submenu's row, right-aligned 24 px from the edge with its unit; shortcuts too (header menus, `HeaderMenu`) | `text2`; disabled `text3` |
| Disabled entry, section heading | text | `text3` |
| Check box | an independent switch: 12 px, 1 px border, 2 px radius; checked: `text` border and check mark | `text3`, `text`; disabled `textOff` |
| Radio dot | one choice of several (an exclusive action group): the same box as a circle; chosen: `text` border and a 6 px dot | `text3`, `text`; disabled `textOff` |
| Icon | 16 px at the check box's column: the colour SVG; disabled at `iconOffOpacity` | |
| Checked icon | a checkable entry with an icon shows it in place of the box; checked: a 2 px underline the icon's width, 2 px under it (the strip's "on") | `onLayerMark`; disabled `textOff` |
| Submenu arrow | 6 x 8 px, 1.5 px stroke like the strip's chevrons, 9 px from the edge (`menu_chevron.svg`, `_on`, `_off`) | `text2`; current `text`, disabled `textOff` |
| Separator | 1 px, 8 px from each side | `line` |

## Pointer

One icon button immediately left of Candles, the layer buttons' size (20 px SVG in the 28 px
control, the layers' 2 px gap), no divider of its own. Its icon is the active mode: `crosshair`
while the crosshair is on, `arrow` while the regular pointer is; `resources/icons/header/color`,
drawn in the set's style (24-unit grid, 1.5-unit strokes, `text2` ink, the set's cyan). Every
click, Space or Return switches to the other mode, so it carries no underline. It shows and sets
the chart setting `crosshair` (Settings > Chart > Crosshair). Tooltip and accessible name say
the mode and the action: "Crosshair pointer: click for the regular arrow" / "Pointer: crosshair,
activate for the arrow", and the arrow's counterparts. Live only with a chart attached.

## Candle magnet

One split control (`MagnetButton.qml`) immediately right of Drawings, 2 px gap: the icon button
(`magnet`, a 16 px stroke horseshoe), 28 x 28 px, and a 21 x 28 px chevron against it with no gap,
so the two read as one. The horseshoe is a mode of the chart: on shows the layers' `onLayerMark`
underline and `text` ink, off `text2`. A click, Space or Return switches it. A click takes no focus, so an armed level stays
armed. The width never changes. The tooltip says what it snaps, the strength and its reach, and
while on why it may not: no Candle or Hollow candles, or candles beside footprint cells. Shown and
live with Drawings.

The chevron opens the strength, like Drawings a pop-up in the scene (`bg2`, `popupLine`, 168 px,
32 px rows): Weak and Strong with the menus' radio dot, the reach right-aligned in `text2`. The dot
shows the current strength while the magnet is off too. A choice also turns the magnet on; Escape
or a click elsewhere changes nothing. Opened by a key, the current row has the `accent` ring
and rows ignore the pointer's hover, though a click still picks.
Closing gives the keyboard back to the plot after a click, to the chevron after a key.

## Order and fit

Fixed order: symbol, the pointer, the layers (each icon and its chevron), timeframes, then the
actions pinned right (Drawings and the candle magnet where the chart can draw, layouts, screenshot,
fullscreen, settings). Nothing else is on the strip and nothing ever
moves behind a ">>" (there is none): when the strip is too narrow only the timeframes shorten
(all, then 1m 5m 15m 1h plus the current one and a "more" chevron, then one drop-down), and below
the fixed controls' width they scroll. The strip is the same in every layer mode. While the search
field is open the row makes room for it. With no chart attached only symbol search, layouts,
fullscreen and settings stay live (search is how a chart gets attached).

Fit table (test FitTableAtTheOwnersWidths), against the icon strip at 45a11f3c (with Extend, Tick,
Bars and LIQ on the strip):

| Width | 45a11f3c | Now |
|---|---|---|
| 1920 | everything | every timeframe |
| 1280 | four favourites | every timeframe |
| 1146 | one drop-down | every timeframe |
| 1100 | four favourites, LIQ behind >> | every timeframe |
| 900 | one drop-down, LIQ behind >> | every timeframe |

Every timeframe shows down to 830 px, the four favourites down to 728 px; below that one
drop-down. The fixed controls scroll below 580 px (the dock's minimum is 480 px). (The pointer
toggle added 30 px: 800, 698 and 550 px before it.) These widths are the strip without Drawings and
the magnet; with them the timeframes shorten that much earlier, the magnet's share being 51 px
(30 px for the horseshoe, 21 px for its chevron).
