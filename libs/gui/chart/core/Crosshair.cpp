#include "chart/core/Crosshair.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace chart::crosshair {
namespace {
// Days since 1970-01-01 to a proleptic Gregorian date (H. Hinnant's civil_from_days).
void civilFromDays(int64_t z, int64_t& y, int& m, int& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    d = int(doy - (153 * mp + 2) / 5 + 1);
    m = int(mp < 10 ? mp + 3 : mp - 9);
    y = yoe + era * 400 + (m <= 2 ? 1 : 0);
}

int64_t floorDiv(int64_t a, int64_t b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0)) ? 1 : 0); }

// Sub-second digits a timeframe resolves: 100 ms -> 1, 10 ms -> 2, else 3; none from 1 s.
int subsecondDigits(int64_t timeframeMs) {
    if (timeframeMs >= 1000) return 0;
    if (timeframeMs > 0 && timeframeMs % 100 == 0) return 1;
    if (timeframeMs > 0 && timeframeMs % 10 == 0) return 2;
    return 3;
}

int clampLength(int written, int cap) { return written < 0 ? 0 : std::min(written, cap - 1); }
} // namespace

// The row on the pointer's own price, when it has one. A price that left the plot under a still
// pointer gives the row back to the pointer.
static Guides onPrice(Guides guides, const chart_raster::RasterCamera& cam, const Pointer& pointer, int heightDev) {
    if (!pointer.price) return guides;
    const double row = cam.yDev(*pointer.price);
    if (!(row >= 0 && row < heightDev)) return guides;
    guides.yDev = int(std::floor(row));
    guides.price = *pointer.price;
    return guides;
}

Guides place(const chart_raster::RasterCamera& cam, Pointer pointer, int widthDev, int heightDev) {
    Guides out;
    const bool mapped = cam.valid && cam.dpr > 0 && cam.colPxF > 0 && cam.tfMs > 0 && cam.rowPxF > 0 && cam.tick > 0;
    if (!pointer.inside || !mapped || !std::isfinite(pointer.x) || !std::isfinite(pointer.y)) return out;
    const double xDev = pointer.x * cam.dpr, yDev = pointer.y * cam.dpr;
    if (xDev < 0 || xDev >= widthDev) return out;
    out.timeMs = cam.epochAtXDev(xDev);
    out.xDev = int(std::floor(xDev));
    if (pointer.timeOnly) {
        out.shown = out.timeOnly = true;
        return out;
    }
    if (yDev < 0 || yDev >= heightDev) return {};
    out.shown = true;
    out.yDev = int(std::floor(yDev));
    out.price = cam.priceAtYDev(yDev);
    return onPrice(out, cam, pointer, heightDev);
}

Guides onBar(Guides guides, const Bar& bar, int wickDev, int widthDev) {
    if (!guides.shown || wickDev < 0 || wickDev >= widthDev) return guides;
    guides.xDev = wickDev;
    guides.timeMs = double(bar.startMs);
    guides.onBar = true;
    return guides;
}

int64_t TimeReadout::precisionMs() const {
    constexpr int64_t dayMs = 86400000;
    if (!onBar || timeframeMs < dayMs) return timeframeMs;
    const int64_t wall = int64_t(std::floor(timeMs)) + int64_t(offsetSeconds) * 1000;
    return wall == floorDiv(wall, dayMs) * dayMs ? timeframeMs : 60000;
}

Dashes dashes(double dpr) {
    if (!(dpr > 0) || !std::isfinite(dpr)) dpr = 1;
    return {std::max(1, int(std::lround(4 * dpr))), std::max(1, int(std::lround(3 * dpr)))};
}

