#include "parser/ast.h"

#include <algorithm>

namespace mapsql::ast
{
namespace
{

// The expression children of a node, in order.
std::vector<Expr> ExprChildren(const SyntaxNode *node)
{
    std::vector<Expr> exprs;
    for (const SyntaxElement &child : node->Children())
    {
        if (child.node != nullptr && Expr::classof(child.node))
        {
            exprs.emplace_back(child.node);
        }
    }
    return exprs;
}

std::optional<Expr> NthExpr(const SyntaxNode *node, std::size_t n)
{
    std::vector<Expr> exprs = ExprChildren(node);
    if (n < exprs.size())
    {
        return exprs[n];
    }
    return std::nullopt;
}

// The expression that follows the token of `kind` among the children, if any.
std::optional<Expr> ExprAfterToken(const SyntaxNode *node, TokenKind kind)
{
    bool seen = false;
    for (const SyntaxElement &child : node->Children())
    {
        if (child.token != nullptr && child.token->Kind() == kind)
        {
            seen = true;
        }
        else if (seen && child.node != nullptr && Expr::classof(child.node))
        {
            return Expr(child.node);
        }
    }
    return std::nullopt;
}

template <typename View>
std::vector<View> ViewsOfKind(const SyntaxNode *node, NodeKind kind)
{
    std::vector<View> views;
    for (const SyntaxNode *child : node->ChildrenOfKind(kind))
    {
        views.emplace_back(child);
    }
    return views;
}

template <typename View>
std::optional<View> ViewOfKind(const SyntaxNode *node, NodeKind kind)
{
    if (const SyntaxNode *child = node->ChildOfKind(kind))
    {
        return View(child);
    }
    return std::nullopt;
}

std::optional<Expr> ClauseExpr(const SyntaxNode *node, NodeKind clause)
{
    if (const SyntaxNode *found = node->ChildOfKind(clause))
    {
        return NthExpr(found, 0);
    }
    return std::nullopt;
}

bool HasToken(const SyntaxNode *node, TokenKind kind)
{
    return node->TokenOfKind(kind) != nullptr;
}

} // namespace

// ----- Names --------------------------------------------------------------------------------

std::string Name::Value() const
{
    const SyntaxToken *token = syntax_->FirstChildToken();
    if (token == nullptr)
    {
        return {};
    }
    return token->Kind() == TokenKind::kQuotedName ? UnquoteName(token->Text())
                                                   : FoldName(token->Text());
}

bool Name::IsQuoted() const noexcept
{
    const SyntaxToken *token = syntax_->FirstChildToken();
    return token != nullptr && token->Kind() == TokenKind::kQuotedName;
}

std::vector<Name> NameChain::Parts() const
{
    return ViewsOfKind<Name>(syntax_, NodeKind::kName);
}

std::optional<Name> TypeName::BaseName() const
{
    return ViewOfKind<Name>(syntax_, NodeKind::kName);
}

std::vector<std::string_view> TypeName::Arguments() const
{
    std::vector<std::string_view> arguments;
    for (const SyntaxElement &child : syntax_->Children())
    {
        if (child.token != nullptr && child.token->Kind() == TokenKind::kInteger)
        {
            arguments.push_back(child.token->Text());
        }
    }
    return arguments;
}

// ----- Expressions --------------------------------------------------------------------------

bool Expr::classof(const SyntaxNode *node) noexcept
{
    switch (node->Kind())
    {
    case NodeKind::kLiteral:
    case NodeKind::kParameterExpr:
    case NodeKind::kNameRef:
    case NodeKind::kParenExpr:
    case NodeKind::kPrefixExpr:
    case NodeKind::kBinaryExpr:
    case NodeKind::kCastExpr:
    case NodeKind::kCallExpr:
    case NodeKind::kCaseExpr:
    case NodeKind::kBetweenExpr:
    case NodeKind::kInExpr:
    case NodeKind::kLikeExpr:
    case NodeKind::kIsExpr:
    case NodeKind::kExistsExpr:
    case NodeKind::kSubqueryExpr:
        return true;
    default:
        return false;
    }
}

std::optional<Expr> Expr::Cast(const SyntaxNode *node) noexcept
{
    if (node != nullptr && classof(node))
    {
        return Expr(node);
    }
    return std::nullopt;
}

const SyntaxToken *Literal::Token() const noexcept
{
    return syntax_->FirstChildToken();
}

const SyntaxToken *ParameterExpr::Token() const noexcept
{
    return syntax_->FirstChildToken();
}

std::vector<Name> NameRef::Parts() const
{
    return ViewsOfKind<Name>(syntax_, NodeKind::kName);
}

std::optional<Expr> ParenExpr::Inner() const
{
    return NthExpr(syntax_, 0);
}

const SyntaxToken *PrefixExpr::Operator() const noexcept
{
    return syntax_->FirstChildToken();
}

std::optional<Expr> PrefixExpr::Operand() const
{
    return NthExpr(syntax_, 0);
}

std::optional<Expr> BinaryExpr::Lhs() const
{
    // The left side is the first child; if it's missing, the operator comes first.
    const SyntaxNode *first = syntax_->NthChildNode(0);
    const SyntaxToken *op = Operator();
    if (first == nullptr || op == nullptr || first->Span().offset > op->Span().offset)
    {
        return std::nullopt;
    }
    return Expr::Cast(first);
}

const SyntaxToken *BinaryExpr::Operator() const noexcept
{
    return syntax_->FirstChildToken();
}

std::optional<Expr> BinaryExpr::Rhs() const
{
    const SyntaxToken *op = Operator();
    return op != nullptr ? ExprAfterToken(syntax_, op->Kind()) : std::nullopt;
}

std::optional<Expr> CastExpr::Operand() const
{
    return NthExpr(syntax_, 0);
}

std::optional<ast::TypeName> CastExpr::Type() const
{
    return ViewOfKind<ast::TypeName>(syntax_, NodeKind::kTypeName);
}

bool CastExpr::IsShorthand() const noexcept
{
    return HasToken(syntax_, TokenKind::kColonColon);
}

std::vector<Name> CallExpr::NameParts() const
{
    return ViewsOfKind<Name>(syntax_, NodeKind::kName);
}

bool CallExpr::IsStar() const noexcept
{
    const SyntaxNode *args = syntax_->ChildOfKind(NodeKind::kArgList);
    return args != nullptr && HasToken(args, TokenKind::kStar);
}

bool CallExpr::IsDistinct() const noexcept
{
    const SyntaxNode *args = syntax_->ChildOfKind(NodeKind::kArgList);
    return args != nullptr && HasToken(args, TokenKind::kKwDistinct);
}

std::vector<Expr> CallExpr::Arguments() const
{
    const SyntaxNode *args = syntax_->ChildOfKind(NodeKind::kArgList);
    return args != nullptr ? ExprChildren(args) : std::vector<Expr>{};
}

std::optional<Expr> WhenClause::Condition() const
{
    return NthExpr(syntax_, 0);
}

std::optional<Expr> WhenClause::Result() const
{
    return ExprAfterToken(syntax_, TokenKind::kKwThen);
}

std::optional<Expr> CaseExpr::Operand() const
{
    return NthExpr(syntax_, 0);
}

std::vector<WhenClause> CaseExpr::Whens() const
{
    return ViewsOfKind<WhenClause>(syntax_, NodeKind::kWhenClause);
}

std::optional<Expr> CaseExpr::Else() const
{
    return ClauseExpr(syntax_, NodeKind::kCaseElse);
}

std::optional<Expr> BetweenExpr::Operand() const
{
    return NthExpr(syntax_, 0);
}

bool BetweenExpr::IsNegated() const noexcept
{
    return HasToken(syntax_, TokenKind::kKwNot);
}

std::optional<Expr> BetweenExpr::Low() const
{
    return ExprAfterToken(syntax_, TokenKind::kKwBetween);
}

std::optional<Expr> BetweenExpr::High() const
{
    return ExprAfterToken(syntax_, TokenKind::kKwAnd);
}

std::optional<Expr> InExpr::Operand() const
{
    return NthExpr(syntax_, 0);
}

bool InExpr::IsNegated() const noexcept
{
    return HasToken(syntax_, TokenKind::kKwNot);
}

std::vector<Expr> InExpr::List() const
{
    const SyntaxNode *list = syntax_->ChildOfKind(NodeKind::kInList);
    return list != nullptr ? ExprChildren(list) : std::vector<Expr>{};
}

std::optional<Query> InExpr::Subquery() const
{
    // The subquery after IN: the operand before it may be a subquery too, as in
    // (SELECT 1) IN (2, 3).
    bool after_in = false;
    for (const SyntaxElement &child : syntax_->Children())
    {
        if (child.token != nullptr && child.token->Kind() == TokenKind::kKwIn)
        {
            after_in = true;
        }
        else if (after_in && child.node != nullptr && child.node->Kind() == NodeKind::kSubqueryExpr)
        {
            return ViewOfKind<Query>(child.node, NodeKind::kQuery);
        }
    }
    return std::nullopt;
}

std::optional<Expr> LikeExpr::Operand() const
{
    return NthExpr(syntax_, 0);
}

bool LikeExpr::IsNegated() const noexcept
{
    return HasToken(syntax_, TokenKind::kKwNot);
}

std::optional<Expr> LikeExpr::Pattern() const
{
    return ExprAfterToken(syntax_, TokenKind::kKwLike);
}

std::optional<Expr> LikeExpr::Escape() const
{
    // ESCAPE is a contextual keyword, so it is a name token: the escape is the third expression.
    return NthExpr(syntax_, 2);
}

std::optional<Expr> IsExpr::Operand() const
{
    return NthExpr(syntax_, 0);
}

bool IsExpr::IsNegated() const noexcept
{
    return HasToken(syntax_, TokenKind::kKwNot);
}

IsExpr::Test IsExpr::GetTest() const noexcept
{
    if (HasToken(syntax_, TokenKind::kKwNull))
    {
        return Test::kNull;
    }
    if (HasToken(syntax_, TokenKind::kKwTrue))
    {
        return Test::kTrue;
    }
    if (HasToken(syntax_, TokenKind::kKwFalse))
    {
        return Test::kFalse;
    }
    if (HasToken(syntax_, TokenKind::kKwDistinct))
    {
        return Test::kDistinctFrom;
    }
    return Test::kMissing;
}

std::optional<Expr> IsExpr::Other() const
{
    return ExprAfterToken(syntax_, TokenKind::kKwFrom);
}

std::optional<ast::Query> ExistsExpr::Query() const
{
    return ViewOfKind<ast::Query>(syntax_, NodeKind::kQuery);
}

std::optional<ast::Query> SubqueryExpr::Query() const
{
    return ViewOfKind<ast::Query>(syntax_, NodeKind::kQuery);
}

// ----- Queries ------------------------------------------------------------------------------

bool SelectItem::IsWildcard() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kWildcard) != nullptr;
}

