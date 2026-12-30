#include "chart/core/KeyboardPan.hpp"
#include "chart/core/ChartViewController.hpp"
#include "models/ChartInstrument.hpp"
#include <algorithm>
#include <cmath>

namespace chart {
namespace {
enum Direction { Left, Right, Up, Down };
// The picture's movement, in the direction a drag would move it: Left shows earlier time.
constexpr std::array<std::pair<int, int>, 4> kPicture{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
} // namespace

KeyboardPan::KeyboardPan(ChartViewController& controller, IChartEnvironment& environment)
    : controller_(controller), environment_(environment) {}

std::optional<KeyboardPan::Binding> KeyboardPan::binding(int key) {
    switch (key) {
    case Qt::Key_Left: return Binding{Left, Arrow};
    case Qt::Key_Right: return Binding{Right, Arrow};
    case Qt::Key_Up: return Binding{Up, Arrow};
    case Qt::Key_Down: return Binding{Down, Arrow};
    case Qt::Key_A: return Binding{Left, Letter};
    case Qt::Key_D: return Binding{Right, Letter};
    case Qt::Key_W: return Binding{Up, Letter};
    case Qt::Key_S: return Binding{Down, Letter};
    default: return std::nullopt;
    }
}

bool KeyboardPan::available() const {
    const auto* view = controller_.viewPtr();
    return view && view->isTimeWindowValid() && !view->isDragging() &&
           !instrument::executionAxis(controller_.session().symbol) && ownsKeys_();
}

bool KeyboardPan::press(int key, Qt::KeyboardModifiers modifiers, bool autoRepeat) {
    const auto bound = binding(key);
    const bool command = modifiers & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
    const bool ours = bound && !command && (bound->source == Arrow || (modifiers & Qt::ShiftModifier));
    if (!ours || !available()) {
        // Another command replaces the hold. Shift alone only starts a letter.
        if (!autoRepeat && key != Qt::Key_Shift) stop();
        return false;
    }
    if (autoRepeat) return true;
    const bool idle = !moving();
    auto& hold = holds_[bound->direction];
    hold.keys |= bound->source;
    hold.sinceMs = -1;
    step(bound->direction);
    if (idle) {
        lastMs_ = -1;
        emit polishRequested();
    }
    return true;
}

bool KeyboardPan::release(int key, bool autoRepeat) {
    if (autoRepeat) return false; // some platforms repeat a held key as release and press
    if (key == Qt::Key_Shift) {
        for (int direction : {Left, Right, Up, Down}) letGo(direction, Letter);
        return false;
    }
    const auto bound = binding(key);
    if (!bound || !(holds_[bound->direction].keys & bound->source)) return false;
    letGo(bound->direction, bound->source);
    return true;
}

void KeyboardPan::letGo(int direction, unsigned keys) {
    auto& hold = holds_[direction];
    if (!(hold.keys & keys)) return;
    hold.keys &= ~keys;
    if (hold.keys) return;
    hold.sinceMs = -1;
    (kPicture[direction].first ? carryX_ : carryY_) = 0;
}

void KeyboardPan::stop() {
    holds_ = {};
    carryX_ = carryY_ = 0;
    lastMs_ = -1;
}

bool KeyboardPan::moving() const {
    return std::any_of(holds_.begin(), holds_.end(), [](const Hold& hold) { return hold.keys != 0; });
}

void KeyboardPan::step(int direction) {
    const auto [x, y] = kPicture[direction];
    const auto size = environment_.surface();
    const auto camera = controller_.camera().restCameraNow(false);
    // A bar thinner than a device pixel cannot be stepped to: one pixel is the smallest move.
    const double bar = camera.valid ? std::max(1.0, std::round(camera.colPxF)) : 1.0;
    const double rise = std::max(1.0, std::round(size.heightLogical * size.dpr * kPriceStepFrac));
    controller_.commands().panDevicePixels(x * bar, y * rise);
}

void KeyboardPan::advance(qint64 nowMs) {
    if (!moving()) return;
    if (!available()) {
        stop();
        return;
    }
    const qint64 frame = lastMs_ < 0 ? 0 : std::clamp<qint64>(nowMs - lastMs_, 0, kMaxStepMs);
    lastMs_ = nowMs;
    const auto size = environment_.surface();
    for (int direction : {Left, Right, Up, Down}) {
        auto& hold = holds_[direction];
        if (!hold.keys) continue;
        if (hold.sinceMs < 0) hold.sinceMs = nowMs;
        const qint64 held = std::min(frame, nowMs - hold.sinceMs - kHoldDelayMs);
        if (held <= 0) continue;
        const double seconds = double(held) / 1000.0;
        carryX_ += kPicture[direction].first * seconds * kWidthsPerSec * size.widthLogical * size.dpr;
        carryY_ += kPicture[direction].second * seconds * kHeightsPerSec * size.heightLogical * size.dpr;
    }
    // Whole device pixels only, as every resting camera draws; the rest waits for the next frame.
    const double x = std::trunc(carryX_), y = std::trunc(carryY_);
    if (x == 0 && y == 0) return;
    carryX_ -= x;
    carryY_ -= y;
    controller_.commands().panDevicePixels(x, y);
}
} // namespace chart
