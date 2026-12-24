#include "common/version.h"

namespace mapsql
{

std::string_view VersionString() noexcept
{
    return MAPSQL_VERSION_STRING;
}

} // namespace mapsql