std::optional<Name> SelectItem::WildcardTable() const
{
    const SyntaxNode *wildcard = syntax_->ChildOfKind(NodeKind::kWildcard);
    return wildcard != nullptr ? ViewOfKind<Name>(wildcard, NodeKind::kName) : std::nullopt;
}

std::optional<ast::Expr> SelectItem::Expr() const
{
    return NthExpr(syntax_, 0);
}

std::optional<Name> SelectItem::Alias() const
{
    const SyntaxNode *alias = syntax_->ChildOfKind(NodeKind::kAlias);
    return alias != nullptr ? ViewOfKind<Name>(alias, NodeKind::kName) : std::nullopt;
}

bool SelectCore::IsDistinct() const noexcept
{
    return HasToken(syntax_, TokenKind::kKwDistinct);
}

std::vector<SelectItem> SelectCore::Items() const
{
    return ViewsOfKind<SelectItem>(syntax_, NodeKind::kSelectItem);
}

std::vector<const SyntaxNode *> SelectCore::From() const
{
    const SyntaxNode *from = syntax_->ChildOfKind(NodeKind::kFromClause);
    return from != nullptr ? from->ChildNodes() : std::vector<const SyntaxNode *>{};
}

std::optional<Expr> SelectCore::Where() const
{
    return ClauseExpr(syntax_, NodeKind::kWhereClause);
}

