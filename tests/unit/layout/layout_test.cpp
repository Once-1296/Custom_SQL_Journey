#include "layout/layout.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace mapsql
{
namespace
{

const std::vector<std::string> kColumns = {"id", "kind", "amount", "note"};

Layout MustParse(std::string_view json)
{
    Result<Layout> layout = ParseLayout(json, kColumns);
    EXPECT_TRUE(layout.IsOk()) << json << ": " << layout.GetStatus();
    return layout.IsOk() ? std::move(layout).Value() : Layout();
}

std::string ErrorOf(std::string_view json)
{
    return ParseLayout(json, kColumns).GetStatus().Message();
}

TEST(LayoutTest, TheRowLayoutIsOneRowFormatGroup)
{
    const Layout layout = MustParse(R"({"layout": "row"})");
    EXPECT_EQ(layout.kind, LayoutKind::kRow);
    EXPECT_EQ(layout.row_group_size, kDefaultRowGroupSize);
    ASSERT_EQ(layout.groups.size(), 1u);
    EXPECT_EQ(layout.groups[0], (ColumnGroup{{0, 1, 2, 3}, GroupFormat::kRow}));
    EXPECT_EQ(layout.encodings, std::vector<Encoding>(4, Encoding::kPlain));
    EXPECT_EQ(layout, RowLayout(4));
}

TEST(LayoutTest, TheColumnLayoutIsAGroupPerColumn)
{
    const Layout layout = MustParse(R"({"layout": "column", "row_group_size": 100})");
    EXPECT_EQ(layout.row_group_size, 100u);
    ASSERT_EQ(layout.groups.size(), 4u);
    for (std::uint32_t c = 0; c < 4; ++c)
    {
        EXPECT_EQ(layout.groups[c], (ColumnGroup{{c}, GroupFormat::kColumn}));
    }
}

TEST(LayoutTest, ThePaxLayoutIsOneColumnFormatGroup)
{
    const Layout layout = MustParse(R"({"layout": "pax", "encodings": {"kind": "dict"}})");
    ASSERT_EQ(layout.groups.size(), 1u);
    EXPECT_EQ(layout.groups[0], (ColumnGroup{{0, 1, 2, 3}, GroupFormat::kColumn}));
    EXPECT_EQ(layout.encodings[1], Encoding::kDict);
}

TEST(LayoutTest, AHybridLayoutHasTheGroupsItNames)
{
    const Layout layout = MustParse(R"({
        "layout": "hybrid",
        "groups": [
            {"columns": ["note", "id"]},
            {"columns": ["kind", "amount"], "format": "column"}
        ],
        "encodings": {"kind": "dict", "amount": "plain"}
    })");
    ASSERT_EQ(layout.groups.size(), 2u);
    EXPECT_EQ(layout.groups[0], (ColumnGroup{{3, 0}, GroupFormat::kRow}));
    EXPECT_EQ(layout.groups[1], (ColumnGroup{{1, 2}, GroupFormat::kColumn}));
    EXPECT_EQ(layout.encodings, (std::vector<Encoding>{Encoding::kPlain, Encoding::kDict,
                                                       Encoding::kPlain, Encoding::kPlain}));
}

TEST(LayoutTest, BuiltInLayoutsByName)
{
    EXPECT_EQ(BuiltInLayout("COLUMN", 4).Value(), MustParse(R"({"layout": "column"})"));
    EXPECT_EQ(BuiltInLayout("pax", 4).Value(), MustParse(R"({"layout": "pax"})"));
    EXPECT_EQ(BuiltInLayout("Row", 4).Value(), RowLayout(4));
    EXPECT_EQ(BuiltInLayout("hybrid", 4).GetStatus().Message(),
              "there is no built-in layout hybrid; the built-in layouts are ROW, COLUMN and PAX");
}

TEST(LayoutTest, MistakesAreReportedWithTheirPath)
{
    EXPECT_EQ(ErrorOf("[]"),
              "invalid layout: a layout map is a JSON object, such as {\"layout\": \"column\"}");
    EXPECT_EQ(ErrorOf("{}"), "invalid layout: the key \"layout\" is missing; it is one of \"row\", "
                             "\"column\", \"pax\" or \"hybrid\"");
    EXPECT_EQ(ErrorOf(R"({"layout": "rows"})"),
              "invalid layout: layout: \"rows\" is not a layout; use \"row\", \"column\", \"pax\" "
              "or \"hybrid\"");
    EXPECT_EQ(ErrorOf(R"({"layout": 1})"),
              "invalid layout: layout: expected a string, found a number");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "page_size": 8192})"),
              "invalid layout: unknown key \"page_size\" (the keys are \"layout\", "
              "\"row_group_size\", \"groups\", \"encodings\", \"indexes\")");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "row_group_size": 0})"),
              "invalid layout: row_group_size: expected a whole number from 1 to 1048576");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "row_group_size": 1.5})"),
              "invalid layout: row_group_size: expected a whole number from 1 to 1048576");
    EXPECT_EQ(ErrorOf(R"({"layout": "column", "groups": []})"),
              "invalid layout: groups: groups are only for \"layout\": \"hybrid\"; the \"column\" "
              "layout makes its own");
    EXPECT_EQ(ErrorOf(R"({"layout": "hybrid"})"),
              "invalid layout: a hybrid layout needs \"groups\", such as \"groups\": "
              "[{\"columns\": [\"a\", \"b\"]}, {\"columns\": [\"c\"]}]");
    EXPECT_EQ(
        ErrorOf(
            R"({"layout": "hybrid", "groups": [{"columns": ["id", "kind", "amount", "amont"]}]})"),
        "invalid layout: groups[0].columns[3]: there is no column \"amont\"");
    EXPECT_EQ(
        ErrorOf(R"({"layout": "hybrid", "groups": [{"columns": ["ID"]}]})"),
        "invalid layout: groups[0].columns[0]: there is no column \"ID\"; did you mean \"id\"?");
    EXPECT_EQ(
        ErrorOf(
            R"({"layout": "hybrid", "groups": [{"columns": ["id", "kind"]}, {"columns": ["kind"]}]})"),
        "invalid layout: groups[1].columns[0]: the column \"kind\" is already in groups[0]");
    EXPECT_EQ(
        ErrorOf(R"({"layout": "hybrid", "groups": [{"columns": ["id", "kind", "note"]}]})"),
        "invalid layout: groups: the column \"amount\" is in no group; every column needs one");
    EXPECT_EQ(ErrorOf(R"({"layout": "hybrid", "groups": [{"columns": []}]})"),
              "invalid layout: groups[0].columns: a group needs at least one column");
    EXPECT_EQ(ErrorOf(R"({"layout": "hybrid", "groups": [{"columns": ["id"], "format": "pax"}]})"),
              "invalid layout: groups[0].format: \"pax\" is not a group format; use \"row\" or "
              "\"column\"");
    EXPECT_EQ(
        ErrorOf(R"({"layout": "hybrid", "groups": [{"cols": ["id"]}]})"),
        "invalid layout: groups[0]: unknown key \"cols\" (the keys are \"columns\", \"format\")");
    EXPECT_EQ(
        ErrorOf(R"({"layout": "row", "encodings": {"kind": "dict"}})"),
        "invalid layout: encodings.kind: \"dict\" needs a column-format group, but \"kind\" is "
        "stored in row format");
    EXPECT_EQ(
        ErrorOf(R"({"layout": "column", "encodings": {"kind": "rle"}})"),
        "invalid layout: encodings.kind: \"rle\" is not an encoding; use \"plain\" or \"dict\"");
    EXPECT_EQ(ErrorOf(R"({"layout": "column", "encodings": {"knd": "dict"}})"),
              "invalid layout: encodings.knd: there is no column \"knd\"");
}

