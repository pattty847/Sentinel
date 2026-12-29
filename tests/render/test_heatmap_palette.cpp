#include "render/heatmap/HeatmapPalette.hpp"
#include "../support/TestPaths.hpp"
#include <QFile>
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>
#include <utility>
#include <set>

namespace {
using namespace heatmap::gpu;
TEST(HeatmapPalette, BuiltInsFadeToTheChartOnBothSides) {
    for (const auto name : {"Tide", "Electric", "Fire", "Ocean", "Monochrome", "Matrix"}) {
        SCOPED_TRACE(name);
        ASSERT_TRUE(presetGradients(name).has_value());
        const auto g = presetGradients(name).value();
        const auto pixels = paletteTexels(g);
        const auto opaque = paletteTexels({g.bid, g.ask, g.gamma});
        for (int base : {0, 256}) {
            SCOPED_TRACE(base);
            const auto &first = (base ? g.ask : g.bid)[1];
            ASSERT_EQ(pixels[4 * base + 3], 0);
            EXPECT_EQ(pixels[4 * (base + 255) + 3], 255);
            for (int i = base; i < base + 256; ++i) {
                SCOPED_TRACE(i);
                const int offset = i * 4;
                const float x = (2 * i - (base ? 511 : 0)) / 511.0f;
                const float fraction = std::pow(x, g.gamma) / first.position;
                if (fraction >= 1) {
                    for (int c = 0; c < 4; ++c) EXPECT_EQ(pixels[offset + c], opaque[offset + c]);
                    continue;
                }
                const int alpha = pixels[offset + 3];
                EXPECT_NEAR(alpha, fraction * 255, 0.501);
                EXPECT_EQ(pixels[offset], first.r);
                EXPECT_EQ(pixels[offset + 1], first.g);
                EXPECT_EQ(pixels[offset + 2], first.b);
                for (int c = 0; c < 3; ++c)
                    EXPECT_NEAR(pixels[offset + c] * alpha / 255.0, opaque[offset + c], 1.2);
            }
        }
    }
}

TEST(HeatmapPalette, TideSeparatesSidesAndOrdersLightOverTheDarkChart) {
    heatmap::HeatmapChartSettings settings;
    ASSERT_EQ(settings.palettePreset, "Tide");
    const auto palette = makePalette(gradientsFor(settings), {});
    constexpr std::array<double, 3> background{15, 17, 20};
    for (const int side : {0, 0x8000}) {
        double previous = 0;
        for (int code = 0; code <= 256; ++code) {
            auto sample = legacyRecordingColor(side | code, {0, 256}, *palette);
            if (code == 0) EXPECT_EQ(sample, (std::array<float, 4>{}));
            if (code == 48) EXPECT_GT(sample[3], 0.01f);
            if (code == 256) EXPECT_GT((side ? 1 : -1) * (sample[0] - sample[2]), 0.35f);
            auto linear = [&](size_t i) {
                const double x = sample[i] + (1.0 - sample[3]) * background[i] / 255;
                return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
            };
            const double light = 0.2126 * linear(0) + 0.7152 * linear(1) + 0.0722 * linear(2);
            EXPECT_GE(light + 1e-6, previous) << side << " at " << code;
            previous = light;
        }
    }
}

TEST(HeatmapPalette, TransparentCustomLowFollowsTheChartWithoutDarkeningTheOtherSide) {
    heatmap::HeatmapChartSettings settings;
    settings.palettePreset = "Custom";
    settings.bidGradient = {{0, "#00000000"}, {.25, "#60bfe0"}, {1, "#e0f8ff"}};
    settings.askGradient = {{0, "#443322"}, {1, "#ffaa77"}};
    const auto px = paletteTexels(gradientsFor(settings));
    EXPECT_EQ(px[3], 0);
    EXPECT_EQ(px[256 * 4 + 3], 255);
    EXPECT_EQ(px[256 * 4], 0x44);
    EXPECT_NEAR(px[64 * 4 + 3], 64, 1);
    EXPECT_EQ(px[64 * 4], 0x60);
    EXPECT_EQ(px[64 * 4 + 1], 0xbf);
    EXPECT_EQ(px[64 * 4 + 2], 0xe0);
}

TEST(HeatmapPalette, CustomBlackAndLegacyGradientsStayOpaque) {
    heatmap::HeatmapChartSettings settings;
    settings.palettePreset = "Custom";
    settings.bidGradient = {{0, "#000000"}, {1, "#00ffff"}};
    settings.askGradient = {{0, "#000000"}, {1, "#ffc800"}};
    const auto custom = paletteTexels(gradientsFor(settings));
    const auto legacy = paletteTexels(legacyDefaultGradients());
    for (int i = 0; i < kPaletteWidth; ++i) {
        EXPECT_EQ(custom[4 * i + 3], 255);
        EXPECT_EQ(legacy[4 * i + 3], 255);
    }
    for (int base : {0, 256})
        for (int c = 0; c < 3; ++c) EXPECT_EQ(custom[4 * base + c], 0);
}

TEST(HeatmapPalette, RecordingFloorSelectsProductDisplayOctave) {
    const double base = recording::SizeScale{}.floor;
    const std::array<std::pair<const char *, double>, 7> products{{
        {"BTC/ETH/SOL/AVAX", 1e-8}, {"synthetic BTC", base}, {"FARTCOIN", 0.01},
        {"DOGE", 0.1}, {"PEPE", 1.0}, {"small alternate grid", 1e-7},
        {"invalid grid", 0.0}}};
    const std::array<int, 7> octaves{0, 0, 2, 2, 3, 0, 0};
    for (size_t i = 0; i < products.size(); ++i)
        EXPECT_DOUBLE_EQ(displaySizeScale(products[i].second).floor,
                         base * std::pow(1024.0, octaves[i])) << products[i].first;
}
TEST(HeatmapPalette, ProductDisplayScaleKeepsGradientsAcrossPresetsAndTones) {
    for (const auto &[recordingFloor, sizes] : {
             std::pair{1e-8, std::array<double, 5>{0.01, 0.1, 1, 10, 50}},
             std::pair{1.0, std::array<double, 5>{1e9, 3e9, 1e10, 3e10, 1e11}}}) {
        const auto scale = displaySizeScale(recordingFloor);
        const double relative = scale.floor / recording::SizeScale{}.floor;
        const auto window = codeWindow(0.05 * relative, 50 * relative, scale.floor, scale.codesPerOctave);
        std::set<uint16_t> codes;
        for (double size : sizes) codes.insert(recording::encodeSize(size, scale));
        EXPECT_EQ(codes.size(), sizes.size());
        for (const auto preset : {"Tide", "Electric", "Fire", "Ocean", "Monochrome", "Matrix", "Custom"}) {
            heatmap::HeatmapChartSettings settings;
            settings.palettePreset = preset;
            const auto gradients = gradientsFor(settings);
            for (const PaletteTone tone : {PaletteTone{}, PaletteTone{0.85f, 1.6f, 0.0f},
                                           PaletteTone{1.4f, 0.9f, 0.02f}}) {
                const auto palette = makePalette(gradients, tone);
                for (bool ask : {false, true}) {
                    std::set<std::array<int, 4>> colours;
                    for (double size : sizes) {
                        const auto code = recording::encodeSize(size, scale);
                        const auto rgba = legacyRecordingColor(code | (ask ? 0x8000u : 0u), window, *palette);
                        colours.insert({int(rgba[0] * 255), int(rgba[1] * 255), int(rgba[2] * 255), int(rgba[3] * 255)});
                    }
                    EXPECT_GE(colours.size(), 3u) << preset << " ask=" << ask;
                }
            }
        }
    }
}
HeatmapPalette testPalette() {
    HeatmapPalette palette;
    // Codes 128..384 with range 512 produce adjusted 0..1 exactly, including
    // adjusted zero from a nonzero magnitude (zero codes remain transparent).
    palette.tone = {1.0f, 2.0f, 0.0f};
    for (int i = 0; i < kPaletteWidth; ++i) {
        palette.texels[i * 4] = uint8_t(i % 256);
        palette.texels[i * 4 + 1] = uint8_t((i * 37) % 256);
        palette.texels[i * 4 + 2] = uint8_t(i < 256 ? 41 : 213);
        palette.texels[i * 4 + 3] = 255;
    }
    return palette;
}

// A4: mutation: restore a*0.49 / 0.51+a*0.49 in the CPU helper. Distinct
// endpoint texels expose the unreachable bid top / ask bottom and half bleed.
TEST(HeatmapPalette, BothHalvesReachTheirFirstAndLastTexelCentres) {
    const auto palette = testPalette();
    for (const bool ask : {false, true}) {
        for (const bool last : {false, true}) {
            const uint16_t code = last ? 384 : 128;
            const auto color = legacyRecordingColor(code | (ask ? 0x8000u : 0u), {0, 512}, palette);
            const int texel = (ask ? 256 : 0) + (last ? 255 : 0);
            for (int c = 0; c < 4; ++c)
                EXPECT_FLOAT_EQ(color[c], palette.texels[texel * 4 + c] / 255.0f)
                    << "ask=" << ask << " adjusted=" << last << " channel=" << c;
        }
    }
}

TEST(HeatmapPalette, CpuLinearSamplingMatchesTheTexelCentreFormula) {
    const auto palette = testPalette();
    for (const bool ask : {false, true}) {
        for (const uint16_t code : {128, 160, 256, 352, 384}) {
            const float a = float(code - 128) / 256.0f;
            const float coord = float(ask ? 256 : 0) + a * 255.0f;
            const int lo = int(std::floor(coord));
            const int hi = std::min(lo + 1, ask ? 511 : 255);
            const float weight = coord - lo;
            const float opacity = 0.625f;
            const auto actual = legacyRecordingColor(code | (ask ? 0x8000u : 0u), {0, 512}, palette, opacity);
            for (int c = 0; c < 3; ++c) {
                const float expected =
                    (palette.texels[lo * 4 + c] * (1.0f - weight) + palette.texels[hi * 4 + c] * weight) /
                    255.0f * opacity;
                EXPECT_NEAR(actual[c], expected, 1e-7f) << "ask=" << ask << " adjusted=" << a;
            }
            EXPECT_FLOAT_EQ(actual[3], opacity);
        }
    }
}

// Tick brightness: the reference tick is the {1,2,5}x10^k step nearest one basis
// point of the reference price (arithmetic distance, ties upward), as the roller's
// near tick before its product overrides.
TEST(HeatmapTickBrightness, ReferenceTickIsTheStepNearestOneBasisPoint) {
    EXPECT_DOUBLE_EQ(referenceTickFor(90'000), 10) << "BTC: 9 -> $10";
    EXPECT_DOUBLE_EQ(referenceTickFor(3'500), 0.5) << "ETH: 0.35 -> $0.5";
    EXPECT_DOUBLE_EQ(referenceTickFor(0.40), 0.00005) << "DOGE: 0.00004 -> 0.00005";
    EXPECT_DOUBLE_EQ(referenceTickFor(200), 0.02) << "SOL: 0.02 -> $0.02";
    EXPECT_DOUBLE_EQ(referenceTickFor(15'000), 2) << "tie 1.5 between $1 and $2: upward";
    EXPECT_DOUBLE_EQ(referenceTickFor(35'000), 5) << "tie 3.5 between $2 and $5: upward";
    EXPECT_DOUBLE_EQ(referenceTickFor(25'000), 2) << "2.5 is nearer $2";
    EXPECT_DOUBLE_EQ(referenceTickFor(95'000), 10) << "9.5 is nearer $10 than $5";
    for (const double unknown : {0.0, -1.0, std::nan(""), double(INFINITY)})
        EXPECT_EQ(referenceTickFor(unknown), 0) << unknown << ": no reference, no correction";
}

// Both ends shift by k * log2(T / Tref) * codesPerOctave codes; the range stays.
TEST(HeatmapTickBrightness, TheWindowShiftsByKOctavesPerDoublingOfTheTick) {
    const CodeWindow reference = codeWindow(0.05, 50);
    const TickBrightness brightness{10, 0.7, 819};
    for (const auto &[ratio, shift] : {std::pair{1.0, 0.0}, std::pair{2.5, 757.8613767989248},
                                       std::pair{10.0, 1904.4613767989247}, std::pair{0.5, -573.3}}) {
        SCOPED_TRACE(ratio);
        const CodeWindow w = windowAtTick(reference, 10 * ratio, brightness);
        EXPECT_FLOAT_EQ(w.floor - reference.floor, float(shift));
        EXPECT_NEAR(w.floor, reference.floor + 0.7 * std::log2(ratio) * 819, 1e-3);
        EXPECT_EQ(w.range, reference.range);
        EXPECT_NEAR(tickSizeFactor(10 * ratio, brightness), std::pow(ratio, 0.7), 1e-12);
    }
    EXPECT_EQ(windowAtTick(reference, 10, brightness).floor, reference.floor) << "T = Tref: no shift at all";
    // The display scale's octave decides the codes of a doubling.
    EXPECT_FLOAT_EQ(windowAtTick(reference, 20, {10, 1.0, 500}).floor - reference.floor, 500.0f);
}

// k = 0, an unknown reference tick or no drawn tick reproduce the uncorrected window bit for bit.
TEST(HeatmapTickBrightness, NoCorrectionIsTheOldWindowBitForBit) {
    const CodeWindow reference = codeWindow(0.013, 7.7);
    auto same = [&](CodeWindow w) {
        return std::memcmp(&w.floor, &reference.floor, sizeof(float)) == 0 &&
               std::memcmp(&w.range, &reference.range, sizeof(float)) == 0;
    };
    for (const double tick : {0.00005, 0.5, 1.0, 2.5, 10.0, 250.0, 1e6}) {
        SCOPED_TRACE(tick);
        EXPECT_TRUE(same(windowAtTick(reference, tick, {10, 0.0, 819}))) << "k = 0";
        EXPECT_TRUE(same(windowAtTick(reference, tick, {0, 0.7, 819}))) << "reference tick unknown";
        EXPECT_EQ(tickSizeFactor(tick, {10, 0.0, 819}), 1.0);
    }
    for (const double tick : {0.0, -1.0, std::nan(""), double(INFINITY)})
        EXPECT_TRUE(same(windowAtTick(reference, tick, {10, 0.7, 819}))) << tick;
}

// The point of the correction, on the CPU reference: a book drawn at T = 10 Tref whose
// cells sum (T / Tref)^k times the size colours as the same book at the reference tick.
TEST(HeatmapTickBrightness, ACoarserTickOfTheScaledBookColoursAsTheReference) {
    const auto palette = makePalette(legacyDefaultGradients(), {});
    const CodeWindow reference = codeWindow(0.05, 50);
    const TickBrightness brightness{10, 0.7, 819};
    for (const double ratio : {0.5, 2.5, 10.0, 25.0}) {
        const CodeWindow drawn = windowAtTick(reference, 10 * ratio, brightness);
        const double factor = tickSizeFactor(10 * ratio, brightness);
        for (const double size : {0.08, 0.5, 3.0, 20.0}) {
            SCOPED_TRACE(std::to_string(ratio) + " x, size " + std::to_string(size));
            const auto want = legacyRecordingColor(recording::encodeSize(size), reference, *palette);
            const auto got = legacyRecordingColor(recording::encodeSize(size * factor), drawn, *palette);
            for (int c = 0; c < 4; ++c) EXPECT_NEAR(got[c], want[c], 2.0 / 255) << c;
            if (ratio > 1) { // uncorrected, the coarser tick reads brighter
                const auto raw = legacyRecordingColor(recording::encodeSize(size * factor), reference, *palette);
                EXPECT_GT(raw[0] + raw[1] + raw[2], want[0] + want[1] + want[2]);
            }
        }
    }
}

// SENTINEL_HEATMAP_TICK_BRIGHTNESS: a finite number in [0, 1.5]; anything else is the default.
TEST(HeatmapTickBrightness, EnvValueParsing) {
    bool valid = false;
    EXPECT_EQ(parseTickBrightness(nullptr, &valid), kDefaultTickBrightness);
    EXPECT_TRUE(valid) << "unset";
    EXPECT_EQ(parseTickBrightness("", &valid), kDefaultTickBrightness);
    EXPECT_TRUE(valid) << "empty";
    for (const auto &[text, k] : {std::pair{"0", 0.0}, std::pair{"0.35", 0.35}, std::pair{"1.5", 1.5},
                                  std::pair{"1", 1.0}, std::pair{"7e-1", 0.7}}) {
        EXPECT_DOUBLE_EQ(parseTickBrightness(text, &valid), k) << text;
        EXPECT_TRUE(valid) << text;
    }
    for (const char *text : {"abc", "1.6", "-0.1", "nan", "inf", "0.5x", " ", "0.7 ", "1e9"}) {
        EXPECT_EQ(parseTickBrightness(text, &valid), kDefaultTickBrightness) << text;
        EXPECT_FALSE(valid) << text;
    }
    EXPECT_EQ(kDefaultTickBrightness, 0.7);
    const double k = tickBrightnessExponent();
    EXPECT_EQ(k, tickBrightnessExponent()) << "read once";
    EXPECT_EQ(k, parseTickBrightness(std::getenv("SENTINEL_HEATMAP_TICK_BRIGHTNESS")));
}

// A4 parity mutation: restore the old mapping in the display shader.
// The shader parity check is a source-text match of the u statement.
TEST(HeatmapPalette, DisplayShaderMappingUsesTheCpuTexelCentres) {
    const std::string bid = "(0.5+adjusted*255.0)/512.0";
    const std::string ask = "(256.5+adjusted*255.0)/512.0";
    for (const auto &[path, expression] :
         {std::pair{"libs/gui/render/heatmap/shaders/heatmap_display.frag", "ask?" + ask + ":" + bid}}) {
        QFile source(testpaths::qsource() + '/' + QString::fromUtf8(path));
        ASSERT_TRUE(source.open(QIODevice::ReadOnly)) << path;
        const auto text = std::regex_replace(source.readAll().toStdString(), std::regex("\\s+"), "");
        EXPECT_NE(text.find("floatu=" + expression + ";"), std::string::npos) << path;
    }
}
} // namespace
