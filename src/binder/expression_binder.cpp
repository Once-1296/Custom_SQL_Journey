#include "binder/expression_binder.h"

#include "binder/type_rules.h"
#include "catalog/database.h"
#include "common/casting.h"
#include "execution/cast.h"
#include "execution/expression_executor.h"
#include "execution/functions.h"
#include "parser/token.h"
#include "types/number.h"

#include <algorithm>

namespace mapsql
{
namespace
{

Status TypeError(std::string message, SourceSpan span)
{
    return Status(ErrorCode::kTypeError, std::move(message)).WithSpan(span);
}

Status Incomplete(SourceSpan span)
{
    return Status(ErrorCode::kSyntaxError, "the expression is incomplete").WithSpan(span);
}

// The part of an expression a syntax error left out, as an error.
template <typename View>
Result<View> Require(const std::optional<View> &part, SourceSpan whole)
{
    if (!part)
    {
        return Incomplete(whole);
    }
    return *part;
}

bool IsBooleanOrNull(const LogicalType &type) noexcept
{
    return type.Id() == TypeId::kBoolean || IsNull(type);
}

// Converts a BOOLEAN-or-NULL operand to BOOLEAN; kTypeError naming `what` otherwise.
Result<ExprPtr> AsBoolean(ExprPtr expr, std::string_view what)
{
    if (!IsBooleanOrNull(expr->Type()))
    {
        const SourceSpan span = expr->Span();
        return TypeError(std::string(what) + " needs a BOOLEAN, not " + expr->Type().ToString(),
                         span);
    }
    return ImplicitCast(std::move(expr), LogicalType::Boolean());
}

ExprPtr MakeCase(std::vector<ExprPtr> children, const LogicalType &type, SourceSpan span)
{
    return std::make_unique<BoundCase>(std::move(children), type, span);
}

ExprPtr MakeIsNotNull(ExprPtr operand)
{
    const SourceSpan span = operand->Span();
    return std::make_unique<BoundUnary>(UnaryOp::kIsNotNull, std::move(operand),
                                        LogicalType::Boolean(), span);
}

std::optional<BinaryOp> BinaryOpOf(TokenKind kind) noexcept
{
    switch (kind)
    {
    case TokenKind::kPlus:
        return BinaryOp::kAdd;
    case TokenKind::kMinus:
        return BinaryOp::kSubtract;
    case TokenKind::kStar:
        return BinaryOp::kMultiply;
    case TokenKind::kSlash:
        return BinaryOp::kDivide;
    case TokenKind::kPercent:
        return BinaryOp::kModulo;
    case TokenKind::kStarStar:
        return BinaryOp::kPower;
    case TokenKind::kConcat:
        return BinaryOp::kConcat;
    case TokenKind::kAmpersand:
        return BinaryOp::kBitAnd;
    case TokenKind::kPipe:
        return BinaryOp::kBitOr;
    case TokenKind::kCaret:
        return BinaryOp::kBitXor;
    case TokenKind::kShiftLeft:
        return BinaryOp::kShiftLeft;
    case TokenKind::kShiftRight:
        return BinaryOp::kShiftRight;
    case TokenKind::kEqual:
        return BinaryOp::kEqual;
    case TokenKind::kNotEqual:
        return BinaryOp::kNotEqual;
    case TokenKind::kLess:
        return BinaryOp::kLess;
    case TokenKind::kLessEqual:
        return BinaryOp::kLessEqual;
    case TokenKind::kGreater:
        return BinaryOp::kGreater;
    case TokenKind::kGreaterEqual:
        return BinaryOp::kGreaterEqual;
    case TokenKind::kKwAnd:
        return BinaryOp::kAnd;
    case TokenKind::kKwOr:
        return BinaryOp::kOr;
    default:
        return std::nullopt;
    }
}

// The type a list of values (CASE results, coalesce arguments) shares, or a kTypeError saying
// `what` can't mix two of them.
Result<LogicalType> SharedType(std::span<const ExprPtr> values, std::string_view what,
                               SourceSpan span)
{
    LogicalType shared;
    for (const ExprPtr &value : values)
    {
        const std::optional<LogicalType> common = CommonType(shared, value->Type());
        if (!common)
        {
            return TypeError(std::string(what) + " can't mix " + shared.ToString() + " and " +
                                 value->Type().ToString(),
                             span);
        }
        shared = *common;
    }
    return shared;
}

std::string FunctionName(const std::vector<ast::Name> &parts)
{
    std::string name;
    for (const ast::Name &part : parts)
    {
        name += (name.empty() ? "" : ".") + part.Value();
    }
    return name;
}

} // namespace

ExprPtr ImplicitCast(ExprPtr expr, const LogicalType &type)
{
    if (expr->Type() == type)
    {
        return expr;
    }
    const SourceSpan span = expr->Span();
    if (const auto *constant = dyn_cast<BoundConstant>(expr.get());
        constant != nullptr && constant->GetValue().IsNull())
    {
        return std::make_unique<BoundConstant>(Value::Null(type), span);
    }
    return std::make_unique<BoundCast>(std::move(expr), type, span, true);
}

Result<ExprPtr> ConvertForAssignment(ExprPtr value, const LogicalType &type,
                                     std::string_view target)
{
    const LogicalType &from = value->Type();
    if (from == type)
    {
        return value;
    }
    const bool dates = (from.Id() == TypeId::kDate && type.Id() == TypeId::kTimestamp) ||
                       (from.Id() == TypeId::kTimestamp && type.Id() == TypeId::kDate);
    if (IsNull(from) || (IsNumeric(from) && IsNumeric(type)) || (from.IsText() && type.IsText()) ||
        dates)
    {
        return ImplicitCast(std::move(value), type);
    }
    std::string hint;
    if (CanCast(from, type))
    {
        hint = "; convert it with CAST(... AS " + type.ToString() + ")";
    }
    return TypeError(std::string(target) + " is " + type.ToString() + " and can't take a " +
                         from.ToString() + hint,
                     value->Span());
}

Result<ExprPtr> MakeBinary(BinaryOp op, ExprPtr left, ExprPtr right, SourceSpan span)
{
    switch (op)
    {
    case BinaryOp::kAnd:
    case BinaryOp::kOr:
    {
        const std::string what = "`" + std::string(BinaryOpText(op)) + "`";
        MAPSQL_ASSIGN_OR_RETURN(left, AsBoolean(std::move(left), what));
        MAPSQL_ASSIGN_OR_RETURN(right, AsBoolean(std::move(right), what));
        return std::make_unique<BoundBinary>(op, std::move(left), std::move(right),
                                             LogicalType::Boolean(), span);
    }
    case BinaryOp::kEqual:
    case BinaryOp::kNotEqual:
    case BinaryOp::kLess:
    case BinaryOp::kLessEqual:
    case BinaryOp::kGreater:
    case BinaryOp::kGreaterEqual:
    case BinaryOp::kIsDistinctFrom:
    case BinaryOp::kIsNotDistinctFrom:
    {
        const Result<OperatorTypes> types = ComparisonTypes(left->Type(), right->Type());
        if (!types.IsOk())
        {
            return types.GetStatus().WithSpan(span);
        }
        return std::make_unique<BoundBinary>(op, ImplicitCast(std::move(left), types->left),
                                             ImplicitCast(std::move(right), types->right),
                                             LogicalType::Boolean(), span);
    }
    default:
    {
        const Result<OperatorTypes> types = ArithmeticTypes(op, left->Type(), right->Type());
        if (!types.IsOk())
        {
            return types.GetStatus().WithSpan(span);
        }
        return std::make_unique<BoundBinary>(op, ImplicitCast(std::move(left), types->left),
                                             ImplicitCast(std::move(right), types->right),
                                             types->result, span);
    }
    }
}

Result<ExprPtr> ExpressionBinder::BindCondition(const ast::Expr &expr, std::string_view clause)
{
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, Bind(expr));
    return AsBoolean(std::move(bound), clause);
}

