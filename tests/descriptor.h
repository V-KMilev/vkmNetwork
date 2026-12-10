#pragma once

#include <unistd.h>

#include "vkm_test/check.h"

/// The descriptor a socket opened next takes: POSIX only.
inline int lowestFreeDescriptor() {
    const int lowest = ::dup(STDERR_FILENO);
    REQUIRE(lowest >= 0);
    ::close(lowest);
    return lowest;
}
