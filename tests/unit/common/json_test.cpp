#include "common/json.h"

#include <gtest/gtest.h>

#include <string>

namespace mapsql
{
namespace
{

JsonValue MustParse(std::string_view text)
{
    Result<JsonValue> json = ParseJson(text);
    EXPECT_TRUE(json.IsOk()) << text << ": " << json.GetStatus();
    return json.IsOk() ? std::move(json).Value() : JsonValue();
}

std::string ErrorOf(std::string_view text)
{
    const Result<JsonValue> json = ParseJson(text);
    EXPECT_EQ(json.GetStatus().Code(), ErrorCode::kSyntaxError) << text;
    return json.GetStatus().Message();
}

TEST(JsonTest, ParsesEveryKindOfValue)
{
    const JsonValue json =
        MustParse(R"( {"a": [1, -2.5, 3e2, true, false, null, "x"], "b": {}, "c": []} )");
    ASSERT_TRUE(json.IsObject());
    const JsonValue::Array &a = json.Find("a")->AsArray();
    ASSERT_EQ(a.size(), 7u);
    EXPECT_TRUE(a[0].IsInteger());
    EXPECT_EQ(a[0].AsInteger(), 1);
    EXPECT_FALSE(a[1].IsInteger());
    EXPECT_EQ(a[1].AsNumber(), -2.5);
    EXPECT_FALSE(a[2].IsInteger()); // an exponent makes it a double
    EXPECT_EQ(a[2].AsNumber(), 300);
    EXPECT_TRUE(a[3].AsBoolean());
    EXPECT_FALSE(a[4].AsBoolean());
    EXPECT_TRUE(a[5].IsNull());
    EXPECT_EQ(a[6].AsString(), "x");
    EXPECT_TRUE(json.Find("b")->AsObject().empty());
    EXPECT_TRUE(json.Find("c")->AsArray().empty());
    EXPECT_EQ(json.Find("missing"), nullptr);
}

TEST(JsonTest, MembersKeepTheirOrder)
{
    const JsonValue json = MustParse(R"({"z": 1, "a": 2, "m": 3})");
    const JsonValue::Object &members = json.AsObject();
    ASSERT_EQ(members.size(), 3u);
    EXPECT_EQ(members[0].first, "z");
    EXPECT_EQ(members[1].first, "a");
    EXPECT_EQ(members[2].first, "m");
}

TEST(JsonTest, StringEscapes)
{
    EXPECT_EQ(MustParse(R"("a\"b\\c\/d\b\f\n\r\t")").AsString(), "a\"b\\c/d\b\f\n\r\t");
    EXPECT_EQ(MustParse(R"("\u00e9\u20AC")").AsString(), "\xC3\xA9\xE2\x82\xAC");
    EXPECT_EQ(MustParse(R"("\ud83d\ude00")").AsString(), "\xF0\x9F\x98\x80"); // a surrogate pair
    EXPECT_EQ(MustParse("\"caf\xC3\xA9\"").AsString(), "caf\xC3\xA9");
}

TEST(JsonTest, LargeIntegersBecomeDoubles)
{
    EXPECT_TRUE(MustParse("9223372036854775807").IsInteger());
    EXPECT_TRUE(MustParse("-9223372036854775808").IsInteger());
    const JsonValue big = MustParse("9223372036854775808");
    EXPECT_FALSE(big.IsInteger());
    EXPECT_EQ(big.AsNumber(), 9223372036854775808.0);
}

TEST(JsonTest, ALeadingByteOrderMarkIsSkipped)
{
    EXPECT_EQ(MustParse("\xEF\xBB\xBF[1]").AsArray().size(), 1u);
}

TEST(JsonTest, ErrorsSayWhereAndWhat)
{
    EXPECT_EQ(ErrorOf(""), "1:1: expected a JSON value, found the end of the text");
    EXPECT_EQ(ErrorOf("{\"a\": 1,}"), "1:9: expected a key in double quotes, found `}`");
    EXPECT_EQ(ErrorOf("[1, 2"), "1:6: expected `,` or `]`, found the end of the text");
    EXPECT_EQ(ErrorOf("{\n  \"a\" 1}"), "2:7: expected `:` after the key, found `1`");
    EXPECT_EQ(ErrorOf("{\"a\": 1, \"a\": 2}"), "1:10: the key \"a\" appears twice");
    EXPECT_EQ(ErrorOf("[1] x"), "1:5: unexpected text after the JSON value");
    EXPECT_EQ(ErrorOf("\"abc"), "1:1: this string is never closed");
    EXPECT_EQ(ErrorOf("[01]"), "1:2: numbers can't have leading zeros");
    EXPECT_EQ(ErrorOf("[1.]"), "1:4: expected digits after the decimal point");
    EXPECT_EQ(ErrorOf("[1e]"), "1:4: expected digits in the exponent");
    EXPECT_EQ(ErrorOf("[-]"), "1:3: expected digits after `-`");
    EXPECT_EQ(ErrorOf("[1e999]"), "1:2: this number is too large");
    EXPECT_EQ(ErrorOf("\"\\q\""), "1:2: unknown escape `\\q`");
    EXPECT_EQ(ErrorOf("\"abc\\"), "1:1: this string is never closed"); // found by the fuzzer
    EXPECT_EQ(ErrorOf("\"\\u12\""), "1:6: a \\u escape needs four hex digits");
    EXPECT_EQ(ErrorOf("\"\\ud83d\""),
              "1:2: a \\u escape is half of a surrogate pair without its second half");
    EXPECT_EQ(ErrorOf("\"\\ude00\""),
              "1:2: a \\u escape is half of a surrogate pair without its first half");
    EXPECT_EQ(ErrorOf("\"a\nb\""),
              "1:3: strings can't contain control characters; write them as escapes such as \\n");
    EXPECT_EQ(ErrorOf("\"\xFF\""), "1:2: the text is not valid UTF-8");
    EXPECT_EQ(ErrorOf("[tru]"), "1:2: expected a JSON value, found `t`");
    EXPECT_EQ(ErrorOf("// comment\n{}"), "1:1: expected a JSON value, found `/`");
    EXPECT_EQ(ErrorOf("[NaN]"), "1:2: expected a JSON value, found `N`");
}

TEST(JsonTest, ColumnsCountCharacters)
{
    EXPECT_EQ(ErrorOf("[\"\xC3\xA9\" x]"), "1:6: expected `,` or `]`, found `x`");
}

TEST(JsonTest, DeepNestingIsLimited)
{
    EXPECT_TRUE(ParseJson(std::string(200, '[') + std::string(200, ']')).IsOk());
    EXPECT_EQ(ErrorOf(std::string(300, '[') + std::string(300, ']')),
              "1:202: nested too deeply (the limit is 200 levels)");
}

TEST(JsonTest, WritesCompactly)
{
    const JsonValue json = MustParse(R"({"a": [1, 2.5, "x\"y"], "b": {"c": null}, "d": true})");
    EXPECT_EQ(WriteJson(json), R"({"a":[1,2.5,"x\"y"],"b":{"c":null},"d":true})");
}

