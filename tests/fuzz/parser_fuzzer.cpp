// Fuzzes the lexer and parser: any input must parse without crashing, and the tree must rebuild
// the input byte for byte. Rendering every diagnostic and dumping the tree are exercised too.

#include "common/diagnostic.h"
#include "parser/parser.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

// Aborts, which libFuzzer reports as a crash, unless the tree's tokens rebuild `source`.
void CheckLossless(const mapsql::SyntaxTree &tree, std::string_view source)
{
    std::string rebuilt;
    std::vector<std::pair<const mapsql::SyntaxNode *, std::size_t>> walk{{tree.Root(), 0}};
    while (!walk.empty())
    {
        auto &[node, index] = walk.back();
        if (index == node->Children().size())
        {
            walk.pop_back();
            continue;
        }
        const mapsql::SyntaxElement &child = node->Children()[index++];
        if (child.node != nullptr)
        {
            walk.emplace_back(child.node, 0);
        }
        else
        {
            rebuilt += child.token->Text();
        }
    }
    if (rebuilt != source)
    {
        std::abort();
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    const std::string_view source(reinterpret_cast<const char *>(data), size);
    for (const auto parse : {&mapsql::ParseScript, &mapsql::ParseExpression})
    {
        const mapsql::Result<mapsql::SyntaxTree> tree = parse(source);
        if (!tree.IsOk())
        {
            std::abort(); // parsing only fails for texts of 4 GiB or more
        }
        CheckLossless(*tree, source);
        for (const mapsql::Diagnostic &diagnostic : tree->Diagnostics())
        {
            static_cast<void>(mapsql::RenderDiagnostic(diagnostic, tree->Source(), "fuzz"));
        }
        static_cast<void>(mapsql::DumpTree(tree->Root()));
    }
    return 0;
}
