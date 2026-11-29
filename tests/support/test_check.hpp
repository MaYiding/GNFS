#pragma once

#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace gnfs::test {

[[noreturn]] inline void check_failed(std::string_view expression, std::string_view file,
                                      int line) {
    std::string message(file);
    message += ':';
    message += std::to_string(line);
    message += ": CHECK failed: ";
    message.append(expression);
    // Standard error is unbuffered, so the line reaches the test log even when
    // the test's main does not catch the exception: the process then ends
    // through std::terminate, which MSVC reports as exit code 0xc0000409
    // without any output of its own.
    std::cerr << message << '\n';
    throw std::runtime_error(message);
}

} // namespace gnfs::test

#define GNFS_TEST_CHECK(expression)                                                                \
    do {                                                                                           \
        if (!static_cast<bool>(expression)) {                                                      \
            ::gnfs::test::check_failed(#expression, __FILE__, __LINE__);                           \
        }                                                                                          \
    } while (false)
