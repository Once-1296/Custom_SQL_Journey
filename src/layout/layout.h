#pragma once

#include "common/json.h"
#include "common/status.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

// A table's layout map: how its rows are physically stored. docs/reference/layouts.md describes
// the JSON form.
//
// Every layout splits the columns into column groups. Each group is stored in one of two formats:
//   - row: each row's values for the group's columns, together, as a record
//   - column: each column's values for many rows, together, as a mini-page
// The four layouts are presets of that: `row` is one row-format group with every column,
// `column` one column-format group per column, `pax` one column-format group with every column
// (each page holds a mini-page per column), and `hybrid` lets you choose the groups.
//
// Rows are kept in row groups of `row_group_size` rows; each group stores its part of a row group
// in its own chain of pages (a block).

enum class LayoutKind : std::uint8_t
{
    kRow,
    kColumn,
    kPax,
    kHybrid,
};

enum class GroupFormat : std::uint8_t
{
    kRow,
    kColumn,
};

// How a column-format group stores a column's values.
enum class Encoding : std::uint8_t
{
    kPlain, // each value as it is
    kDict,  // each page keeps a dictionary of its distinct values; rows store small codes
};

inline constexpr std::uint32_t kDefaultRowGroupSize = 2048;
inline constexpr std::uint32_t kMaxRowGroupSize = 1 << 20;

struct ColumnGroup
{
    std::vector<std::uint32_t> columns; // positions of the table's columns, in storage order
    GroupFormat format = GroupFormat::kRow;

    bool operator==(const ColumnGroup &) const = default;
};

// An index a layout map declares (its "indexes" key), with columns by position.
struct LayoutIndex
{
    std::string name;           // empty: the default, table_column_..._idx
    std::string kind = "btree"; // "btree", "hash" or "zonemap"
    bool unique = false;
    std::vector<std::uint32_t> columns;
    std::vector<std::uint32_t> descending; // which of `columns` sort descending

    bool operator==(const LayoutIndex &) const = default;
};

struct Layout
{
    LayoutKind kind = LayoutKind::kRow;
    std::uint32_t row_group_size = kDefaultRowGroupSize;
    // Always filled in, built-in layouts included. Each column is in exactly one group.
    std::vector<ColumnGroup> groups;
    // One per column of the table.
    std::vector<Encoding> encodings;
    // The indexes the map lists, if it has the "indexes" key: the table's indexes are made to
    // be exactly these (besides its constraints'). Never stored with the layout itself: the
    // catalog keeps indexes apart and fills this in for SHOW LAYOUT.
    std::optional<std::vector<LayoutIndex>> indexes;

    bool operator==(const Layout &) const = default;
};

std::string_view LayoutKindName(LayoutKind kind) noexcept;

// The row layout for a table of `column_count` columns: what a table gets without a layout clause.
Layout RowLayout(std::size_t column_count);

// A built-in layout by name, as in `USING COLUMN`: "row", "column" or "pax", in any letter case.
// kNotFound for other names.
Result<Layout> BuiltInLayout(std::string_view name, std::size_t column_count);

// Reads a layout map for a table with the given (folded) column names, filling in defaults.
// Malformed JSON is kSyntaxError; a map that doesn't fit the table is kInvalidArgument, with the
// path of the problem: `groups[1].columns[0]: there is no column "amont"`.
Result<Layout> ParseLayout(std::string_view json, std::span<const std::string> columns);
Result<Layout> LayoutFromJson(const JsonValue &json, std::span<const std::string> columns);

// The layout as JSON with every default spelled out: what SHOW LAYOUT prints, and what the
// catalog stores. ParseLayout() reads it back to the same Layout.
JsonValue LayoutToJson(const Layout &layout, std::span<const std::string> columns);
std::string LayoutToJsonText(const Layout &layout, std::span<const std::string> columns,
                             bool pretty);

} // namespace mapsql
