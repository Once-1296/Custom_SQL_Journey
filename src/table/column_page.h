#pragma once

#include "common/status.h"
#include "execution/vector.h"
#include "layout/layout.h"
#include "storage/pager.h"
#include "types/type.h"
#include "types/value.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace mapsql
{

// One value as a column page stores it: NULL, a fixed-size value's bytes, or a variable-size
// value's bytes (inline, or the 12 bytes of an overflow reference).
struct StoredValue
{
    bool null = true;
    std::array<std::byte, 8> fixed{};
    std::string bytes;
    bool overflow = false;

    bool operator==(const StoredValue &) const = default;
};

// A page of a column-format block: a run of rows, with one mini-page per column.
//
//     offset  size   field
//         16     4   next page of the block (0xFFFFFFFF on the last)
//         20     4   rows in this page
//         24  8 × C  for each of the C columns: u32 offset of its mini-page, u32 size
//                    the mini-pages
//
// A mini-page starts with its encoding (one byte: 0 plain, 1 dict) and a null bitmap
// ((rows + 7) / 8 bytes, bit set for NULL). Then:
//   - plain, fixed-size type: rows × size bytes (zeros for NULLs)
//   - plain, variable-size type: an 8-byte entry per row (u32 offset from the mini-page's start,
//     u32 length whose top bit marks an overflow reference), then the bytes
//   - dict: a u32 dictionary size D, the D distinct values stored as plain values are, then a
//     code per row: 1 byte wide if D <= 256, 2 if D <= 65,536, otherwise 4 (0 for NULLs)
//
// The class builds pages (Add, then Encode) and reads them (Decode, then Read).
class ColumnPage
{
public:
    ColumnPage(std::vector<LogicalType> types, std::vector<Encoding> encodings);

    // Reads a page that Encode() wrote, checking it: kCorruption if it doesn't make sense.
    static Result<ColumnPage> Decode(std::span<const std::byte> page,
                                     std::vector<LogicalType> types);

    // The size of a page holding one row of these columns, every value present and every
    // variable-size one moved to an overflow chain: the least a page must hold.
    static std::size_t OneRowSize(std::span<const LogicalType> types,
                                  std::span<const Encoding> encodings);

    std::uint32_t RowCount() const noexcept { return rows_; }
    PageId Next() const noexcept { return next_; }
    void SetNext(PageId next) noexcept { next_ = next; }

    // The bytes Encode() writes, the page header included.
    std::size_t EncodedSize() const noexcept;
    // What EncodedSize() would be after Add(row).
    std::size_t SizeWith(std::span<const StoredValue> row) const;
    // Adds a row: one value per column.
    void Add(std::span<const StoredValue> row);
    // Add(row), and the same change made to `page`, which holds this page as Encode wrote it:
    // the row's values written in place and the bytes after them moved, which is much less
    // than encoding the page again. False, changing nothing, for a page with a dictionary
    // column; then Add and Encode.
    bool AppendInPlace(std::span<std::byte> page, std::span<const StoredValue> row);
    // Writes the page after its page header. The page must be big enough.
    void Encode(std::span<std::byte> page) const;

    // The column's values in every row, appended to `out`.
    Status Read(std::uint32_t column, Pager &pager, std::vector<Value> &out) const;
    Result<Value> ReadOne(std::uint32_t column, std::uint32_t row, Pager &pager) const;

    // The first page of every overflow chain the page refers to.
    std::vector<PageId> OverflowChains() const;

    // Reading straight from a page Encode() wrote, without decoding all of it (what scans and
    // lookups use; Decode is for changing a page). The same checks as Decode, for the column
    // read: kCorruption if it doesn't make sense.
    //
    // Appends column `column`'s value in every row to `out`.
    static Status ReadColumn(std::span<const std::byte> page, std::span<const LogicalType> types,
                             std::uint32_t column, Pager &pager, std::vector<Value> &out);
    // The same, straight into `out` (a vector of the column's type): the page's rows that
    // `deleted` (the row group's, its row `first` being the page's first) doesn't mark go to rows
    // `next`, `next + 1`, ... of `out`, and `next` moves past them.
    static Status ReadColumnInto(std::span<const std::byte> page,
                                 std::span<const LogicalType> types, std::uint32_t column,
                                 Pager &pager, const std::vector<bool> &deleted,
                                 std::uint32_t first, Vector &out, std::size_t &next);
    // Whether column `column`'s values can be overwritten in place: plain encoding of a
    // fixed-size type, where every row has a slot of its own.
    static Result<bool> CanOverwrite(std::span<const std::byte> page,
                                     std::span<const LogicalType> types, std::uint32_t column);
    // Writes `value` (Store()d for the column's type) over row `row`'s, which CanOverwrite allows.
    static Status Overwrite(std::span<std::byte> page, std::span<const LogicalType> types,
                            std::uint32_t column, std::uint32_t row, const StoredValue &value);
    // Column `column`'s value in row `row`, straight into row `at` of `out` (a vector of the
    // column's type): what a lookup reads, with no Value made for it.
    static Status ReadValueInto(std::span<const std::byte> page, std::span<const LogicalType> types,
                                std::uint32_t column, std::uint32_t row, Pager &pager, Vector &out,
                                std::size_t at);
    // The value of column `column` in row `row`.
    static Result<Value> ReadValue(std::span<const std::byte> page,
                                   std::span<const LogicalType> types, std::uint32_t column,
                                   std::uint32_t row, Pager &pager);

private:
    struct Column
    {
        LogicalType type;
        Encoding encoding = Encoding::kPlain;
        std::vector<bool> nulls;          // per row
        std::vector<StoredValue> values;  // per row (plain) or per dictionary entry (dict)
        std::size_t variable_bytes = 0;   // bytes of the variable-size values in `values`
        std::vector<std::uint32_t> codes; // per row (dict)
        std::unordered_map<std::string, std::uint32_t> index; // dictionary lookup (dict)
    };

    static std::string DictKey(const LogicalType &type, const StoredValue &value);
    static std::size_t ColumnSize(const Column &column, std::size_t rows, std::size_t entries,
                                  std::size_t variable_bytes);
    void EncodeColumn(const Column &column, std::byte *out) const;
    Result<Value> Materialize(const Column &column, const StoredValue &value, Pager &pager) const;

    std::vector<Column> columns_;
    std::uint32_t rows_ = 0;
    PageId next_;
    // AppendInPlace's: where each mini-page is, and where the row moves it.
    struct MiniPageMove
    {
        std::size_t start = 0;
        std::size_t size = 0;
        std::size_t growth = 0;
        std::size_t moved = 0;
    };
    std::vector<MiniPageMove> moves_;
};

} // namespace mapsql