std::vector<Expr> SelectCore::GroupBy() const
{
    const SyntaxNode *group = syntax_->ChildOfKind(NodeKind::kGroupByClause);
    return group != nullptr ? ExprChildren(group) : std::vector<Expr>{};
}

std::optional<Expr> SelectCore::Having() const
{
    return ClauseExpr(syntax_, NodeKind::kHavingClause);
}

std::optional<ast::Expr> OrderItem::Expr() const
{
    return NthExpr(syntax_, 0);
}

bool OrderItem::IsDescending() const noexcept
{
    return HasToken(syntax_, TokenKind::kKwDesc);
}

std::optional<bool> OrderItem::NullsFirst() const noexcept
{
    bool after_nulls = false;
    for (const SyntaxElement &child : syntax_->Children())
    {
        if (child.token == nullptr || child.token->Kind() != TokenKind::kName)
        {
            continue;
        }
        const std::string word = FoldName(child.token->Text());
        if (word == "nulls")
        {
            after_nulls = true;
        }
        else if (after_nulls && (word == "first" || word == "last"))
        {
            return word == "first";
        }
    }
    return std::nullopt;
}

bool IsFromItem(NodeKind kind) noexcept
{
    switch (kind)
    {
    case NodeKind::kTableRef:
    case NodeKind::kSubqueryRef:
    case NodeKind::kJoin:
    case NodeKind::kParenJoin:
        return true;
    default:
        return false;
    }
}

