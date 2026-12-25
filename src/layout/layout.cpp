#include "layout/layout.h"

#include "common/sql_text.h"

#include <algorithm>
#include <cassert>
#include <optional>

namespace mapsql
{
namespace
{

Status Invalid(std::string_view path, std::string_view message)
{
    std::string text = "invalid layout: ";
    if (!path.empty())
    {
        text += std::string(path) + ": ";
    }
    return Status(ErrorCode::kInvalidArgument, text + std::string(message));
}

std::string Quoted(std::string_view text)
{
    return "\"" + std::string(text) + "\"";
}

// Checks that `json` is of `kind`, for the member at `path`.
Status Expect(const JsonValue &json, JsonValue::Kind kind, std::string_view path)
{
    if (json.GetKind() != kind)
    {
        return Invalid(path, "expected " + std::string(JsonValue::KindName(kind)) + ", found " +
                                 std::string(JsonValue::KindName(json.GetKind())));
    }
    return Status::Ok();
}

// Checks that `object` has only `allowed` keys.
Status CheckKeys(const JsonValue &object, std::span<const std::string_view> allowed,
                 std::string_view path)
{
    for (const auto &[key, value] : object.AsObject())
    {
        if (std::ranges::find(allowed, key) == allowed.end())
        {
            std::string known;
            for (const std::string_view name : allowed)
            {
                known += (known.empty() ? "" : ", ") + Quoted(name);
            }
            return Invalid(path, "unknown key " + Quoted(key) + " (the keys are " + known + ")");
        }
    }
    return Status::Ok();
}

Result<std::uint32_t> FindColumn(std::string_view name, std::span<const std::string> columns,
                                 std::string_view path)
{
    for (std::size_t i = 0; i < columns.size(); ++i)
    {
        if (columns[i] == name)
        {
            return static_cast<std::uint32_t>(i);
        }
    }
    for (const std::string &column : columns)
    {
        if (EqualsIgnoringCase(column, name))
        {
            return Invalid(path, "there is no column " + Quoted(name) + "; did you mean " +
                                     Quoted(column) + "?");
        }
    }
    return Invalid(path, "there is no column " + Quoted(name));
}

std::optional<LayoutKind> LayoutKindFromName(std::string_view name)
{
    for (const LayoutKind kind :
         {LayoutKind::kRow, LayoutKind::kColumn, LayoutKind::kPax, LayoutKind::kHybrid})
    {
        if (name == LayoutKindName(kind))
        {
            return kind;
        }
    }
    return std::nullopt;
}

Layout Preset(LayoutKind kind, std::size_t column_count)
{
    Layout layout;
    layout.kind = kind;
    layout.encodings.assign(column_count, Encoding::kPlain);
    std::vector<std::uint32_t> all(column_count);
    for (std::size_t i = 0; i < column_count; ++i)
    {
        all[i] = static_cast<std::uint32_t>(i);
    }
    switch (kind)
    {
    case LayoutKind::kRow:
        layout.groups.push_back({all, GroupFormat::kRow});
        break;
    case LayoutKind::kPax:
        layout.groups.push_back({all, GroupFormat::kColumn});
        break;
    case LayoutKind::kColumn:
        for (const std::uint32_t column : all)
        {
            layout.groups.push_back({{column}, GroupFormat::kColumn});
        }
        break;
    case LayoutKind::kHybrid:
        break;
    }
    return layout;
}

} // namespace

std::string_view LayoutKindName(LayoutKind kind) noexcept
{
    switch (kind)
    {
    case LayoutKind::kRow:
        return "row";
    case LayoutKind::kColumn:
        return "column";
    case LayoutKind::kPax:
        return "pax";
    case LayoutKind::kHybrid:
        return "hybrid";
    }
    return "row";
}

Layout RowLayout(std::size_t column_count)
{
    return Preset(LayoutKind::kRow, column_count);
}

Result<Layout> BuiltInLayout(std::string_view name, std::size_t column_count)
{
    for (const LayoutKind kind : {LayoutKind::kRow, LayoutKind::kColumn, LayoutKind::kPax})
    {
        if (EqualsIgnoringCase(name, LayoutKindName(kind)))
        {
            return Preset(kind, column_count);
        }
    }
    return Status(ErrorCode::kNotFound, "there is no built-in layout " + std::string(name) +
                                            "; the built-in layouts are ROW, COLUMN and PAX");
}

Result<Layout> ParseLayout(std::string_view json, std::span<const std::string> columns)
{
    Result<JsonValue> parsed = ParseJson(json);
    if (!parsed.IsOk())
    {
        return Status(ErrorCode::kSyntaxError,
                      "the layout is not valid JSON: " + parsed.GetStatus().Message());
    }
    return LayoutFromJson(*parsed, columns);
}

namespace
{

// The "indexes" key: a list of {name?, columns, using?, unique?, descending?}.
Result<std::vector<LayoutIndex>> IndexesFromJson(const JsonValue &json,
                                                 std::span<const std::string> columns)
{
    MAPSQL_RETURN_IF_ERROR(Expect(json, JsonValue::Kind::kArray, "indexes"));
    std::vector<LayoutIndex> indexes;
    for (std::size_t i = 0; i < json.AsArray().size(); ++i)
    {
        const JsonValue &item = json.AsArray()[i];
        const std::string path = "indexes[" + std::to_string(i) + "]";
        if (!item.IsObject())
        {
            return Invalid(path, "an index is a JSON object, such as {\"columns\": [\"id\"]}");
        }
        static constexpr std::string_view kIndexKeys[] = {"name", "columns", "using", "unique",
                                                          "descending"};
        MAPSQL_RETURN_IF_ERROR(CheckKeys(item, kIndexKeys, path));
        LayoutIndex index;
        if (const JsonValue *name = item.Find("name"))
        {
            MAPSQL_RETURN_IF_ERROR(Expect(*name, JsonValue::Kind::kString, path + ".name"));
            if (name->AsString().empty())
            {
                return Invalid(path + ".name", "an index's name can't be empty");
            }
            for (const LayoutIndex &other : indexes)
            {
                if (other.name == name->AsString())
                {
                    return Invalid(path + ".name",
                                   "two indexes are named " + Quoted(name->AsString()));
                }
            }
            index.name = name->AsString();
        }
        const JsonValue *names = item.Find("columns");
        if (names == nullptr)
        {
            return Invalid(path, "the key \"columns\" is missing");
        }
        MAPSQL_RETURN_IF_ERROR(Expect(*names, JsonValue::Kind::kArray, path + ".columns"));
        if (names->AsArray().empty())
        {
            return Invalid(path + ".columns", "an index needs at least one column");
        }
        for (std::size_t c = 0; c < names->AsArray().size(); ++c)
        {
            const std::string column_path = path + ".columns[" + std::to_string(c) + "]";
            const JsonValue &name = names->AsArray()[c];
            MAPSQL_RETURN_IF_ERROR(Expect(name, JsonValue::Kind::kString, column_path));
            MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t column,
                                    FindColumn(name.AsString(), columns, column_path));
            if (std::ranges::find(index.columns, column) != index.columns.end())
            {
                return Invalid(column_path, Quoted(name.AsString()) + " is in the index twice");
            }
            index.columns.push_back(column);
        }
        if (const JsonValue *kind = item.Find("using"))
        {
            MAPSQL_RETURN_IF_ERROR(Expect(*kind, JsonValue::Kind::kString, path + ".using"));
            if (kind->AsString() != "btree" && kind->AsString() != "hash" &&
                kind->AsString() != "zonemap")
            {
                return Invalid(path + ".using",
                               Quoted(kind->AsString()) +
                                   " is not an index kind; use \"btree\", \"hash\" or \"zonemap\"");
            }
            index.kind = kind->AsString();
        }
        if (const JsonValue *unique = item.Find("unique"))
        {
            MAPSQL_RETURN_IF_ERROR(Expect(*unique, JsonValue::Kind::kBoolean, path + ".unique"));
            index.unique = unique->AsBoolean();
            if (index.unique && index.kind == "zonemap")
            {
                return Invalid(path + ".unique", "a zone map can't be unique");
            }
        }
        if (const JsonValue *descending = item.Find("descending"))
        {
            MAPSQL_RETURN_IF_ERROR(
                Expect(*descending, JsonValue::Kind::kArray, path + ".descending"));
            for (std::size_t d = 0; d < descending->AsArray().size(); ++d)
            {
                const std::string column_path = path + ".descending[" + std::to_string(d) + "]";
                const JsonValue &name = descending->AsArray()[d];
                MAPSQL_RETURN_IF_ERROR(Expect(name, JsonValue::Kind::kString, column_path));
                MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t column,
                                        FindColumn(name.AsString(), columns, column_path));
                if (std::ranges::find(index.columns, column) == index.columns.end())
                {
                    return Invalid(column_path,
                                   Quoted(name.AsString()) + " is not one of the index's columns");
                }
                if (index.kind != "btree")
                {
                    return Invalid(column_path, "only a B+tree index has an order");
                }
                if (std::ranges::find(index.descending, column) == index.descending.end())
                {
                    index.descending.push_back(column);
                }
            }
        }
        indexes.push_back(std::move(index));
    }
    return indexes;
}

} // namespace

