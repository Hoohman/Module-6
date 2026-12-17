#pragma once

#include <boost/json/object.hpp>
#include <chrono>
#include <string>

struct LogMessage {
    std::string message_id;
    std::string source_service;
    std::chrono::system_clock::time_point timestamp_utc;
    std::string status;
    boost::json::object payload;
};
