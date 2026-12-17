#include "log_filter.h"
#include "sender.h"
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

static const std::vector<FilterRule> kDefaultFilterRules{
    {"subnet", "192.168.0.0/24"},
};

struct ActiveFilter {
    std::vector<FilterRule> rules = kDefaultFilterRules;
    std::unique_ptr<IFilter> filter = create_filter(rules);
};

static boost::asio::awaitable<void>
save_file(NetworkClient& client, const IFilter& filter, std::string path) {
    std::ifstream input(path);
    if (!input) {
        std::cerr << "Cannot open input file: " << path << '\n';
        co_return;
    }

    std::size_t confirmed = 0;
    std::size_t skipped = 0;
    std::size_t line_number = 0;
    std::string line;
    while (std::getline(input, line)) {
        ++line_number;
        if (line.ends_with('\r')) {
            line.pop_back();
        }
        const auto result = evaluate_log_line(line, filter);
        boost::json::object payload{
            {"raw_line", line},
            {"filter_decision", result.accepted ? "accepted" : "rejected"},
        };
        if (result.parsed_ip) {
            payload["parsed_ip"] =
                boost::asio::ip::address_v4(*result.parsed_ip).to_string();
        }
        if (!result.accepted) {
            payload["reject_reason"] =
                result.parsed_ip ? "outside_filter" : "invalid_ipv4";
        }

        const auto delivery = co_await client.save_event(
            "ipv4_filter", result.parsed_ip ? "success" : "error",
            std::move(payload));
        if (delivery == SaveEventResult::too_large) {
            std::cerr << "Skipping line " << line_number
                      << ": JSON request exceeds the frame size limit\n";
            ++skipped;
            continue;
        }
        if (delivery == SaveEventResult::failed) {
            std::cerr << "Import stopped at line " << line_number
                      << ". Confirmed events: " << confirmed << '\n';
            co_return;
        }
        ++confirmed;
    }

    if (input.bad() || !input.eof()) {
        std::cerr << "Error reading " << path << ". Confirmed events: " << confirmed
                  << '\n';
        co_return;
    }
    std::cout << "Confirmed events: " << confirmed << '\n'
              << "Skipped lines: " << skipped << '\n';
}

static boost::asio::awaitable<void> print_stats(NetworkClient& client) {
    const auto stats = co_await client.get_stats();
    if (!stats) {
        co_return;
    }

    std::cout << "Total events: " << stats->total << '\n'
              << "Successful events: " << stats->success << '\n'
              << "Failed events: " << stats->error << '\n';
}

static std::optional<std::pair<std::string_view, std::string_view>>
split_key_value(std::string_view argument) {
    const auto separator = argument.find('=');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 == argument.size()) {
        return std::nullopt;
    }
    return std::pair{argument.substr(0, separator),
                     argument.substr(separator + 1)};
}

static std::optional<boost::json::object>
parse_event_filters(std::istream& input) {
    boost::json::object filters;
    std::string token;
    while (input >> token) {
        const auto field = split_key_value(token);
        if (!field) {
            return std::nullopt;
        }

        const std::string key(field->first);
        const auto value = field->second;
        if (filters.contains(key)) {
            return std::nullopt;
        }
        if (key == "limit" || key == "offset") {
            std::int64_t number;
            const auto* end = value.data() + value.size();
            const auto conversion = std::from_chars(value.data(), end, number);
            if (conversion.ec != std::errc{} || conversion.ptr != end) {
                return std::nullopt;
            }
            filters.emplace(key, number);
        } else {
            filters.emplace(key, std::string(value));
        }
    }
    return filters;
}

static void print_active_filter(const std::vector<FilterRule>& rules) {
    if (rules.empty()) {
        std::cout << "IPv4 filter: all valid addresses\n";
        return;
    }
    std::cout << "IPv4 filter:";
    for (const auto& rule : rules) {
        std::cout << ' ' << rule.type << '=' << rule.value;
    }
    std::cout << '\n';
}

