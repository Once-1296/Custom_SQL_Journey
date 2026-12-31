#include "table/column_page.h"

#include "common/endian.h"
#include "storage/overflow.h"
#include "storage/value_codec.h"
#include "table/stored_field.h"

#include <cassert>
#include <cstring>

namespace mapsql
{
namespace
{

constexpr std::size_t kColumnPageNextOffset = 16;
constexpr std::size_t kColumnPageRowsOffset = 20;
constexpr std::size_t kDirectoryOffset = 24;
constexpr std::size_t kEntrySize = 8;
constexpr std::uint32_t kColumnOverflowFlag = 0x8000'0000;

std::size_t BitmapSize(std::size_t rows)
{
    return (rows + 7) / 8;
}

std::size_t CodeWidth(std::size_t entries)
{
    return entries <= 256 ? 1 : entries <= 65536 ? 2 : 4;
}

} // namespace

ColumnPage::ColumnPage(std::vector<LogicalType> types, std::vector<Encoding> encodings)
{
    assert(types.size() == encodings.size());
    for (std::size_t i = 0; i < types.size(); ++i)
    {
        Column column;
        column.type = types[i];
        column.encoding = encodings[i];
        columns_.push_back(std::move(column));
    }
}

std::string ColumnPage::DictKey(const LogicalType &type, const StoredValue &value)
{
    if (!type.IsVariableSize())
    {
        return std::string(reinterpret_cast<const char *>(value.fixed.data()), type.FixedSize());
    }
    // Overflow references are never equal to inline bytes, whatever they hold.
    return (value.overflow ? "o" : "i") + value.bytes;
}

std::size_t ColumnPage::ColumnSize(const Column &column, std::size_t rows, std::size_t entries,
                                   std::size_t variable_bytes)
{
    const std::size_t value_size =
        column.type.IsVariableSize() ? kEntrySize : column.type.FixedSize();
    const std::size_t base = 1 + BitmapSize(rows);
    if (column.encoding == Encoding::kPlain)
    {
        return base + rows * value_size + variable_bytes;
    }
    return base + 4 + entries * value_size + variable_bytes + rows * CodeWidth(entries);
}

std::size_t ColumnPage::OneRowSize(std::span<const LogicalType> types,
                                   std::span<const Encoding> encodings)
{
    std::size_t size = kDirectoryOffset + kEntrySize * types.size();
    for (std::size_t i = 0; i < types.size(); ++i)
    {
        Column column;
        column.type = types[i];
        column.encoding = encodings[i];
        size += ColumnSize(column, 1, 1, types[i].IsVariableSize() ? kOverflowRefSize : 0);
    }
    return size;
}

std::size_t ColumnPage::EncodedSize() const noexcept
{
    std::size_t size = kDirectoryOffset + kEntrySize * columns_.size();
    for (const Column &column : columns_)
    {
        size += ColumnSize(column, rows_, column.values.size(), column.variable_bytes);
    }
    return size;
}

std::size_t ColumnPage::SizeWith(std::span<const StoredValue> row) const
{
    assert(row.size() == columns_.size());
    std::size_t size = kDirectoryOffset + kEntrySize * columns_.size();
    for (std::size_t i = 0; i < columns_.size(); ++i)
    {
        const Column &column = columns_[i];
        std::size_t entries = column.values.size();
        std::size_t bytes = column.variable_bytes;
        const bool adds_value =
            column.encoding == Encoding::kPlain ||
            (!row[i].null && !column.index.contains(DictKey(column.type, row[i])));
        if (adds_value)
        {
            ++entries;
            bytes += row[i].null ? 0 : row[i].bytes.size();
        }
        size += ColumnSize(column, rows_ + 1, entries, bytes);
    }
    return size;
}

void ColumnPage::Add(std::span<const StoredValue> row)
{
    assert(row.size() == columns_.size());
    for (std::size_t i = 0; i < columns_.size(); ++i)
    {
        Column &column = columns_[i];
        const StoredValue &value = row[i];
        column.nulls.push_back(value.null);
        if (column.encoding == Encoding::kPlain)
        {
            column.values.push_back(value);
            column.variable_bytes += value.null ? 0 : value.bytes.size();
            continue;
        }
        if (value.null)
        {
            column.codes.push_back(0);
            continue;
        }
        const auto [it, added] = column.index.emplace(
            DictKey(column.type, value), static_cast<std::uint32_t>(column.values.size()));
        if (added)
        {
            column.values.push_back(value);
            column.variable_bytes += value.bytes.size();
        }
        column.codes.push_back(it->second);
    }
    ++rows_;
}

bool ColumnPage::AppendInPlace(std::span<std::byte> page, std::span<const StoredValue> row)
{
    assert(row.size() == columns_.size() && SizeWith(row) <= page.size());
    for (const Column &column : columns_)
    {
        if (column.encoding != Encoding::kPlain)
        {
            return false;
        }
    }
    const std::size_t rows = rows_;
    const std::size_t head = 1 + BitmapSize(rows);                     // encoding + bitmap
    const std::size_t grown = BitmapSize(rows + 1) - BitmapSize(rows); // 1 every 8 rows
    const std::size_t count = columns_.size();
    std::byte *data = page.data();
    // Each mini-page's place now, and after the row: they follow one another, so each moves
    // by what those before it grow. In a vector the page keeps, for appends to allocate nothing.
    std::vector<MiniPageMove> &moves = moves_;
    moves.resize(count);
    std::size_t shift = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        MiniPageMove &move = moves[i];
        move.start = LoadLe<std::uint32_t>(data + kDirectoryOffset + kEntrySize * i);
        move.size = LoadLe<std::uint32_t>(data + kDirectoryOffset + kEntrySize * i + 4);
        const LogicalType &type = columns_[i].type;
        move.growth =
            grown + (type.IsVariableSize() ? kEntrySize + (row[i].null ? 0 : row[i].bytes.size())
                                           : type.FixedSize());
        move.moved = move.start + shift;
        shift += move.growth;
    }
    // From the last mini-page to the first, so each moves into room already made.
    for (std::size_t i = count; i-- > 0;)
    {
        const Column &column = columns_[i];
        const StoredValue &value = row[i];
        const std::byte *from = data + moves[i].start;
        std::byte *to = data + moves[i].moved;
        const std::size_t rest = moves[i].size - head; // values (or entries and their bytes)
        if (column.type.IsVariableSize())
        {
            const std::size_t entries = rows * kEntrySize;
            const std::size_t bytes = rest - entries;
            // [encoding][bitmap][entries][bytes] -> [encoding][bitmap'][entries][new entry][bytes]
            // [new bytes]: the later parts first, since each moves forward.
            std::memmove(to + head + grown + entries + kEntrySize, from + head + entries, bytes);
            std::memmove(to + head + grown, from + head, entries);
            std::memmove(to, from, head);
            for (std::size_t r = 0; r < rows; ++r)
            {
                std::byte *entry = to + head + grown + r * kEntrySize;
                StoreLe(entry, LoadLe<std::uint32_t>(entry) +
                                   static_cast<std::uint32_t>(grown + kEntrySize));
            }
            const std::size_t at = head + grown + entries + kEntrySize + bytes;
            const auto length = static_cast<std::uint32_t>(value.null ? 0 : value.bytes.size());
            std::byte *entry = to + head + grown + entries;
            StoreLe(entry, static_cast<std::uint32_t>(at));
            StoreLe(entry + 4, length | (value.overflow ? kColumnOverflowFlag : 0));
            if (length > 0)
            {
                std::memcpy(to + at, value.bytes.data(), length);
            }
        }
        else
        {
            // [encoding][bitmap][values] -> [encoding][bitmap'][values][new value]
            std::memmove(to + head + grown, from + head, rest);
            std::memmove(to, from, head);
            std::memcpy(to + head + grown + rest, value.fixed.data(), column.type.FixedSize());
        }
        if (grown > 0)
        {
            to[head] = std::byte{0};
        }
        if (value.null)
        {
            to[1 + rows / 8] |= static_cast<std::byte>(1u << (rows % 8));
        }
    }
    for (std::size_t i = 0; i < count; ++i)
    {
        StoreLe(data + kDirectoryOffset + kEntrySize * i,
                static_cast<std::uint32_t>(moves[i].moved));
        StoreLe(data + kDirectoryOffset + kEntrySize * i + 4,
                static_cast<std::uint32_t>(moves[i].size + moves[i].growth));
    }
    StoreLe(data + kColumnPageRowsOffset, static_cast<std::uint32_t>(rows + 1));
    Add(row);
    return true;
}

