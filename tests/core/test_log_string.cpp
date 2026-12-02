#include "LogString.hpp"
#include <gtest/gtest.h>

using sentinel::logging::logString;

TEST(LogString, EscapesLineControlsAndDelimiters) {
    const std::string input = std::string("a\n\r\t", 4) + '\0' + '\x1b' + '\x7f' + '"' + '\\';
    EXPECT_EQ(logString(input), R"("a\n\r\t\u0000\u001b\u007f\"\\")");
    EXPECT_EQ(logString("\xC2\x85"), R"("\u0085")");
    EXPECT_EQ(logString(""), R"("")");
}

TEST(LogString, PreservesUtf8AndCutsAtCharacterBoundary) {
    EXPECT_EQ(logString("caf\xC3\xA9"), "\"caf\xC3\xA9\"");
    EXPECT_EQ(logString(std::string(63, 'a') + "\xC3\xA9"),
              "\"" + std::string(63, 'a') + "\"...");
    EXPECT_EQ(logString(std::string(256, 'a') + "x", 256),
              "\"" + std::string(256, 'a') + "\"...");
    EXPECT_EQ(logString(std::string(64, 'a')), std::string(64, 'a'));
    EXPECT_EQ(logString(std::string(64, 'a') + "..."),
              "\"" + std::string(64, 'a') + "\"...");
}

TEST(LogString, BareLogfmtTokensStayBare) {
    EXPECT_EQ(logString("BTC-USD"), "BTC-USD");
    EXPECT_EQ(logString("Az09._:/@+-"), "Az09._:/@+-");
    EXPECT_EQ(logString("..."), "...");
    EXPECT_EQ(logString("two words"), R"("two words")");
}

TEST(LogString, ReplacesInvalidUtf8WithoutThrowing) {
    EXPECT_NO_THROW({
        const auto output = logString(std::string("a\xff"));
        EXPECT_EQ(output, "\"a\xEF\xBF\xBD\"");
    });
}
