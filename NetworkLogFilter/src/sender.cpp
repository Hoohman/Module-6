#include "sender.h"
#include "log_message.h"
#include <boost/asio.hpp>
#include <boost/json.hpp>
#include <boost/uuid.hpp>
#include <chrono>
#include <format>
#include <iostream>
#include <string>
#include <utility>

using boost::asio::ip::tcp;

static constexpr std::chrono::seconds kMaxTimeLimit{5};
static constexpr std::size_t kMaxRequestSize = 1024;
static constexpr std::size_t kMaxResponseSize = 1024;
static constexpr std::size_t kMaxEventsResponseSize = 64 * 1024;

static bool log_error_response(const boost::json::object& response) {
    const auto* type = response.if_contains("type");
    if (!type || !type->is_string() || type->get_string() != "error") {
        return false;
    }

    std::cerr << "Receiver rejected the request: "
              << boost::json::serialize(response) << '\n';
    return true;
}

static std::optional<std::uint64_t> read_count(const boost::json::object& reply,
                                               const char* field) {
    const auto* count = reply.if_contains(field);
    if (!count || !count->is_int64() || count->get_int64() < 0) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(count->get_int64());
}

void tag_invoke(const boost::json::value_from_tag&, boost::json::value& jv,
                const LogMessage& message) {
    const auto timestamp =
        std::chrono::floor<std::chrono::microseconds>(message.timestamp_utc);
    std::string time = std::format("{:%Y-%m-%dT%H:%M:%S}Z", timestamp);

    jv = {{"source_service", message.source_service},
          {"timestamp_utc", time},
          {"status", message.status},
          {"payload", message.payload}};
}

NetworkClient::NetworkClient(boost::asio::io_context& io_context,
                             const std::string& ip, const std::string& port)
    : io_context_(io_context), socket_(io_context_), ip_(ip), port_(port) {}

boost::asio::awaitable<bool> NetworkClient::connect() {
    tcp::resolver resolver(io_context_);

    auto [ec_resolver, endpoints] = co_await resolver.async_resolve(
        ip_, port_, boost::asio::as_tuple(boost::asio::use_awaitable));

    if (ec_resolver) {
        std::cerr << "Resolver error: " << ec_resolver.message() << '\n';
        co_return false;
    }

    auto [ec_connect, _] = co_await boost::asio::async_connect(
        socket_, endpoints,
        boost::asio::as_tuple(boost::asio::cancel_after(
            kMaxTimeLimit, boost::asio::use_awaitable)));

    if (ec_connect) {
        std::cerr << "Unable to connect (" << ip_ << ":" << port_
                  << "): " << ec_connect.message() << '\n';
        co_return false;
    }

    std::cout << "Successfully connected (" << ip_ << ":" << port_ << ")\n";
    co_return true;
}

boost::asio::awaitable<SaveEventResult>
NetworkClient::save_event(std::string source, std::string status,
                          boost::json::object payload) {
    const LogMessage message{boost::uuids::to_string(id_generator_()),
                             std::move(source),
                             std::chrono::system_clock::now(),
                             std::move(status), std::move(payload)};
    const boost::json::value request{
        {"operation", "SaveEvent"},
        {"message_id", message.message_id},
        {"event", boost::json::value_from(message)},
    };
    const std::string request_data = boost::json::serialize(request) + '\n';
    if (request_data.size() > kMaxRequestSize) {
        co_return SaveEventResult::too_large;
    }

    boost::asio::steady_timer retry_timer(io_context_);

    for (std::size_t attempt = 0; attempt < kMaxAttempts; attempt++) {
        bool connected = socket_.is_open();

        if (!connected) {
            connected = co_await connect();
        }

        if (connected) {
            auto result = co_await exchange(request_data, kMaxResponseSize);
            if (const auto* response =
                    std::get_if<boost::json::object>(&result)) {
                if (log_error_response(*response)) {
                    co_return SaveEventResult::failed;
                }
                if (validate_ack(*response, message.message_id)) {
                    co_return SaveEventResult::confirmed;
                }

                std::cerr << "Invalid ACK: unexpected type or message_id\n";
                disconnect();
                co_return SaveEventResult::failed;
            }

            if (std::get<ExchangeError>(result) ==
                ExchangeError::invalid_response) {
                disconnect();
                co_return SaveEventResult::failed;
            }
        }

        disconnect();

        if (attempt + 1 < kMaxAttempts) {
            retry_timer.expires_after(std::chrono::milliseconds(1500));
            co_await retry_timer.async_wait(boost::asio::use_awaitable);
        }
    }

    co_return SaveEventResult::failed;
}