void ColumnPage::EncodeColumn(const Column &column, std::byte *out) const
{
    out[0] = static_cast<std::byte>(column.encoding);
    std::byte *bitmap = out + 1;
    std::memset(bitmap, 0, BitmapSize(rows_));
    for (std::size_t row = 0; row < rows_; ++row)
    {
        if (column.nulls[row])
        {
            bitmap[row / 8] |= static_cast<std::byte>(1u << (row % 8));
        }
    }
    std::size_t pos = 1 + BitmapSize(rows_);
    if (column.encoding == Encoding::kDict)
    {
        StoreLe(out + pos, static_cast<std::uint32_t>(column.values.size()));
        pos += 4;
    }
    // The values: one per row (plain) or per dictionary entry (dict).
    const std::size_t count = column.values.size();
    if (column.type.IsVariableSize())
    {
        std::size_t data = pos + count * kEntrySize;
        for (std::size_t i = 0; i < count; ++i)
        {
            const StoredValue &value = column.values[i];
            const auto length = static_cast<std::uint32_t>(value.null ? 0 : value.bytes.size());
            StoreLe(out + pos + i * kEntrySize, static_cast<std::uint32_t>(data));
            StoreLe(out + pos + i * kEntrySize + 4,
                    length | (value.overflow ? kColumnOverflowFlag : 0));
            if (length > 0)
            {
                std::memcpy(out + data, value.bytes.data(), length);
            }
            data += length;
        }
        pos = data;
    }
    else
    {
        const std::size_t size = column.type.FixedSize();
        for (std::size_t i = 0; i < count; ++i)
        {
            std::memcpy(out + pos + i * size, column.values[i].fixed.data(), size);
        }
        pos += count * size;
    }
    if (column.encoding == Encoding::kDict)
    {
        const std::size_t width = CodeWidth(count);
        for (std::size_t row = 0; row < rows_; ++row)
        {
            const std::uint32_t code = column.codes[row];
            switch (width)
            {
            case 1:
                out[pos + row] = static_cast<std::byte>(code);
                break;
            case 2:
                StoreLe(out + pos + 2 * row, static_cast<std::uint16_t>(code));
                break;
            default:
                StoreLe(out + pos + 4 * row, code);
                break;
            }
        }
    }
}

