// Keeps the layout chapter honest: every JSON example in docs/reference/layouts.md must be a
// valid layout map for the chapter's `orders` table, and the JSON Schema must be valid JSON.

#include "layout/layout.h"

#include <gtest/gtest.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

std::string ReadFile(const std::string &path)
{
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

TEST(LayoutDocsTest, EveryJsonExampleIsAValidLayout)
{
    const std::string chapter = ReadFile(MAPSQL_SOURCE_DIR "/docs/reference/layouts.md");
    ASSERT_FALSE(chapter.empty());
    const std::vector<std::string> columns = {"id", "customer_id", "status", "amount", "note"};
    int examples = 0;
    for (std::size_t at = chapter.find("```json\n"); at != std::string::npos;
         at = chapter.find("```json\n", at))
    {
        at += 8;
        const std::size_t end = chapter.find("```", at);
        ASSERT_NE(end, std::string::npos);
        const std::string example = chapter.substr(at, end - at);
        const Result<Layout> layout = ParseLayout(example, columns);
        EXPECT_TRUE(layout.IsOk()) << example << layout.GetStatus();
        ++examples;
    }
    EXPECT_GE(examples, 4);
}

TEST(LayoutDocsTest, TheSchemaIsValidJson)
{
    const Result<JsonValue> schema =
        ParseJson(ReadFile(MAPSQL_SOURCE_DIR "/docs/layout.schema.json"));
    ASSERT_TRUE(schema.IsOk()) << schema.GetStatus();
    EXPECT_NE(schema->Find("properties"), nullptr);
}

} // namespace
} // namespace mapsql
