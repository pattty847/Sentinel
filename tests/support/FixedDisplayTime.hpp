#pragma once
#include "models/DisplayTime.hpp"
#include <gtest/gtest.h>

namespace testdisplaytime {
// Tests that format/bucket chart times start in Local with an injected UTC
// system zone. Zone-specific cases override it; no case inherits the host or
// the preceding test's choice, including when run through a gtest filter.
class FixedLocalZone final : public testing::EmptyTestEventListener {
    void OnTestStart(const testing::TestInfo&) override {
        auto& display = DisplayTime::instance();
        display.setNamedZoneResolver({});
        display.setSystemZoneIdSource({});
        display.setLocalZone(QTimeZone::utc());
        display.setZone("local");
    }
};
inline const bool installed = [] {
    testing::UnitTest::GetInstance()->listeners().Append(new FixedLocalZone);
    return true;
}();
} // namespace testdisplaytime