void ColumnPage::Encode(std::span<std::byte> page) const
{
    assert(page.size() >= EncodedSize());
    std::fill(page.begin() + kPageHeaderSize, page.end(), std::byte{0});
    StorePageId(page.data() + kColumnPageNextOffset, next_);
    StoreLe(page.data() + kColumnPageRowsOffset, rows_);
    std::size_t offset = kDirectoryOffset + kEntrySize * columns_.size();
    for (std::size_t i = 0; i < columns_.size(); ++i)
    {
        const Column &column = columns_[i];
        const std::size_t size =
            ColumnSize(column, rows_, column.values.size(), column.variable_bytes);
        StoreLe(page.data() + kDirectoryOffset + kEntrySize * i,
                static_cast<std::uint32_t>(offset));
        StoreLe(page.data() + kDirectoryOffset + kEntrySize * i + 4,
                static_cast<std::uint32_t>(size));
        EncodeColumn(column, page.data() + offset);
        offset += size;
    }
}

Result<ColumnPage> ColumnPage::Decode(std::span<const std::byte> page,
                                      std::vector<LogicalType> types)
{
    const std::size_t directory_end = kDirectoryOffset + kEntrySize * types.size();
    if (directory_end > page.size())
    {
        return DamagedFile("a column page is too small for its columns");
    }
    ColumnPage result(types, std::vector<Encoding>(types.size(), Encoding::kPlain));
    result.next_ = LoadPageId(page.data() + kColumnPageNextOffset);
    const std::uint32_t rows = LoadLe<std::uint32_t>(page.data() + kColumnPageRowsOffset);
    if (rows == 0 || rows > page.size() * 8)
    {
        return DamagedFile("a column page has an impossible row count");
    }
    result.rows_ = rows;
    for (std::size_t c = 0; c < types.size(); ++c)
    {
        Column &column = result.columns_[c];
        const std::uint32_t offset =
            LoadLe<std::uint32_t>(page.data() + kDirectoryOffset + kEntrySize * c);
        const std::uint32_t size =
            LoadLe<std::uint32_t>(page.data() + kDirectoryOffset + kEntrySize * c + 4);
        if (offset < directory_end || std::size_t{offset} + size > page.size() ||
            size < 1 + BitmapSize(rows))
        {
            return DamagedFile("a column page's mini-page lies outside it");
        }
        const std::span<const std::byte> mini = page.subspan(offset, size);
        const auto encoding = std::to_integer<std::uint8_t>(mini[0]);
        if (encoding > 1)
        {
            return DamagedFile("a mini-page has an unknown encoding");
        }
        column.encoding = static_cast<Encoding>(encoding);
        for (std::size_t row = 0; row < rows; ++row)
        {
            column.nulls.push_back(
                (std::to_integer<unsigned>(mini[1 + row / 8]) >> (row % 8) & 1) != 0);
        }
        std::size_t pos = 1 + BitmapSize(rows);
        std::size_t count = rows;
        if (column.encoding == Encoding::kDict)
        {
            if (pos + 4 > size)
            {
                return DamagedFile("a mini-page is too short");
            }
            count = LoadLe<std::uint32_t>(mini.data() + pos);
            pos += 4;
            if (count > rows)
            {
                return DamagedFile("a mini-page's dictionary is bigger than its page");
            }
        }
        const std::size_t value_size =
            column.type.IsVariableSize() ? kEntrySize : column.type.FixedSize();
        if (pos + count * value_size > size)
        {
            return DamagedFile("a mini-page is too short");
        }
        std::size_t end = pos + count * value_size;
        for (std::size_t i = 0; i < count; ++i)
        {
            StoredValue value;
            value.null = column.encoding == Encoding::kPlain && column.nulls[i];
            if (column.type.IsVariableSize())
            {
                const std::uint32_t data =
                    LoadLe<std::uint32_t>(mini.data() + pos + i * kEntrySize);
                const std::uint32_t length =
                    LoadLe<std::uint32_t>(mini.data() + pos + i * kEntrySize + 4);
                value.overflow = (length & kColumnOverflowFlag) != 0;
                const std::uint32_t stored = length & ~kColumnOverflowFlag;
                if (data < pos + count * kEntrySize || std::size_t{data} + stored > size ||
                    (value.overflow && stored != kOverflowRefSize))
                {
                    return DamagedFile("a mini-page's value lies outside it");
                }
                value.bytes.assign(reinterpret_cast<const char *>(mini.data() + data), stored);
                end = std::max<std::size_t>(end, std::size_t{data} + stored);
                column.variable_bytes += stored;
            }
            else
            {
                std::memcpy(value.fixed.data(), mini.data() + pos + i * value_size, value_size);
            }
            if (column.encoding == Encoding::kDict)
            {
                column.index.emplace(DictKey(column.type, value), static_cast<std::uint32_t>(i));
            }
            column.values.push_back(std::move(value));
        }
        if (column.encoding == Encoding::kDict)
        {
            const std::size_t width = CodeWidth(count);
            if (end + rows * width > size)
            {
                return DamagedFile("a mini-page is too short");
            }
            for (std::size_t row = 0; row < rows; ++row)
            {
                const std::byte *code_at = mini.data() + end + row * width;
                const std::uint32_t code = width == 1   ? std::to_integer<std::uint32_t>(code_at[0])
                                           : width == 2 ? LoadLe<std::uint16_t>(code_at)
                                                        : LoadLe<std::uint32_t>(code_at);
                if (!column.nulls[row] && code >= count)
                {
                    return DamagedFile("a mini-page's code is past its dictionary");
                }
                column.codes.push_back(column.nulls[row] ? 0 : code);
            }
        }
    }
    return result;
}

