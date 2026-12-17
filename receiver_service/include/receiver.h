#pragma once

#include "EventRepository.h"
#include <boost/asio.hpp>

boost::asio::awaitable<void> listener(boost::asio::ip::tcp::acceptor acceptor,
                                      EventRepository& repository);
