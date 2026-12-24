#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>

namespace mapsql::test
{

// The seed for randomized tests: the MAPSQL_TEST_SEED environment variable if it is set,
// otherwise a fixed default so ordinary runs are reproducible. Tests report the seed with
// SCOPED_TRACE(DescribeSeed(seed)), so a failure can be replayed with MAPSQL_TEST_SEED=<seed>.
inline std::uint64_t TestSeed()
{
    if (const char *seed = std::getenv("MAPSQL_TEST_SEED"))
    {
        return std::stoull(seed);
    }
    return 20261224;
}

// How much work randomized tests do, as a multiple of their default: the MAPSQL_TEST_SCALE
// environment variable, or 1. Long runs use e.g. MAPSQL_TEST_SCALE=50.
inline std::uint64_t TestScale()
{
    if (const char *scale = std::getenv("MAPSQL_TEST_SCALE"))
    {
        return std::stoull(scale);
    }
    return 1;
}

// E.g. "seed 42 (replay with MAPSQL_TEST_SEED=42)".
inline std::string DescribeSeed(std::uint64_t seed)
{
    const std::string number = std::to_string(seed);
    return "seed " + number + " (replay with MAPSQL_TEST_SEED=" + number + ")";
}

} // namespace mapsql::test