Result<Value> ColumnPage::Materialize(const Column &column, const StoredValue &value,
                                      Pager &pager) const
{
    if (!column.type.IsVariableSize())
    {
        return LoadFixedValue(column.type, value.fixed.data());
    }
    const auto *bytes = reinterpret_cast<const std::byte *>(value.bytes.data());
    if (!value.overflow)
    {
        return MakeVariableValue(column.type, std::span(bytes, value.bytes.size()));
    }
    const OverflowRef ref = LoadOverflowRef(bytes);
    if (ref.length > kMaxValueSize)
    {
        return DamagedFile("a value is larger than any MapSQL stores");
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::byte> data,
                            ReadOverflow(pager, ref.first, ref.length));
    return MakeVariableValue(column.type, data);
}

Result<Value> ColumnPage::ReadOne(std::uint32_t column_index, std::uint32_t row, Pager &pager) const
{
    assert(column_index < columns_.size() && row < rows_);
    const Column &column = columns_[column_index];
    if (column.nulls[row])
    {
        return Value::Null(column.type);
    }
    const std::size_t value = column.encoding == Encoding::kDict ? column.codes[row] : row;
    return Materialize(column, column.values[value], pager);
}

Status ColumnPage::Read(std::uint32_t column, Pager &pager, std::vector<Value> &out) const
{
    for (std::uint32_t row = 0; row < rows_; ++row)
    {
        MAPSQL_ASSIGN_OR_RETURN(Value value, ReadOne(column, row, pager));
        out.push_back(std::move(value));
    }
    return Status::Ok();
}

