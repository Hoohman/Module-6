#include "receiver.h"
#include "IncomingMessage.h"
#include <boost/asio.hpp>
#include <boost/json.hpp>
#include <chrono>
#include <cstddef>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

using boost::asio::ip::tcp;
static constexpr std::size_t kMaxMessageSize = 1024;
static constexpr std::size_t kMaxResponseSize = 64 * 1024;
static constexpr std::chrono::seconds kMaxTimeLimit{10};

namespace {

const boost::json::string* string_field(const boost::json::object& object,
                                        const char* key) {
    const auto* field = object.if_contains(key);
    return field ? field->if_string() : nullptr;
}

bool valid_message_id(const boost::json::string& message_id) {
    if (message_id.size() != 36) {
        return false;
    }

    for (std::size_t i = 0; i < message_id.size(); ++i) {
        const char c = message_id[i];
        const bool is_separator = i == 8 || i == 13 || i == 18 || i == 23;
        const bool valid_character =
            is_separator ? c == '-'
                         : (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                               (c >= 'A' && c <= 'F');

        if (!valid_character) {
            return false;
        }
    }
    return true;
}

int decimal_value(std::string_view digits) {
    int number = 0;
    for (const char digit : digits) {
        if (digit < '0' || digit > '9') {
            return -1;
        }
        number = number * 10 + (digit - '0');
    }
    return number;
}

using UtcTime = std::chrono::sys_time<std::chrono::microseconds>;

std::optional<UtcTime> parse_utc_timestamp(std::string_view timestamp) {
    using namespace std::chrono;

    if (timestamp.ends_with('Z')) {
        timestamp.remove_suffix(1);
    } else if (timestamp.ends_with("+00:00")) {
        timestamp.remove_suffix(6);
    } else {
        return std::nullopt;
    }

    if (timestamp.size() < 19 || timestamp.size() > 26 || timestamp[4] != '-' ||
        timestamp[7] != '-' || timestamp[10] != 'T' || timestamp[13] != ':' ||
        timestamp[16] != ':') {
        return std::nullopt;
    }
    int microsecond = 0;
    if (timestamp.size() > 19) {
        if (timestamp[19] != '.' || timestamp.size() == 20) {
            return std::nullopt;
        }
        const auto fraction = timestamp.substr(20);
        microsecond = decimal_value(fraction);
        if (microsecond < 0) {
            return std::nullopt;
        }
        for (auto digits = fraction.size(); digits < 6; ++digits) {
            microsecond *= 10;
        }
    }

    const auto year_number = decimal_value(timestamp.substr(0, 4));
    const auto month_number = decimal_value(timestamp.substr(5, 2));
    const auto day = decimal_value(timestamp.substr(8, 2));
    const auto hour = decimal_value(timestamp.substr(11, 2));
    const auto minute = decimal_value(timestamp.substr(14, 2));
    const auto second = decimal_value(timestamp.substr(17, 2));
    if (year_number < 1 || month_number < 1 || day < 1 || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 59) {
        return std::nullopt;
    }

    const auto date =
        year(year_number) / month(static_cast<unsigned>(month_number)) /
        static_cast<unsigned>(day);
    if (!date.ok()) {
        return std::nullopt;
    }
    return sys_days(date) + hours(hour) + minutes(minute) + seconds(second) +
           microseconds(microsecond);
}

bool valid_status(const boost::json::string* status) {
    return status && (*status == "success" || *status == "error");
}

const char* parse_filters(const boost::json::object& object, EventFilters& filters) {
    std::optional<UtcTime> from;
    std::optional<UtcTime> to;

    for (const auto& field : object) {
        const auto key = field.key();
        const auto& value = field.value();
        if (key == "from" || key == "to") {
            const auto* text = value.if_string();
            auto& bound = (key == "from" ? from : to);
            if (text) {
                bound = parse_utc_timestamp({text->data(), text->size()});
            }
            if (!bound) {
                return "from and to must be ISO-8601 UTC strings";
            }
            auto& param = (key == "from" ? filters.from : filters.to);
            param.emplace(text->data(), text->size());
        } else if (key == "status") {
            const auto* status = value.if_string();
            if (!valid_status(status)) {
                return "status must be success or error";
            }
            filters.status.emplace(status->data(), status->size());
        } else if (key == "source_service") {
            const auto* source = value.if_string();
            if (!source || (*source != "ipv4_filter")) {
                return "source_service must be ipv4_filter";
            }
            filters.source_service.emplace(source->data(), source->size());
        } else if (key == "limit") {
            if (!value.is_int64() || value.get_int64() < 1 ||
                value.get_int64() > EventFilters::kMaxLimit) {
                return "limit must be an integer between 1 and 50";
            }
            filters.limit = value.get_int64();
        } else if (key == "offset") {
            if (!value.is_int64() || value.get_int64() < 0) {
                return "offset must be a non-negative integer";
            }
            filters.offset = value.get_int64();
        } else {
            return "Unknown filter";
        }
    }

    if (from && to && *from >= *to) {
        return "from must be earlier than to";
    }
    return nullptr;
}

const char* validate_ipv4_payload(const boost::json::object& payload) {
    if (!string_field(payload, "raw_line")) {
        return "payload.raw_line must be a string";
    }
    const auto* decision = string_field(payload, "filter_decision");
    if (!decision || (*decision != "accepted" && *decision != "rejected")) {
        return "payload.filter_decision must be accepted or rejected";
    }
    if (const auto* parsed_ip = payload.if_contains("parsed_ip")) {
        if (!parsed_ip->is_string()) {
            return "payload.parsed_ip must be an IPv4 string";
        }
        const auto& ip = parsed_ip->get_string();
        boost::system::error_code ec;
        boost::asio::ip::make_address_v4(std::string(ip.data(), ip.size()), ec);
        if (ec || ip.find('\0') != boost::json::string::npos) {
            return "payload.parsed_ip must be an IPv4 string";
        }
    }
    if (const auto* reason = payload.if_contains("reject_reason");
        reason && !reason->is_string()) {
        return "payload.reject_reason must be a string";
    }
    return nullptr;
}

boost::json::object error_response(const char* code, const char* description) {
    std::cerr << "Request error [" << code << "]: " << description << '\n';
    return {{"type", "error"}, {"code", code}, {"message", description}};
}

boost::json::object handle_save_event(const boost::json::object& request,
                                      EventRepository& repository) {
    const auto* id = string_field(request, "message_id");
    if (!id || !valid_message_id(*id)) {
        return error_response("invalid_event", "message_id must be a UUID");
    }
    const auto* event_value = request.if_contains("event");
    if (!event_value || !event_value->is_object()) {
        return error_response("invalid_event", "event must be a JSON object");
    }

    const auto& event = event_value->get_object();
    const auto* source = string_field(event, "source_service");
    if (!source || (*source != "ipv4_filter")) {
        return error_response("invalid_event", "Unknown event.source_service");
    }
    const auto* timestamp = string_field(event, "timestamp_utc");
    if (!timestamp ||
        !parse_utc_timestamp({timestamp->data(), timestamp->size()})) {
        return error_response("invalid_event",
                              "event.timestamp_utc must be ISO-8601 UTC");
    }
    const auto* status = string_field(event, "status");
    if (!valid_status(status)) {
        return error_response("invalid_event",
                              "event.status must be success or error");
    }
    const auto* payload = event.if_contains("payload");
    if (!payload || !payload->is_object()) {
        return error_response("invalid_event",
                              "event.payload must be a JSON object");
    }
    if (*source == "ipv4_filter") {
        if (const char* error = validate_ipv4_payload(payload->get_object())) {
            return error_response("invalid_event", error);
        }
    }

    const IncomingMessage message{
        std::string(id->data(), id->size()),
        std::string(source->data(), source->size()),
        std::string(timestamp->data(), timestamp->size()),
        std::string(status->data(), status->size()),
        payload->get_object(),
    };
    if (repository.store(message)) {
        std::cout << "[DB] Stored event id=" << message.message_id << '\n';
    }
    return {{"type", "ack"}, {"message_id", message.message_id}};
}

boost::json::object handle_get_events(const boost::json::object& request,
                                      const EventRepository& repository) {
    EventFilters filters;
    if (const auto* value = request.if_contains("filters")) {
        if (!value->is_object()) {
            return error_response("invalid_filters", "filters must be a JSON object");
        }
        if (const auto* error = parse_filters(value->get_object(), filters)) {
            return error_response("invalid_filters", error);
        }
    }

    auto events = repository.get_events(filters);
    boost::json::array result;
    result.reserve(events.size());
    for (auto& event : events) {
        result.emplace_back(boost::json::object{
            {"message_id", event.message_id},
            {"source_service", event.source_service},
            {"timestamp_utc", event.timestamp_utc},
            {"status", event.status},
            {"payload", std::move(event.payload)},
        });
    }
    return {{"type", "events"}, {"events", std::move(result)}};
}

boost::json::object handle_request(const boost::json::value& root,
                                   EventRepository& repository) {
    const auto* request = root.if_object();
    if (!request) {
        return error_response("invalid_request",
                              "Request must be a JSON object");
    }
    const auto* operation = string_field(*request, "operation");
    if (!operation) {
        return error_response("invalid_request", "operation must be a string");
    }

    try {
        if (*operation == "SaveEvent") {
            return handle_save_event(*request, repository);
        }
        if (*operation == "GetEvents") {
            return handle_get_events(*request, repository);
        }
        if (*operation == "GetStats") {
            const auto stats = repository.get_stats();
            return {{"type", "stats"},
                    {"total", stats.total},
                    {"success", stats.success},
                    {"error", stats.error}};
        }
    } catch (const std::exception& e) {
        std::cerr << "[DB] " << *operation << " failed: " << e.what() << '\n';
        return error_response("storage_error", "Database operation failed");
    }
    return error_response("unknown_operation", "Unsupported operation");
}

boost::asio::awaitable<bool> send_response(tcp::socket& socket,
                                           const boost::json::object& reply) {
    std::string response = boost::json::serialize(reply);
    if (response.size() >= kMaxResponseSize) {
        response = boost::json::serialize(
            error_response("response_too_large", "Request fewer events with limit"));
    }
    response += '\n';

    auto [ec, bytes_written] = co_await boost::asio::async_write(
        socket, boost::asio::buffer(response),
        boost::asio::as_tuple(boost::asio::cancel_after(
            kMaxTimeLimit, boost::asio::use_awaitable)));

    if (ec) {
        std::cerr << "Error sending response: " << ec.message() << '\n';
        co_return false;
    }

    co_return true;
}

boost::asio::awaitable<void> session(tcp::socket socket,
                                     EventRepository& repository) {
    try {
        std::string received_string;
        auto dyn_buf =
            boost::asio::dynamic_buffer(received_string, kMaxMessageSize);

        for (;;) {
            auto [ec, length] = co_await boost::asio::async_read_until(
                socket, dyn_buf, "\n",
                boost::asio::as_tuple(boost::asio::cancel_after(
                    kMaxTimeLimit, boost::asio::use_awaitable)));

            if (ec == boost::asio::error::eof ||
                ec == boost::asio::error::connection_reset) {
                std::cout << "Client disconnected cleanly.\n";
                break;
            }

            if (ec == boost::asio::error::operation_aborted) {
                std::cerr << "Session timeout\n";
                break;
            }

            if (ec == boost::asio::error::not_found) {
                std::cerr << "Message is too long\n";
                break;
            }

            if (ec) {
                throw boost::system::system_error(ec);
            }

            boost::system::error_code parse_error;
            auto request = boost::json::parse(
                boost::json::string_view(received_string.data(), length),
                parse_error);
            dyn_buf.consume(length);

            const auto response =
                parse_error ? error_response("invalid_json", "Malformed JSON")
                            : handle_request(request, repository);
            if (!(co_await send_response(socket, response))) {
                break;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "Session error: " << e.what() << '\n';
    }
}
} // namespace

boost::asio::awaitable<void> listener(tcp::acceptor acceptor,
                                      EventRepository& repository) {
    for (;;) {
        tcp::socket socket =
            co_await acceptor.async_accept(boost::asio::use_awaitable);

        boost::asio::co_spawn(acceptor.get_executor(),
                              session(std::move(socket), repository),
                              boost::asio::detached);
    }
}
