#pragma once

#include "common/arena.h"
#include "common/diagnostic.h"
#include "common/source_text.h"
#include "parser/token.h"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mapsql
{

// Every kind of syntax tree node; the list lives in node_kinds.def.
enum class NodeKind : std::uint16_t
{
#define MAPSQL_NODE(name, display) k##name,
#include "parser/node_kinds.def"
};

inline constexpr int kNodeKindCount = static_cast<int>(NodeKind::kExplainStmt) + 1;

// How dumps and debug output name a kind: "select-core", "binary-expr", ...
std::string_view NodeKindName(NodeKind kind) noexcept;
std::ostream &operator<<(std::ostream &out, NodeKind kind);

// ----- The green tree -----------------------------------------------------------------------
//
// Green nodes are immutable and know only their width, not their position, so identical pieces
// can be shared. They live in an arena owned by the SyntaxTree.

struct GreenNode;

struct GreenToken
{
    TokenKind kind;
    std::string_view text;
};

// A child of a green node: exactly one of the two pointers is set.
struct GreenElement
{
    const GreenNode *node = nullptr;
    const GreenToken *token = nullptr;

    std::uint32_t Width() const noexcept;
};

struct GreenNode
{
    NodeKind kind;
    std::uint32_t width; // the bytes of source text covered by the node
    std::uint32_t child_count;
    const GreenElement *children;

    std::span<const GreenElement> Children() const noexcept { return {children, child_count}; }
};

// Builds a green tree into an arena. Tokens are added in source order and nodes are opened and
// closed around them. A checkpoint remembers a position, so a node can be opened there later to
// wrap everything added since: that is how `a + b` becomes a binary expression after `a` has
// already been built. Identical tokens are created once and shared.
class GreenBuilder
{
public:
    explicit GreenBuilder(Arena &arena) noexcept : arena_(arena) {}

    void StartNode(NodeKind kind);
    // `text` must stay valid as long as the arena (the parser passes slices of an arena copy).
    void AddToken(TokenKind kind, std::string_view text);
    void FinishNode();

    struct Checkpoint
    {
        std::size_t position;
    };
    Checkpoint MakeCheckpoint() const noexcept { return {children_.size()}; }
    // Opens a node that will hold everything added since `checkpoint`.
    void StartNodeAt(Checkpoint checkpoint, NodeKind kind);

    // The finished tree. Every node must be closed, leaving exactly one root node.
    const GreenNode *Finish();

private:
    struct OpenNode
    {
        NodeKind kind;
        std::size_t first_child;
    };
    struct TokenKey
    {
        TokenKind kind;
        std::string_view text;
        bool operator==(const TokenKey &) const = default;
    };
    struct TokenKeyHash
    {
        std::size_t operator()(const TokenKey &key) const noexcept;
    };

    Arena &arena_;
    std::vector<GreenElement> children_; // the children of every open node, innermost last
    std::vector<OpenNode> open_;
    std::unordered_map<TokenKey, const GreenToken *, TokenKeyHash> tokens_;
};

// ----- The red tree -------------------------------------------------------------------------
//
// Red nodes wrap green ones with what depends on context: their absolute position and their
// parent. A SyntaxTree builds them once, in its arena.

class SyntaxNode;

class SyntaxToken
{
public:
    TokenKind Kind() const noexcept { return green_->kind; }
    std::string_view Text() const noexcept { return green_->text; }
    SourceSpan Span() const noexcept
    {
        return {offset_, static_cast<std::uint32_t>(green_->text.size())};
    }
    const SyntaxNode *Parent() const noexcept { return parent_; }

private:
    friend class SyntaxTree;
    const GreenToken *green_ = nullptr;
    const SyntaxNode *parent_ = nullptr;
    std::uint32_t offset_ = 0;
};

// A child of a red node: exactly one of the two pointers is set.
struct SyntaxElement
{
    const SyntaxNode *node = nullptr;
    const SyntaxToken *token = nullptr;

    SourceSpan Span() const noexcept;
};

class SyntaxNode
{
public:
    NodeKind Kind() const noexcept { return green_->kind; }
    SourceSpan Span() const noexcept { return {offset_, green_->width}; }
    // The node's exact source text, including any trivia between its tokens.
    std::string_view Text() const noexcept { return source_.substr(offset_, green_->width); }
    const SyntaxNode *Parent() const noexcept { return parent_; }
    std::span<const SyntaxElement> Children() const noexcept { return {children_, child_count_}; }

    // The first child node of `kind`, or null.
    const SyntaxNode *ChildOfKind(NodeKind kind) const noexcept;
    // Child nodes (not tokens): all of them, or those of one kind.
    std::vector<const SyntaxNode *> ChildNodes() const;
    std::vector<const SyntaxNode *> ChildrenOfKind(NodeKind kind) const;
    // The `n`-th child node (from 0), skipping tokens; null if there are fewer.
    const SyntaxNode *NthChildNode(std::size_t n) const noexcept;
    // The first child token of `kind`, or null.
    const SyntaxToken *TokenOfKind(TokenKind kind) const noexcept;
    // The first child token that isn't trivia, or null.
    const SyntaxToken *FirstChildToken() const noexcept;

private:
    friend class SyntaxTree;
    const GreenNode *green_ = nullptr;
    const SyntaxNode *parent_ = nullptr;
    std::string_view source_;
    std::uint32_t offset_ = 0;
    std::uint32_t child_count_ = 0;
    const SyntaxElement *children_ = nullptr;
};

// A parsed text: its lossless syntax tree (every byte of the source is in some token) and the
// problems found while lexing and parsing it. Move-only.
class SyntaxTree
{
public:
    SyntaxTree(SyntaxTree &&) noexcept = default;
    SyntaxTree &operator=(SyntaxTree &&) noexcept = default;

    // Wraps a finished green tree. `source` must be the arena's copy of the text the tokens point
    // into. The parser is the usual caller.
    static SyntaxTree Build(Arena arena, std::string_view source, const GreenNode *green_root,
                            std::vector<Diagnostic> diagnostics, bool ended_early);

    std::string_view Source() const noexcept { return source_; }
    const SyntaxNode *Root() const noexcept { return root_; }
    const std::vector<Diagnostic> &Diagnostics() const noexcept { return diagnostics_; }
    bool HasErrors() const noexcept { return !diagnostics_.empty(); }
    // True if the text stopped in the middle of something, such as an unclosed block or
    // parenthesis, so that more text could still complete it. The shell uses this to keep reading.
    bool EndedEarly() const noexcept { return ended_early_; }

private:
    SyntaxTree() = default;
    const SyntaxNode *BuildRed(const GreenNode *green, const SyntaxNode *parent,
                               std::uint32_t offset);

    Arena arena_;
    std::string_view source_;
    const SyntaxNode *root_ = nullptr;
    std::vector<Diagnostic> diagnostics_;
    bool ended_early_ = false;
};

// The tree as indented text, one node or token per line, as in the parser tests
// (tests/parser/README.md). Trivia is left out unless `include_trivia` is set.
std::string DumpTree(const SyntaxNode *node, bool include_trivia = false);

} // namespace mapsql
