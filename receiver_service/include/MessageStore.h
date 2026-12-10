#pragma once

#include "EventRepository.h"
#include <pqxx/pqxx>
#include <string>

class MessageStore final : public EventRepository {
public:
    MessageStore(pqxx::connection& conn) : conn_(conn) {}

    bool store(const IncomingMessage& message) override;
    std::vector<IncomingMessage> get_events(const EventFilters& filters) override;
    EventStats get_stats() override;
    void initialize_schema(const std::string& path);

private:
    pqxx::connection& conn_;
};
