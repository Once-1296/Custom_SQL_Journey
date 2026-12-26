#include "storage/record.h"

#include "storage/overflow.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <memory>
#include <random>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

class RecordTest : public testing::Test
{
protected:
    void SetUp() override
    {
        Result<std::unique_ptr<Pager>> pager =
            Pager::Create(std::make_unique<MemoryFile>(), {.page_size = 512, .cache_pages = 8});
        ASSERT_TRUE(pager.IsOk());
        pager_ = std::move(pager).Value();
    }

    std::vector<Value> RoundTrip(const RecordFormat &format, const std::vector<Value> &values,
                                 std::size_t max_size = 100000)
    {
        Result<std::vector<std::byte>> record = format.Encode(values, *pager_, max_size);
        EXPECT_TRUE(record.IsOk()) << record.GetStatus();
        std::vector<Value> out;
        EXPECT_TRUE(format.DecodeAll(*record, *pager_, out).IsOk());
        return out;
    }

    void LargestValuesMoveOut(const RecordFormat &format, std::size_t entry);
    void DamageIsReported(const RecordFormat &format, std::size_t length_at);

    std::unique_ptr<Pager> pager_;
};

const LogicalType kDecimal = LogicalType::Decimal(10, 2);

std::vector<LogicalType> EveryType()
{
    return {LogicalType::Boolean(),
            LogicalType::SmallInt(),
            LogicalType::Integer(),
            LogicalType::BigInt(),
            LogicalType::Real(),
            LogicalType::Double(),
            kDecimal,
            LogicalType::Text(),
            LogicalType::Varchar(5),
            LogicalType::Blob(),
            LogicalType::Date(),
            LogicalType::Time(),
            LogicalType::Timestamp()};
}

TEST_F(RecordTest, EveryTypeRoundTrips)
{
    const RecordFormat format(EveryType());
    const std::vector<Value> values = {
        Value::Boolean(true),
        Value::SmallInt(-32768),
        Value::Integer(2147483647),
        Value::BigInt(-9223372036854775807 - 1),
        Value::Real(0.1f),
        Value::Double(-2.5e300),
        Value::Decimal(-12345, kDecimal),
        Value::Text("héllo"),
        Value::Text("abc", LogicalType::Varchar(5)),
        Value::Blob(std::string("\0\xFF", 2)),
        Value::Date(-719162),
        Value::Time(86399999999),
        Value::Timestamp(-1),
    };
    EXPECT_EQ(RoundTrip(format, values), values);
}

TEST_F(RecordTest, NullsRoundTrip)
{
    const std::vector<LogicalType> types = EveryType();
    const RecordFormat format(types);
    std::vector<Value> values;
    for (const LogicalType &type : types)
    {
        values.push_back(Value::Null(type));
    }
    EXPECT_EQ(RoundTrip(format, values), values);
}

TEST_F(RecordTest, CompactRecordsFollowTheDocumentedLayout)
{
    const RecordFormat format({LogicalType::Integer(), LogicalType::Text(), LogicalType::BigInt()});
    const std::vector<Value> values = {Value::Integer(5), Value::Text("ab"),
                                       Value::Null(LogicalType::BigInt())};
    Result<std::vector<std::byte>> record = format.Encode(values, *pager_, 1000);
    ASSERT_TRUE(record.IsOk());
    const std::vector<int> expected = {
        0x04,                               // null bitmap: column 2 is NULL
        0x05, 0x00, 0x00, 0x00,             // INTEGER 5
        0x11, 0x00,                         // the TEXT's bytes start at offset 17
        0x02, 0x00,                         // and are 2 long
        0,    0,    0,    0,    0, 0, 0, 0, // the NULL BIGINT keeps its space
        'a',  'b',                          // the variable area
    };
    std::vector<int> actual;
    for (const std::byte byte : *record)
    {
        actual.push_back(std::to_integer<int>(byte));
    }
    EXPECT_EQ(actual, expected);
}