Result<ExprPtr> ExpressionBinder::Bind(const ast::Expr &expr)
{
    const SyntaxNode *node = expr.Syntax();
    switch (node->Kind())
    {
    case NodeKind::kLiteral:
        return BindLiteral(ast::Literal(node));
    case NodeKind::kParameterExpr:
        if (const ScriptNames *names = scope_ != nullptr ? scope_->Names() : nullptr)
        {
            if (const Value *value = names->Parameter(expr.Span().offset))
            {
                const std::optional<std::uint32_t> slot = names->ParameterSlot(expr.Span().offset);
                if (slot && !value->IsNull())
                {
                    return std::make_unique<BoundParameter>(*slot, *value, expr.Span());
                }
                if (slot)
                {
                    // A NULL has no type of its own to keep the plan to.
                    names->NoteParameterValueUsed();
                }
                return std::make_unique<BoundConstant>(*value, expr.Span());
            }
        }
        return Status(ErrorCode::kNotSupported,
                      "parameters such as `" + std::string(expr.Text()) +
                          "` need a prepared statement (mapsql_prepare in the C API), which "
                          "gives them values")
            .WithSpan(expr.Span());
    case NodeKind::kNameRef:
        if (scope_ == nullptr)
        {
            return Status(ErrorCode::kNotFound, "there is no column " + std::string(expr.Text()))
                .WithSpan(expr.Span());
        }
        return scope_->BindColumn(ast::NameRef(node));
    case NodeKind::kParenExpr:
    {
        MAPSQL_ASSIGN_OR_RETURN(const ast::Expr inner,
                                Require(ast::ParenExpr(node).Inner(), expr.Span()));
        return Bind(inner);
    }
    case NodeKind::kPrefixExpr:
        return BindPrefix(ast::PrefixExpr(node));
    case NodeKind::kBinaryExpr:
        return BindBinary(ast::BinaryExpr(node));
    case NodeKind::kCastExpr:
        return BindCast(ast::CastExpr(node));
    case NodeKind::kCallExpr:
        return BindCall(ast::CallExpr(node));
    case NodeKind::kCaseExpr:
        return BindCase(ast::CaseExpr(node));
    case NodeKind::kBetweenExpr:
        return BindBetween(ast::BetweenExpr(node));
    case NodeKind::kInExpr:
        return BindIn(ast::InExpr(node));
    case NodeKind::kLikeExpr:
        return BindLike(ast::LikeExpr(node));
    case NodeKind::kIsExpr:
        return BindIs(ast::IsExpr(node));
    case NodeKind::kExistsExpr:
        return BindSubquery(SubqueryKind::kExists, ast::ExistsExpr(node).Query(), nullptr,
                            expr.Span());
    case NodeKind::kSubqueryExpr:
        return BindSubquery(SubqueryKind::kScalar, ast::SubqueryExpr(node).Query(), nullptr,
                            expr.Span());
    default:
        return Incomplete(expr.Span());
    }
}

