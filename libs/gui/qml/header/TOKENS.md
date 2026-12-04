# Header strip tokens

The in-window strip above the chart. Values live in `HeaderTokens.qml`; colours mirror
`libs/gui/themes/ThemePalette.hpp` (the approved UI brief, section 5). New tokens are marked *new*.

## Colour

| Token | Hex | Use |
|---|---|---|
| `bg0` | `#0F1114` | plot background; fill of the open search field |
| `bg1` | `#1B1F24` | the strip |
| `bg2` | `#20252B` | pop-up panels (search results) |
| `hover` *new* | `#2B323B` | control fill on hover / open |
| `press` *new* | `#434C59` | control fill while pressed |
| `line` | `#2B3138` | strip bottom hairline, group dividers, slider track |
| `text` | `#E6EDF3` | symbol, values (tick, style, range, session), anything "on" or hovered (14.0:1 on bg1) |
| `text2` | `#B6C2CF` | toggles and choices that are off, icons (9.2:1) |
| `text3` | `#93A1AF` | captions, tags (COINBASE, AUTO), drop-down chevrons at rest, slider range (6.3:1) |
| `textOff` | `#6E7580` | disabled only (3.6:1) |
| `sel` + `selLine` | `#2A4A6A` + `#3A6A9A` | the one "on" look: fill, plus a 1 px border on toggles |
| `selHover` + `selLineHover` *new* | `#356088` + `#4A80B8` | "on" under the pointer |
| `accent` | `#00AAFF` | focus ring and caret only; never a fill (too close to bid cyan) |
| `warn` | `#E6C07B` | veiled-tick mark, with "!" |

No bid cyan, ask amber, green or red in the strip: those belong to the data.

## Type

Roboto Mono (bundled), native text rendering.

| Role | Size | Weight | Colour |
|---|---|---|---|
| Symbol | 15 px | Medium | `text` |
| Control | 13 px | Regular; Medium when on | `text2`; `text` when on, hovered or a value |
| Caption | 11 px | Regular | `text3` |

All three sizes sit on one baseline.

## Spacing and shape

| Token | Value |
|---|---|
| Strip height | 40 px + 1 px `line` at the bottom |
| Control height | 28 px (6 px above and below) |
| Radius | 4 px controls, 6 px pop-ups |
| Text button padding | 10 px left/right; segments (timeframes, modes) 8 px |
| Icon button | 28 x 28 px, 16 px icon drawn from straight lines on the pixel grid; stroke 1 px at 1x, 1.5 px on HiDPI |
| Chevron | 8 x 5 px; `text3` at rest, `text` on hover, `textOff` disabled |
| Range slider | 2 px `line` track, `text3` selected span, 12 px `text2` handles with a 1 px `bg1` ring |
| Gap inside a group | 2 px; caption to its control 6 px, 8 px before a caption |
| Group divider | 1 x 16 px `line`, 8 px each side |
| Strip side padding | 8 px |
| Borders | 1 px only: toggle "on" (`selLine`), focus and open search field (`accent`), pop-up (`line`) |
| Widths | whole pixels; actions keep 16 px clear of the scrolling controls |

## States

| State | Fill | Border | Text / icon |
|---|---|---|---|
| Rest | none | none | `text2` |
| Hover, menu open | `hover` | none | `text` |
| Pressed | `press` | none | `text` |
| On: layer toggle | `sel` | `selLine` | `text`, Medium |
| On: current timeframe | `sel` | none | `text`, Medium |
| On + hover | `selHover` | `selLineHover` (toggles) | `text` |
| Disabled | none | none | `textOff`; no hover |
| Disabled + on (toggles) | none | `line` | `textOff` |
| Keyboard focus | as above | 1 px `accent` ring | as above |

Motion: hover fill fades 80 ms. Nothing else moves.

## Order and overflow

Fixed order: symbol, layers, timeframe, tick, candle style, mode-specific (liquidity range or TPO
session/layout), then actions pinned right (layouts, screenshot, fullscreen, settings). When the strip
is too narrow, timeframes shorten first (all, then 1m 5m 15m 1h plus the current one and a "more"
chevron, then one drop-down). Then whichever of the mode-specific group and candle style does not
fit moves behind ">>"; the mode-specific group is kept first. Symbol, layers, timeframe and tick
never leave. While the search field is open the row makes room for it. With no chart attached only
symbol search, layouts, fullscreen and settings stay live (search is how a chart gets attached).
