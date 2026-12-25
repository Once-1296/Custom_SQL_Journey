#include "index/key.h"

#include "common/crypto.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>
#include <vector>

namespace mapsql
{
namespace
{

std::string Hex(const Value &value, bool descending = false)
{
    std::string key;
    AppendKeyPart(key, value, descending);
    return ToHex(AsBytes(key));
}

// One example per line: the value, and its encoding in hexadecimal.
TEST(KeyTest, EachTypeEncodesAsTheHeaderSays)
{
    EXPECT_EQ(Hex(Value::Null(LogicalType::BigInt())), "00");
    EXPECT_EQ(Hex(Value::Boolean(false)), "0100");
    EXPECT_EQ(Hex(Value::Boolean(true)), "0101");
    EXPECT_EQ(Hex(Value::BigInt(0)), "018000000000000000");
    EXPECT_EQ(Hex(Value::BigInt(1)), "018000000000000001");
    EXPECT_EQ(Hex(Value::BigInt(-1)), "017fffffffffffffff");
    EXPECT_EQ(Hex(Value::Integer(-2)), "017ffffffffffffffe");
    EXPECT_EQ(Hex(Value::Decimal(1990, LogicalType::Decimal(8, 2))), "0180000000000007c6");
    EXPECT_EQ(Hex(Value::Date(1)), "018000000000000001");
    EXPECT_EQ(Hex(Value::Double(1.0)), "01bff0000000000000");
    EXPECT_EQ(Hex(Value::Double(-1.0)), "01400fffffffffffff");
    EXPECT_EQ(Hex(Value::Double(0.0)), "018000000000000000");
    EXPECT_EQ(Hex(Value::Double(-0.0)), "018000000000000000"); // -0 equals 0
    EXPECT_EQ(Hex(Value::Text("ab")), "0161620000");
    EXPECT_EQ(Hex(Value::Text("")), "010000");
    EXPECT_EQ(Hex(Value::Blob(std::string("a\0b", 3))), "016100ff620000");
    EXPECT_EQ(Hex(Value::BigInt(1), true), "fe7ffffffffffffffe");
    EXPECT_EQ(Hex(Value::Null(LogicalType::Text()), true), "ff");
}

TEST(KeyTest, RowIdsGoAtTheEndBigEndian)
{
    std::string key = EncodeKey(std::vector<Value>{Value::BigInt(7)});
    AppendKeyRowId(key, 0x0102030405060708);
    EXPECT_EQ(ToHex(AsBytes(key)), "0180000000000000070102030405060708");
    EXPECT_EQ(KeyRowId(key), 0x0102030405060708u);
}

TEST(KeyTest, PrefixEndIsTheFirstStringPastThePrefix)
{
    EXPECT_EQ(PrefixEnd("ab"), "ac");
    EXPECT_EQ(PrefixEnd(std::string("a\xff\xff", 3)), "b");
    EXPECT_EQ(PrefixEnd(std::string("\xff", 1)), std::nullopt);
    EXPECT_EQ(PrefixEnd(""), std::nullopt);
}

// How ORDER BY compares two values of one column: NULL first, then by value.
int Order(const Value &a, const Value &b)
{
    if (a.IsNull() || b.IsNull())
    {
        return static_cast<int>(!a.IsNull()) - static_cast<int>(!b.IsNull());
    }
    switch (a.Type().Id())
    {
    case TypeId::kBoolean:
        return static_cast<int>(a.GetBoolean()) - static_cast<int>(b.GetBoolean());
    case TypeId::kDouble:
        return a.GetDouble() < b.GetDouble() ? -1 : a.GetDouble() > b.GetDouble() ? 1 : 0;
    case TypeId::kText:
    case TypeId::kBlob:
    {
        const int order = a.GetBytes().compare(b.GetBytes());
        return order < 0 ? -1 : order > 0 ? 1 : 0;
    }
    default:
        return a.GetInteger() < b.GetInteger() ? -1 : a.GetInteger() > b.GetInteger() ? 1 : 0;
    }
}

Value RandomValue(std::mt19937_64 &random, TypeId type)
{
    if (random() % 8 == 0)
    {
        return Value::Null(type == TypeId::kText ? LogicalType::Text() : LogicalType::BigInt());
    }
    switch (type)
    {
    case TypeId::kBoolean:
        return Value::Boolean(random() % 2 == 0);
    case TypeId::kDouble:
    {
        const double pool[] = {0.0,
                               -0.0,
                               1.5,
                               -1.5,
                               1e300,
                               -1e300,
                               5e-324,
                               std::numeric_limits<double>::infinity(),
                               -std::numeric_limits<double>::infinity()};
        return random() % 2 == 0
                   ? Value::Double(pool[random() % std::size(pool)])
                   : Value::Double(std::ldexp(static_cast<double>(random() % 2001) - 1000.0,
                                              static_cast<int>(random() % 41) - 20));
    }
    case TypeId::kText:
    {
        std::string text(random() % 5, 'a');
        for (char &c : text)
        {
            c = "\x00\x01\xff"
                "ab"[random() % 5];
        }
        return Value::Text(text);
    }
    default:
    {
        const std::int64_t pool[] = {0, 1, -1, std::numeric_limits<std::int64_t>::max(),
                                     std::numeric_limits<std::int64_t>::min()};
        return Value::BigInt(random() % 3 == 0 ? pool[random() % std::size(pool)]
                                               : static_cast<std::int64_t>(random() % 2001) - 1000);
    }
    }
}

// The property: for random rows of two columns (with either order), sorting the encoded keys
// sorts the rows as ORDER BY would, and two keys are equal exactly when the rows are.
TEST(KeyPropertyTest, EncodedKeysSortAsTheValuesDo)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 random(seed);
    const TypeId types[] = {TypeId::kBigInt, TypeId::kDouble, TypeId::kText, TypeId::kBoolean};
    for (int trial = 0; trial < 200; ++trial)
    {
        const TypeId first = types[random() % std::size(types)];
        const TypeId second = types[random() % std::size(types)];
        const std::vector<bool> descending = {random() % 2 == 0, random() % 2 == 0};
        std::vector<std::vector<Value>> rows;
        for (int i = 0; i < 30; ++i)
        {
            rows.push_back({RandomValue(random, first), RandomValue(random, second)});
        }
        const auto compare = [&](const std::vector<Value> &a, const std::vector<Value> &b)
        {
            for (std::size_t c = 0; c < 2; ++c)
            {
                if (const int order = Order(a[c], b[c]); order != 0)
                {
                    return descending[c] ? -order : order;
                }
            }
            return 0;
        };
        const bool flags[] = {descending[0], descending[1]};
        for (const auto &a : rows)
        {
            for (const auto &b : rows)
            {
                const std::string ka = EncodeKey(a, flags);
                const std::string kb = EncodeKey(b, flags);
                const int expected = compare(a, b);
                const int actual = ka < kb ? -1 : ka > kb ? 1 : 0;
                ASSERT_EQ(actual, expected) << a[0].ToString() << ", " << a[1].ToString() << " vs "
                                            << b[0].ToString() << ", " << b[1].ToString();
                // The first column's encoding is a prefix of every key with its value.
                std::string prefix;
                AppendKeyPart(prefix, a[0], descending[0]);
                ASSERT_EQ(kb.starts_with(prefix), Order(a[0], b[0]) == 0);
            }
        }
    }
}

} // namespace
} // namespace mapsql