int formatPrice(double price, double tick, sentinel::PriceDisplayUnit unit, char (&out)[kTextCap]) {
    if (!std::isfinite(price)) return clampLength(std::snprintf(out, kTextCap, "-"), kTextCap);
    const int decimals = tick > 0 ? sentinel::displayDecimals(unit.toDisplay(tick)) : 2;
    char digits[kTextCap];
    const int n = clampLength(std::snprintf(digits, kTextCap, "%.*f", decimals, unit.toDisplay(price)), kTextCap);
    // Group the integer digits in thousands, as the price axis labels do.
    const int sign = n > 0 && digits[0] == '-' ? 1 : 0;
    int end = sign;
    while (end < n && digits[end] != '.') ++end;
    int length = 0;
    for (int i = 0; i < n && length < kTextCap - 1; ++i) {
        const int fromEnd = end - i; // integer digits still to come, this one included
        if (i > sign && i < end && fromEnd % 3 == 0) out[length++] = ',';
        if (length < kTextCap - 1) out[length++] = digits[i];
    }
    out[length] = '\0';
    return length;
}

void ZoneTable::reset(int64_t coverFrom, int64_t coverTo) {
    coverFromMs = coverFrom;
    coverToMs = coverTo;
    fromMs.clear(); // keeps capacity
    offsetSeconds.clear();
    ++builds;
}

void ZoneTable::add(int64_t from, int offset) {
    if (!offsetSeconds.empty() && offset == offsetSeconds.back()) return; // a relabel keeps the offset
    fromMs.push_back(from);
    offsetSeconds.push_back(offset);
}

int ZoneTable::offsetAt(double timeMs) const {
    if (fromMs.empty()) return 0;
    // The last segment starting at or before timeMs (the first before the cover).
    const auto after = std::upper_bound(fromMs.begin(), fromMs.end(), timeMs,
                                        [](double t, int64_t from) { return t < double(from); });
    return offsetSeconds[after == fromMs.begin() ? 0 : size_t(after - fromMs.begin() - 1)];
}

// The wall clock at the timeframe's precision, without sub-second digits.
static int writeClock(int64_t wall, int64_t timeframeMs, bool brief, char (&out)[kTextCap]) {
    const int64_t day = floorDiv(wall, 86400000);
    const int64_t msOfDay = wall - day * 86400000;
    int64_t year = 0;
    int month = 0, dayOfMonth = 0;
    civilFromDays(day, year, month, dayOfMonth);
    const auto y = static_cast<long long>(year);
    if (timeframeMs >= 86400000)
        return brief ? std::snprintf(out, kTextCap, "%02d-%02d", month, dayOfMonth)
                     : std::snprintf(out, kTextCap, "%04lld-%02d-%02d", y, month, dayOfMonth);
    int n = brief ? 0 : clampLength(std::snprintf(out, kTextCap, "%04lld-%02d-%02d ", y, month, dayOfMonth), kTextCap);
    const int hour = int(msOfDay / 3600000), minute = int(msOfDay / 60000 % 60), second = int(msOfDay / 1000 % 60);
    n += clampLength(std::snprintf(out + n, size_t(kTextCap - n), "%02d:%02d", hour, minute), kTextCap - n);
    if (timeframeMs < 60000)
        n += clampLength(std::snprintf(out + n, size_t(kTextCap - n), ":%02d", second), kTextCap - n);
    return n;
}

int formatTime(double timeMs, int64_t timeframeMs, int offsetSeconds, char (&out)[kTextCap], bool brief) {
    if (!std::isfinite(timeMs) || std::abs(timeMs) > 1e15) return clampLength(std::snprintf(out, kTextCap, "-"), kTextCap);
    const int64_t wall = int64_t(std::floor(timeMs)) + int64_t(offsetSeconds) * 1000;
    int n = clampLength(writeClock(wall, timeframeMs, brief, out), kTextCap);
    const int digits = timeframeMs < 60000 ? subsecondDigits(timeframeMs) : 0;
    if (digits > 0) {
        const int milli = int(wall - floorDiv(wall, 1000) * 1000);
        const int divisor = digits == 1 ? 100 : digits == 2 ? 10 : 1;
        n += clampLength(std::snprintf(out + n, size_t(kTextCap - n), ".%0*d", digits, milli / divisor), kTextCap - n);
    }
    return n;
}

double clampedStart(double centre, double size, double lo, double hi) {
    const double start = centre - size * 0.5;
    if (size >= hi - lo) return lo;
    return std::clamp(start, lo, hi - size);
}

} // namespace chart::crosshair