std::vector<PageId> ColumnPage::OverflowChains() const
{
    std::vector<PageId> chains;
    for (const Column &column : columns_)
    {
        for (const StoredValue &value : column.values)
        {
            if (value.overflow)
            {
                chains.push_back(
                    LoadOverflowRef(reinterpret_cast<const std::byte *>(value.bytes.data())).first);
            }
        }
    }
    return chains;
}

// ----- Reading without decoding ------------------------------------------------------------

namespace
{

// One column's mini-page in an encoded page, located and checked.
struct MiniPage
{
    std::span<const std::byte> bytes;
    LogicalType type;
    bool dict = false;
    std::uint32_t rows = 0;
    std::size_t values = 0; // where the plain values (or the dictionary entries) start
    std::size_t count = 0;  // values stored: rows (plain) or dictionary entries (dict)
    std::size_t codes = 0;  // dict: where the codes start
};

Result<MiniPage> LocateMiniPage(std::span<const std::byte> page, std::span<const LogicalType> types,
                                std::uint32_t column)
{
    const std::size_t directory_end = kDirectoryOffset + kEntrySize * types.size();
    if (directory_end > page.size() || column >= types.size())
    {
        return DamagedFile("a column page is too small for its columns");
    }
    MiniPage mini;
    mini.type = types[column];
    mini.rows = LoadLe<std::uint32_t>(page.data() + kColumnPageRowsOffset);
    if (mini.rows == 0 || mini.rows > page.size() * 8)
    {
        return DamagedFile("a column page has an impossible row count");
    }
    const std::uint32_t offset =
        LoadLe<std::uint32_t>(page.data() + kDirectoryOffset + kEntrySize * column);
    const std::uint32_t size =
        LoadLe<std::uint32_t>(page.data() + kDirectoryOffset + kEntrySize * column + 4);
    if (offset < directory_end || std::size_t{offset} + size > page.size() ||
        size < 1 + BitmapSize(mini.rows))
    {
        return DamagedFile("a column page's mini-page lies outside it");
    }
    mini.bytes = page.subspan(offset, size);
    const auto encoding = std::to_integer<std::uint8_t>(mini.bytes[0]);
    if (encoding > 1)
    {
        return DamagedFile("a mini-page has an unknown encoding");
    }
    mini.dict = encoding == 1;
    std::size_t pos = 1 + BitmapSize(mini.rows);
    mini.count = mini.rows;
    if (mini.dict)
    {
        if (pos + 4 > size)
        {
            return DamagedFile("a mini-page is too short");
        }
        mini.count = LoadLe<std::uint32_t>(mini.bytes.data() + pos);
        pos += 4;
        if (mini.count > mini.rows)
        {
            return DamagedFile("a mini-page's dictionary is bigger than its page");
        }
    }
    mini.values = pos;
    const bool variable = mini.type.IsVariableSize();
    const std::size_t value_size = variable ? kEntrySize : mini.type.FixedSize();
    if (pos + mini.count * value_size > size)
    {
        return DamagedFile("a mini-page is too short");
    }
    std::size_t end = pos + mini.count * value_size;
    if (variable)
    {
        for (std::size_t i = 0; i < mini.count; ++i)
        {
            const std::byte *entry = mini.bytes.data() + pos + i * kEntrySize;
            const std::uint32_t data = LoadLe<std::uint32_t>(entry);
            const std::uint32_t length = LoadLe<std::uint32_t>(entry + 4);
            const bool overflow = (length & kColumnOverflowFlag) != 0;
            const std::uint32_t stored = length & ~kColumnOverflowFlag;
            if (data < pos + mini.count * kEntrySize || std::size_t{data} + stored > size ||
                (overflow && stored != kOverflowRefSize))
            {
                return DamagedFile("a mini-page's value lies outside it");
            }
            end = std::max<std::size_t>(end, std::size_t{data} + stored);
        }
    }
    if (mini.dict)
    {
        mini.codes = end;
        if (end + mini.rows * CodeWidth(mini.count) > size)
        {
            return DamagedFile("a mini-page is too short");
        }
    }
    return mini;
}

bool IsNullAt(const MiniPage &mini, std::uint32_t row) noexcept
{
    return (std::to_integer<unsigned>(mini.bytes[1 + row / 8]) >> (row % 8) & 1) != 0;
}

// The bytes stored at position `i` (a row, or a dictionary entry) of a variable-size column's
// mini-page, which isn't NULL.
StoredField VariableFieldAt(const MiniPage &mini, std::size_t i) noexcept
{
    const std::byte *entry = mini.bytes.data() + mini.values + i * kEntrySize;
    const std::uint32_t data = LoadLe<std::uint32_t>(entry);
    const std::uint32_t length = LoadLe<std::uint32_t>(entry + 4);
    return {.null = false,
            .overflow = (length & kColumnOverflowFlag) != 0,
            .bytes = mini.bytes.subspan(data, length & ~kColumnOverflowFlag)};
}

// The bytes stored at position `i` (a row, or a dictionary entry), which isn't NULL.
StoredField StoredFieldAt(const MiniPage &mini, std::size_t i) noexcept
{
    if (!mini.type.IsVariableSize())
    {
        return {.null = false,
                .overflow = false,
                .bytes = mini.bytes.subspan(mini.values + i * mini.type.FixedSize(),
                                            mini.type.FixedSize())};
    }
    return VariableFieldAt(mini, i);
}

// The value stored at position `i` (a row, or a dictionary entry).
Result<Value> StoredValueAt(const MiniPage &mini, std::size_t i, Pager &pager)
{
    const StoredField field = StoredFieldAt(mini, i);
    if (!mini.type.IsVariableSize())
    {
        return LoadFixedValue(mini.type, field.bytes.data());
    }
    if (!field.overflow)
    {
        return MakeVariableValue(mini.type, field.bytes);
    }
    const OverflowRef ref = LoadOverflowRef(field.bytes.data());
    if (ref.length > kMaxValueSize)
    {
        return DamagedFile("a value is larger than any MapSQL stores");
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::vector<std::byte> overflow,
                            ReadOverflow(pager, ref.first, ref.length));
    return MakeVariableValue(mini.type, overflow);
}

// Where row `row`'s value is stored: the row itself, or its dictionary entry.
Result<std::size_t> PositionOf(const MiniPage &mini, std::uint32_t row)
{
    if (!mini.dict)
    {
        return std::size_t{row};
    }
    const std::size_t width = CodeWidth(mini.count);
    const std::byte *code_at = mini.bytes.data() + mini.codes + row * width;
    const std::uint32_t code = width == 1   ? std::to_integer<std::uint32_t>(code_at[0])
                               : width == 2 ? LoadLe<std::uint16_t>(code_at)
                                            : LoadLe<std::uint32_t>(code_at);
    if (code >= mini.count)
    {
        return DamagedFile("a mini-page's code is past its dictionary");
    }
    return std::size_t{code};
}

Result<Value> ValueAt(const MiniPage &mini, std::uint32_t row, Pager &pager)
{
    if (IsNullAt(mini, row))
    {
        return Value::Null(mini.type);
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::size_t position, PositionOf(mini, row));
    return StoredValueAt(mini, position, pager);
}

} // namespace

