# Header strip tokens

The in-window strip above the chart. Values live in `HeaderTokens.qml`; this is the one sheet.

## Colour

| Token | Hex | Use |
|---|---|---|
| `bg0` | `#0F1114` | plot background; the 3 px gutter under the strip; the open search field |
| `bg1` | `#0D0F12` | the strip (as dark as the plot) |
| `bg2` | `#111418` | pop-ups (search results) |
| `hover` | `#262C34` | control fill on hover / open |
| `press` | `#363E49` | control fill while pressed; search-field selection |
| `line` | `#1C2026` | group dividers inside the strip |
| `stripEdge` | `#5E6670` | the 1 px line under the strip, the only edge between strip and chart |
| `popupLine` | `#3A424C` | pop-up border |
| `menuHover` | `#252B33` | hovered or current pop-up row |
| `text` | `#E6EDF3` | symbol, values, checked choices |
| `text2` | `#9AA5B1` | layers and timeframes that are off (an off layer's mono icon), icons |
| `text3` | `#8A94A0` | captions, tags, chevrons |
| `textOff` | `#4A525B` | disabled only (a disabled layer's mono icon) |
| `onLayer` | `#F2A33A` | an on layer's mono icon (`monoAmber`) |
| `onLayerMark` | `#C58A1E` | every on layer's underline; the liquidity range's selected span |
| `onChoiceMark` | `#0E9EB4` | the current timeframe's underline |
| `markOff` | `#2A2F36` | the liquidity range's track outside the range |
| `accent` | `#00AAFF` | focus ring and caret only; never a fill |
| `warn` | `#E6C07B` | veiled-tick mark, with "!" |

Amber layer and teal timeframe marks are 2 px underlines; amber also marks the range span. None is a fill.

## Type

Roboto Mono (bundled), native text rendering. All sizes sit on one baseline.

| Role | Size | Weight | Colour |
|---|---|---|---|
| Symbol | 15 px | Medium | `text` |
| Control | 13 px | Regular; Medium when on | see States |
| Caption | 11 px, capitals, 0.8 px letter spacing | Regular | `text3` |

Captions: TICK, BARS (candle style), LIQ, SESSION, LAYOUT. A caption sits 10 px from its value.

## Spacing and shape

| Token | Value |
|---|---|
| Strip height | 40 px + 1 px `stripEdge`, then a 3 px `bg0` gutter before the plot |
| Control height | 28 px (6 px above and below) |
| Radius | 4 px controls, 6 px pop-ups |
| Text button padding | 10 px left/right; segments (timeframes, layers) 8 px |
| Icon button | 28 x 28 px, 16 px icon from straight lines on the pixel grid; stroke 1 px at 1x, 1.5 px on HiDPI |
| Layer button | 28 x 28 px, 20 px layer icon (4 px each side) |
| Chevron | 9 x 5 px; `text3` at rest, `text` on hover, `textOff` disabled; ">>" draws `text` |
| Range slider | 130 px; 2 px `markOff` track, `onLayerMark` span, 12 px `text2` handles with a 1 px `bg1` ring |
| Gap inside a group | 2 px |
| Group divider | 1 x 16 px `line`, 8 px each side |
| Strip side padding | 8 px |
| Underline | 2 px, under the text, its bottom on the strip's bottom edge |

## States

| State | Look |
|---|---|
| Layer off | its icon off (Layer icons below) |
| Timeframe off | `text2`, Regular |
| Layer on | its icon on (Layer icons below), `onLayerMark` underline |
| Current timeframe | `text`, Medium, `onChoiceMark` underline |
| Hover / pressed | fill `hover` / `press`; a layer, timeframe or icon keeps its ink, so hover never looks like on |
| Disabled | `textOff` (a layer: its mono icon in `textOff`), no underline, no hover |
| Keyboard focus | 1 px `accent` ring |

There are no boxes for "on". Motion: hover fill fades 80 ms. Nothing else moves.

## Layer icons

The layer buttons (Candles, Heatmap, Extend, Footprint, MP) are icons, not words: the owner's
SVG set in `resources/icons/header/{color,mono}` (24 x 24 viewBox, drawn at 20 px and rasterised at
device pixels by `HeaderSvgIcon`). The old word is the tooltip and the accessible name. The mono
set ships white and is tinted with the button's ink. `headerIconStyle` (chart menu > Header icons)
is the owner's live A/B:

| Style | On | Off |
|---|---|---|
| `colorWhenOn` (default) | colour icon | mono, `text2` |
| `monoAmber` | mono, `onLayer` | mono, `text2` |
| `allColor` | colour icon | colour icon at 45% opacity |

Every style keeps the `onLayerMark` underline for on and draws a disabled button as mono `textOff`.
MP's options menu shows the set's colour icons on its Squares, Session and Naked levels headings.

## Order and overflow

Fixed order: symbol, layers (Heatmap's Extend toggle right after it, disabled while the heatmap
is off; MP's options chevron right after MP while MP is on), timeframe, tick,
candle style, mode-specific (the liquidity range), then actions pinned right (layouts, screenshot, fullscreen, settings). When the strip
is too narrow, timeframes shorten first (all, then 1m 5m 15m 1h plus the current one and a "more"
chevron, then one drop-down). Then whichever of the mode-specific group and candle style does not
fit moves behind ">>"; the mode-specific group is kept first. Symbol, layers, timeframe and tick
never leave. While the search field is open the row makes room for it. With no chart attached only
symbol search, layouts, fullscreen and settings stay live (search is how a chart gets attached).
