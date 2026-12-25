#include "common/status.h"

#include "support/expect_assert.h"

#include <gtest/gtest.h>

#include <memory>
#include <sstream>
#include <string>

namespace mapsql
{
namespace
{

// ----- Status -----

TEST(StatusTest, DefaultStatusIsOk)
{
    const Status status;
    EXPECT_TRUE(status.IsOk());
    EXPECT_EQ(status.Code(), ErrorCode::kOk);
    EXPECT_EQ(status.Message(), "");
    EXPECT_EQ(status, Status::Ok());
}

TEST(StatusTest, ErrorStatusKeepsItsCodeAndMessage)
{
    const Status status(ErrorCode::kNotFound, "table \"users\" does not exist");
    EXPECT_FALSE(status.IsOk());
    EXPECT_EQ(status.Code(), ErrorCode::kNotFound);
    EXPECT_EQ(status.Message(), "table \"users\" does not exist");
}

TEST(StatusTest, ToStringNamesTheCodeAndIncludesTheMessage)
{
    EXPECT_EQ(Status().ToString(), "OK");
    EXPECT_EQ(Status(ErrorCode::kSyntaxError, "unexpected ')'").ToString(),
              "SyntaxError: unexpected ')'");
}

TEST(StatusTest, StreamsAsItsString)
{
    std::ostringstream out;
    out << Status(ErrorCode::kBusy, "database is locked") << " / " << ErrorCode::kCorruption;
    EXPECT_EQ(out.str(), "Busy: database is locked / Corruption");
}

TEST(StatusTest, StatusesAreEqualWhenCodeAndMessageMatch)
{
    EXPECT_EQ(Status(ErrorCode::kIoError, "disk full"), Status(ErrorCode::kIoError, "disk full"));
    EXPECT_NE(Status(ErrorCode::kIoError, "disk full"), Status(ErrorCode::kIoError, "no disk"));
    EXPECT_NE(Status(ErrorCode::kIoError, "x"), Status(ErrorCode::kCorruption, "x"));
    EXPECT_NE(Status(ErrorCode::kIoError, "x"), Status());
}

TEST(StatusTest, EveryErrorCodeHasAName)
{
    EXPECT_EQ(ErrorCodeName(ErrorCode::kOk), "OK");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kSyntaxError), "SyntaxError");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kNotFound), "NotFound");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kAlreadyExists), "AlreadyExists");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kTypeError), "TypeError");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kDataError), "DataError");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kConstraintViolation), "ConstraintViolation");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kIoError), "IoError");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kCorruption), "Corruption");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kBusy), "Busy");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kPermissionDenied), "PermissionDenied");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kInvalidArgument), "InvalidArgument");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kNotSupported), "NotSupported");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kInternal), "Internal");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kResourceExhausted), "ResourceExhausted");
    EXPECT_EQ(ErrorCodeName(ErrorCode::kRaised), "Raised");
}

TEST(StatusTest, ValuesOutsideTheEnumAreNamedUnknown)
{
    EXPECT_EQ(ErrorCodeName(static_cast<ErrorCode>(200)), "Unknown");
}

TEST(StatusDeathTest, AnErrorStatusCannotUseTheOkCode)
{
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(Status(ErrorCode::kOk, "not an error")));
}

// ----- Result<T> -----

TEST(ResultTest, HoldsAValue)
{
    const Result<int> result = 42;
    ASSERT_TRUE(result.IsOk());
    EXPECT_EQ(result.Value(), 42);
    EXPECT_EQ(*result, 42);
    EXPECT_TRUE(result.GetStatus().IsOk());
}

TEST(ResultTest, HoldsAnError)
{
    const Result<int> result = Status(ErrorCode::kDataError, "division by zero");
    ASSERT_FALSE(result.IsOk());
    EXPECT_EQ(result.GetStatus(), Status(ErrorCode::kDataError, "division by zero"));
}

TEST(ResultTest, ArrowReachesMembersOfTheValue)
{
    const Result<std::string> result = std::string("mapsql");
    EXPECT_EQ(result->size(), 6u);
}

struct Node
{
    virtual ~Node() = default;
};
struct LiteralNode : Node
{
};

TEST(ResultTest, ConvertsFromTypesConvertibleToTheValueType)
{
    const Result<std::string> from_literal = "orders"; // const char * -> std::string
    EXPECT_EQ(*from_literal, "orders");

    // The common factory shape: return a derived node where a base pointer is expected.
    const Result<std::unique_ptr<Node>> from_derived = std::make_unique<LiteralNode>();
    ASSERT_TRUE(from_derived.IsOk());
    EXPECT_NE(*from_derived, nullptr);
}

TEST(ResultTest, SupportsMoveOnlyValues)
{
    Result<std::unique_ptr<int>> result = std::make_unique<int>(7);
    const std::unique_ptr<int> value = std::move(result).Value();
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 7);
}

TEST(ResultTest, ValueOrFallsBackOnError)
{
    const Result<int> good = 1;
    const Result<int> bad = Status(ErrorCode::kNotFound, "missing");
    EXPECT_EQ(good.ValueOr(0), 1);
    EXPECT_EQ(bad.ValueOr(0), 0);
}

// Small functions that use the propagation macros the way engine code will.
Status RequireNonNegative(int n)
{
    if (n < 0)
    {
        return Status(ErrorCode::kInvalidArgument, std::to_string(n) + " is negative");
    }
    return Status::Ok();
}

Status RequireBothNonNegative(int a, int b)
{
    MAPSQL_RETURN_IF_ERROR(RequireNonNegative(a));
    MAPSQL_RETURN_IF_ERROR(RequireNonNegative(b));
    return Status::Ok();
}

Result<int> Halve(int n)
{
    if (n % 2 != 0)
    {
        return Status(ErrorCode::kInvalidArgument, std::to_string(n) + " is odd");
    }
    return n / 2;
}

Result<int> Quarter(int n)
{
    MAPSQL_ASSIGN_OR_RETURN(const int half, Halve(n));
    MAPSQL_ASSIGN_OR_RETURN(const int quarter, Halve(half));
    return quarter;
}

TEST(ResultTest, ReturnIfErrorStopsAtTheFirstError)
{
    EXPECT_TRUE(RequireBothNonNegative(1, 2).IsOk());
    EXPECT_EQ(RequireBothNonNegative(-1, -2),
              Status(ErrorCode::kInvalidArgument, "-1 is negative"));
    EXPECT_EQ(RequireBothNonNegative(1, -2), Status(ErrorCode::kInvalidArgument, "-2 is negative"));
}

TEST(ResultTest, AssignOrReturnUnwrapsValuesAndPropagatesErrors)
{
    EXPECT_EQ(Quarter(12).Value(), 3);
    EXPECT_EQ(Quarter(5).GetStatus(), Status(ErrorCode::kInvalidArgument, "5 is odd"));
    EXPECT_EQ(Quarter(6).GetStatus(), Status(ErrorCode::kInvalidArgument, "3 is odd"));
}

TEST(ResultDeathTest, AResultCannotHoldAnOkStatus)
{
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(Result<int>(Status())));
}

TEST(ResultDeathTest, ValueOfAnErrorResultAsserts)
{
    const Result<int> result = Status(ErrorCode::kInternal, "boom");
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(result.Value()));
}

} // namespace
} // namespace mapsql