Status ColumnPage::ReadColumn(std::span<const std::byte> page, std::span<const LogicalType> types,
                              std::uint32_t column, Pager &pager, std::vector<Value> &out)
{
    MAPSQL_ASSIGN_OR_RETURN(const MiniPage mini, LocateMiniPage(page, types, column));
    out.reserve(out.size() + mini.rows);
    for (std::uint32_t row = 0; row < mini.rows; ++row)
    {
        MAPSQL_ASSIGN_OR_RETURN(Value value, ValueAt(mini, row, pager));
        out.push_back(std::move(value));
    }
    return Status::Ok();
}

Status ColumnPage::ReadColumnInto(std::span<const std::byte> page,
                                  std::span<const LogicalType> types, std::uint32_t column,
                                  Pager &pager, const std::vector<bool> &deleted,
                                  std::uint32_t first, Vector &out, std::size_t &next)
{
    MAPSQL_ASSIGN_OR_RETURN(const MiniPage mini, LocateMiniPage(page, types, column));
    if (std::size_t{first} + mini.rows > deleted.size())
    {
        return DamagedFile("a block holds more rows than its row group");
    }
    const StoredKind kind = StoredKindOf(mini.type);
    const std::size_t width = kind == StoredKind::kBytes ? 0 : mini.type.FixedSize();
    for (std::uint32_t row = 0; row < mini.rows; ++row)
    {
        if (deleted[first + row])
        {
            continue;
        }
        const std::size_t at = next++;
        if (IsNullAt(mini, row))
        {
            out.SetNull(at);
            continue;
        }
        std::size_t position = row;
        if (mini.dict)
        {
            MAPSQL_ASSIGN_OR_RETURN(position, PositionOf(mini, row));
        }
        if (kind != StoredKind::kBytes)
        {
            MAPSQL_RETURN_IF_ERROR(
                PutFixed(out, at, kind, mini.bytes.data() + mini.values + position * width));
            continue;
        }
        const StoredField field = VariableFieldAt(mini, position);
        if (!field.overflow)
        {
            out.AssignString(at,
                             std::string_view(reinterpret_cast<const char *>(field.bytes.data()),
                                              field.bytes.size()));
            continue;
        }
        MAPSQL_RETURN_IF_ERROR(PutStored(out, at, mini.type, field, pager));
    }
    return Status::Ok();
}