static void configure_filter(ActiveFilter& active, std::istream& arguments) {
    constexpr auto usage =
        "Usage: filter set <subnet=CIDR|range=START-END> ... "
        "or filter <show|clear|reset>";
    std::string action;
    arguments >> action;
    std::vector<FilterRule> rules;
    if (action == "set") {
        std::string token;
        while (arguments >> token) {
            const auto rule = split_key_value(token);
            if (!rule) {
                throw std::invalid_argument(
                    std::string("Invalid filter rule: ") + token);
            }
            rules.push_back(
                {std::string(rule->first), std::string(rule->second)});
        }
        if (rules.empty()) {
            throw std::invalid_argument(usage);
        }
    } else {
        std::string extra;
        if (arguments >> extra) {
            throw std::invalid_argument(usage);
        }
        if (action == "show") {
            print_active_filter(active.rules);
            return;
        }
        if (action == "reset") {
            rules = kDefaultFilterRules;
        } else if (action != "clear") {
            throw std::invalid_argument(usage);
        }
    }

    auto filter = create_filter(rules);
    active = {std::move(rules), std::move(filter)};
    print_active_filter(active.rules);
}

static boost::asio::awaitable<void> print_events(NetworkClient& client,
                                                 boost::json::object filters) {
    auto events = co_await client.get_events(std::move(filters));
    if (events) {
        std::cout << boost::json::serialize(*events) << '\n';
    }
}

static void print_help() {
    std::cout << "save <path>            Save events from a text file\n"
                 "events [key=value ...] Read stored events\n"
                 "stats                  Read event counts\n"
                 "filter set <subnet=CIDR|range=START-END> ...\n"
                 "filter <show|clear|reset>\n"
                 "help                   Show commands\n"
                 "exit                   Close the client\n";
}

static boost::asio::awaitable<void> execute_command(NetworkClient& client,
                                                    const IFilter& filter,
                                                    const std::string& command,
                                                    std::istream& arguments) {
    if (command == "save") {
        std::string path;
        if (!std::getline(arguments >> std::ws, path) || path.empty()) {
            std::cerr << "Usage: save <path>\n";
            co_return;
        }
        co_await save_file(client, filter, std::move(path));
    } else if (command == "events") {
        auto filters = parse_event_filters(arguments);
        if (!filters) {
            std::cerr << "Usage: events [key=value ...]\n";
            co_return;
        }
        co_await print_events(client, std::move(*filters));
    } else if (command == "stats") {
        std::string extra;
        if (arguments >> extra) {
            std::cerr << "Usage: stats\n";
            co_return;
        }
        co_await print_stats(client);
    } else {
        std::cerr << "Unknown command. Type help for available commands.\n";
    }
}

int main() {
    std::cout << "IPv4 Filter Service\n";
    print_help();

    boost::asio::io_context io_context;
    const char* receiver_host = std::getenv("RECEIVER_HOST");
    NetworkClient client(
        io_context,
        receiver_host && *receiver_host ? receiver_host : "127.0.0.1", "30303");

    ActiveFilter active;
    for (std::string line;;) {
        std::cout << "> " << std::flush;
        if (!std::getline(std::cin, line)) {
            break;
        }

        std::istringstream arguments(line);
        std::string command;
        if (!(arguments >> command)) {
            continue;
        }
        if (command == "exit") {
            break;
        }
        if (command == "help") {
            print_help();
            continue;
        }

        try {
            if (command == "filter") {
                configure_filter(active, arguments);
                continue;
            }
            io_context.restart();
            auto result = boost::asio::co_spawn(
                io_context,
                execute_command(client, *active.filter, command, arguments),
                boost::asio::use_future);
            io_context.run();
            result.get();
        } catch (const std::exception& e) {
            std::cerr << "Sender error: " << e.what() << '\n';
        }
        client.disconnect();
    }

    return 0;
}
