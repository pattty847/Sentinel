// Pins every exported boundary in both checked-in Coinbase captures, including
// the CBOR bytes used by anchors. Never regenerate on a port; regenerate only with
// a deliberate state format change (last: Coinbase version 3, sequence validator).
#include "roller/JournalFeed.hpp"
#include "../support/TestPaths.hpp"
#include <gtest/gtest.h>
#include <QCryptographicHash>
#include <QTemporaryDir>
#include <filesystem>

using namespace sentinel::roller;
TEST(CoinbaseFeedState, CapturedFixturesMatchBaseBytes) {
    for (const auto* name : {"btc-prefix.rawl2", "btc-hour-boundary.rawl2"}) {
        QTemporaryDir temp; ASSERT_TRUE(temp.isValid());
        std::filesystem::copy_file(std::filesystem::path(testpaths::source("tests/roller/fixtures")) / name,
                                  std::filesystem::path(temp.path().toStdString()) / name);
        JournalReader reader(temp.path().toStdString(), "BTC-USD");
        JournalFeed feed("BTC-USD");
        feed.onTrade = [](const Trade&) {};
        QCryptographicHash hash(QCryptographicHash::Sha256);
        JournalRecord record;
        size_t count = 0;
        while (reader.next(record)) {
            feed.apply(record);
            const auto state = feed.exportState();
            const auto text = state.dump();
            const auto bytes = nlohmann::json::to_cbor(state);
            hash.addData(QByteArrayView(text.data(), text.size()));
            hash.addData(QByteArrayView(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
            ++count;
        }
        std::cout << name << " records=" << count << " sha256=" << hash.result().toHex().constData() << '\n';
        const bool prefix = std::string_view(name) == "btc-prefix.rawl2";
        EXPECT_EQ(count, prefix ? 4143u : 44266u);
        EXPECT_EQ(hash.result().toHex().toStdString(), prefix
            ? "79fcf2e833192d2f4aeffed526805f136cd3021bfd6fb2ee1bb388326586a501"
            : "791b02e827e7bca3c0306e7618ea0f26c91659568ba7456a52f905644d9aa5a5");
    }
}
