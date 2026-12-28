#include "common/function_ref.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>

namespace mapsql
{
namespace
{

// What a FunctionRef calls with: the arguments it is given, and the result comes back.
int Apply(FunctionRef<int(int)> f, int x)
{
    return f(x);
}

TEST(FunctionRefTest, CallsALambdaWithItsArgumentsAndReturnsItsResult)
{
    EXPECT_EQ(Apply([](int x) { return x + 1; }, 41), 42);
}

// It refers to the callable rather than copying it: what the call changes is changed in the
// caller's lambda, and a lambda with many captures needs no room of its own.
TEST(FunctionRefTest, RefersToTheCallableItWasGiven)
{
    int calls = 0;
    std::string a = "a";
    std::string b = "b";
    std::string c = "c";
    auto count = [&calls, &a, &b, &c](int x)
    {
        ++calls;
        return x + static_cast<int>(a.size() + b.size() + c.size());
    };
    EXPECT_EQ(Apply(count, 1), 4);
    EXPECT_EQ(Apply(count, 2), 5);
    EXPECT_EQ(calls, 2);
}

TEST(FunctionRefTest, PassesArgumentsThatOnlyMove)
{
    const auto take = [](std::unique_ptr<int> p) { return *p; };
    const FunctionRef<int(std::unique_ptr<int>)> f = take;
    EXPECT_EQ(f(std::make_unique<int>(7)), 7);
}

TEST(FunctionRefTest, CallsAMutableLambdaKeepingItsState)
{
    auto next = [n = 0]() mutable { return ++n; };
    const FunctionRef<int()> f = next;
    EXPECT_EQ(f(), 1);
    EXPECT_EQ(f(), 2);
    EXPECT_EQ(next(), 3);
}

} // namespace
} // namespace mapsql