Result<ExprPtr> ExpressionBinder::BindLiteral(const ast::Literal &literal, bool negative)
{
    const SyntaxToken *token = literal.Token();
    const SourceSpan span = literal.Span();
    if (token == nullptr)
    {
        return Incomplete(span);
    }
    switch (token->Kind())
    {
    case TokenKind::kInteger:
    case TokenKind::kDecimal:
    {
        Result<Value> value = NumericLiteral(token->Text(), negative);
        if (!value.IsOk())
        {
            return std::move(value).GetStatus().WithSpan(span);
        }
        return std::make_unique<BoundConstant>(std::move(*value), span);
    }
    case TokenKind::kString:
        return std::make_unique<BoundConstant>(Value::Text(UnquoteString(token->Text())), span);
    case TokenKind::kBlob:
        return std::make_unique<BoundConstant>(Value::Blob(DecodeBlob(token->Text())), span);
    case TokenKind::kKwTrue:
        return std::make_unique<BoundConstant>(Value::Boolean(true), span);
    case TokenKind::kKwFalse:
        return std::make_unique<BoundConstant>(Value::Boolean(false), span);
    case TokenKind::kKwNull:
        return std::make_unique<BoundConstant>(Value(), span);
    default:
        return Incomplete(span);
    }
}

Result<ExprPtr> ExpressionBinder::BindPrefix(const ast::PrefixExpr &prefix)
{
    const SourceSpan span = prefix.Span();
    const SyntaxToken *op = prefix.Operator();
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr operand_syntax, Require(prefix.Operand(), span));
    if (op == nullptr)
    {
        return Incomplete(span);
    }
    // A minus written just before a number is part of the number.
    if (op->Kind() == TokenKind::kMinus)
    {
        if (const std::optional<ast::Literal> literal = ast::Literal::Cast(operand_syntax.Syntax());
            literal && literal->Token() != nullptr &&
            (literal->Token()->Kind() == TokenKind::kInteger ||
             literal->Token()->Kind() == TokenKind::kDecimal))
        {
            MAPSQL_ASSIGN_OR_RETURN(ExprPtr folded, BindLiteral(*literal, true));
            return std::make_unique<BoundConstant>(cast<BoundConstant>(folded.get())->GetValue(),
                                                   span);
        }
    }
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr operand, Bind(operand_syntax));
    const LogicalType type = operand->Type();
    const std::string spelling = "`" + std::string(op->Text()) + "`";
    switch (op->Kind())
    {
    case TokenKind::kKwNot:
    {
        MAPSQL_ASSIGN_OR_RETURN(operand, AsBoolean(std::move(operand), "`NOT`"));
        return std::make_unique<BoundUnary>(UnaryOp::kNot, std::move(operand),
                                            LogicalType::Boolean(), span);
    }
    case TokenKind::kPlus:
    case TokenKind::kMinus:
    {
        if (!IsNumeric(type) && !IsNull(type))
        {
            return TypeError(spelling + " needs a number, not " + type.ToString(), span);
        }
        operand = ImplicitCast(std::move(operand), IsNull(type) ? LogicalType::BigInt() : type);
        if (op->Kind() == TokenKind::kPlus)
        {
            return operand;
        }
        const LogicalType result = operand->Type();
        return std::make_unique<BoundUnary>(UnaryOp::kNegate, std::move(operand), result, span);
    }
    case TokenKind::kTilde:
    {
        if (!type.IsInteger() && !IsNull(type))
        {
            return TypeError("`~` needs an integer, not " + type.ToString(), span);
        }
        operand = ImplicitCast(std::move(operand), IsNull(type) ? LogicalType::BigInt() : type);
        const LogicalType result = operand->Type();
        return std::make_unique<BoundUnary>(UnaryOp::kBitNot, std::move(operand), result, span);
    }
    default:
        return Incomplete(span);
    }
}

