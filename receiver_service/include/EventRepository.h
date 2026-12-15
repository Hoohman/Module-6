#pragma once

#include "IncomingMessage.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

struct EventFilters {
    static constexpr std::int64_t kMaxLimit = 50;

    std::optional<std::string> from;
    std::optional<std::string> to;
    std::optional<std::string> status;
    std::optional<std::string> source_service;
    std::int64_t limit = 20;
    std::int64_t offset = 0;
};

struct EventStats {
    std::uint64_t total;
    std::uint64_t success;
    std::uint64_t error;
};

class EventRepository {
public:
    virtual ~EventRepository() = default;
    virtual bool store(const IncomingMessage& message) = 0;
    virtual std::vector<IncomingMessage>
    get_events(const EventFilters& filters) const = 0;
    virtual EventStats get_stats() const = 0;
};
