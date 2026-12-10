#pragma once

#include "log_message.h"
#include <boost/asio.hpp>
#include <boost/json.hpp>
#include <boost/uuid.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

void tag_invoke(const boost::json::value_from_tag&, boost::json::value& jv,
                const LogMessage& message);

struct EventStats {
    std::uint64_t total;
    std::uint64_t success;
    std::uint64_t error;
};

enum class SaveEventResult : std::uint8_t { confirmed, too_large, failed };

class NetworkClient {
public:
    NetworkClient(boost::asio::io_context& io_context, const std::string& ip,
                  const std::string& port);

    boost::asio::awaitable<bool> connect();
    boost::asio::awaitable<SaveEventResult>
    save_event(std::string source, std::string status, boost::json::object payload);
    boost::asio::awaitable<std::optional<boost::json::array>>
    get_events(boost::json::object filters = {});
    boost::asio::awaitable<std::optional<EventStats>> get_stats();
    void disconnect();

private:
    enum class ExchangeError : std::uint8_t { transport, invalid_response };
    using ExchangeResult = std::variant<boost::json::object, ExchangeError>;

    bool validate_ack(const boost::json::object& response,
                      const std::string& id);
    boost::asio::awaitable<ExchangeResult>
    exchange(const std::string& request_data, std::size_t max_response_size);
    boost::asio::awaitable<std::optional<boost::json::object>>
    request_once(const boost::json::value& request,
                 std::size_t max_response_size);

    static constexpr std::size_t kMaxAttempts = 3;
    boost::uuids::random_generator id_generator_;
    boost::asio::io_context& io_context_;
    boost::asio::ip::tcp::socket socket_;
    std::string ip_;
    std::string port_;
};