Result<ExprPtr> ExpressionBinder::BindBinary(const ast::BinaryExpr &binary)
{
    const SourceSpan span = binary.Span();
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr lhs, Require(binary.Lhs(), span));
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr rhs, Require(binary.Rhs(), span));
    const SyntaxToken *token = binary.Operator();
    const std::optional<BinaryOp> op = token != nullptr ? BinaryOpOf(token->Kind()) : std::nullopt;
    if (!op)
    {
        return Incomplete(span);
    }
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr left, Bind(lhs));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr right, Bind(rhs));
    return MakeBinary(*op, std::move(left), std::move(right), span);
}

Result<ExprPtr> ExpressionBinder::BindCast(const ast::CastExpr &cast_expr)
{
    const SourceSpan span = cast_expr.Span();
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr operand_syntax, Require(cast_expr.Operand(), span));
    MAPSQL_ASSIGN_OR_RETURN(const ast::TypeName type_name, Require(cast_expr.Type(), span));
    MAPSQL_ASSIGN_OR_RETURN(const ast::Name base, Require(type_name.BaseName(), span));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr operand, Bind(operand_syntax));
    const std::string base_name = base.Value();
    const std::vector<std::string_view> arguments = type_name.Arguments();
    Result<LogicalType> target = LogicalType::FromSql(base_name, arguments);
    if (!target.IsOk())
    {
        return std::move(target).GetStatus().WithSpan(type_name.Span());
    }
    if (!CanCast(operand->Type(), *target))
    {
        return TypeError("can't cast " + operand->Type().ToString() + " to " + target->ToString(),
                         span);
    }
    if (operand->Type() == *target)
    {
        return operand;
    }
    return std::make_unique<BoundCast>(std::move(operand), *target, span);
}

