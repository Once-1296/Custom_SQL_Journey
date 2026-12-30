#pragma once

// Batches of rows as the executor moves them: a Vector is one column of a batch, a DataChunk a
// batch of rows (one Vector per column). Operators pass DataChunks of at most kBatchSize rows,
// the default size of a row group, so a table scan hands on one row group at a time.

#include "types/type.h"
#include "types/value.h"

#include <cassert>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mapsql
{

inline constexpr std::size_t kBatchSize = 2048;

// How a type's values sit in memory. Integers, BOOLEAN (0 or 1), DECIMAL (its unscaled number),
// DATE, TIME and TIMESTAMP are std::int64_t; REAL and DOUBLE are double (a REAL rounded to float
// precision); TEXT, VARCHAR and BLOB are std::string. A Vector of the NULL type (untyped NULLs)
// holds only NULLs, kept as integers.
enum class PhysicalType : std::uint8_t
{
    kInteger,
    kFloat,
    kString,
};

PhysicalType PhysicalOf(const LogicalType &type) noexcept;

// One column of a batch: a value or NULL for each row.
class Vector
{
public:
    Vector() = default;
    explicit Vector(LogicalType type, std::size_t size = 0);
    // Copies only the rows (not the strings kept past the end for later), and a copy into a
    // vector reuses its strings' memory.
    Vector(const Vector &other);
    Vector &operator=(const Vector &other);
    Vector(Vector &&) noexcept = default;
    Vector &operator=(Vector &&) noexcept = default;
    // Exchanges the two vectors' rows and memory.
    void Swap(Vector &other) noexcept
    {
        std::swap(type_, other.type_);
        std::swap(physical_, other.physical_);
        nulls_.swap(other.nulls_);
        integers_.swap(other.integers_);
        floats_.swap(other.floats_);
        strings_.swap(other.strings_);
    }

    const LogicalType &Type() const noexcept { return type_; }
    PhysicalType Physical() const noexcept { return physical_; }
    std::size_t Size() const noexcept { return nulls_.size(); }

    // Changes the number of rows. Rows that are added are NULL. Strings keep their memory for
    // rows added again later.
    void Resize(std::size_t size);
    // Makes every row NULL and frees nothing, so a vector can be reused for the next batch.
    void Reset(std::size_t size);

    bool IsNull(std::size_t row) const noexcept { return nulls_[row] != 0; }
    void SetNull(std::size_t row) noexcept { nulls_[row] = 1; }

    // A non-NULL row's payload, of the vector's physical type. The setters also mark the row
    // non-NULL.
    std::int64_t GetInteger(std::size_t row) const noexcept
    {
        assert(physical_ == PhysicalType::kInteger);
        return integers_[row];
    }
    double GetFloat(std::size_t row) const noexcept
    {
        assert(physical_ == PhysicalType::kFloat);
        return floats_[row];
    }
    const std::string &GetString(std::size_t row) const noexcept
    {
        assert(physical_ == PhysicalType::kString);
        return strings_[row];
    }
    void SetInteger(std::size_t row, std::int64_t value) noexcept
    {
        assert(physical_ == PhysicalType::kInteger);
        nulls_[row] = 0;
        integers_[row] = value;
    }
    void SetFloat(std::size_t row, double value) noexcept
    {
        assert(physical_ == PhysicalType::kFloat);
        nulls_[row] = 0;
        floats_[row] = value;
    }
    // The same from bytes, reusing the row's string memory from the batch before.
    void AssignString(std::size_t row, std::string_view value)
    {
        assert(physical_ == PhysicalType::kString);
        nulls_[row] = 0;
        strings_[row].assign(value);
    }
    void SetString(std::size_t row, std::string value)
    {
        assert(physical_ == PhysicalType::kString);
        nulls_[row] = 0;
        strings_[row] = std::move(value);
    }

    // Rows as Values, for slow paths and tests. SetValue needs a value of the vector's type, or
    // a NULL of any type.
    Value GetValue(std::size_t row) const;
    void SetValue(std::size_t row, const Value &value);
    void Append(const Value &value);

    // Copies row `from` of `source`, which has the same physical type, to row `to`.
    void CopyRow(const Vector &source, std::size_t from, std::size_t to);
    // The same, taking a string's memory rather than copying it (`source`'s row is left empty).
    void MoveRow(Vector &source, std::size_t from, std::size_t to);
    void AppendRow(const Vector &source, std::size_t row);
    // Keeps only rows `rows` (in increasing order), which become rows 0, 1, ...; no string is
    // copied or freed.
    void KeepRows(std::span<const std::uint32_t> rows);

private:
    LogicalType type_;
    PhysicalType physical_ = PhysicalType::kInteger;
    std::vector<std::uint8_t> nulls_;
    std::vector<std::int64_t> integers_;
    std::vector<double> floats_;
    std::vector<std::string> strings_;
};

// A batch of rows, one Vector per column. `size` is kept separately because a batch may have no
// columns at all (SELECT 1 reads one row of nothing).
struct DataChunk
{
    std::vector<Vector> columns;
    std::size_t size = 0;

    // Empty columns of `types`.
    void Initialize(std::span<const LogicalType> types);
    // No rows, keeping the columns and their memory.
    void Reset();
    std::vector<LogicalType> Types() const;
    std::vector<Value> Row(std::size_t row) const;
    void AppendRow(std::span<const Value> values);
    // Appends row `row` of `source`, which has the same column types.
    void AppendRow(const DataChunk &source, std::size_t row);
    // Keeps only rows `rows` (in increasing order), as Vector::KeepRows.
    void KeepRows(std::span<const std::uint32_t> rows);
};

// The rows of a batch an operation works on: all of them, or a list of row numbers in increasing
// order. Kernels visit the selected rows with ForEach.
class Selection
{
public:
    static Selection All(std::size_t count) { return Selection(count); }
    static Selection Of(std::vector<std::uint32_t> rows) { return Selection(std::move(rows)); }

    bool IsAll() const noexcept { return all_; }
    std::size_t Count() const noexcept { return all_ ? count_ : rows_.size(); }
    std::size_t operator[](std::size_t i) const noexcept { return all_ ? i : rows_[i]; }
    // The selected rows in order, when IsAll() is false.
    std::span<const std::uint32_t> List() const noexcept { return rows_; }

    // Selects all `count` rows again, keeping the memory a list of rows had.
    void SelectAll(std::size_t count) noexcept
    {
        all_ = true;
        count_ = count;
        rows_.clear();
    }
    // Keeps the selected rows for which keep(row) is true, in order. A selection of all rows
    // stays one while every row is kept. Reuses the memory of earlier lists.
    template <typename Keep>
    void KeepIf(Keep &&keep)
    {
        if (all_)
        {
            std::size_t row = 0;
            while (row < count_ && keep(row))
            {
                ++row;
            }
            if (row == count_)
            {
                return;
            }
            rows_.clear();
            rows_.reserve(count_);
            for (std::size_t kept = 0; kept < row; ++kept)
            {
                rows_.push_back(static_cast<std::uint32_t>(kept));
            }
            for (++row; row < count_; ++row)
            {
                if (keep(row))
                {
                    rows_.push_back(static_cast<std::uint32_t>(row));
                }
            }
            all_ = false;
            return;
        }
        std::size_t kept = 0;
        for (const std::uint32_t row : rows_)
        {
            if (keep(std::size_t{row}))
            {
                rows_[kept++] = row;
            }
        }
        rows_.resize(kept);
    }

    template <typename Visit>
    void ForEach(Visit &&visit) const
    {
        if (all_)
        {
            for (std::size_t row = 0; row < count_; ++row)
            {
                visit(row);
            }
        }
        else
        {
            for (const std::uint32_t row : rows_)
            {
                visit(std::size_t{row});
            }
        }
    }

private:
    explicit Selection(std::size_t count) : all_(true), count_(count) {}
    explicit Selection(std::vector<std::uint32_t> rows) : all_(false), rows_(std::move(rows)) {}

    bool all_;
    std::size_t count_ = 0;
    std::vector<std::uint32_t> rows_;
};

// ----- Comparing, hashing and ordering values in vectors -----------------------------------

// Appends an encoding of row `row` of `vector` to `key`, such that two rows of vectors of the same
// type get equal encodings exactly when GROUP BY puts them together: NULLs are equal to each
// other, and 0.0 equals -0.0.
void AppendKey(const Vector &vector, std::size_t row, std::string &key);

// Orders two non-NULL rows of vectors of the same type: negative, 0 or positive. Text and blobs
// compare byte by byte, which for UTF-8 text is code point order.
int CompareRows(const Vector &a, std::size_t a_row, const Vector &b, std::size_t b_row) noexcept;

} // namespace mapsql
