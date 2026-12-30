#include "execution/vector.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace mapsql
{
namespace
{

// Each row of `vector` as text: its value, or NULL.
std::vector<std::string> Rows(const Vector &vector)
{
    std::vector<std::string> rows;
    for (std::size_t row = 0; row < vector.Size(); ++row)
    {
        rows.push_back(vector.IsNull(row) ? "NULL" : vector.GetValue(row).ToString());
    }
    return rows;
}

Vector Texts(const std::vector<std::string> &values)
{
    Vector vector(LogicalType::Text(), values.size());
    for (std::size_t row = 0; row < values.size(); ++row)
    {
        if (values[row] != "NULL")
        {
            vector.SetString(row, values[row]);
        }
    }
    return vector;
}

TEST(VectorTest, KeepRowsKeepsTheListedRowsInOrder)
{
    Vector vector = Texts({"a", "NULL", "a string longer than fifteen bytes", "d", "e"});
    const std::vector<std::uint32_t> rows = {1, 2, 4};
    vector.KeepRows(rows);
    EXPECT_EQ(Rows(vector),
              (std::vector<std::string>{"NULL", "a string longer than fifteen bytes", "e"}));
}

TEST(VectorTest, KeepRowsOfIntegersAndOfNoRows)
{
    Vector numbers(LogicalType::BigInt(), 4);
    for (std::size_t row = 0; row < 4; ++row)
    {
        numbers.SetInteger(row, static_cast<std::int64_t>(row) * 10);
    }
    const std::vector<std::uint32_t> odd = {1, 3};
    numbers.KeepRows(odd);
    EXPECT_EQ(Rows(numbers), (std::vector<std::string>{"10", "30"}));
    numbers.KeepRows({});
    EXPECT_EQ(numbers.Size(), 0u);
}

// The memory a batch's strings had serves the next batch: rows dropped by KeepRows, and rows
// past a smaller size, come back as NULLs that take new values.
TEST(VectorTest, RowsAddedAgainAfterKeepRowsAreNullAndTakeNewValues)
{
    Vector vector = Texts({"first long string, past SSO", "b", "third long string, past SSO"});
    const std::vector<std::uint32_t> last = {2};
    vector.KeepRows(last);
    vector.Resize(3);
    EXPECT_EQ(Rows(vector),
              (std::vector<std::string>{"third long string, past SSO", "NULL", "NULL"}));
    vector.AssignString(1, "new");
    EXPECT_EQ(Rows(vector),
              (std::vector<std::string>{"third long string, past SSO", "new", "NULL"}));
}

TEST(DataChunkTest, KeepRowsKeepsTheSameRowsOfEveryColumn)
{
    DataChunk chunk;
    const LogicalType types[] = {LogicalType::BigInt(), LogicalType::Text()};
    chunk.Initialize(types);
    for (std::int64_t i = 0; i < 4; ++i)
    {
        const Value row[] = {Value::BigInt(i), Value::Text("row " + std::to_string(i))};
        chunk.AppendRow(row);
    }
    const std::vector<std::uint32_t> rows = {0, 3};
    chunk.KeepRows(rows);
    ASSERT_EQ(chunk.size, 2u);
    EXPECT_EQ(Rows(chunk.columns[0]), (std::vector<std::string>{"0", "3"}));
    EXPECT_EQ(Rows(chunk.columns[1]), (std::vector<std::string>{"row 0", "row 3"}));
}

} // namespace
} // namespace mapsql