Result<ExprPtr> ExpressionBinder::BindCall(const ast::CallExpr &call)
{
    const SourceSpan span = call.Span();
    const std::vector<ast::Name> parts = call.NameParts();
    const std::string name = FunctionName(parts);
    if (parts.size() == 1)
    {
        if (const std::optional<AggregateKind> aggregate = FindAggregate(name))
        {
            return BindAggregate(call, call.IsStar() ? AggregateKind::kCountStar : *aggregate);
        }
    }
    if (call.IsStar())
    {
        return TypeError("only `count` takes `*`, as in count(*)", span);
    }
    if (call.IsDistinct())
    {
        return TypeError("DISTINCT is only for aggregates, as in count(DISTINCT x)", span);
    }
    const ScriptNames *names = scope_ != nullptr ? scope_->Names() : nullptr;
    if (name == "error_message" || name == "error_code")
    {
        // Inside CATCH: the message, or the name of the error's code ('DataError', 'Raised').
        if (!call.Arguments().empty())
        {
            return TypeError("`" + name + "` takes no arguments", span);
        }
        const Status *error = names != nullptr ? names->CaughtError() : nullptr;
        if (error == nullptr)
        {
            return Status(ErrorCode::kInvalidArgument, name + "() can only be used inside CATCH")
                .WithSpan(span);
        }
        return std::make_unique<BoundConstant>(
            Value::Text(name == "error_message" ? error->Message()
                                                : std::string(ErrorCodeName(error->Code()))),
            span);
    }
    const ScalarFunction *function = parts.size() == 1 ? FindScalarFunction(name) : nullptr;
    const RoutineSchema *routine = function == nullptr && parts.size() == 1 && names != nullptr
                                       ? names->Function(name)
                                       : nullptr;
    if (routine != nullptr)
    {
        // A function written in SQL: its arguments convert to its parameters' types.
        std::vector<ExprPtr> arguments;
        for (const ast::Expr &argument : call.Arguments())
        {
            MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, Bind(argument));
            arguments.push_back(std::move(bound));
        }
        if (arguments.size() != routine->parameters.size())
        {
            return TypeError("`" + name + "` takes " + std::to_string(routine->parameters.size()) +
                                 (routine->parameters.size() == 1 ? " argument" : " arguments") +
                                 ", not " + std::to_string(arguments.size()),
                             span);
        }
        for (std::size_t i = 0; i < arguments.size(); ++i)
        {
            MAPSQL_ASSIGN_OR_RETURN(
                arguments[i], ConvertForAssignment(
                                  std::move(arguments[i]), routine->parameters[i].type,
                                  "the parameter " + routine->parameters[i].name + " of " + name));
        }
        return std::make_unique<BoundUserCall>(name, std::move(arguments), routine->returns, span);
    }
    if (function == nullptr && name != "coalesce" && name != "nullif" && name != "typeof")
    {
        return Status(ErrorCode::kNotFound, "there is no function " + name).WithSpan(span);
    }
    std::vector<ExprPtr> arguments;
    for (const ast::Expr &argument : call.Arguments())
    {
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, Bind(argument));
        arguments.push_back(std::move(bound));
    }
    const auto wrong_count = [&](std::string_view expected)
    {
        return TypeError("`" + name + "` takes " + std::string(expected) + ", not " +
                             std::to_string(arguments.size()),
                         span);
    };
    if (name == "typeof")
    {
        if (arguments.size() != 1)
        {
            return wrong_count("1 argument");
        }
        return std::make_unique<BoundConstant>(Value::Text(arguments[0]->Type().ToString()), span);
    }
    if (name == "coalesce")
    {
        if (arguments.empty())
        {
            return wrong_count("at least 1 argument");
        }
        MAPSQL_ASSIGN_OR_RETURN(const LogicalType type, SharedType(arguments, "`coalesce`", span));
        // CASE WHEN a IS NOT NULL THEN a WHEN b IS NOT NULL THEN b ... ELSE last END
        std::vector<ExprPtr> children;
        for (std::size_t i = 0; i + 1 < arguments.size(); ++i)
        {
            ExprPtr value = ImplicitCast(std::move(arguments[i]), type);
            children.push_back(MakeIsNotNull(value->Clone()));
            children.push_back(std::move(value));
        }
        ExprPtr last = ImplicitCast(std::move(arguments.back()), type);
        if (children.empty())
        {
            return last;
        }
        children.push_back(std::move(last));
        return MakeCase(std::move(children), type, span);
    }
    if (name == "nullif")
    {
        if (arguments.size() != 2)
        {
            return wrong_count("2 arguments");
        }
        // CASE WHEN a = b THEN NULL ELSE a END
        const LogicalType type = arguments[0]->Type();
        ExprPtr value = arguments[0]->Clone();
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr equal, MakeBinary(BinaryOp::kEqual, std::move(arguments[0]),
                                                          std::move(arguments[1]), span));
        std::vector<ExprPtr> children;
        children.push_back(std::move(equal));
        children.push_back(MakeNull(type));
        children.push_back(std::move(value));
        return MakeCase(std::move(children), type, span);
    }
    // A built-in function: its bind step checks the types, and may look at constant arguments.
    // The functions take DECIMALs of up to 18 digits: a wider one (a sum) converts, failing
    // when its value needs more.
    for (ExprPtr &argument : arguments)
    {
        if (argument->Type().IsWideDecimal())
        {
            const int scale = std::min(argument->Type().Scale(), kMaxDecimalPrecision);
            argument = ImplicitCast(std::move(argument),
                                    LogicalType::Decimal(kMaxDecimalPrecision, scale));
        }
    }
    std::vector<LogicalType> types;
    std::vector<Value> constants;
    for (const ExprPtr &argument : arguments)
    {
        types.push_back(argument->Type());
        if (!IsFoldable(*argument) && IsRunConstant(*argument))
        {
            // A parameter: the function sees the value it is bound with, so a plan kept for
            // other values could be wrong.
            if (const ScriptNames *script = scope_ != nullptr ? scope_->Names() : nullptr)
            {
                script->NoteParameterValueUsed();
            }
        }
        if (IsRunConstant(*argument))
        {
            ExecutionContext context;
            Result<Value> value = EvaluateConstant(*argument, context);
            if (!value.IsOk())
            {
                return std::move(value).GetStatus().WithSpan(argument->Span());
            }
            constants.push_back(value->IsNull() ? Value() : std::move(*value));
        }
        else
        {
            constants.push_back(
                Value::Null(argument->Type().IsValid() ? argument->Type() : LogicalType::BigInt()));
        }
    }
    Result<FunctionSignature> signature = function->bind(types, constants);
    if (!signature.IsOk())
    {
        return std::move(signature).GetStatus().WithSpan(span);
    }
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        arguments[i] = ImplicitCast(std::move(arguments[i]), signature->parameters[i]);
    }
    return std::make_unique<BoundFunction>(*function, std::move(arguments), signature->result,
                                           span);
}