Result<Layout> LayoutFromJson(const JsonValue &json, std::span<const std::string> columns)
{
    if (!json.IsObject())
    {
        return Invalid("", "a layout map is a JSON object, such as {\"layout\": \"column\"}");
    }
    static constexpr std::string_view kKeys[] = {"layout", "row_group_size", "groups", "encodings",
                                                 "indexes"};
    MAPSQL_RETURN_IF_ERROR(CheckKeys(json, kKeys, ""));

    const JsonValue *kind_json = json.Find("layout");
    if (kind_json == nullptr)
    {
        return Invalid("", "the key \"layout\" is missing; it is one of \"row\", \"column\", "
                           "\"pax\" or \"hybrid\"");
    }
    MAPSQL_RETURN_IF_ERROR(Expect(*kind_json, JsonValue::Kind::kString, "layout"));
    const std::optional<LayoutKind> kind = LayoutKindFromName(kind_json->AsString());
    if (!kind)
    {
        return Invalid("layout", Quoted(kind_json->AsString()) +
                                     " is not a layout; use \"row\", \"column\", \"pax\" or "
                                     "\"hybrid\"");
    }
    Layout layout = Preset(*kind, columns.size());

    if (const JsonValue *size = json.Find("row_group_size"))
    {
        if (!size->IsInteger() || size->AsInteger() < 1 || size->AsInteger() > kMaxRowGroupSize)
        {
            return Invalid("row_group_size", "expected a whole number from 1 to 1048576");
        }
        layout.row_group_size = static_cast<std::uint32_t>(size->AsInteger());
    }

    const JsonValue *groups = json.Find("groups");
    if (*kind != LayoutKind::kHybrid && groups != nullptr)
    {
        return Invalid("groups", "groups are only for \"layout\": \"hybrid\"; the " +
                                     Quoted(kind_json->AsString()) + " layout makes its own");
    }
    if (*kind == LayoutKind::kHybrid)
    {
        if (groups == nullptr)
        {
            return Invalid("", "a hybrid layout needs \"groups\", such as \"groups\": "
                               "[{\"columns\": [\"a\", \"b\"]}, {\"columns\": [\"c\"]}]");
        }
        MAPSQL_RETURN_IF_ERROR(Expect(*groups, JsonValue::Kind::kArray, "groups"));
        if (groups->AsArray().empty())
        {
            return Invalid("groups", "a hybrid layout needs at least one group");
        }
        std::vector<int> group_of(columns.size(), -1);
        const JsonValue::Array &items = groups->AsArray();
        for (std::size_t g = 0; g < items.size(); ++g)
        {
            const std::string path = "groups[" + std::to_string(g) + "]";
            MAPSQL_RETURN_IF_ERROR(Expect(items[g], JsonValue::Kind::kObject, path));
            static constexpr std::string_view kGroupKeys[] = {"columns", "format"};
            MAPSQL_RETURN_IF_ERROR(CheckKeys(items[g], kGroupKeys, path));
            ColumnGroup group;
            if (const JsonValue *format = items[g].Find("format"))
            {
                MAPSQL_RETURN_IF_ERROR(Expect(*format, JsonValue::Kind::kString, path + ".format"));
                if (format->AsString() == "row")
                {
                    group.format = GroupFormat::kRow;
                }
                else if (format->AsString() == "column")
                {
                    group.format = GroupFormat::kColumn;
                }
                else
                {
                    return Invalid(path + ".format", Quoted(format->AsString()) +
                                                         " is not a group format; use \"row\" or "
                                                         "\"column\"");
                }
            }
            const JsonValue *names = items[g].Find("columns");
            if (names == nullptr)
            {
                return Invalid(path, "the key \"columns\" is missing");
            }
            MAPSQL_RETURN_IF_ERROR(Expect(*names, JsonValue::Kind::kArray, path + ".columns"));
            if (names->AsArray().empty())
            {
                return Invalid(path + ".columns", "a group needs at least one column");
            }
            for (std::size_t c = 0; c < names->AsArray().size(); ++c)
            {
                const std::string column_path = path + ".columns[" + std::to_string(c) + "]";
                const JsonValue &name = names->AsArray()[c];
                MAPSQL_RETURN_IF_ERROR(Expect(name, JsonValue::Kind::kString, column_path));
                MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t column,
                                        FindColumn(name.AsString(), columns, column_path));
                if (group_of[column] >= 0)
                {
                    return Invalid(column_path, "the column " + Quoted(name.AsString()) +
                                                    " is already in groups[" +
                                                    std::to_string(group_of[column]) + "]");
                }
                group_of[column] = static_cast<int>(g);
                group.columns.push_back(column);
            }
            layout.groups.push_back(std::move(group));
        }
        for (std::size_t c = 0; c < columns.size(); ++c)
        {
            if (group_of[c] < 0)
            {
                return Invalid("groups", "the column " + Quoted(columns[c]) +
                                             " is in no group; every column needs one");
            }
        }
    }

    if (const JsonValue *encodings = json.Find("encodings"))
    {
        MAPSQL_RETURN_IF_ERROR(Expect(*encodings, JsonValue::Kind::kObject, "encodings"));
        for (const auto &[name, encoding] : encodings->AsObject())
        {
            const std::string path = "encodings." + name;
            MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t column, FindColumn(name, columns, path));
            MAPSQL_RETURN_IF_ERROR(Expect(encoding, JsonValue::Kind::kString, path));
            if (encoding.AsString() == "plain")
            {
                layout.encodings[column] = Encoding::kPlain;
                continue;
            }
            if (encoding.AsString() != "dict")
            {
                return Invalid(path, Quoted(encoding.AsString()) +
                                         " is not an encoding; use \"plain\" or \"dict\"");
            }
            const auto group = std::ranges::find_if(
                layout.groups, [&](const ColumnGroup &g)
                { return std::ranges::find(g.columns, column) != g.columns.end(); });
            assert(group != layout.groups.end());
            if (group->format != GroupFormat::kColumn)
            {
                return Invalid(path, "\"dict\" needs a column-format group, but " + Quoted(name) +
                                         " is stored in row format");
            }
            layout.encodings[column] = Encoding::kDict;
        }
    }
    if (const JsonValue *indexes = json.Find("indexes"))
    {
        MAPSQL_ASSIGN_OR_RETURN(layout.indexes, IndexesFromJson(*indexes, columns));
    }
    return layout;
}