std::optional<NameChain> TableRef::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

std::optional<Name> TableRef::Alias() const
{
    const SyntaxNode *alias = syntax_->ChildOfKind(NodeKind::kAlias);
    return alias != nullptr ? ViewOfKind<Name>(alias, NodeKind::kName) : std::nullopt;
}

std::optional<ast::Query> SubqueryRef::Query() const
{
    return ViewOfKind<ast::Query>(syntax_, NodeKind::kQuery);
}

std::optional<Name> SubqueryRef::Alias() const
{
    const SyntaxNode *alias = syntax_->ChildOfKind(NodeKind::kAlias);
    return alias != nullptr ? ViewOfKind<Name>(alias, NodeKind::kName) : std::nullopt;
}

const SyntaxNode *ParenJoin::Inner() const noexcept
{
    for (const SyntaxElement &child : syntax_->Children())
    {
        if (child.node != nullptr && IsFromItem(child.node->Kind()))
        {
            return child.node;
        }
    }
    return nullptr;
}

Join::Type Join::GetType() const noexcept
{
    if (HasToken(syntax_, TokenKind::kKwCross))
    {
        return Type::kCross;
    }
    if (HasToken(syntax_, TokenKind::kKwLeft))
    {
        return Type::kLeft;
    }
    if (HasToken(syntax_, TokenKind::kKwRight))
    {
        return Type::kRight;
    }
    if (HasToken(syntax_, TokenKind::kKwFull))
    {
        return Type::kFull;
    }
    return Type::kInner;
}

const SyntaxNode *Join::Left() const noexcept
{
    const SyntaxNode *left = syntax_->NthChildNode(0);
    return left != nullptr && IsFromItem(left->Kind()) ? left : nullptr;
}

const SyntaxNode *Join::Right() const noexcept
{
    const SyntaxNode *right = syntax_->NthChildNode(1);
    return right != nullptr && IsFromItem(right->Kind()) ? right : nullptr;
}

std::optional<Expr> Join::On() const
{
    return ClauseExpr(syntax_, NodeKind::kOnClause);
}

bool Join::HasUsing() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kUsingClause) != nullptr;
}

std::vector<Name> Join::Using() const
{
    const SyntaxNode *clause = syntax_->ChildOfKind(NodeKind::kUsingClause);
    const SyntaxNode *list =
        clause != nullptr ? clause->ChildOfKind(NodeKind::kColumnList) : nullptr;
    return list != nullptr ? ViewsOfKind<Name>(list, NodeKind::kName) : std::vector<Name>{};
}

std::vector<Expr> Row::Values() const
{
    return ExprChildren(syntax_);
}

std::vector<Row> ValuesCore::Rows() const
{
    return ViewsOfKind<Row>(syntax_, NodeKind::kRow);
}

std::optional<ast::Query> ParenQuery::Inner() const
{
    return ViewOfKind<ast::Query>(syntax_, NodeKind::kQuery);
}

SetOperation::Op SetOperation::GetOp() const noexcept
{
    if (HasToken(syntax_, TokenKind::kKwIntersect))
    {
        return Op::kIntersect;
    }
    if (HasToken(syntax_, TokenKind::kKwExcept))
    {
        return Op::kExcept;
    }
    return Op::kUnion;
}