TEST(JsonTest, WritesPrettily)
{
    const JsonValue json = MustParse(R"({"a": [1, 2], "b": [{"c": 1}], "e": {}})");
    EXPECT_EQ(WriteJson(json, true), "{\n"
                                     "  \"a\": [1, 2],\n"
                                     "  \"b\": [\n"
                                     "    {\n"
                                     "      \"c\": 1\n"
                                     "    }\n"
                                     "  ],\n"
                                     "  \"e\": {}\n"
                                     "}");
}

TEST(JsonTest, WrittenJsonReadsBackTheSame)
{
    for (const std::string_view text :
         {R"({"x": [1, -0.5, 1e300, 2.0, "\u0001\n", "é", [], {}], "y": false})",
          R"([9223372036854775807, -9223372036854775808, 1.5e-7])"})
    {
        const JsonValue json = MustParse(text);
        for (const bool pretty : {false, true})
        {
            const std::string written = WriteJson(json, pretty);
            EXPECT_EQ(MustParse(written), json) << written;
        }
    }
    // A double that happens to be whole stays a double.
    EXPECT_EQ(WriteJson(JsonValue::Number(2)), "2.0");
    EXPECT_EQ(WriteJson(JsonValue::String("\x1F")), "\"\\u001f\"");
}

} // namespace
} // namespace mapsql
