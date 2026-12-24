#include "common/version.h"

#include <gtest/gtest.h>

#include <regex>
#include <string>

namespace mapsql
{
namespace
{

TEST(VersionTest, VersionStringIsSemanticVersion)
{
    // MAJOR.MINOR.PATCH with an optional pre-release suffix, e.g. "2.0.0" or "2.0.0-dev".
    const std::regex semver(R"(\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?)");
    const std::string version(VersionString());
    EXPECT_TRUE(std::regex_match(version, semver)) << "got \"" << version << '"';
}

TEST(VersionTest, MajorVersionIsTwo)
{
    EXPECT_EQ(VersionString().substr(0, 2), "2.");
}

} // namespace
} // namespace mapsql
