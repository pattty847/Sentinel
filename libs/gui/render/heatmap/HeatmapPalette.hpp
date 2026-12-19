#pragma once
// Heatmap colour palettes of the GPU path (HeatmapTileNode, heatmap_display.frag).
// They keep the colours of the retired legacy renderer (deleted in S8a), so the
// "legacy" names below are the reference the GPU colours were matched to (S6 plan
// section 4, owner decision 4). The 512-texel palette image is sampled with
// linear filtering: bids in the left half, asks in the right.
//
// Tick brightness: a coarser tick sums the sizes of the finer rows it covers, so
// the same book reads brighter at every step up the tick ladder. The sensitivity
// min/max apply at the symbol's reference tick Tref (the {1,2,5}x10^k step nearest
// one basis point of its reference price, latched per symbol by HeatmapGpuLayer);
// a grid drawn at tick T is coloured with that window scaled by (T / Tref)^k in
// size: in code space both ends shift by k * log2(T / Tref) * codesPerOctave, the
// range stays. The window belongs to the grid being drawn (each picture of a
// crossfade or hold, and the labels of the tick they describe), never the frame.
// k = 0, or an unknown Tref (0), is the uncorrected window bit for bit.
#include "heatmap/HeatmapChartSettings.hpp"
#include "servermodel/RecordingCodec.hpp"
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace heatmap::gpu {
struct PaletteStop {
    float position = 0;
    int r = 0, g = 0, b = 0;
};
struct PaletteGradients {
    std::vector<PaletteStop> bid, ask;
    float gamma = 2.0f; // curve applied to the gradient position
    bool fadeFromTransparent = false; // built-ins fade their first colour over the chart
};
// Legacy tone mapping of a code's magnitude (heatmap.gamma/contrast/shader_floor).
struct PaletteTone {
    float gamma = 1.05f, contrast = 1.15f, floor = 0.01f;
    bool operator==(const PaletteTone &) const = default;
};
constexpr int kPaletteWidth = 512;
using PaletteTexels = std::array<uint8_t, kPaletteWidth * 4>; // RGBA8, texel i at 4 * i
struct HeatmapPalette {
    PaletteTexels texels{};
    PaletteTone tone;
};

// The gradients the legacy renderer draws before any preset is chosen.
PaletteGradients legacyDefaultGradients();
// The five legacy presets (Electric, Fire, Ocean, Monochrome, Matrix); nullopt otherwise.
std::optional<PaletteGradients> presetGradients(std::string_view name);
// A chart's palette: its preset, or Custom from its bid/ask gradients (gamma 2,
// as the legacy renderer's default; #RRGGBBAA alpha is ignored). An unknown
// preset or an unparsable custom gradient falls back to Electric.
PaletteGradients gradientsFor(const HeatmapChartSettings &settings);
// Straight RGBA. The shader premultiplies after sampling.
PaletteTexels paletteTexels(const PaletteGradients &gradients);
std::shared_ptr<const HeatmapPalette> makePalette(const PaletteGradients &gradients, PaletteTone tone);
// Code normalization of the recording palette: [loCode, loCode + range] maps to
// [0, 1] (legacy params3.y/z; the GPU DrawStyle codeFloor/codeRange).
struct CodeWindow {
    float floor = 0, range = 1;
};
CodeWindow codeWindow(double sensitivityMin, double sensitivityMax, double sizeFloor = 1e-6,
                      double codesPerOctave = 819.0);
// Default k; SENTINEL_HEATMAP_TICK_BRIGHTNESS overrides it with a finite number in
// [0, kMaxTickBrightness] (anything else keeps the default).
inline constexpr double kDefaultTickBrightness = 0.7;
inline constexpr double kMaxTickBrightness = 1.5;
// The exponent an env value gives; *valid (optional) is false when a set value
// was rejected. nullptr or an empty value: the default, valid.
double parseTickBrightness(const char *value, bool *valid = nullptr);
// k for this process: SENTINEL_HEATMAP_TICK_BRIGHTNESS read once (logged once).
double tickBrightnessExponent();
// Tref for a reference price: the {1,2,5}x10^k step nearest one basis point of it
// (sentinel::roller::nearestOneTwoFive); 0 while the price is unknown.
double referenceTickFor(double referencePrice);
struct TickBrightness {
    double referenceTick = 0;    // price; 0: unknown (no correction)
    double exponent = 0;         // k
    double codesPerOctave = 819; // of the codes being coloured (the display scale)
    bool operator==(const TickBrightness &) const = default;
};
// The window of a grid drawn at `tick` (price): `reference` shifted by
// k * log2(tick / Tref) * codesPerOctave codes; `reference` itself when k is 0,
// Tref is unknown or the tick is not a positive finite price.
CodeWindow windowAtTick(CodeWindow reference, double tick, const TickBrightness &brightness);
// The same correction in size: (tick / Tref)^k, 1 when there is none. A cell of size
// s at `tick` is coloured as s / factor would be at the reference tick.
double tickSizeFactor(double tick, const TickBrightness &brightness);
// Quantized display scale from the advertised product size floor. The recording
// code count is a format limit, not an estimate of actual book sizes.
recording::SizeScale displaySizeScale(double recordingFloor);

// CPU reference of heatmap_display.frag in recording mode (a nonzero code
// without the unknown marker), sampling the palette with linear filtering:
// premultiplied RGBA in [0, 1]. Tests compare both renderers against it.
std::array<float, 4> legacyRecordingColor(uint16_t cell, CodeWindow window, const HeatmapPalette &palette,
                                          float opacity = 1.0f);
} // namespace heatmap::gpu
