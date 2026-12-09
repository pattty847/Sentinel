#pragma once

#include <boost/system/system_error.hpp>
#include <exception>
#include <string>

namespace sentinel::util {
inline std::string wireErrorText(const std::exception& error) {
    if (const auto* systemError = dynamic_cast<const boost::system::system_error*>(&error)) {
        const auto& code = systemError->code();
        return code.message() + " [" + code.category().name() + ":" + std::to_string(code.value()) + "]";
    }
    return error.what();
}
} // namespace sentinel::util
