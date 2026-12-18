#pragma once
#include "Delivery.hpp"
#include <algorithm>
#include <stdexcept>

namespace sentinel::hl {
struct RollOptions {
    std::filesystem::path python, list, decoderIdentity, archive, output;
    enum class Point { Identity, Column, BeforeFence };
    // Column runs on the worker immediately after a durable minute append.
    std::function<void(Point)> observeForTest;
};

// Scratch only. No resume, no live publication, no synthetic end-of-range tick.
void roll(const RollOptions& options);

template<class Recorder>
int64_t fence(Recorder& recorder, int64_t savedThrough) {
    recorder.drain();
    if (recorder.stats().diskErrors) throw std::runtime_error("HL recorder disk error");
    const auto nearMs = recorder.watermarks(Product, "near").minuteThroughMs;
    const auto deepMs = recorder.watermarks(Product, "deep").minuteThroughMs;
    const auto through = std::min(nearMs, deepMs);
    if (through < savedThrough) throw std::runtime_error("HL watermark regressed");
    return through;
}
} // namespace sentinel::hl
