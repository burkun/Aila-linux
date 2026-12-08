#pragma once

// Force-included into every C++ translation unit on non-Windows builds (see
// CMakeLists.txt). Maps the MSVC CRT environment/process helpers used across
// Aila onto POSIX equivalents so call sites stay identical on both platforms.

#ifndef _WIN32

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

inline int _putenv_s(const char* name, const char* value) {
    if (!name || !*name || !value) return 22;
    if (*value == '\0') return ::unsetenv(name);
    return ::setenv(name, value, 1);
}

inline int _putenv(const char* assignment) {
    if (!assignment) return -1;
    const char* equals = std::strchr(assignment, '=');
    if (!equals || equals == assignment) return -1;
    const std::string name(assignment, equals);
    return _putenv_s(name.c_str(), equals + 1);
}

inline int _getpid() {
    return static_cast<int>(::getpid());
}

#endif