bool SetOperation::IsAll() const noexcept
{
    return HasToken(syntax_, TokenKind::kKwAll);
}

const SyntaxNode *SetOperation::Left() const noexcept
{
    return syntax_->NthChildNode(0);
}

const SyntaxNode *SetOperation::Right() const noexcept
{
    return syntax_->NthChildNode(1);
}

std::optional<ast::Name> Cte::Name() const
{
    return ViewOfKind<ast::Name>(syntax_, NodeKind::kName);
}

std::vector<ast::Name> Cte::Columns() const
{
    const SyntaxNode *list = syntax_->ChildOfKind(NodeKind::kColumnList);
    return list != nullptr ? ViewsOfKind<ast::Name>(list, NodeKind::kName)
                           : std::vector<ast::Name>{};
}

std::optional<ast::Query> Cte::Query() const
{
    return ViewOfKind<ast::Query>(syntax_, NodeKind::kQuery);
}

bool WithClause::IsRecursive() const noexcept
{
    for (const SyntaxElement &child : syntax_->Children())
    {
        if (child.token != nullptr && child.token->Kind() == TokenKind::kName &&
            FoldName(child.token->Text()) == "recursive")
        {
            return true;
        }
    }
    return false;
}

std::vector<Cte> WithClause::Ctes() const
{
    return ViewsOfKind<Cte>(syntax_, NodeKind::kCte);
}

std::optional<WithClause> Query::With() const
{
    return ViewOfKind<WithClause>(syntax_, NodeKind::kWithClause);
}

const SyntaxNode *Query::Body() const noexcept
{
    for (const SyntaxElement &child : syntax_->Children())
    {
        if (child.node == nullptr)
        {
            continue;
        }
        switch (child.node->Kind())
        {
        case NodeKind::kSelectCore:
        case NodeKind::kValuesCore:
        case NodeKind::kSetOperation:
        case NodeKind::kParenQuery:
            return child.node;
        default:
            break;
        }
    }
    return nullptr;
}

std::vector<OrderItem> Query::OrderBy() const
{
    const SyntaxNode *order = syntax_->ChildOfKind(NodeKind::kOrderByClause);
    return order != nullptr ? ViewsOfKind<OrderItem>(order, NodeKind::kOrderItem)
                            : std::vector<OrderItem>{};
}

std::optional<Expr> Query::Limit() const
{
    return ClauseExpr(syntax_, NodeKind::kLimitClause);
}

std::optional<Expr> Query::Offset() const
{
    return ClauseExpr(syntax_, NodeKind::kOffsetClause);
}

bool Query::HasWith() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kWithClause) != nullptr;
}

// ----- Statements ---------------------------------------------------------------------------

bool IsStatement(NodeKind kind) noexcept
{
    switch (kind)
    {
    case NodeKind::kQueryStmt:
    case NodeKind::kInsertStmt:
    case NodeKind::kUpdateStmt:
    case NodeKind::kDeleteStmt:
    case NodeKind::kTruncateStmt:
    case NodeKind::kVacuumStmt:
    case NodeKind::kCreateTableStmt:
    case NodeKind::kDropTableStmt:
    case NodeKind::kAlterTableStmt:
    case NodeKind::kCreateIndexStmt:
    case NodeKind::kDropIndexStmt:
    case NodeKind::kCreateViewStmt:
    case NodeKind::kDropViewStmt:
    case NodeKind::kBeginStmt:
    case NodeKind::kCommitStmt:
    case NodeKind::kRollbackStmt:
    case NodeKind::kSavepointStmt:
    case NodeKind::kReleaseStmt:
    case NodeKind::kCreateUserStmt:
    case NodeKind::kAlterUserStmt:
    case NodeKind::kDropUserStmt:
    case NodeKind::kCreateRoleStmt:
    case NodeKind::kDropRoleStmt:
    case NodeKind::kGrantStmt:
    case NodeKind::kRevokeStmt:
    case NodeKind::kLetStmt:
    case NodeKind::kSetVariableStmt:
    case NodeKind::kIfStmt:
    case NodeKind::kWhileStmt:
    case NodeKind::kForStmt:
    case NodeKind::kBreakStmt:
    case NodeKind::kContinueStmt:
    case NodeKind::kReturnStmt:
    case NodeKind::kRaiseStmt:
    case NodeKind::kTryStmt:
    case NodeKind::kCallStmt:
    case NodeKind::kCreateFunctionStmt:
    case NodeKind::kCreateProcedureStmt:
    case NodeKind::kDropRoutineStmt:
    case NodeKind::kShowStmt:
    case NodeKind::kExplainStmt:
        return true;
    default:
        return false;
    }
}

