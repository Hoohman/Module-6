#include "MessageStore.h"
#include "IncomingMessage.h"
#include <boost/json/parse.hpp>
#include <boost/json/serialize.hpp>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

bool MessageStore::store(const IncomingMessage& message) {
    pqxx::work tx(conn_);

    auto result =
        tx.exec("INSERT INTO messages (message_id, source_service, "
                "timestamp_utc, status, payload) "
                "VALUES ($1, $2, $3, $4, $5::jsonb) "
                "ON CONFLICT (message_id) DO NOTHING "
                "RETURNING id",
                pqxx::params{message.message_id, message.source_service,
                             message.timestamp_utc, message.status,
                             boost::json::serialize(message.payload)});

    const bool inserted = !result.empty();
    tx.commit();
    return inserted;
}

std::vector<IncomingMessage>
MessageStore::get_events(const EventFilters& filters) const {
    pqxx::read_transaction tx(conn_);
    const auto result = tx.exec(
        R"sql(
        SELECT message_id, source_service,
               to_char(timestamp_utc AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS.US"Z"'),
               status, payload::text
        FROM messages
        WHERE ($1::timestamptz IS NULL OR timestamp_utc >= $1::timestamptz)
          AND ($2::timestamptz IS NULL OR timestamp_utc < $2::timestamptz)
          AND ($3::text IS NULL OR status = $3::text)
          AND ($4::text IS NULL OR source_service = $4::text)
        ORDER BY timestamp_utc DESC, id DESC
        LIMIT $5 OFFSET $6
    )sql",
        pqxx::params{filters.from, filters.to, filters.status,
                     filters.source_service, filters.limit, filters.offset});

    std::vector<IncomingMessage> events;
    events.reserve(result.size());
    for (const auto& row : result) {
        auto [message_id, source, timestamp, status, payload] =
            row.as<std::string, std::string, std::string, std::string,
                   std::string>();
        auto parsed_payload = boost::json::parse(payload);
        events.push_back({std::move(message_id), std::move(source),
                          std::move(timestamp), std::move(status),
                          std::move(parsed_payload.as_object())});
    }

    tx.commit();
    return events;
}

EventStats MessageStore::get_stats() const {
    pqxx::read_transaction tx(conn_);

    const auto result = tx.exec("SELECT COUNT(*), "
                                "COUNT(*) FILTER (WHERE status = 'success'), "
                                "COUNT(*) FILTER (WHERE status = 'error') "
                                "FROM messages");
    const auto [total, success, error] =
        result[0].as<std::uint64_t, std::uint64_t, std::uint64_t>();
    tx.commit();
    return {total, success, error};
}

void MessageStore::initialize_schema(const std::string& path) {
    std::ifstream file(path);
    std::ostringstream sql;

    if (!file || !(sql << file.rdbuf())) {
        throw std::runtime_error("Cannot read schema file: " + path);
    }

    pqxx::work tx(conn_);
    tx.exec(sql.str());
    tx.commit();
}
