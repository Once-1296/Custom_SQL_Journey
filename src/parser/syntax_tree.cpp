#include "parser/syntax_tree.h"

#include "common/utf8.h"

#include <cassert>
#include <cstdio>
#include <functional>
#include <ostream>
#include <utility>

namespace mapsql
{

std::string_view NodeKindName(NodeKind kind) noexcept
{
    switch (kind)
    {
#define MAPSQL_NODE(name, display)                                                                 \
    case NodeKind::k##name:                                                                        \
        return display;
#include "parser/node_kinds.def"
    }
    return "unknown";
}

std::ostream &operator<<(std::ostream &out, NodeKind kind)
{
    return out << NodeKindName(kind);
}

std::uint32_t GreenElement::Width() const noexcept
{
    return node != nullptr ? node->width : static_cast<std::uint32_t>(token->text.size());
}

std::size_t GreenBuilder::TokenKeyHash::operator()(const TokenKey &key) const noexcept
{
    return std::hash<std::string_view>{}(key.text) * 31 + static_cast<std::size_t>(key.kind);
}

void GreenBuilder::StartNode(NodeKind kind)
{
    open_.push_back({kind, children_.size()});
}

void GreenBuilder::AddToken(TokenKind kind, std::string_view text)
{
    const TokenKey key{kind, text};
    const auto found = tokens_.find(key);
    const GreenToken *token = found != tokens_.end() ? found->second : nullptr;
    if (token == nullptr)
    {
        token = arena_.Create<GreenToken>(GreenToken{kind, text});
        tokens_.emplace(key, token);
    }
    children_.push_back(GreenElement{nullptr, token});
}

void GreenBuilder::StartNodeAt(Checkpoint checkpoint, NodeKind kind)
{
    assert(checkpoint.position <= children_.size() && "checkpoint from the future");
    assert((open_.empty() || checkpoint.position >= open_.back().first_child) &&
           "a checkpoint can't reach outside the innermost open node");
    open_.push_back({kind, checkpoint.position});
}

void GreenBuilder::FinishNode()
{
    assert(!open_.empty() && "FinishNode() without a matching StartNode()");
    const OpenNode open = open_.back();
    open_.pop_back();

    const std::size_t count = children_.size() - open.first_child;
    auto *children = static_cast<GreenElement *>(
        arena_.Allocate(sizeof(GreenElement) * count, alignof(GreenElement)));
    std::uint32_t width = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        children[i] = children_[open.first_child + i];
        width += children[i].Width();
    }
    children_.resize(open.first_child);
    const GreenNode *node = arena_.Create<GreenNode>(
        GreenNode{open.kind, width, static_cast<std::uint32_t>(count), children});
    children_.push_back(GreenElement{node, nullptr});
}

const GreenNode *GreenBuilder::Finish()
{
    assert(open_.empty() && "Finish() with nodes still open");
    assert(children_.size() == 1 && children_[0].node != nullptr && "Finish() needs one root node");
    const GreenNode *root = children_[0].node;
    children_.clear();
    return root;
}

SourceSpan SyntaxElement::Span() const noexcept
{
    return node != nullptr ? node->Span() : token->Span();
}

const SyntaxNode *SyntaxNode::ChildOfKind(NodeKind kind) const noexcept
{
    for (const SyntaxElement &child : Children())
    {
        if (child.node != nullptr && child.node->Kind() == kind)
        {
            return child.node;
        }
    }
    return nullptr;
}

std::vector<const SyntaxNode *> SyntaxNode::ChildNodes() const
{
    std::vector<const SyntaxNode *> nodes;
    for (const SyntaxElement &child : Children())
    {
        if (child.node != nullptr)
        {
            nodes.push_back(child.node);
        }
    }
    return nodes;
}

std::vector<const SyntaxNode *> SyntaxNode::ChildrenOfKind(NodeKind kind) const
{
    std::vector<const SyntaxNode *> nodes;
    for (const SyntaxElement &child : Children())
    {
        if (child.node != nullptr && child.node->Kind() == kind)
        {
            nodes.push_back(child.node);
        }
    }
    return nodes;
}

const SyntaxNode *SyntaxNode::NthChildNode(std::size_t n) const noexcept
{
    for (const SyntaxElement &child : Children())
    {
        if (child.node != nullptr && n-- == 0)
        {
            return child.node;
        }
    }
    return nullptr;
}

const SyntaxToken *SyntaxNode::TokenOfKind(TokenKind kind) const noexcept
{
    for (const SyntaxElement &child : Children())
    {
        if (child.token != nullptr && child.token->Kind() == kind)
        {
            return child.token;
        }
    }
    return nullptr;
}

const SyntaxToken *SyntaxNode::FirstChildToken() const noexcept
{
    for (const SyntaxElement &child : Children())
    {
        if (child.token != nullptr && !IsTrivia(child.token->Kind()))
        {
            return child.token;
        }
    }
    return nullptr;
}

SyntaxTree SyntaxTree::Build(Arena arena, std::string_view source, const GreenNode *green_root,
                             std::vector<Diagnostic> diagnostics, bool ended_early)
{
    SyntaxTree tree;
    tree.arena_ = std::move(arena);
    tree.source_ = source;
    tree.diagnostics_ = std::move(diagnostics);
    tree.ended_early_ = ended_early;
    tree.root_ = tree.BuildRed(green_root, nullptr, 0);
    return tree;
}

