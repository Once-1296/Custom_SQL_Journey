#pragma once

// The URIs mapsql_open takes (include/mapsql.h): file:PATH, a plain PATH, :memory:, or
// mapsql://USER@HOST[:PORT].

#include "client/connection.h"
#include "common/status.h"

#include <cstdint>
#include <memory>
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
    DatabaseOptions options;
};

// kInvalidArgument with what is wrong for a URI that isn't one of the forms above.
Result<Uri> ParseUri(std::string_view text);

// Opens the connection a URI names; `password` is for mapsql:// URIs.
Result<std::unique_ptr<Connection>> OpenUri(std::string_view text, std::string_view password);

} // namespace mapsql
