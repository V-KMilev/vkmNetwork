#pragma once

#include <unistd.h>

#include "vkm_test/check.h"

/// The descriptor that the next socket to open will get, on POSIX systems only.
inline int lowestFreeDescriptor() {
    const int lowest = ::dup(STDERR_FILENO);
    REQUIRE(lowest >= 0);
    ::close(lowest);
    return lowest;
}