TEST_F(RecordTest, WideRecordsFollowTheDocumentedLayout)
{
    // MapSQL 2.0's records, which the tables it made keep.
    const RecordFormat format({LogicalType::Integer(), LogicalType::Text(), LogicalType::BigInt()},
                              RecordVersion::kWide);
    const std::vector<Value> values = {Value::Integer(5), Value::Text("ab"),
                                       Value::Null(LogicalType::BigInt())};
    Result<std::vector<std::byte>> record = format.Encode(values, *pager_, 1000);
    ASSERT_TRUE(record.IsOk());
    const std::vector<int> expected = {
        0x04,                               // null bitmap: column 2 is NULL
        0x05, 0x00, 0x00, 0x00,             // INTEGER 5
        0x15, 0x00, 0x00, 0x00,             // the TEXT's bytes start at offset 21
        0x02, 0x00, 0x00, 0x00,             // and are 2 long
        0,    0,    0,    0,    0, 0, 0, 0, // the NULL BIGINT keeps its space
        'a',  'b',                          // the variable area
    };
    std::vector<int> actual;
    for (const std::byte byte : *record)
    {
        actual.push_back(std::to_integer<int>(byte));
    }
    EXPECT_EQ(actual, expected);
}

TEST_F(RecordTest, ChosenColumnsAreDecodedInTheOrderAsked)
{
    const RecordFormat format(
        {LogicalType::Integer(), LogicalType::Text(), LogicalType::Boolean()});
    Result<std::vector<std::byte>> record = format.Encode(
        std::vector<Value>{Value::Integer(1), Value::Text("x"), Value::Boolean(false)}, *pager_,
        100);
    ASSERT_TRUE(record.IsOk());
    std::vector<Value> out;
    const std::uint32_t columns[] = {2, 0};
    ASSERT_TRUE(format.Decode(*record, *pager_, columns, out).IsOk());
    EXPECT_EQ(out, (std::vector<Value>{Value::Boolean(false), Value::Integer(1)}));
}

TEST_F(RecordTest, TheLargestValuesMoveToOverflowChains)
{
    for (const auto &[version, entry] :
         {std::pair{RecordVersion::kCompact, 4}, std::pair{RecordVersion::kWide, 8}})
    {
        SCOPED_TRACE(entry);
        LargestValuesMoveOut(
            RecordFormat({LogicalType::Text(), LogicalType::Text(), LogicalType::Blob()}, version),
            static_cast<std::size_t>(entry));
    }
}

void RecordTest::LargestValuesMoveOut(const RecordFormat &format, std::size_t entry)
{
    const std::vector<Value> values = {Value::Text(std::string(300, 'a')),
                                       Value::Text(std::string(50, 'b')),
                                       Value::Blob(std::string(2000, 'c'))};
    Result<std::vector<std::byte>> record = format.Encode(values, *pager_, 200);
    ASSERT_TRUE(record.IsOk());
    // The blob and the long text moved out; the 50-byte text fits.
    EXPECT_EQ(record->size(), 1 + 3 * entry + 12 + 50 + 12);
    std::vector<Value> out;
    ASSERT_TRUE(format.DecodeAll(*record, *pager_, out).IsOk());
    EXPECT_EQ(out, values);
    const std::uint32_t used = pager_->PageCount() - 1;
    ASSERT_TRUE(format.FreeOverflow(*record, *pager_).IsOk());
    EXPECT_EQ(pager_->FreePageCount(), used);
}

