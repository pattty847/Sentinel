// Pins every exported boundary in both checked-in Coinbase captures, including
// the CBOR bytes used by anchors. Never regenerate on a port; regenerate only with
// a deliberate state format change (last: Coinbase version 3 validator
// state without the cross-connection start memory).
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
            ? "823e07866dd45214b498b2a7dcd716a6495ded045e9635e9b92184caca2665a1"
            : "849d780f89450dfc2cd5b155d10eb333b05e1239dddce4364c76bc9dec1feca4");
    }
}
