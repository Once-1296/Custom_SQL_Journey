#include "table/column_page.h"

#include "storage/value_codec.h"
#include "support/random.h"
#include "support/random_values.h"

#include <gtest/gtest.h>

#include <memory>
#include <random>

namespace mapsql
{
namespace
{

StoredValue Stored(const Value &value)
{
    StoredValue stored;
    if (value.IsNull())
    {
        return stored;
    }
    stored.null = false;
    if (value.Type().IsVariableSize())
    {
        stored.bytes = std::string(value.GetBytes());
    }
    else
    {
        StoreFixedValue(value, stored.fixed.data());
    }
    return stored;
}

class ColumnPageTest : public testing::Test
{
protected:
    void SetUp() override
    {
        pager_ =
            Pager::Create(std::make_unique<MemoryFile>(), {.page_size = 65536, .cache_pages = 4})
                .Value();
    }

    std::unique_ptr<Pager> pager_;
};

TEST_F(ColumnPageTest, RowsReadBackAfterEncodingAndDecoding)
{
    const std::vector<LogicalType> types = {LogicalType::Integer(), LogicalType::Text(),
                                            LogicalType::Text(), LogicalType::Double()};
    ColumnPage page(types, {Encoding::kPlain, Encoding::kPlain, Encoding::kDict, Encoding::kDict});
    const std::vector<std::vector<Value>> rows = {
        {Value::Integer(1), Value::Text("one"), Value::Text("x"), Value::Double(0.5)},
        {Value::Null(types[0]), Value::Text(""), Value::Text("y"), Value::Null(types[3])},
        {Value::Integer(-3), Value::Null(types[1]), Value::Text("x"), Value::Double(0.5)},
    };
    for (const std::vector<Value> &row : rows)
    {
        std::vector<StoredValue> stored;
        for (const Value &value : row)
        {
            stored.push_back(Stored(value));
        }
        const std::size_t predicted = page.SizeWith(stored);
        page.Add(stored);
        EXPECT_EQ(page.EncodedSize(), predicted);
    }
    std::vector<std::byte> bytes(4096);
    page.Encode(bytes);
    Result<ColumnPage> decoded = ColumnPage::Decode(bytes, types);
    ASSERT_TRUE(decoded.IsOk()) << decoded.GetStatus();
    EXPECT_EQ(decoded->RowCount(), 3u);
    for (std::uint32_t c = 0; c < types.size(); ++c)
    {
        std::vector<Value> values;
        ASSERT_TRUE(decoded->Read(c, *pager_, values).IsOk());
        ASSERT_EQ(values.size(), 3u);
        for (std::size_t r = 0; r < 3; ++r)
        {
            EXPECT_EQ(values[r], rows[r][c]) << "column " << c << ", row " << r;
        }
    }
    // Encoding the decoded page gives the same bytes.
    std::vector<std::byte> again(4096);
    decoded->Encode(again);
    EXPECT_EQ(again, bytes);
}

TEST_F(ColumnPageTest, ADictionaryStoresEachValueOnce)
{
    const std::vector<LogicalType> types = {LogicalType::Text()};
    ColumnPage plain(types, {Encoding::kPlain});
    ColumnPage dict(types, {Encoding::kDict});
    for (int i = 0; i < 100; ++i)
    {
        const std::vector<StoredValue> row = {
            Stored(Value::Text(i % 2 == 0 ? "shipped" : "pending"))};
        plain.Add(row);
        dict.Add(row);
    }
    // plain: 1 + 13 + 100 × (8 + 7); dict: 1 + 13 + 4 + 2 × 8 + 14 + 100 codes of one byte
    EXPECT_EQ(plain.EncodedSize(), 32u + 1514u);
    EXPECT_EQ(dict.EncodedSize(), 32u + 148u);
}

TEST_F(ColumnPageTest, CodesWidenWithTheDictionary)
{
    const std::vector<LogicalType> types = {LogicalType::SmallInt()};
    ColumnPage page(types, {Encoding::kDict});
    for (int i = 0; i < 300; ++i)
    {
        page.Add(std::vector<StoredValue>{Stored(Value::SmallInt(static_cast<std::int16_t>(i)))});
    }
    // 300 entries need two-byte codes: 1 + 38 + 4 + 300 × 2 + 300 × 2.
    EXPECT_EQ(page.EncodedSize(), 32u + 1243u);
    std::vector<std::byte> bytes(65536);
    page.Encode(bytes);
    Result<ColumnPage> decoded = ColumnPage::Decode(bytes, types);
    ASSERT_TRUE(decoded.IsOk());
    std::vector<Value> values;
    ASSERT_TRUE(decoded->Read(0, *pager_, values).IsOk());
    EXPECT_EQ(values[299], Value::SmallInt(299));
}

TEST_F(ColumnPageTest, CodesAreOneByteUpTo256Entries)
{
    const std::vector<LogicalType> types = {LogicalType::SmallInt()};
    for (const int entries : {256, 257})
    {
        ColumnPage page(types, {Encoding::kDict});
        for (int i = 0; i < entries; ++i)
        {
            page.Add(
                std::vector<StoredValue>{Stored(Value::SmallInt(static_cast<std::int16_t>(i)))});
        }
        const std::size_t code_width = entries == 256 ? 1 : 2;
        const auto rows = static_cast<std::size_t>(entries);
        EXPECT_EQ(page.EncodedSize(), 32 + 1 + (rows + 7) / 8 + 4 + rows * 2 + rows * code_width)
            << entries;
    }
}

TEST_F(ColumnPageTest, OneRowSizeIsTheSmallestPage)
{
    const std::vector<LogicalType> types = {LogicalType::BigInt(), LogicalType::Text()};
    // header 24 + directory 16 + BIGINT (1 + 1 + 8) + TEXT (1 + 1 + 8 + 12)
    EXPECT_EQ(
        ColumnPage::OneRowSize(types, std::vector<Encoding>{Encoding::kPlain, Encoding::kPlain}),
        72u);
    // dict adds a dictionary size (4) and a code (1)
    EXPECT_EQ(
        ColumnPage::OneRowSize(types, std::vector<Encoding>{Encoding::kDict, Encoding::kDict}),
        82u);
}

TEST_F(ColumnPageTest, DamagedPagesAreReported)
{
    const std::vector<LogicalType> types = {LogicalType::Integer()};
    ColumnPage page(types, {Encoding::kDict});
    page.Add(std::vector<StoredValue>{Stored(Value::Integer(5))});
    std::vector<std::byte> bytes(512);
    page.Encode(bytes);
    const auto damage = [&](std::size_t offset, std::byte value)
    {
        std::vector<std::byte> copy = bytes;
        copy[offset] = value;
        return ColumnPage::Decode(copy, types).GetStatus().Code();
    };
    EXPECT_TRUE(ColumnPage::Decode(bytes, types).IsOk());
    EXPECT_EQ(damage(20, std::byte{0}), ErrorCode::kCorruption);    // no rows
    EXPECT_EQ(damage(25, std::byte{0x10}), ErrorCode::kCorruption); // mini-page past the end
    EXPECT_EQ(damage(32, std::byte{7}), ErrorCode::kCorruption);    // unknown encoding
    EXPECT_EQ(damage(32 + 2 + 4 + 4, std::byte{3}),
              ErrorCode::kCorruption); // code past the dictionary
}

TEST_F(ColumnPageTest, AppendingInPlaceWritesWhatEncodingWrites)
{
    // Rows of random types (NULLs, empty and long text, overflow references among them), added
    // one by one: after each, the page appended in place must be the page encoded afresh.
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    for (int round = 0; round < 30 * static_cast<int>(test::TestScale()); ++round)
    {
        std::vector<LogicalType> types;
        for (std::size_t c = 1 + rng() % 4; c > 0; --c)
        {
            types.push_back(test::RandomType(rng));
        }
        ColumnPage in_place(types, std::vector<Encoding>(types.size(), Encoding::kPlain));
        ColumnPage encoded(types, std::vector<Encoding>(types.size(), Encoding::kPlain));
        std::vector<std::byte> page(4096);
        in_place.Encode(page);
        std::vector<std::byte> expected(4096);
        for (int r = 0; r < 300; ++r)
        {
            std::vector<StoredValue> row;
            for (const Value &value : test::RandomRow(rng, types))
            {
                row.push_back(Stored(value));
                if (!row.back().null && !row.back().bytes.empty() && rng() % 10 == 0)
                {
                    row.back().bytes = std::string(12, 'r'); // as an overflow reference is
                    row.back().overflow = true;
                }
            }
            if (in_place.SizeWith(row) > page.size())
            {
                break;
            }
            ASSERT_TRUE(in_place.AppendInPlace(page, row));
            encoded.Add(row);
            encoded.Encode(expected);
            ASSERT_EQ(page, expected) << "round " << round << ", row " << r;
        }
    }
}

TEST_F(ColumnPageTest, APageWithADictionaryIsNotAppendedInPlace)
{
    ColumnPage page({LogicalType::Text()}, {Encoding::kDict});
    std::vector<std::byte> bytes(4096);
    page.Encode(bytes);
    EXPECT_FALSE(page.AppendInPlace(bytes, std::vector<StoredValue>{Stored(Value::Text("x"))}));
    EXPECT_EQ(page.RowCount(), 0u);
}

TEST_F(ColumnPageTest, RandomPagesRoundTrip)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    for (std::uint64_t round = 0; round < 300 * test::TestScale(); ++round)
    {
        std::vector<LogicalType> types;
        std::vector<Encoding> encodings;
        for (std::size_t c = std::uniform_int_distribution<std::size_t>(1, 6)(rng); c > 0; --c)
        {
            types.push_back(test::RandomType(rng));
            encodings.push_back(std::bernoulli_distribution(0.5)(rng) ? Encoding::kDict
                                                                      : Encoding::kPlain);
        }
        ColumnPage page(types, encodings);
        std::vector<std::vector<Value>> rows;
        while (true)
        {
            std::vector<Value> row = test::RandomRow(rng, types);
            std::vector<StoredValue> stored;
            for (Value &value : row)
            {
                if (value.Type().IsVariableSize() && !value.IsNull() &&
                    value.GetBytes().size() > 1000)
                {
                    value =
                        Value::Null(value.Type()); // keep this test about the page, not overflow
                }
                stored.push_back(Stored(value));
            }
            if (page.SizeWith(stored) > 65536 || rows.size() == 200)
            {
                break;
            }
            page.Add(stored);
            rows.push_back(std::move(row));
        }
        std::vector<std::byte> bytes(65536);
        page.Encode(bytes);
        Result<ColumnPage> decoded = ColumnPage::Decode(bytes, types);
        ASSERT_TRUE(decoded.IsOk()) << decoded.GetStatus();
        ASSERT_EQ(decoded->EncodedSize(), page.EncodedSize());
        for (std::uint32_t c = 0; c < types.size(); ++c)
        {
            std::vector<Value> values;
            ASSERT_TRUE(decoded->Read(c, *pager_, values).IsOk());
            for (std::size_t r = 0; r < rows.size(); ++r)
            {
                ASSERT_EQ(values[r], rows[r][c])
                    << "round " << round << ", column " << c << ", row " << r;
            }
        }
    }
}

} // namespace
} // namespace mapsql