std::vector<const SyntaxNode *> Script::Statements() const
{
    std::vector<const SyntaxNode *> statements;
    for (const SyntaxNode *child : syntax_->ChildNodes())
    {
        if (IsStatement(child->Kind()))
        {
            statements.push_back(child);
        }
    }
    return statements;
}

std::optional<ast::Name> ColumnDef::Name() const
{
    return ViewOfKind<ast::Name>(syntax_, NodeKind::kName);
}

std::optional<ast::TypeName> ColumnDef::Type() const
{
    return ViewOfKind<ast::TypeName>(syntax_, NodeKind::kTypeName);
}

std::vector<const SyntaxNode *> ColumnDef::Constraints() const
{
    std::vector<const SyntaxNode *> constraints;
    for (const SyntaxNode *child : syntax_->ChildNodes())
    {
        if (child->Kind() != NodeKind::kName && child->Kind() != NodeKind::kTypeName)
        {
            constraints.push_back(child);
        }
    }
    return constraints;
}

std::optional<std::string> LayoutClause::LayoutText() const
{
    const SyntaxToken *text = syntax_->TokenOfKind(TokenKind::kString);
    if (text == nullptr)
    {
        return std::nullopt;
    }
    return UnquoteString(text->Text());
}

std::optional<ast::Name> LayoutClause::BuiltIn() const
{
    return ViewOfKind<ast::Name>(syntax_, NodeKind::kName);
}

std::optional<std::string> SetLayout::LayoutText() const
{
    const SyntaxToken *text = syntax_->TokenOfKind(TokenKind::kString);
    if (text == nullptr)
    {
        return std::nullopt;
    }
    return UnquoteString(text->Text());
}

std::optional<ast::Name> SetLayout::BuiltIn() const
{
    return ViewOfKind<ast::Name>(syntax_, NodeKind::kName);
}

bool DropTableStmt::IfExists() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kIfExists) != nullptr;
}

std::vector<NameChain> DropTableStmt::Tables() const
{
    return ViewsOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

std::optional<NameChain> AlterTableStmt::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

const SyntaxNode *AlterTableStmt::Action() const
{
    for (const SyntaxNode *child : syntax_->ChildNodes())
    {
        if (child->Kind() != NodeKind::kNameChain)
        {
            return child;
        }
    }
    return nullptr;
}

std::optional<ShowStmt::What> ShowStmt::GetWhat() const
{
    int seen = 0;
    for (const SyntaxElement &child : syntax_->Children())
    {
        if (child.token == nullptr || IsTrivia(child.token->Kind()) || ++seen < 2)
        {
            continue;
        }
        std::string word(child.token->Text());
        for (char &c : word)
        {
            c = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        }
        if (word == "TABLES")
        {
            return What::kTables;
        }
        if (word == "COLUMNS")
        {
            return What::kColumns;
        }
        if (word == "LAYOUT")
        {
            return What::kLayout;
        }
        if (word == "INDEXES")
        {
            return What::kIndexes;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<NameChain> ShowStmt::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

bool CreateTableStmt::IfNotExists() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kIfNotExists) != nullptr;
}

std::optional<NameChain> CreateTableStmt::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

std::vector<ColumnDef> CreateTableStmt::Columns() const
{
    return ViewsOfKind<ColumnDef>(syntax_, NodeKind::kColumnDef);
}

std::vector<const SyntaxNode *> CreateTableStmt::Constraints() const
{
    std::vector<const SyntaxNode *> constraints;
    for (const SyntaxNode *child : syntax_->ChildNodes())
    {
        switch (child->Kind())
        {
        case NodeKind::kPrimaryKeyConstraint:
        case NodeKind::kUniqueConstraint:
        case NodeKind::kCheckConstraint:
        case NodeKind::kForeignKeyConstraint:
            constraints.push_back(child);
            break;
        default:
            break;
        }
    }
    return constraints;
}

std::optional<ast::LayoutClause> CreateTableStmt::Layout() const
{
    return ViewOfKind<ast::LayoutClause>(syntax_, NodeKind::kLayoutClause);
}

std::optional<NameChain> InsertStmt::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

std::vector<Name> InsertStmt::Columns() const
{
    const SyntaxNode *columns = syntax_->ChildOfKind(NodeKind::kColumnList);
    return columns != nullptr ? ViewsOfKind<Name>(columns, NodeKind::kName) : std::vector<Name>{};
}

std::optional<ast::Query> InsertStmt::Query() const
{
    return ViewOfKind<ast::Query>(syntax_, NodeKind::kQuery);
}

bool InsertStmt::IsDefaultValues() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kDefaultValues) != nullptr;
}

