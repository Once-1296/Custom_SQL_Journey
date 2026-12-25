#pragma once

// A connection to a mapsqld server (server/server.h) over the wire protocol (net/protocol.h),
// logging in with SCRAM-SHA-256: the password never crosses the network, and the server proves
// it knows the password's keys before the client trusts it.

#include "client/connection.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace mapsql
{

// kPermissionDenied "the user name or password is wrong" when the login fails, kIoError when the
// server can't be reached.
Result<std::unique_ptr<Connection>> OpenRemote(const std::string &user, const std::string &host,
                                               std::uint16_t port, std::string_view password);

} // namespace mapsql
