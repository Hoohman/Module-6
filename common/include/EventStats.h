#pragma once

#include <cstdint>

struct EventStats {
    std::uint64_t total;
    std::uint64_t success;
    std::uint64_t error;
};