Result<ExprPtr> ExpressionBinder::BindAggregate(const ast::CallExpr &call, AggregateKind kind)
{
    const SourceSpan span = call.Span();
    const std::string name(AggregateName(kind));
    if (!aggregate_clause_.empty())
    {
        return TypeError("aggregates such as `" + name + "` aren't allowed in " + aggregate_clause_,
                         span);
    }
    if (in_aggregate_)
    {
        return TypeError("an aggregate can't contain another aggregate", span);
    }
    std::vector<ExprPtr> arguments;
    if (kind != AggregateKind::kCountStar)
    {
        const std::vector<ast::Expr> syntax = call.Arguments();
        if (syntax.size() != 1)
        {
            return TypeError(
                "`" + name + "` takes 1 argument, not " + std::to_string(syntax.size()), span);
        }
        in_aggregate_ = true;
        Result<ExprPtr> argument = Bind(syntax[0]);
        in_aggregate_ = false;
        MAPSQL_RETURN_IF_ERROR(argument.GetStatus());
        arguments.push_back(std::move(*argument));
    }
    LogicalType type = LogicalType::BigInt();
    if (!arguments.empty())
    {
        Result<LogicalType> result = AggregateType(kind, arguments[0]->Type());
        if (!result.IsOk())
        {
            return std::move(result).GetStatus().WithSpan(span);
        }
        type = *result;
        if ((kind == AggregateKind::kSum || kind == AggregateKind::kAvg) &&
            IsNull(arguments[0]->Type()))
        {
            arguments[0] = ImplicitCast(std::move(arguments[0]), LogicalType::BigInt());
        }
    }
    return std::make_unique<BoundAggregate>(kind, std::move(arguments), call.IsDistinct(), type,
                                            span);
}