boost::asio::awaitable<std::optional<boost::json::object>>
NetworkClient::request_once(const boost::json::value& request,
                            std::size_t max_response_size) {
    const std::string request_data = boost::json::serialize(request) + '\n';
    if (request_data.size() > kMaxRequestSize) {
        std::cerr << "Request frame exceeds " << kMaxRequestSize << " bytes\n";
        co_return std::nullopt;
    }

    if (!socket_.is_open() && !(co_await connect())) {
        disconnect();
        co_return std::nullopt;
    }

    auto result = co_await exchange(request_data, max_response_size);
    auto* response = std::get_if<boost::json::object>(&result);
    if (!response) {
        disconnect();
        co_return std::nullopt;
    }
    if (log_error_response(*response)) {
        co_return std::nullopt;
    }

    co_return std::move(*response);
}

boost::asio::awaitable<std::optional<boost::json::array>>
NetworkClient::get_events(boost::json::object filters) {
    const boost::json::value request{
        {"operation", "GetEvents"},
        {"filters", std::move(filters)},
    };
    auto response = co_await request_once(request, kMaxEventsResponseSize);
    if (!response) {
        co_return std::nullopt;
    }

    const auto* type = response->if_contains("type");
    auto* events = response->if_contains("events");
    if (!type || !type->is_string() || type->get_string() != "events" ||
        !events || !events->is_array()) {
        std::cerr << "Invalid GetEvents response\n";
        disconnect();
        co_return std::nullopt;
    }

    co_return std::move(events->get_array());
}

boost::asio::awaitable<std::optional<EventStats>> NetworkClient::get_stats() {
    const boost::json::value request{{"operation", "GetStats"}};
    const auto response = co_await request_once(request, kMaxResponseSize);
    if (!response) {
        co_return std::nullopt;
    }

    const auto* type = response->if_contains("type");
    const auto total = read_count(*response, "total");
    const auto success = read_count(*response, "success");
    const auto error = read_count(*response, "error");
    if (!type || !type->is_string() || type->get_string() != "stats" ||
        !total || !success || !error || *success > *total ||
        *error != *total - *success) {
        std::cerr << "Invalid GetStats response\n";
        disconnect();
        co_return std::nullopt;
    }

    co_return EventStats{*total, *success, *error};
}

void NetworkClient::disconnect() {
    if (socket_.is_open()) {
        socket_.close();
    }
}

boost::asio::awaitable<NetworkClient::ExchangeResult>
NetworkClient::exchange(const std::string& request_data,
                        std::size_t max_response_size) {
    std::string received_string;
    auto dyn_buf = boost::asio::dynamic_buffer(received_string, max_response_size);

    auto [ec_write, bytes_written] = co_await boost::asio::async_write(
        socket_, boost::asio::buffer(request_data),
        boost::asio::as_tuple(boost::asio::cancel_after(
            kMaxTimeLimit, boost::asio::use_awaitable)));
    if (ec_write) {
        std::cerr << "Error sending data: " << ec_write.message() << '\n';
        co_return ExchangeError::transport;
    }

    auto [ec_read, bytes_read] = co_await boost::asio::async_read_until(
        socket_, dyn_buf, '\n',
        boost::asio::as_tuple(boost::asio::cancel_after(
            kMaxTimeLimit, boost::asio::use_awaitable)));
    if (ec_read) {
        std::cerr << "Error reading response: " << ec_read.message() << '\n';
        if (ec_read == boost::asio::error::not_found) {
            co_return ExchangeError::invalid_response;
        }
        co_return ExchangeError::transport;
    }

    boost::system::error_code parse_ec;
    auto response = boost::json::parse(
        boost::json::string_view(received_string.data(), bytes_read), parse_ec);
    if (parse_ec) {
        std::cerr << "Invalid response JSON: " << parse_ec.message() << '\n';
        co_return ExchangeError::invalid_response;
    }
    if (!response.is_object()) {
        std::cerr << "Response must be a JSON object\n";
        co_return ExchangeError::invalid_response;
    }

    co_return std::move(response.get_object());
}

bool NetworkClient::validate_ack(const boost::json::object& response,
                                 const std::string& id) {
    const auto* value_type = response.if_contains("type");
    if (!value_type || !value_type->is_string()) {
        return false;
    }
    if (value_type->get_string() != "ack") {
        return false;
    }

    const auto& value_id = response.if_contains("message_id");
    if (!value_id || !value_id->is_string()) {
        return false;
    }

    return value_id->get_string() == id;
}
