#pragma once

#include "connection.h"
#include <chrono>

void attachProxy(Session &session, const Profile &profile, std::chrono::seconds timeout);
void closeProxySocket(socket_t socket) noexcept;