namespace
{

std::vector<SelectItem> ReturningItems(const SyntaxNode *statement)
{
    const SyntaxNode *clause = statement->ChildOfKind(NodeKind::kReturningClause);
    return clause != nullptr ? ViewsOfKind<SelectItem>(clause, NodeKind::kSelectItem)
                             : std::vector<SelectItem>{};
}

std::optional<Name> AliasName(const SyntaxNode *node)
{
    const SyntaxNode *alias = node->ChildOfKind(NodeKind::kAlias);
    return alias != nullptr ? ViewOfKind<Name>(alias, NodeKind::kName) : std::nullopt;
}

} // namespace

bool InsertStmt::HasReturning() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kReturningClause) != nullptr;
}

std::vector<SelectItem> InsertStmt::Returning() const
{
    return ReturningItems(syntax_);
}

std::optional<Name> UpdateStmt::Alias() const
{
    return AliasName(syntax_);
}

bool UpdateStmt::HasReturning() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kReturningClause) != nullptr;
}

std::vector<SelectItem> UpdateStmt::Returning() const
{
    return ReturningItems(syntax_);
}

std::optional<Name> DeleteStmt::Alias() const
{
    return AliasName(syntax_);
}

bool DeleteStmt::HasReturning() const noexcept
{
    return syntax_->ChildOfKind(NodeKind::kReturningClause) != nullptr;
}

std::vector<SelectItem> DeleteStmt::Returning() const
{
    return ReturningItems(syntax_);
}

std::optional<NameChain> TruncateStmt::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

std::optional<NameChain> VacuumStmt::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

const SyntaxNode *ExplainStmt::Statement() const noexcept
{
    for (const SyntaxNode *child : syntax_->ChildNodes())
    {
        if (IsStatement(child->Kind()))
        {
            return child;
        }
    }
    return nullptr;
}

std::optional<Name> Assignment::Column() const
{
    return ViewOfKind<Name>(syntax_, NodeKind::kName);
}

std::optional<Expr> Assignment::Value() const
{
    return NthExpr(syntax_, 0);
}

std::optional<NameChain> UpdateStmt::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

std::vector<Assignment> UpdateStmt::Assignments() const
{
    return ViewsOfKind<Assignment>(syntax_, NodeKind::kAssignment);
}

std::optional<Expr> UpdateStmt::Where() const
{
    return ClauseExpr(syntax_, NodeKind::kWhereClause);
}

std::optional<NameChain> DeleteStmt::Table() const
{
    return ViewOfKind<NameChain>(syntax_, NodeKind::kNameChain);
}

std::optional<Expr> DeleteStmt::Where() const
{
    return ClauseExpr(syntax_, NodeKind::kWhereClause);
}

// ----- Parenthesize -------------------------------------------------------------------------