TEST_F(RecordTest, ShortValuesStayInlineAndOnlyLongOnesMoveOut)
{
    // Forty short texts and a long one: a record with room keeps the short ones whatever their
    // number, and moves out only the value over the inline limit.
    const RecordFormat format(std::vector<LogicalType>(41, LogicalType::Text()));
    std::vector<Value> values;
    for (int i = 0; i < 40; ++i)
    {
        values.push_back(Value::Text("value " + std::to_string(i)));
    }
    values.push_back(Value::Text(std::string(300, 'x')));
    const std::uint32_t pages = pager_->PageCount();
    Result<std::vector<std::byte>> record = format.Encode(values, *pager_, 100000, 100);
    ASSERT_TRUE(record.IsOk());
    EXPECT_EQ(pager_->PageCount() - pages, 1u); // the long text's overflow page, nothing else
    std::vector<Value> out;
    ASSERT_TRUE(format.DecodeAll(*record, *pager_, out).IsOk());
    EXPECT_EQ(out, values);
    // Without an inline limit, a record with room keeps every value.
    Result<std::vector<std::byte>> whole = format.Encode(values, *pager_, 100000);
    ASSERT_TRUE(whole.IsOk());
    EXPECT_EQ(pager_->PageCount() - pages, 1u);
}

TEST_F(RecordTest, ACompactRecordStaysWithinWhatItsEntriesReach)
{
    // Room for 60,000 bytes, but a compact entry's offset and length stop at 32,767: the longest
    // value moves out instead.
    const RecordFormat format({LogicalType::Text(), LogicalType::Text()});
    const std::vector<Value> values = {Value::Text(std::string(30000, 'a')),
                                       Value::Text(std::string(20000, 'b'))};
    Result<std::vector<std::byte>> record = format.Encode(values, *pager_, 60000);
    ASSERT_TRUE(record.IsOk());
    EXPECT_EQ(record->size(), 1 + 2 * 4 + 12 + 20000u);
    std::vector<Value> out;
    ASSERT_TRUE(format.DecodeAll(*record, *pager_, out).IsOk());
    EXPECT_EQ(out, values);
}

TEST_F(RecordTest, MinimumSizeIsWhatTheSmallestRecordTakes)
{
    for (const auto &[version, entry] :
         {std::pair{RecordVersion::kCompact, 4}, std::pair{RecordVersion::kWide, 8}})
    {
        const RecordFormat format({LogicalType::BigInt(), LogicalType::Text(), LogicalType::Text()},
                                  version);
        EXPECT_EQ(format.MinimumSize(), static_cast<std::size_t>(1 + 8 + 2 * entry + 2 * 12));
        const std::vector<Value> values = {Value::BigInt(1), Value::Text(std::string(100, 'x')),
                                           Value::Text(std::string(100, 'y'))};
        Result<std::vector<std::byte>> record =
            format.Encode(values, *pager_, format.MinimumSize());
        ASSERT_TRUE(record.IsOk());
        EXPECT_EQ(record->size(), format.MinimumSize());
    }
}

TEST_F(RecordTest, DamagedRecordsAreReported)
{
    for (const auto &[version, length_at] :
         {std::pair{RecordVersion::kCompact, 4}, std::pair{RecordVersion::kWide, 6}})
    {
        SCOPED_TRACE(length_at);
        DamageIsReported(RecordFormat({LogicalType::Boolean(), LogicalType::Text()}, version),
                         static_cast<std::size_t>(length_at));
    }
}

void RecordTest::DamageIsReported(const RecordFormat &format, std::size_t length_at)
{
    Result<std::vector<std::byte>> record =
        format.Encode(std::vector<Value>{Value::Boolean(true), Value::Text("abc")}, *pager_, 100);
    ASSERT_TRUE(record.IsOk());
    std::vector<Value> out;
    EXPECT_EQ(format.DecodeAll(std::span(*record).first(5), *pager_, out).Code(),
              ErrorCode::kCorruption);
    std::vector<std::byte> bad_boolean = *record;
    bad_boolean[1] = std::byte{2};
    EXPECT_EQ(format.DecodeColumn(bad_boolean, *pager_, 0).GetStatus().Code(),
              ErrorCode::kCorruption);
    std::vector<std::byte> bad_length = *record;
    bad_length[length_at] = std::byte{200}; // the TEXT's length, past the record
    EXPECT_EQ(format.DecodeColumn(bad_length, *pager_, 1).GetStatus().Code(),
              ErrorCode::kCorruption);
}

