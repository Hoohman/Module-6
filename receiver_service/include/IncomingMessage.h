#pragma once

#include <boost/json/object.hpp>
#include <string>

struct IncomingMessage {
    std::string message_id;
    std::string source_service;
    std::string timestamp_utc;
    std::string status;
    boost::json::object payload;
};