Status ColumnPage::ReadValueInto(std::span<const std::byte> page,
                                 std::span<const LogicalType> types, std::uint32_t column,
                                 std::uint32_t row, Pager &pager, Vector &out, std::size_t at)
{
    MAPSQL_ASSIGN_OR_RETURN(const MiniPage mini, LocateMiniPage(page, types, column));
    if (row >= mini.rows)
    {
        return DamagedFile("a column page has fewer rows than its row group says");
    }
    if (IsNullAt(mini, row))
    {
        out.SetNull(at);
        return Status::Ok();
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::size_t position, PositionOf(mini, row));
    const StoredKind kind = StoredKindOf(mini.type);
    if (kind != StoredKind::kBytes)
    {
        return PutFixed(out, at, kind,
                        mini.bytes.data() + mini.values + position * mini.type.FixedSize());
    }
    const StoredField field = StoredFieldAt(mini, position);
    if (!field.overflow)
    {
        out.AssignString(at, std::string_view(reinterpret_cast<const char *>(field.bytes.data()),
                                              field.bytes.size()));
        return Status::Ok();
    }
    return PutStored(out, at, mini.type, field, pager);
}

Result<bool> ColumnPage::CanOverwrite(std::span<const std::byte> page,
                                      std::span<const LogicalType> types, std::uint32_t column)
{
    MAPSQL_ASSIGN_OR_RETURN(const MiniPage mini, LocateMiniPage(page, types, column));
    return !mini.dict && !mini.type.IsVariableSize();
}

