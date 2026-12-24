#pragma once

// Typed views of the syntax tree. A view wraps one red node of a known kind and offers accessors
// for its parts, so code that consumes the tree (the binder, EXPLAIN, tools) needn't know the
// exact child layout. Views are cheap to copy and stay valid as long as their SyntaxTree.
//
// After a syntax error a part may be missing: accessors then return std::nullopt (or an empty
// vector) instead of a view. Each view has a static classof(), so isa<ast::BinaryExpr>(node)
// works with the LLVM-style helpers in common/casting.h, and Cast() returns the view if the node
// has the right kind.
//
// The set of views covers expressions and the statement shapes Part 4 starts with; more are added
// as the binder needs them.

#include "parser/syntax_tree.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql::ast
{

class Node
{
public:
    explicit Node(const SyntaxNode *syntax) noexcept : syntax_(syntax) {}
    const SyntaxNode *Syntax() const noexcept { return syntax_; }
    NodeKind Kind() const noexcept { return syntax_->Kind(); }
    SourceSpan Span() const noexcept { return syntax_->Span(); }
    std::string_view Text() const noexcept { return syntax_->Text(); }

protected:
    const SyntaxNode *syntax_;
};

#define MAPSQL_AST_VIEW(Type)                                                                      \
    explicit Type(const SyntaxNode *syntax) noexcept : Node(syntax) {}                             \
    static bool classof(const SyntaxNode *node) noexcept                                           \
    {                                                                                              \
        return node->Kind() == NodeKind::k##Type;                                                  \
    }                                                                                              \
    static std::optional<Type> Cast(const SyntaxNode *node) noexcept                               \
    {                                                                                              \
        if (node != nullptr && classof(node))                                                      \
        {                                                                                          \
            return Type(node);                                                                     \
        }                                                                                          \
        return std::nullopt;                                                                       \
    }

// ----- Names --------------------------------------------------------------------------------

class Name : public Node
{
public:
    MAPSQL_AST_VIEW(Name)
    // The name it stands for: folded to lowercase if unquoted, unquoted if quoted.
    std::string Value() const;
    bool IsQuoted() const noexcept;
};

class NameChain : public Node
{
public:
    MAPSQL_AST_VIEW(NameChain)
    std::vector<Name> Parts() const;
};

class TypeName : public Node
{
public:
    MAPSQL_AST_VIEW(TypeName)
    std::optional<Name> BaseName() const;
    // The integers in parentheses, as written: DECIMAL(10, 2) -> {"10", "2"}.
    std::vector<std::string_view> Arguments() const;
};

// ----- Expressions --------------------------------------------------------------------------

class Query;

// Any expression node.
class Expr : public Node
{
public:
    explicit Expr(const SyntaxNode *syntax) noexcept : Node(syntax) {}
    static bool classof(const SyntaxNode *node) noexcept;
    static std::optional<Expr> Cast(const SyntaxNode *node) noexcept;
};

class Literal : public Node
{
public:
    MAPSQL_AST_VIEW(Literal)
    const SyntaxToken *Token() const noexcept;
};

class ParameterExpr : public Node
{
public:
    MAPSQL_AST_VIEW(ParameterExpr)
    const SyntaxToken *Token() const noexcept;
};

class NameRef : public Node
{
public:
    MAPSQL_AST_VIEW(NameRef)
    std::vector<Name> Parts() const;
};

class ParenExpr : public Node
{
public:
    MAPSQL_AST_VIEW(ParenExpr)
    std::optional<Expr> Inner() const;
};

class PrefixExpr : public Node
{
public:
    MAPSQL_AST_VIEW(PrefixExpr)
    const SyntaxToken *Operator() const noexcept;
    std::optional<Expr> Operand() const;
};

class BinaryExpr : public Node
{
public:
    MAPSQL_AST_VIEW(BinaryExpr)
    std::optional<Expr> Lhs() const;
    const SyntaxToken *Operator() const noexcept;
    std::optional<Expr> Rhs() const;
};

class CastExpr : public Node
{
public:
    MAPSQL_AST_VIEW(CastExpr)
    std::optional<Expr> Operand() const;
    std::optional<ast::TypeName> Type() const;
    bool IsShorthand() const noexcept; // x::T rather than CAST(x AS T)
};

class CallExpr : public Node
{
public:
    MAPSQL_AST_VIEW(CallExpr)
    std::vector<Name> NameParts() const;
    bool IsStar() const noexcept;     // COUNT(*)
    bool IsDistinct() const noexcept; // COUNT(DISTINCT x)
    std::vector<Expr> Arguments() const;
};

class WhenClause : public Node
{
public:
    MAPSQL_AST_VIEW(WhenClause)
    std::optional<Expr> Condition() const;
    std::optional<Expr> Result() const;
};

class CaseExpr : public Node
{
public:
    MAPSQL_AST_VIEW(CaseExpr)
    std::optional<Expr> Operand() const; // only in the simple form: CASE x WHEN ...
    std::vector<WhenClause> Whens() const;
    std::optional<Expr> Else() const;
};

class BetweenExpr : public Node
{
public:
    MAPSQL_AST_VIEW(BetweenExpr)
    std::optional<Expr> Operand() const;
    bool IsNegated() const noexcept;
    std::optional<Expr> Low() const;
    std::optional<Expr> High() const;
};

class InExpr : public Node
{
public:
    MAPSQL_AST_VIEW(InExpr)
    std::optional<Expr> Operand() const;
    bool IsNegated() const noexcept;
    std::vector<Expr> List() const;        // for IN (a, b, c)
    std::optional<Query> Subquery() const; // for IN (SELECT ...)
};

class LikeExpr : public Node
{
public:
    MAPSQL_AST_VIEW(LikeExpr)
    std::optional<Expr> Operand() const;
    bool IsNegated() const noexcept;
    std::optional<Expr> Pattern() const;
    std::optional<Expr> Escape() const;
};

class IsExpr : public Node
{
public:
    MAPSQL_AST_VIEW(IsExpr)
    enum class Test
    {
        kNull,
        kTrue,
        kFalse,
        kDistinctFrom,
        kMissing, // after a syntax error
    };
    std::optional<Expr> Operand() const;
    bool IsNegated() const noexcept;
    Test GetTest() const noexcept;
    std::optional<Expr> Other() const; // the right side of IS [NOT] DISTINCT FROM
};

class ExistsExpr : public Node
{
public:
    MAPSQL_AST_VIEW(ExistsExpr)
    std::optional<ast::Query> Query() const;
};

class SubqueryExpr : public Node
{
public:
    MAPSQL_AST_VIEW(SubqueryExpr)
    std::optional<ast::Query> Query() const;
};

// ----- Queries ------------------------------------------------------------------------------

class SelectItem : public Node
{
public:
    MAPSQL_AST_VIEW(SelectItem)
    bool IsWildcard() const noexcept;          // * or t.*
    std::optional<Name> WildcardTable() const; // the t of t.*
    std::optional<ast::Expr> Expr() const;
    std::optional<Name> Alias() const;
};

class SelectCore : public Node
{
public:
    MAPSQL_AST_VIEW(SelectCore)
    bool IsDistinct() const noexcept;
    std::vector<SelectItem> Items() const;
    // The FROM clause's items: table-ref, subquery-ref, join or paren-join nodes.
    std::vector<const SyntaxNode *> From() const;
    std::optional<Expr> Where() const;
    std::vector<Expr> GroupBy() const;
    std::optional<Expr> Having() const;
};

class OrderItem : public Node
{
public:
    MAPSQL_AST_VIEW(OrderItem)
    std::optional<ast::Expr> Expr() const;
    bool IsDescending() const noexcept;
    // std::nullopt when not written; true for NULLS FIRST.
    std::optional<bool> NullsFirst() const noexcept;
};

class Query : public Node
{
public:
    MAPSQL_AST_VIEW(Query)
    // The body: a select-core, values-core, set-operation or paren-query node.
    const SyntaxNode *Body() const noexcept;
    std::vector<OrderItem> OrderBy() const;
    std::optional<Expr> Limit() const;
    std::optional<Expr> Offset() const;
    bool HasWith() const noexcept;
};

// ----- Statements ---------------------------------------------------------------------------

// Any statement node.
bool IsStatement(NodeKind kind) noexcept;

class Script : public Node
{
public:
    MAPSQL_AST_VIEW(Script)
    std::vector<const SyntaxNode *> Statements() const;
};

class ColumnDef : public Node
{
public:
    MAPSQL_AST_VIEW(ColumnDef)
    std::optional<ast::Name> Name() const;
    std::optional<ast::TypeName> Type() const;
    // The constraint nodes: not-null-constraint, default-constraint, ...
    std::vector<const SyntaxNode *> Constraints() const;
};

class LayoutClause : public Node
{
public:
    MAPSQL_AST_VIEW(LayoutClause)
    // WITH LAYOUT '...': the string's value (inline JSON or a file path).
    std::optional<std::string> LayoutText() const;
    // USING ROW|COLUMN|PAX: the layout's name.
    std::optional<ast::Name> BuiltIn() const;
};

class CreateTableStmt : public Node
{
public:
    MAPSQL_AST_VIEW(CreateTableStmt)
    bool IfNotExists() const noexcept;
    std::optional<NameChain> Table() const;
    std::vector<ColumnDef> Columns() const;
    // Table-level constraints: primary-key-constraint, unique-constraint, ...
    std::vector<const SyntaxNode *> Constraints() const;
    std::optional<ast::LayoutClause> Layout() const;
};

class InsertStmt : public Node
{
public:
    MAPSQL_AST_VIEW(InsertStmt)
    std::optional<NameChain> Table() const;
    std::vector<Name> Columns() const;
    std::optional<ast::Query> Query() const; // absent for DEFAULT VALUES
    bool IsDefaultValues() const noexcept;
};

class Assignment : public Node
{
public:
    MAPSQL_AST_VIEW(Assignment)
    std::optional<Name> Column() const;
    std::optional<Expr> Value() const;
};

class UpdateStmt : public Node
{
public:
    MAPSQL_AST_VIEW(UpdateStmt)
    std::optional<NameChain> Table() const;
    std::vector<Assignment> Assignments() const;
    std::optional<Expr> Where() const;
};

class DeleteStmt : public Node
{
public:
    MAPSQL_AST_VIEW(DeleteStmt)
    std::optional<NameChain> Table() const;
    std::optional<Expr> Where() const;
};

class SetLayout : public Node
{
public:
    MAPSQL_AST_VIEW(SetLayout)
    // SET LAYOUT '...': the string's value (inline JSON or a file path).
    std::optional<std::string> LayoutText() const;
    // SET LAYOUT USING ROW|COLUMN|PAX: the layout's name.
    std::optional<ast::Name> BuiltIn() const;
};

class DropTableStmt : public Node
{
public:
    MAPSQL_AST_VIEW(DropTableStmt)
    bool IfExists() const noexcept;
    std::vector<NameChain> Tables() const;
};

class AlterTableStmt : public Node
{
public:
    MAPSQL_AST_VIEW(AlterTableStmt)
    std::optional<NameChain> Table() const;
    // The action's node (add-column, set-layout, ...), or nullptr after a syntax error.
    const SyntaxNode *Action() const;
};

class ShowStmt : public Node
{
public:
    MAPSQL_AST_VIEW(ShowStmt)
    enum class What : std::uint8_t
    {
        kTables,
        kColumns,
        kLayout,
    };
    // What is shown, from the word after SHOW; nullopt after a syntax error.
    std::optional<What> GetWhat() const;
    // The table of SHOW COLUMNS FROM t and SHOW LAYOUT t.
    std::optional<NameChain> Table() const;
};

#undef MAPSQL_AST_VIEW

// Renders an expression with every operation in parentheses, so its grouping is plain:
// `a + b * c` becomes `(a + (b * c))`. A part missing after a syntax error shows as `<missing>`.
std::string Parenthesize(const SyntaxNode *expr);

} // namespace mapsql::ast