TEST(LayoutTest, ErrorCodesSayWhatKindOfMistake)
{
    EXPECT_EQ(ParseLayout("{", kColumns).GetStatus().Code(), ErrorCode::kSyntaxError);
    EXPECT_EQ(
        ParseLayout("{", kColumns).GetStatus().Message(),
        "the layout is not valid JSON: 1:2: expected a key in double quotes, found the end of "
        "the text");
    EXPECT_EQ(ParseLayout(R"({"layout": "rows"})", kColumns).GetStatus().Code(),
              ErrorCode::kInvalidArgument);
}

TEST(LayoutTest, IndexesAreReadWithTheirDefaults)
{
    const Layout layout = MustParse(
        R"({"layout": "row", "indexes": [{"columns": ["kind"]},
            {"name": "by_amount", "columns": ["amount", "id"], "using": "btree", "unique": true,
             "descending": ["id"]}]})");
    ASSERT_TRUE(layout.indexes.has_value());
    EXPECT_EQ(*layout.indexes,
              (std::vector<LayoutIndex>{{"", "btree", false, {1}, {}},
                                        {"by_amount", "btree", true, {2, 0}, {0}}}));
    EXPECT_FALSE(MustParse(R"({"layout": "row"})").indexes.has_value()); // no key: leave them be
    EXPECT_TRUE(MustParse(R"({"layout": "row", "indexes": []})").indexes->empty());
}