Value RandomValue(std::mt19937_64 &rng, const LogicalType &type)
{
    std::uniform_int_distribution<std::int64_t> any;
    if (std::uniform_int_distribution<int>(0, 4)(rng) == 0)
    {
        return Value::Null(type);
    }
    const std::int64_t bits = any(rng);
    switch (type.Id())
    {
    case TypeId::kBoolean:
        return Value::Boolean((bits & 1) != 0);
    case TypeId::kSmallInt:
        return Value::SmallInt(static_cast<std::int16_t>(bits));
    case TypeId::kInteger:
        return Value::Integer(static_cast<std::int32_t>(bits));
    case TypeId::kBigInt:
        return Value::BigInt(bits);
    case TypeId::kReal:
        return Value::Real(static_cast<float>(bits % 100000) / 7.0f);
    case TypeId::kDouble:
        return Value::Double(static_cast<double>(bits) / 3.0);
    case TypeId::kDecimal:
        return Value::Decimal(bits % 1'000'000'000, type);
    case TypeId::kDate:
        return Value::Date(static_cast<std::int32_t>(bits % 2'000'000));
    case TypeId::kTime:
        return Value::Time((bits & 0xFFFFFFFFFF) % 86'400'000'000);
    case TypeId::kTimestamp:
        return Value::Timestamp(bits / 1000);
    case TypeId::kText:
    case TypeId::kVarchar:
    case TypeId::kBlob:
    {
        const std::size_t length = std::uniform_int_distribution<int>(0, 3)(rng) == 0
                                       ? std::uniform_int_distribution<std::size_t>(0, 3000)(rng)
                                       : std::uniform_int_distribution<std::size_t>(0, 30)(rng);
        std::string bytes(length, '\0');
        for (char &c : bytes)
        {
            c = static_cast<char>('a' + std::uniform_int_distribution<int>(0, 25)(rng));
        }
        return type.Id() == TypeId::kBlob ? Value::Blob(bytes) : Value::Text(bytes, type);
    }
    case TypeId::kInvalid:
        break;
    }
    return Value();
}

TEST_F(RecordTest, RandomRowsRoundTripAndFreeEverything)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    const std::vector<LogicalType> types = EveryType();
    for (std::uint64_t round = 0; round < 2000 * test::TestScale(); ++round)
    {
        std::vector<LogicalType> columns;
        const std::size_t count = std::uniform_int_distribution<std::size_t>(1, 20)(rng);
        for (std::size_t i = 0; i < count; ++i)
        {
            columns.push_back(
                types[std::uniform_int_distribution<std::size_t>(0, types.size() - 1)(rng)]);
        }
        const RecordFormat format(columns,
                                  round % 2 == 0 ? RecordVersion::kCompact : RecordVersion::kWide);
        std::vector<Value> values;
        for (const LogicalType &type : columns)
        {
            values.push_back(RandomValue(rng, type));
        }
        const std::size_t max_size =
            std::uniform_int_distribution<std::size_t>(format.MinimumSize(), 600)(rng);
        Result<std::vector<std::byte>> record =
            format.Encode(values, *pager_, std::max(max_size, format.MinimumSize()));
        ASSERT_TRUE(record.IsOk()) << record.GetStatus();
        ASSERT_LE(record->size(), std::max(max_size, format.MinimumSize()));
        std::vector<Value> out;
        ASSERT_TRUE(format.DecodeAll(*record, *pager_, out).IsOk());
        ASSERT_EQ(out, values) << "round " << round;
        ASSERT_TRUE(format.FreeOverflow(*record, *pager_).IsOk());
        ASSERT_EQ(pager_->FreePageCount() + 1, pager_->PageCount()) << "an overflow page leaked";
    }
}

} // namespace
} // namespace mapsql
