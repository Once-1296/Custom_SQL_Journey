#pragma once

#include <string_view>

namespace mapsql
{

// The MapSQL version: "MAJOR.MINOR.PATCH", plus "-SUFFIX" for pre-releases (e.g. "2.0.0-dev").
std::string_view VersionString() noexcept;

} // namespace mapsql