TEST(LayoutTest, IndexMistakesAreReportedWithTheirPath)
{
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": {}})"),
              "invalid layout: indexes: expected an array, found an object");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{}]})"),
              "invalid layout: indexes[0]: the key \"columns\" is missing");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{"columns": []}]})"),
              "invalid layout: indexes[0].columns: an index needs at least one column");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{"columns": ["amont"]}]})"),
              "invalid layout: indexes[0].columns[0]: there is no column \"amont\"");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{"columns": ["id", "id"]}]})"),
              "invalid layout: indexes[0].columns[1]: \"id\" is in the index twice");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{"columns": ["id"], "using": "bitmap"}]})"),
              "invalid layout: indexes[0].using: \"bitmap\" is not an index kind; use "
              "\"btree\", \"hash\" or \"zonemap\"");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{"columns": ["id"], "using": "zonemap",
                                                         "unique": true}]})"),
              "invalid layout: indexes[0].unique: a zone map can't be unique");
    EXPECT_EQ(
        ErrorOf(R"({"layout": "row", "indexes": [{"columns": ["id"], "descending": ["note"]}]})"),
        "invalid layout: indexes[0].descending[0]: \"note\" is not one of the index's "
        "columns");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{"columns": ["id"], "using": "hash",
                                                         "descending": ["id"]}]})"),
              "invalid layout: indexes[0].descending[0]: only a B+tree index has an order");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{"name": "a", "columns": ["id"]},
                                                        {"name": "a", "columns": ["note"]}]})"),
              "invalid layout: indexes[1].name: two indexes are named \"a\"");
    EXPECT_EQ(ErrorOf(R"({"layout": "row", "indexes": [{"columns": ["id"], "size": 3}]})"),
              "invalid layout: indexes[0]: unknown key \"size\" (the keys are \"name\", "
              "\"columns\", \"using\", \"unique\", \"descending\")");
}

TEST(LayoutTest, TheNormalizedJsonSpellsOutEveryDefault)
{
    EXPECT_EQ(LayoutToJsonText(MustParse(R"({"layout": "column"})"), kColumns, false),
              R"({"layout":"column","row_group_size":2048})");
    EXPECT_EQ(
        LayoutToJsonText(MustParse(R"({"layout": "hybrid", "groups": [{"columns": ["id", "kind"]},
                                            {"columns": ["amount", "note"], "format": "column"}],
                                            "encodings": {"note": "dict"}})"),
                         kColumns, false),
        R"({"layout":"hybrid","row_group_size":2048,"groups":[{"columns":["id","kind"],"format":"row"},{"columns":["amount","note"],"format":"column"}],"encodings":{"note":"dict"}})");
}

TEST(LayoutTest, TheNormalizedJsonReadsBackToTheSameLayout)
{
    for (
        const std::string_view json :
        {R"({"layout": "row"})", R"({"layout": "column", "row_group_size": 7})",
         R"({"layout": "pax", "encodings": {"note": "dict", "id": "dict"}})",
         R"({"layout": "hybrid", "groups": [{"columns": ["note"]}, {"columns": ["kind", "id", "amount"], "format": "column"}], "encodings": {"amount": "dict"}})"})
    {
        const Layout layout = MustParse(json);
        for (const bool pretty : {false, true})
        {
            const std::string normalized = LayoutToJsonText(layout, kColumns, pretty);
            EXPECT_EQ(MustParse(normalized), layout) << normalized;
            EXPECT_EQ(LayoutToJsonText(MustParse(normalized), kColumns, pretty), normalized);
        }
    }
}

} // namespace
} // namespace mapsql