const SyntaxNode *SyntaxTree::BuildRed(const GreenNode *green, const SyntaxNode *parent,
                                       std::uint32_t offset)
{
    // Iterative, because a long left-deep chain such as `a OR b OR c ...` makes a tree far
    // deeper than the parser's nesting limit.
    const auto make_node = [this](const GreenNode *g, const SyntaxNode *p, std::uint32_t at)
    {
        auto *node = arena_.Create<SyntaxNode>();
        node->green_ = g;
        node->parent_ = p;
        node->source_ = source_;
        node->offset_ = at;
        node->child_count_ = g->child_count;
        node->children_ = static_cast<SyntaxElement *>(
            arena_.Allocate(sizeof(SyntaxElement) * g->child_count, alignof(SyntaxElement)));
        return node;
    };
    struct Frame
    {
        SyntaxNode *node;
        std::uint32_t next_child;
        std::uint32_t child_offset;
    };
    SyntaxNode *root = make_node(green, parent, offset);
    std::vector<Frame> stack{{root, 0, offset}};
    while (!stack.empty())
    {
        Frame &frame = stack.back();
        if (frame.next_child == frame.node->child_count_)
        {
            stack.pop_back();
            continue;
        }
        const GreenElement &child = frame.node->green_->children[frame.next_child];
        auto *children = const_cast<SyntaxElement *>(frame.node->children_);
        const std::uint32_t at = frame.child_offset;
        SyntaxNode *owner = frame.node;
        const std::uint32_t index = frame.next_child++;
        frame.child_offset += child.Width();
        if (child.node != nullptr)
        {
            SyntaxNode *node = make_node(child.node, owner, at);
            children[index] = SyntaxElement{node, nullptr};
            stack.push_back({node, 0, at}); // invalidates `frame`
        }
        else
        {
            auto *token = arena_.Create<SyntaxToken>();
            token->green_ = child.token;
            token->parent_ = owner;
            token->offset_ = at;
            children[index] = SyntaxElement{nullptr, token};
        }
    }
    return root;
}

namespace
{

// Makes token text visible on one line, as in the lexer tests.
std::string Visible(std::string_view text, bool whitespace)
{
    std::string out;
    for (std::size_t i = 0; i < text.size();)
    {
        const auto byte = static_cast<unsigned char>(text[i]);
        if (byte >= 0x80)
        {
            const Utf8Char character = DecodeUtf8(text, i);
            if (!character.valid || character.code_point < 0xA0 ||
                IsNonAsciiSpace(character.code_point))
            {
                char buffer[16];
                if (character.valid)
                {
                    std::snprintf(buffer, sizeof buffer, "\\u{%04X}",
                                  static_cast<unsigned>(character.code_point));
                }
                else
                {
                    std::snprintf(buffer, sizeof buffer, "\\x%02X", static_cast<unsigned>(byte));
                }
                out += buffer;
            }
            else
            {
                out += text.substr(i, character.length);
            }
            i += character.length;
            continue;
        }
        switch (byte)
        {
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        case ' ':
            out += whitespace ? "·" : " ";
            break;
        default:
            if (byte < 0x20 || byte == 0x7F)
            {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\x%02X", static_cast<unsigned>(byte));
                out += buffer;
            }
            else
            {
                out += static_cast<char>(byte);
            }
        }
        ++i;
    }
    return out;
}

void Dump(const SyntaxNode *node, bool include_trivia, int depth, std::string &out)
{
    const std::string indent(static_cast<std::size_t>(depth) * 2, ' ');
    // A node holding just one (non-trivia) token goes on one line: `name users`.
    const SyntaxToken *only_token = nullptr;
    std::size_t shown = 0;
    for (const SyntaxElement &child : node->Children())
    {
        if (child.token != nullptr && ((IsTrivia(child.token->Kind()) && !include_trivia) ||
                                       child.token->Kind() == TokenKind::kEndOfInput))
        {
            continue;
        }
        ++shown;
        only_token = child.token;
    }
    out += indent;
    out += NodeKindName(node->Kind());
    if (shown == 1 && only_token != nullptr)
    {
        out += ' ';
        out += Visible(only_token->Text(), false);
        out += '\n';
        return;
    }
    out += '\n';
    for (const SyntaxElement &child : node->Children())
    {
        if (child.node != nullptr)
        {
            Dump(child.node, include_trivia, depth + 1, out);
            continue;
        }
        const TokenKind kind = child.token->Kind();
        if (IsTrivia(kind) && !include_trivia)
        {
            continue;
        }
        if (kind == TokenKind::kEndOfInput)
        {
            continue; // the empty end-of-input token says nothing
        }
        out += indent + "  ";
        if (IsTrivia(kind))
        {
            out += TokenKindName(kind);
            out += ' ';
        }
        out += Visible(child.token->Text(), kind == TokenKind::kWhitespace);
        out += '\n';
    }
}

} // namespace

std::string DumpTree(const SyntaxNode *node, bool include_trivia)
{
    std::string out;
    Dump(node, include_trivia, 0, out);
    return out;
}

} // namespace mapsql
