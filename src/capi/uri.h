#pragma once

// The URIs mapsql_open takes (include/mapsql.h): file:PATH, a plain PATH, :memory:, or
// mapsql://USER@HOST[:PORT][?server_key=KEY].

#include "client/connection.h"
#include "common/status.h"
#include "common/x25519.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mapsql
{

inline constexpr std::uint16_t kDefaultPort = 5480;

struct Uri
{
    bool remote = false;
    std::string path; // a file; empty for :memory:
    std::string user;
    std::string host;
    std::uint16_t port = kDefaultPort;
    std::optional<X25519Key> server_key; // the key the server must have
    DatabaseOptions options;
};

// kInvalidArgument with what is wrong for a URI that isn't one of the forms above.
Result<Uri> ParseUri(std::string_view text);

// Opens the connection a URI names; `password` is for mapsql:// URIs.
Result<std::unique_ptr<Connection>> OpenUri(std::string_view text, std::string_view password);

} // namespace mapsql
