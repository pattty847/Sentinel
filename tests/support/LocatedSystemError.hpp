#pragma once

#include <boost/asio/error.hpp>
#include <boost/assert/source_location.hpp>
#include <boost/system/system_error.hpp>
#include <gtest/gtest.h>
#include <string>

namespace test_support {
inline boost::system::system_error locatedSystemError() {
    static const boost::source_location location("/private/build/StreamSession.cpp", 314159, "serve");
    const boost::system::error_code code(boost::asio::error::connection_refused,
                                          boost::system::system_category(), &location);
    return boost::system::system_error(code);
}

inline void expectCleanWireError(const std::string& text, const boost::system::system_error& error) {
    const auto& code = error.code();
    EXPECT_EQ(text, code.message() + " [" + code.category().name() + ":" + std::to_string(code.value()) + "]");
    EXPECT_EQ(text.find('/'), std::string::npos) << text;
    EXPECT_EQ(text.find(":314159"), std::string::npos) << text;
    EXPECT_NE(text.find(code.message()), std::string::npos) << text;
}
} // namespace test_support
