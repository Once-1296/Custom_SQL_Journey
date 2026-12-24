// Fuzzes the JSON parser and writer, and the layout reader on top. Any input must parse or fail
// cleanly; JSON that parses must survive writing and reading back unchanged, and a layout that
// parses must round-trip through its normalized JSON.

#include "common/json.h"
#include "layout/layout.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    const std::string_view text(reinterpret_cast<const char *>(data), size);
    const mapsql::Result<mapsql::JsonValue> json = mapsql::ParseJson(text);
    if (!json.IsOk())
    {
        return 0;
    }
    for (const bool pretty : {false, true})
    {
        const std::string written = mapsql::WriteJson(*json, pretty);
        const mapsql::Result<mapsql::JsonValue> again = mapsql::ParseJson(written);
        if (!again.IsOk() || !(*again == *json))
        {
            std::abort();
        }
    }
    static const std::vector<std::string> kColumns = {"id", "kind", "amount", "note"};
    const mapsql::Result<mapsql::Layout> layout = mapsql::LayoutFromJson(*json, kColumns);
    if (layout.IsOk())
    {
        const std::string normalized = mapsql::LayoutToJsonText(*layout, kColumns, false);
        const mapsql::Result<mapsql::Layout> back = mapsql::ParseLayout(normalized, kColumns);
        if (!back.IsOk() || !(*back == *layout))
        {
            std::abort();
        }
    }
    return 0;
}