namespace
{

std::string Render(const std::optional<Expr> &expr);

std::string Keyword(const SyntaxToken *token)
{
    // Keywords in canonical capitals; operators as written.
    return IsKeyword(token->Kind()) ? std::string(TokenKindName(token->Kind()))
                                    : std::string(token->Text());
}

std::string JoinNames(const std::vector<Name> &names)
{
    std::string out;
    for (const Name &name : names)
    {
        out += (out.empty() ? "" : ".") + std::string(name.Text());
    }
    return out;
}

std::string RenderList(const std::vector<Expr> &exprs)
{
    std::string out;
    for (const Expr &expr : exprs)
    {
        out += (out.empty() ? "" : ", ") + Render(expr);
    }
    return out;
}

std::string RenderNode(const SyntaxNode *node)
{
    switch (node->Kind())
    {
    case NodeKind::kLiteral:
    case NodeKind::kParameterExpr:
        return std::string(node->Text());
    case NodeKind::kNameRef:
        return JoinNames(NameRef(node).Parts());
    case NodeKind::kParenExpr:
        return Render(ParenExpr(node).Inner());
    case NodeKind::kPrefixExpr:
    {
        const PrefixExpr prefix(node);
        const std::string op = Keyword(prefix.Operator());
        return "(" + op + (IsKeyword(prefix.Operator()->Kind()) ? " " : "") +
               Render(prefix.Operand()) + ")";
    }
    case NodeKind::kBinaryExpr:
    {
        const BinaryExpr binary(node);
        return "(" + Render(binary.Lhs()) + " " + Keyword(binary.Operator()) + " " +
               Render(binary.Rhs()) + ")";
    }
    case NodeKind::kCastExpr:
    {
        const CastExpr cast(node);
        const std::string type = cast.Type() ? std::string(cast.Type()->Text()) : "<missing>";
        return cast.IsShorthand() ? "(" + Render(cast.Operand()) + "::" + type + ")"
                                  : "CAST(" + Render(cast.Operand()) + " AS " + type + ")";
    }
    case NodeKind::kCallExpr:
    {
        const CallExpr call(node);
        std::string args = call.IsStar() ? "*" : RenderList(call.Arguments());
        if (call.IsDistinct())
        {
            args = "DISTINCT " + args;
        }
        return JoinNames(call.NameParts()) + "(" + args + ")";
    }
    case NodeKind::kCaseExpr:
    {
        const CaseExpr case_expr(node);
        std::string out = "CASE";
        // In the simple form the operand comes before the first WHEN.
        const std::optional<Expr> operand = case_expr.Operand();
        if (operand)
        {
            out += " " + Render(operand);
        }
        for (const WhenClause &when : case_expr.Whens())
        {
            out += " WHEN " + Render(when.Condition()) + " THEN " + Render(when.Result());
        }
        if (case_expr.Else())
        {
            out += " ELSE " + Render(case_expr.Else());
        }
        return out + " END";
    }
    case NodeKind::kBetweenExpr:
    {
        const BetweenExpr between(node);
        return "(" + Render(between.Operand()) + (between.IsNegated() ? " NOT" : "") + " BETWEEN " +
               Render(between.Low()) + " AND " + Render(between.High()) + ")";
    }
    case NodeKind::kInExpr:
    {
        const InExpr in(node);
        const std::string list = in.Subquery() ? "<subquery>" : RenderList(in.List());
        return "(" + Render(in.Operand()) + (in.IsNegated() ? " NOT" : "") + " IN (" + list + "))";
    }
    case NodeKind::kLikeExpr:
    {
        const LikeExpr like(node);
        std::string out = "(" + Render(like.Operand()) + (like.IsNegated() ? " NOT" : "") +
                          " LIKE " + Render(like.Pattern());
        if (like.Escape())
        {
            out += " ESCAPE " + Render(like.Escape());
        }
        return out + ")";
    }
    case NodeKind::kIsExpr:
    {
        const IsExpr is(node);
        std::string test;
        switch (is.GetTest())
        {
        case IsExpr::Test::kNull:
            test = "NULL";
            break;
        case IsExpr::Test::kTrue:
            test = "TRUE";
            break;
        case IsExpr::Test::kFalse:
            test = "FALSE";
            break;
        case IsExpr::Test::kDistinctFrom:
            test = "DISTINCT FROM " + Render(is.Other());
            break;
        case IsExpr::Test::kMissing:
            test = "<missing>";
            break;
        }
        return "(" + Render(is.Operand()) + " IS " + (is.IsNegated() ? "NOT " : "") + test + ")";
    }
    case NodeKind::kExistsExpr:
        return "EXISTS(<subquery>)";
    case NodeKind::kSubqueryExpr:
        return "(<subquery>)";
    default:
        return "<not an expression>";
    }
}

std::string Render(const std::optional<Expr> &expr)
{
    return expr ? RenderNode(expr->Syntax()) : "<missing>";
}

} // namespace

std::string Parenthesize(const SyntaxNode *expr)
{
    return expr != nullptr ? RenderNode(expr) : "<missing>";
}

} // namespace mapsql::ast
