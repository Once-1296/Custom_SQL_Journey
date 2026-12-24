#pragma once

#include <gtest/gtest.h>

// Expects `statement` to fail an assert(), for tests of misuse that only a bug can cause.
// Release builds compile assertions out, so there the test is skipped instead of running code
// whose behavior would be undefined. (The statement is still compiled, just never run.)
#ifdef NDEBUG
#define MAPSQL_EXPECT_ASSERT_FAILURE(statement)                                                    \
    if constexpr (false)                                                                           \
    {                                                                                              \
        statement;                                                                                 \
    }                                                                                              \
    GTEST_SKIP() << "assertions are disabled in this build (NDEBUG)"
#else
#define MAPSQL_EXPECT_ASSERT_FAILURE(statement) EXPECT_DEATH(statement, "Assertion")
#endif
