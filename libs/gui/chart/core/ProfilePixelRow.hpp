#pragma once
#include "TpoStyle.hpp"
#include <algorithm>
#include <cmath>

namespace tpo {

// Feed contiguous spans from one session-local origin, in device pixels. A
// shared pixel is composited once, not painted repeatedly. Whole pixels of
// one colour stay a single run (important for wide histogram bars).
class ProfilePixelRow {
public:
    template<class Write>
    void through(double end, Rgba color, const Write& write) {
        if (!(end > position_) || !std::isfinite(end)) return;
        if (position_ > pixel_) {
            const double limit = std::min(end, pixel_ + 1);
            accumulate(limit, color);
            if (limit == pixel_ + 1) flush(write);
        }
        const double whole = std::floor(end);
        if (whole > pixel_) {
            write(pixel_, whole, color);
            pixel_ = position_ = whole;
        }
        if (end > position_) accumulate(end, color);
    }

    // Any uncovered fraction of the last pixel stays transparent.
    template<class Write>
    void flush(const Write& write) {
        if (position_ <= pixel_) return;
        // Return straight RGBA. TpoOverlayDraw premultiplies at vertex upload.
        if (alpha_ >= .5)
            write(pixel_, pixel_ + 1, Rgba{byte(r_ / alpha_), byte(g_ / alpha_), byte(b_ / alpha_), byte(alpha_)});
        pixel_ += 1;
        position_ = pixel_;
        r_ = g_ = b_ = alpha_ = 0;
    }
private:
    static uint8_t byte(double value) { return uint8_t(std::clamp(std::lround(value), 0L, 255L)); }
    void accumulate(double end, Rgba color) {
        const double alpha = (end - position_) * color.a;
        r_ += color.r * alpha;
        g_ += color.g * alpha;
        b_ += color.b * alpha;
        alpha_ += alpha;
        position_ = end;
    }
    double position_ = 0, pixel_ = 0;
    double r_ = 0, g_ = 0, b_ = 0, alpha_ = 0;
};

} // namespace tpo
