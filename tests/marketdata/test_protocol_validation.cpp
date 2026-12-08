// Sentinel — Protocol Validation Tests
// Role: Verify schema gating (INV-020)
#include <gtest/gtest.h>
#include "protocol/ProtocolValidation.hpp"

using namespace protocol::validation;

// =============================================================================
// Schema Version Gating (INV-020)
// =============================================================================

TEST(ProtocolValidation, SchemaMatchAccepted) {
    const int kVer = protocol::SentinelProtocol::kCandleSchemaVersion;
    nlohmann::json msg = {{"type", "candle_bar_update"}, {"schema_version", kVer}};
    EXPECT_TRUE(isSchemaCompatible(msg, kVer));
}

TEST(ProtocolValidation, SchemaMismatchRejected) {
    const int kVer = protocol::SentinelProtocol::kCandleSchemaVersion;
    nlohmann::json msg = {{"type", "candle_bar_update"}, {"schema_version", kVer + 99}};
    EXPECT_FALSE(isSchemaCompatible(msg, kVer));
}

TEST(ProtocolValidation, SchemaMissingRejected) {
    const int kVer = protocol::SentinelProtocol::kCandleSchemaVersion;
    nlohmann::json msg = {{"type", "candle_bar_update"}};
    EXPECT_FALSE(isSchemaCompatible(msg, kVer));
    EXPECT_EQ(extractSchemaVersion(msg), -1);
}

TEST(ProtocolValidation, SchemaNonIntegerRejected) {
    const int kVer = protocol::SentinelProtocol::kCandleSchemaVersion;
    nlohmann::json msg = {{"type", "candle_bar_update"}, {"schema_version", "one"}};
    EXPECT_FALSE(isSchemaCompatible(msg, kVer));

    nlohmann::json msg2 = {{"type", "candle_bar_update"}, {"schema_version", 1.5}};
    EXPECT_FALSE(isSchemaCompatible(msg2, kVer));

    nlohmann::json msg3 = {{"type", "candle_bar_update"}, {"schema_version", nullptr}};
    EXPECT_FALSE(isSchemaCompatible(msg3, kVer));
}

// =============================================================================
// Heatmap Family Schema Gating (INV-020, FM-017)
// =============================================================================


TEST(ProtocolValidation, CandleFamilySchemaGating) {
    const int kVer = protocol::SentinelProtocol::kCandleSchemaVersion;

    for (const char* type : {"candle_history_chunk", "candle_bar_update", "candle_bar_closed"}) {
        SCOPED_TRACE(type);
        nlohmann::json good = {{"type", type}, {"schema_version", kVer}};
        EXPECT_TRUE(isSchemaCompatible(good, kVer));

        nlohmann::json wrong = {{"type", type}, {"schema_version", kVer + 1}};
        EXPECT_FALSE(isSchemaCompatible(wrong, kVer));

        nlohmann::json missing = {{"type", type}};
        EXPECT_FALSE(isSchemaCompatible(missing, kVer));
    }
}