JsonValue LayoutToJson(const Layout &layout, std::span<const std::string> columns)
{
    JsonValue::Object members;
    members.emplace_back("layout", JsonValue::String(std::string(LayoutKindName(layout.kind))));
    members.emplace_back("row_group_size", JsonValue::Integer(layout.row_group_size));
    if (layout.kind == LayoutKind::kHybrid)
    {
        JsonValue::Array groups;
        for (const ColumnGroup &group : layout.groups)
        {
            JsonValue::Array names;
            for (const std::uint32_t column : group.columns)
            {
                names.push_back(JsonValue::String(columns[column]));
            }
            groups.push_back(JsonValue::MakeObject(
                {{"columns", JsonValue::MakeArray(std::move(names))},
                 {"format",
                  JsonValue::String(group.format == GroupFormat::kRow ? "row" : "column")}}));
        }
        members.emplace_back("groups", JsonValue::MakeArray(std::move(groups)));
    }
    JsonValue::Object encodings;
    for (std::size_t c = 0; c < layout.encodings.size(); ++c)
    {
        if (layout.encodings[c] == Encoding::kDict)
        {
            encodings.emplace_back(columns[c], JsonValue::String("dict"));
        }
    }
    if (!encodings.empty())
    {
        members.emplace_back("encodings", JsonValue::MakeObject(std::move(encodings)));
    }
    if (layout.indexes && !layout.indexes->empty())
    {
        JsonValue::Array indexes;
        for (const LayoutIndex &index : *layout.indexes)
        {
            JsonValue::Array names;
            for (const std::uint32_t column : index.columns)
            {
                names.push_back(JsonValue::String(columns[column]));
            }
            JsonValue::Array descending;
            for (const std::uint32_t column : index.descending)
            {
                descending.push_back(JsonValue::String(columns[column]));
            }
            indexes.push_back(JsonValue::MakeObject(
                {{"name", JsonValue::String(index.name)},
                 {"columns", JsonValue::MakeArray(std::move(names))},
                 {"using", JsonValue::String(index.kind)},
                 {"unique", JsonValue::Boolean(index.unique)},
                 {"descending", JsonValue::MakeArray(std::move(descending))}}));
        }
        members.emplace_back("indexes", JsonValue::MakeArray(std::move(indexes)));
    }
    return JsonValue::MakeObject(std::move(members));
}

std::string LayoutToJsonText(const Layout &layout, std::span<const std::string> columns,
                             bool pretty)
{
    return WriteJson(LayoutToJson(layout, columns), pretty);
}

} // namespace mapsql