Result<ExprPtr> ExpressionBinder::BindCase(const ast::CaseExpr &expr)
{
    const SourceSpan span = expr.Span();
    ExprPtr operand;
    if (const std::optional<ast::Expr> operand_syntax = expr.Operand())
    {
        MAPSQL_ASSIGN_OR_RETURN(operand, Bind(*operand_syntax));
    }
    std::vector<ExprPtr> conditions;
    std::vector<ExprPtr> results;
    for (const ast::WhenClause &when : expr.Whens())
    {
        MAPSQL_ASSIGN_OR_RETURN(const ast::Expr condition_syntax,
                                Require(when.Condition(), when.Span()));
        MAPSQL_ASSIGN_OR_RETURN(const ast::Expr result_syntax, Require(when.Result(), when.Span()));
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr condition, Bind(condition_syntax));
        if (operand != nullptr)
        {
            // CASE x WHEN v compares x = v.
            MAPSQL_ASSIGN_OR_RETURN(condition,
                                    MakeBinary(BinaryOp::kEqual, operand->Clone(),
                                               std::move(condition), condition_syntax.Span()));
        }
        else
        {
            MAPSQL_ASSIGN_OR_RETURN(condition, AsBoolean(std::move(condition), "a WHEN condition"));
        }
        conditions.push_back(std::move(condition));
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr result, Bind(result_syntax));
        results.push_back(std::move(result));
    }
    if (conditions.empty())
    {
        return Incomplete(span);
    }
    if (const std::optional<ast::Expr> else_syntax = expr.Else())
    {
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr otherwise, Bind(*else_syntax));
        results.push_back(std::move(otherwise));
    }
    else
    {
        results.push_back(MakeNull(LogicalType()));
    }
    MAPSQL_ASSIGN_OR_RETURN(const LogicalType type,
                            SharedType(results, "the results of CASE", span));
    std::vector<ExprPtr> children;
    for (std::size_t i = 0; i < conditions.size(); ++i)
    {
        children.push_back(std::move(conditions[i]));
        children.push_back(ImplicitCast(std::move(results[i]), type));
    }
    children.push_back(ImplicitCast(std::move(results.back()), type));
    return MakeCase(std::move(children), type, span);
}

Result<ExprPtr> ExpressionBinder::BindBetween(const ast::BetweenExpr &between)
{
    const SourceSpan span = between.Span();
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr operand_syntax, Require(between.Operand(), span));
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr low_syntax, Require(between.Low(), span));
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr high_syntax, Require(between.High(), span));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr operand, Bind(operand_syntax));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr low, Bind(low_syntax));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr high, Bind(high_syntax));
    // x BETWEEN a AND b is x >= a AND x <= b; x NOT BETWEEN a AND b is x < a OR x > b.
    const bool negated = between.IsNegated();
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr above,
                            MakeBinary(negated ? BinaryOp::kLess : BinaryOp::kGreaterEqual,
                                       operand->Clone(), std::move(low), span));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr below,
                            MakeBinary(negated ? BinaryOp::kGreater : BinaryOp::kLessEqual,
                                       std::move(operand), std::move(high), span));
    return MakeBinary(negated ? BinaryOp::kOr : BinaryOp::kAnd, std::move(above), std::move(below),
                      span);
}

Result<ExprPtr> ExpressionBinder::BindIn(const ast::InExpr &in)
{
    const SourceSpan span = in.Span();
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr operand_syntax, Require(in.Operand(), span));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr operand, Bind(operand_syntax));
    if (const std::optional<ast::Query> query = in.Subquery())
    {
        return BindSubquery(in.IsNegated() ? SubqueryKind::kNotIn : SubqueryKind::kIn, query,
                            std::move(operand), span);
    }
    std::vector<ExprPtr> list;
    for (const ast::Expr &element : in.List())
    {
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, Bind(element));
        list.push_back(std::move(bound));
    }
    if (list.empty())
    {
        return Incomplete(span);
    }
    // Each element must compare with the operand. Usually only elements need converting (integers
    // and DECIMALs compare as they are); if the operand would need converting too (to DOUBLE, or a
    // DATE to TIMESTAMP), everything becomes the type all of them share.
    bool convert_all = false;
    std::vector<LogicalType> element_types;
    for (const ExprPtr &element : list)
    {
        const Result<OperatorTypes> types = ComparisonTypes(operand->Type(), element->Type());
        if (!types.IsOk())
        {
            return types.GetStatus().WithSpan(element->Span());
        }
        convert_all = convert_all || !(types->left == operand->Type());
        element_types.push_back(types->right);
    }
    std::vector<ExprPtr> children;
    if (convert_all)
    {
        LogicalType shared = operand->Type();
        for (const ExprPtr &element : list)
        {
            shared = CommonType(shared, element->Type()).value_or(shared);
        }
        children.push_back(ImplicitCast(std::move(operand), shared));
        for (ExprPtr &element : list)
        {
            children.push_back(ImplicitCast(std::move(element), shared));
        }
    }
    else
    {
        children.push_back(std::move(operand));
        for (std::size_t i = 0; i < list.size(); ++i)
        {
            children.push_back(ImplicitCast(std::move(list[i]), element_types[i]));
        }
    }
    return std::make_unique<BoundInList>(std::move(children), in.IsNegated(), span);
}