Status ColumnPage::Overwrite(std::span<std::byte> page, std::span<const LogicalType> types,
                             std::uint32_t column, std::uint32_t row, const StoredValue &value)
{
    MAPSQL_ASSIGN_OR_RETURN(const MiniPage mini, LocateMiniPage(page, types, column));
    if (mini.dict || mini.type.IsVariableSize())
    {
        return Status(ErrorCode::kInternal, "a column value can't be overwritten in place");
    }
    if (row >= mini.rows)
    {
        return DamagedFile("a column page has fewer rows than its row group says");
    }
    std::byte *base = page.data() + (mini.bytes.data() - page.data());
    const auto bit = static_cast<std::byte>(1u << (row % 8));
    std::byte &nulls = base[1 + row / 8];
    nulls = value.null ? nulls | bit : nulls & ~bit;
    const std::size_t size = mini.type.FixedSize();
    std::byte *slot = base + mini.values + std::size_t{row} * size;
    if (value.null)
    {
        std::memset(slot, 0, size);
    }
    else
    {
        std::memcpy(slot, value.fixed.data(), size);
    }
    return Status::Ok();
}

Result<Value> ColumnPage::ReadValue(std::span<const std::byte> page,
                                    std::span<const LogicalType> types, std::uint32_t column,
                                    std::uint32_t row, Pager &pager)
{
    MAPSQL_ASSIGN_OR_RETURN(const MiniPage mini, LocateMiniPage(page, types, column));
    if (row >= mini.rows)
    {
        return DamagedFile("a column page has fewer rows than its row group says");
    }
    return ValueAt(mini, row, pager);
}

} // namespace mapsql
