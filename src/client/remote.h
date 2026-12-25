#pragma once

// A connection to a mapsqld server (server/server.h) over the wire protocol (net/protocol.h):
// encrypted (net/secure_channel.h), and logging in with SCRAM-SHA-256 bound to the encrypted
// connection, so the password never crosses the network, the server proves it knows the
// password's keys before the client trusts it, and nobody in the middle can pass the login on.

#include "client/connection.h"
#include "common/x25519.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mapsql
{

// kPermissionDenied "the user name or password is wrong" when the login fails, or when the
// server's key isn't `server_key` (if given); kIoError when the server can't be reached.
Result<std::unique_ptr<Connection>> OpenRemote(const std::string &user, const std::string &host,
                                               std::uint16_t port, std::string_view password,
                                               const std::optional<X25519Key> &server_key = {});

} // namespace mapsql