Result<ExprPtr> ExpressionBinder::BindLike(const ast::LikeExpr &like)
{
    const SourceSpan span = like.Span();
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr operand_syntax, Require(like.Operand(), span));
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr pattern_syntax, Require(like.Pattern(), span));
    std::vector<ExprPtr> children;
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr operand, Bind(operand_syntax));
    children.push_back(std::move(operand));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr pattern, Bind(pattern_syntax));
    children.push_back(std::move(pattern));
    if (const std::optional<ast::Expr> escape_syntax = like.Escape())
    {
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr escape, Bind(*escape_syntax));
        children.push_back(std::move(escape));
    }
    for (ExprPtr &child : children)
    {
        if (!child->Type().IsText() && !IsNull(child->Type()))
        {
            return TypeError("`LIKE` needs TEXT, not " + child->Type().ToString(), child->Span());
        }
        const LogicalType type = IsNull(child->Type()) ? LogicalType::Text() : child->Type();
        child = ImplicitCast(std::move(child), type);
    }
    return std::make_unique<BoundLike>(std::move(children), like.IsNegated(), span);
}

Result<ExprPtr> ExpressionBinder::BindIs(const ast::IsExpr &is)
{
    const SourceSpan span = is.Span();
    MAPSQL_ASSIGN_OR_RETURN(const ast::Expr operand_syntax, Require(is.Operand(), span));
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr operand, Bind(operand_syntax));
    const bool negated = is.IsNegated();
    UnaryOp op = UnaryOp::kIsNull;
    switch (is.GetTest())
    {
    case ast::IsExpr::Test::kNull:
        op = negated ? UnaryOp::kIsNotNull : UnaryOp::kIsNull;
        break;
    case ast::IsExpr::Test::kTrue:
    case ast::IsExpr::Test::kFalse:
    {
        const bool is_true = is.GetTest() == ast::IsExpr::Test::kTrue;
        op = is_true ? (negated ? UnaryOp::kIsNotTrue : UnaryOp::kIsTrue)
                     : (negated ? UnaryOp::kIsNotFalse : UnaryOp::kIsFalse);
        const std::string what =
            std::string("`IS ") + (negated ? "NOT " : "") + (is_true ? "TRUE" : "FALSE") + "`";
        MAPSQL_ASSIGN_OR_RETURN(operand, AsBoolean(std::move(operand), what));
        break;
    }
    case ast::IsExpr::Test::kDistinctFrom:
    {
        MAPSQL_ASSIGN_OR_RETURN(const ast::Expr other_syntax, Require(is.Other(), span));
        MAPSQL_ASSIGN_OR_RETURN(ExprPtr other, Bind(other_syntax));
        return MakeBinary(negated ? BinaryOp::kIsNotDistinctFrom : BinaryOp::kIsDistinctFrom,
                          std::move(operand), std::move(other), span);
    }
    case ast::IsExpr::Test::kMissing:
        return Incomplete(span);
    }
    return std::make_unique<BoundUnary>(op, std::move(operand), LogicalType::Boolean(), span);
}

Result<ExprPtr> ExpressionBinder::BindSubquery(SubqueryKind kind,
                                               const std::optional<ast::Query> &query,
                                               ExprPtr operand, SourceSpan span)
{
    if (!query)
    {
        return Incomplete(span);
    }
    if (scope_ == nullptr)
    {
        return Status(ErrorCode::kNotSupported, "a subquery can't be used here").WithSpan(span);
    }
    return scope_->BindSubquery(kind, *query, std::move(operand), span);
}

} // namespace mapsql
