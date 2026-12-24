#pragma once

#include "parser/syntax_tree.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace mapsql::test
{

// Checks the promises a SyntaxTree makes for any input: walking its tokens in order rebuilds the
// source byte for byte; every element starts where its previous sibling ended; a node's span is
// exactly its children's; parent links point back; and diagnostics lie inside the source, in
// order. The walk is iterative, so very deep trees are fine.
inline testing::AssertionResult KeepsTreePromises(const SyntaxTree &tree)
{
    const SyntaxNode *root = tree.Root();
    if (root == nullptr || root->Kind() != NodeKind::kScript)
    {
        return testing::AssertionFailure() << "the root is not a script node";
    }
    if (root->Span().offset != 0 || root->Span().length != tree.Source().size())
    {
        return testing::AssertionFailure() << "the root doesn't cover the whole source";
    }
    std::string rebuilt;
    std::vector<const SyntaxNode *> stack{root};
    while (!stack.empty())
    {
        const SyntaxNode *node = stack.back();
        stack.pop_back();
        std::uint32_t offset = node->Span().offset;
        for (const SyntaxElement &child : node->Children())
        {
            const SourceSpan span = child.Span();
            if (span.offset != offset)
            {
                return testing::AssertionFailure()
                       << "a child of " << NodeKindName(node->Kind()) << " starts at byte "
                       << span.offset << ", not " << offset;
            }
            const SyntaxNode *parent =
                child.node != nullptr ? child.node->Parent() : child.token->Parent();
            if (parent != node)
            {
                return testing::AssertionFailure() << "a child's parent link is wrong";
            }
            offset = span.End();
        }
        if (offset != node->Span().End())
        {
            return testing::AssertionFailure()
                   << NodeKindName(node->Kind()) << "'s span doesn't match its children";
        }
        // Push children in reverse so they are visited in source order.
        for (auto it = node->Children().rbegin(); it != node->Children().rend(); ++it)
        {
            if (it->node != nullptr)
            {
                stack.push_back(it->node);
            }
        }
    }
    // Rebuild the text from the tokens, in order, with a second (in-order) walk.
    std::vector<std::pair<const SyntaxNode *, std::size_t>> walk{{root, 0}};
    while (!walk.empty())
    {
        auto &[node, index] = walk.back();
        if (index == node->Children().size())
        {
            walk.pop_back();
            continue;
        }
        const SyntaxElement &child = node->Children()[index++];
        if (child.node != nullptr)
        {
            walk.emplace_back(child.node, 0);
        }
        else
        {
            rebuilt += child.token->Text();
        }
    }
    if (rebuilt != tree.Source())
    {
        return testing::AssertionFailure() << "the tokens don't rebuild the source";
    }
    for (std::size_t i = 0; i < tree.Diagnostics().size(); ++i)
    {
        const SourceSpan &span = tree.Diagnostics()[i].span;
        if (span.End() > tree.Source().size())
        {
            return testing::AssertionFailure() << "diagnostic " << i << " is past the end";
        }
        if (i > 0 && span.offset < tree.Diagnostics()[i - 1].span.offset)
        {
            return testing::AssertionFailure() << "diagnostic " << i << " is out of order";
        }
    }
    return testing::AssertionSuccess();
}

} // namespace mapsql::test
