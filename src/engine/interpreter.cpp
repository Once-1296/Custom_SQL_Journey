#include "engine/interpreter.h"

#include "binder/binder.h"
#include "common/casting.h"
#include "engine/privileges.h"
#include "engine/session.h"
#include "execution/cast.h"
#include "execution/executor.h"
#include "execution/expression_executor.h"
#include "execution/functions.h"
#include "parser/ast.h"
#include "parser/parser.h"

#include <algorithm>
#include <cctype>
#include <limits>

namespace mapsql
{

// A variable: a value of a fixed type, or a FOR loop's row (fields and their values).
struct Interpreter::Slot
{
    LogicalType type;
    Value value;
    bool row = false;
    std::vector<std::string> fields;
    std::vector<Value> values;
};

// The variables one routine call (or the session) sees: a block per open IF, WHILE, FOR, TRY or
// body, innermost last.
struct Interpreter::Frame
{
    const RoutineSchema *routine = nullptr; // nullptr for the session
    std::vector<std::map<std::string, Slot, std::less<>>> blocks;
    std::vector<Status> caught; // the errors the open CATCH blocks handle, innermost last
};

// Opens a block of variables for as long as it lives.
struct Interpreter::BlockGuard
{
    explicit BlockGuard(Frame &frame) : frame_(frame) { frame_.blocks.emplace_back(); }
    ~BlockGuard() { frame_.blocks.pop_back(); }
    BlockGuard(const BlockGuard &) = delete;
    BlockGuard &operator=(const BlockGuard &) = delete;

private:
    Frame &frame_;
};

namespace
{

constexpr int kMaxCallDepth = 64;

// The expression children of a node, in order.
std::vector<const SyntaxNode *> Expressions(const SyntaxNode *node)
{
    std::vector<const SyntaxNode *> exprs;
    for (const SyntaxNode *child : node->ChildNodes())
    {
        if (ast::Expr::classof(child))
        {
            exprs.push_back(child);
        }
    }
    return exprs;
}

std::string NameOf(const SyntaxNode *node)
{
    const SyntaxNode *name = node->ChildOfKind(NodeKind::kName);
    return name != nullptr ? ast::Name(name).Value() : std::string();
}

Result<std::string> RoutineName(const SyntaxNode *statement)
{
    const std::optional<ast::NameChain> chain =
        ast::NameChain::Cast(statement->ChildOfKind(NodeKind::kNameChain));
    if (!chain)
    {
        return Status(ErrorCode::kSyntaxError, "a name is missing");
    }
    const std::vector<ast::Name> parts = chain->Parts();
    if (parts.size() != 1)
    {
        return Status(ErrorCode::kNotSupported, "qualified names such as " +
                                                    std::string(chain->Text()) +
                                                    " aren't supported yet; MapSQL has no schemas");
    }
    return parts[0].Value();
}

Result<LogicalType> TypeOf(const SyntaxNode *type_name)
{
    const std::optional<ast::TypeName> type = ast::TypeName::Cast(type_name);
    if (!type || !type->BaseName())
    {
        return Status(ErrorCode::kSyntaxError, "a type is missing");
    }
    const ast::Name base = *type->BaseName();
    const std::string written = base.IsQuoted() ? base.Value() : std::string(base.Syntax()->Text());
    return LogicalType::FromSql(written, type->Arguments());
}

// The statements of a block, in order.
std::vector<const SyntaxNode *> Statements(const SyntaxNode *block)
{
    std::vector<const SyntaxNode *> statements;
    if (block != nullptr)
    {
        for (const SyntaxNode *child : block->ChildNodes())
        {
            if (ast::IsStatement(child->Kind()))
            {
                statements.push_back(child);
            }
        }
    }
    return statements;
}

// Whether an error is the script's to handle; a damaged file, a failed disk or a bug in MapSQL
// isn't.
bool Catchable(const Status &status)
{
    switch (status.Code())
    {
    case ErrorCode::kInternal:
    case ErrorCode::kCorruption:
    case ErrorCode::kIoError:
        return false;
    default:
        return true;
    }
}

// The first statement in a function's body (at any depth) that a function may not run: anything
// that changes data or definitions, CALL, and queries on their own (a function's queries are
// subqueries in its expressions, or FOR loops).
const SyntaxNode *ForbiddenInFunction(const SyntaxNode *node)
{
    for (const SyntaxNode *child : node->ChildNodes())
    {
        if (ast::IsStatement(child->Kind()))
        {
            switch (child->Kind())
            {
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
                break;
            default:
                return child;
            }
        }
        if (const SyntaxNode *found = ForbiddenInFunction(child))
        {
            return found;
        }
    }
    return nullptr;
}

bool IsBuiltIn(std::string_view name)
{
    return FindScalarFunction(name) != nullptr || FindAggregate(name).has_value() ||
           name == "coalesce" || name == "nullif" || name == "typeof" || name == "error_message" ||
           name == "error_code";
}

} // namespace

Interpreter::Interpreter(Database &database, StatementRunner run)
    : database_(database), run_(std::move(run))
{
    frames_.push_back(std::make_unique<Frame>());
    frames_.back()->blocks.emplace_back(); // the session's variables
}

Interpreter::~Interpreter() = default;

// ----- Names ------------------------------------------------------------------------------------

Interpreter::Slot *Interpreter::FindVariable(std::string_view name)
{
    Frame &frame = *frames_.back();
    for (auto block = frame.blocks.rbegin(); block != frame.blocks.rend(); ++block)
    {
        if (const auto found = block->find(name); found != block->end())
        {
            return &found->second;
        }
    }
    return nullptr;
}

const Interpreter::Slot *Interpreter::FindVariable(std::string_view name) const
{
    return const_cast<Interpreter *>(this)->FindVariable(name);
}

const Value *Interpreter::Variable(std::string_view name) const
{
    const Slot *variable = FindVariable(name);
    return variable != nullptr && !variable->row ? &variable->value : nullptr;
}

bool Interpreter::IsRow(std::string_view name) const
{
    const Slot *variable = FindVariable(name);
    return variable != nullptr && variable->row;
}

const Value *Interpreter::Field(std::string_view row, std::string_view field) const
{
    const Slot *variable = FindVariable(row);
    if (variable == nullptr || !variable->row)
    {
        return nullptr;
    }
    for (std::size_t i = 0; i < variable->fields.size(); ++i)
    {
        if (variable->fields[i] == field)
        {
            return &variable->values[i];
        }
    }
    return nullptr;
}

const Status *Interpreter::CaughtError() const
{
    const Frame &frame = *frames_.back();
    return frame.caught.empty() ? nullptr : &frame.caught.back();
}

const RoutineSchema *Interpreter::Function(std::string_view name) const
{
    const RoutineSchema *routine = database_.FindRoutine(name);
    return routine != nullptr && routine->is_function ? routine : nullptr;
}

// ----- Statements ---------------------------------------------------------------------------

const Value *Interpreter::Parameter(std::uint32_t offset) const
{
    // Only the prepared statement's own text has the parameters, not a routine's body.
    if (parameters_ == nullptr || frames_.size() > 1)
    {
        return nullptr;
    }
    return parameters_->At(offset);
}

bool Interpreter::HasNoScriptNames() const noexcept
{
    if (frames_.size() != 1 || !frames_[0]->caught.empty())
    {
        return false;
    }
    return std::all_of(frames_[0]->blocks.begin(), frames_[0]->blocks.end(),
                       [](const auto &block) { return block.empty(); });
}

Status Interpreter::Execute(const SyntaxNode *statement, const ResultSink &emit,
                            const StatementParameters *parameters)
{
    parameters_ = parameters;
    Result<Flow> ran = Run(statement, emit);
    parameters_ = nullptr;
    MAPSQL_ASSIGN_OR_RETURN(const Flow flow, std::move(ran));
    switch (flow)
    {
    case Flow::kBreak:
        return Status(ErrorCode::kSyntaxError, "BREAK can only be used inside a loop");
    case Flow::kContinue:
        return Status(ErrorCode::kSyntaxError, "CONTINUE can only be used inside a loop");
    case Flow::kNext:
    case Flow::kReturn:
        break;
    }
    return Status::Ok();
}

Result<Interpreter::Flow> Interpreter::Run(const SyntaxNode *statement, const ResultSink &emit)
{
    const auto located = [&](Status status)
    {
        // Point an error without a place at the statement it came from.
        return std::move(status).WithSpan(statement->Span());
    };
    Status status;
    switch (statement->Kind())
    {
    case NodeKind::kLetStmt:
        status = Let(statement);
        break;
    case NodeKind::kSetVariableStmt:
        status = Set(statement);
        break;
    case NodeKind::kIfStmt:
        return RunIf(statement, emit);
    case NodeKind::kWhileStmt:
        return RunWhile(statement, emit);
    case NodeKind::kForStmt:
        return RunFor(statement, emit);
    case NodeKind::kTryStmt:
        return RunTry(statement, emit);
    case NodeKind::kBreakStmt:
        return Flow::kBreak;
    case NodeKind::kContinueStmt:
        return Flow::kContinue;
    case NodeKind::kReturnStmt:
    {
        Result<Flow> flow = Return(statement);
        if (!flow.IsOk())
        {
            return located(std::move(flow).GetStatus());
        }
        return flow;
    }
    case NodeKind::kRaiseStmt:
        status = Raise(statement);
        break;
    case NodeKind::kCallStmt:
        status = Call(statement, emit);
        break;
    case NodeKind::kCreateFunctionStmt:
    case NodeKind::kCreateProcedureStmt:
        status = CreateRoutine(statement, emit);
        break;
    case NodeKind::kDropRoutineStmt:
        status = DropRoutine(statement, emit);
        break;
    default:
    {
        Result<StatementResult> result = run_(statement, this);
        if (!result.IsOk())
        {
            return std::move(result).GetStatus();
        }
        emit(std::move(*result));
        return Flow::kNext;
    }
    }
    if (!status.IsOk())
    {
        return status.Code() == ErrorCode::kRaised ? status : located(std::move(status));
    }
    return Flow::kNext;
}

Result<Interpreter::Flow> Interpreter::RunBlock(const SyntaxNode *block, const ResultSink &emit)
{
    BlockGuard guard(*frames_.back());
    for (const SyntaxNode *statement : Statements(block))
    {
        MAPSQL_ASSIGN_OR_RETURN(const Flow flow, Run(statement, emit));
        if (flow != Flow::kNext)
        {
            return flow;
        }
    }
    return Flow::kNext;
}

Result<Value> Interpreter::Evaluate(const SyntaxNode *expr, const LogicalType *type,
                                    std::string_view target)
{
    Binder binder(database_, this);
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, binder.BindExpression(ast::Expr(expr)));
    MAPSQL_RETURN_IF_ERROR(CheckPrivileges(database_, *bound));
    if (type != nullptr)
    {
        MAPSQL_ASSIGN_OR_RETURN(bound, ConvertForAssignment(std::move(bound), *type, target));
    }
    ExecutionContext context(&database_, ExecutorPlanRunner());
    context.SetFunctionCaller([this](std::string_view name, std::span<const Value> arguments)
                              { return CallFunction(name, arguments); });
    return EvaluateConstant(*bound, context);
}

// IF and WHILE conditions, like WHERE, hold only when TRUE: NULL counts as FALSE.
Result<bool> Interpreter::Condition(const SyntaxNode *expr, std::string_view clause)
{
    Binder binder(database_, this);
    MAPSQL_ASSIGN_OR_RETURN(ExprPtr bound, binder.BindExpression(ast::Expr(expr), true, clause));
    MAPSQL_RETURN_IF_ERROR(CheckPrivileges(database_, *bound));
    ExecutionContext context(&database_, ExecutorPlanRunner());
    context.SetFunctionCaller([this](std::string_view name, std::span<const Value> arguments)
                              { return CallFunction(name, arguments); });
    MAPSQL_ASSIGN_OR_RETURN(const Value value, EvaluateConstant(*bound, context));
    return !value.IsNull() && value.GetBoolean();
}

Status Interpreter::Let(const SyntaxNode *statement)
{
    const std::string name = NameOf(statement);
    const std::vector<const SyntaxNode *> exprs = Expressions(statement);
    if (name.empty() || exprs.empty())
    {
        return Status(ErrorCode::kSyntaxError, "LET needs a name and a value");
    }
    std::optional<LogicalType> type;
    if (const SyntaxNode *type_name = statement->ChildOfKind(NodeKind::kTypeName))
    {
        MAPSQL_ASSIGN_OR_RETURN(type, TypeOf(type_name));
    }
    auto &block = frames_.back()->blocks.back();
    if (block.contains(name))
    {
        return Status(ErrorCode::kAlreadyExists,
                      "the variable " + name + " is already declared in this block");
    }
    MAPSQL_ASSIGN_OR_RETURN(Value value,
                            Evaluate(exprs[0], type ? &*type : nullptr, "the variable " + name));
    if (!type)
    {
        if (!value.Type().IsValid())
        {
            return Status(ErrorCode::kTypeError, "LET " + name +
                                                     " = NULL needs a type, as in LET " + name +
                                                     " INTEGER = NULL");
        }
        type = value.Type();
    }
    Slot variable;
    variable.type = *type;
    variable.value = value.IsNull() ? Value::Null(*type) : std::move(value);
    block.emplace(name, std::move(variable));
    return Status::Ok();
}

Status Interpreter::Set(const SyntaxNode *statement)
{
    const std::string name = NameOf(statement);
    const std::vector<const SyntaxNode *> exprs = Expressions(statement);
    if (name.empty() || exprs.empty())
    {
        return Status(ErrorCode::kSyntaxError, "SET needs a name and a value");
    }
    Slot *variable = FindVariable(name);
    if (variable == nullptr)
    {
        return Status(ErrorCode::kNotFound,
                      "there is no variable " + name + "; declare it with LET");
    }
    if (variable->row)
    {
        return Status(ErrorCode::kTypeError, name + " is a FOR loop's row, which SET can't change");
    }
    const LogicalType type = variable->type;
    MAPSQL_ASSIGN_OR_RETURN(Value value, Evaluate(exprs[0], &type, "the variable " + name));
    // Evaluating may have called functions, but they run in frames of their own, so `variable`
    // still points into this frame's blocks.
    variable = FindVariable(name);
    variable->value = value.IsNull() ? Value::Null(type) : std::move(value);
    return Status::Ok();
}

Result<Interpreter::Flow> Interpreter::RunIf(const SyntaxNode *statement, const ResultSink &emit)
{
    const std::vector<const SyntaxNode *> exprs = Expressions(statement);
    if (exprs.empty())
    {
        return Status(ErrorCode::kSyntaxError, "IF needs a condition");
    }
    MAPSQL_ASSIGN_OR_RETURN(const bool holds, Condition(exprs[0], "IF"));
    if (holds)
    {
        return RunBlock(statement->ChildOfKind(NodeKind::kBlock), emit);
    }
    for (const SyntaxNode *branch : statement->ChildrenOfKind(NodeKind::kElseIfBranch))
    {
        const std::vector<const SyntaxNode *> conditions = Expressions(branch);
        if (conditions.empty())
        {
            return Status(ErrorCode::kSyntaxError, "ELSEIF needs a condition");
        }
        MAPSQL_ASSIGN_OR_RETURN(const bool branch_holds, Condition(conditions[0], "ELSEIF"));
        if (branch_holds)
        {
            return RunBlock(branch->ChildOfKind(NodeKind::kBlock), emit);
        }
    }
    if (const SyntaxNode *otherwise = statement->ChildOfKind(NodeKind::kElseBranch))
    {
        return RunBlock(otherwise->ChildOfKind(NodeKind::kBlock), emit);
    }
    return Flow::kNext;
}

Result<Interpreter::Flow> Interpreter::RunWhile(const SyntaxNode *statement, const ResultSink &emit)
{
    const std::vector<const SyntaxNode *> exprs = Expressions(statement);
    if (exprs.empty())
    {
        return Status(ErrorCode::kSyntaxError, "WHILE needs a condition");
    }
    const SyntaxNode *body = statement->ChildOfKind(NodeKind::kBlock);
    while (true)
    {
        MAPSQL_RETURN_IF_ERROR(database_.CheckRunning()); // a script runs long only in loops
        MAPSQL_ASSIGN_OR_RETURN(const bool holds, Condition(exprs[0], "WHILE"));
        if (!holds)
        {
            return Flow::kNext;
        }
        MAPSQL_ASSIGN_OR_RETURN(const Flow flow, RunBlock(body, emit));
        if (flow == Flow::kBreak)
        {
            return Flow::kNext;
        }
        if (flow == Flow::kReturn)
        {
            return flow;
        }
    }
}

// FOR over a query reads all of its rows first, so the body may change the tables it reads.
// FOR over a range evaluates both bounds once and counts up, both bounds included.
Result<Interpreter::Flow> Interpreter::RunFor(const SyntaxNode *statement, const ResultSink &emit)
{
    const std::string name = NameOf(statement);
    const SyntaxNode *body = statement->ChildOfKind(NodeKind::kBlock);
    const auto iterate = [&](Slot variable) -> Result<Flow>
    {
        MAPSQL_RETURN_IF_ERROR(database_.CheckRunning());
        BlockGuard guard(*frames_.back());
        frames_.back()->blocks.back().emplace(name, std::move(variable));
        return RunBlock(body, emit);
    };
    if (const SyntaxNode *range = statement->ChildOfKind(NodeKind::kForRange))
    {
        const std::vector<const SyntaxNode *> bounds = Expressions(range);
        if (bounds.size() != 2)
        {
            return Status(ErrorCode::kSyntaxError, "FOR needs two bounds: FOR i IN 1 TO 10");
        }
        const LogicalType bigint = LogicalType::BigInt();
        MAPSQL_ASSIGN_OR_RETURN(const Value low, Evaluate(bounds[0], &bigint, "a FOR bound"));
        MAPSQL_ASSIGN_OR_RETURN(const Value high, Evaluate(bounds[1], &bigint, "a FOR bound"));
        if (low.IsNull() || high.IsNull())
        {
            return Status(ErrorCode::kDataError, "a bound of FOR is NULL");
        }
        for (std::int64_t i = low.GetInteger(); i <= high.GetInteger(); ++i)
        {
            Slot variable;
            variable.type = bigint;
            variable.value = Value::BigInt(i);
            MAPSQL_ASSIGN_OR_RETURN(const Flow flow, iterate(std::move(variable)));
            if (flow == Flow::kBreak)
            {
                break;
            }
            if (flow == Flow::kReturn)
            {
                return flow;
            }
            if (i == std::numeric_limits<std::int64_t>::max())
            {
                break;
            }
        }
        return Flow::kNext;
    }
    const SyntaxNode *paren = statement->ChildOfKind(NodeKind::kParenQuery);
    const SyntaxNode *query = paren != nullptr ? paren->ChildOfKind(NodeKind::kQuery) : nullptr;
    if (query == nullptr)
    {
        return Status(ErrorCode::kSyntaxError, "FOR needs a query in parentheses or a range");
    }
    MAPSQL_ASSIGN_OR_RETURN(const StatementResult rows, run_(query, this));
    for (const std::vector<Value> &row : rows.rows)
    {
        Slot variable;
        variable.row = true;
        variable.fields = rows.columns;
        variable.values = row;
        MAPSQL_ASSIGN_OR_RETURN(const Flow flow, iterate(std::move(variable)));
        if (flow == Flow::kBreak)
        {
            break;
        }
        if (flow == Flow::kReturn)
        {
            return flow;
        }
    }
    return Flow::kNext;
}

Result<Interpreter::Flow> Interpreter::RunTry(const SyntaxNode *statement, const ResultSink &emit)
{
    // The block runs in a savepoint, so that a failure undoes everything it changed.
    MAPSQL_ASSIGN_OR_RETURN(const std::size_t savepoint, database_.Savepoint());
    Result<Flow> tried = RunBlock(statement->ChildOfKind(NodeKind::kBlock), emit);
    if (tried.IsOk() || !Catchable(tried.GetStatus()))
    {
        database_.Release(savepoint);
        return tried;
    }
    MAPSQL_RETURN_IF_ERROR(database_.RollbackTo(savepoint));
    database_.Release(savepoint);
    const SyntaxNode *handler = statement->ChildOfKind(NodeKind::kCatchBranch);
    if (handler == nullptr)
    {
        return Status(ErrorCode::kSyntaxError, "TRY needs a CATCH");
    }
    Frame &frame = *frames_.back();
    Status caught = tried.GetStatus();
    frame.caught.push_back(Status(caught.Code(), caught.Message()));
    Result<Flow> handled = RunBlock(handler->ChildOfKind(NodeKind::kBlock), emit);
    frames_.back()->caught.pop_back();
    return handled;
}

Result<Interpreter::Flow> Interpreter::Return(const SyntaxNode *statement)
{
    const Frame &frame = *frames_.back();
    const std::vector<const SyntaxNode *> exprs = Expressions(statement);
    if (frame.routine == nullptr)
    {
        return Status(ErrorCode::kSyntaxError,
                      "RETURN can only be used in a function or procedure");
    }
    if (!frame.routine->is_function)
    {
        if (!exprs.empty())
        {
            return Status(ErrorCode::kSyntaxError,
                          "a procedure's RETURN takes no value; functions return values");
        }
        return_value_ = Value();
        return Flow::kReturn;
    }
    if (exprs.empty())
    {
        return Status(ErrorCode::kSyntaxError,
                      "the function " + frame.routine->name + " must RETURN a value");
    }
    const LogicalType returns = frame.routine->returns;
    MAPSQL_ASSIGN_OR_RETURN(Value value,
                            Evaluate(exprs[0], &returns, "the result of " + frame.routine->name));
    return_value_ = value.IsNull() ? Value::Null(returns) : std::move(value);
    return Flow::kReturn;
}

// RAISE ends the script (or reaches the nearest CATCH) with the value's text as the message.
Status Interpreter::Raise(const SyntaxNode *statement)
{
    const std::vector<const SyntaxNode *> exprs = Expressions(statement);
    if (exprs.empty())
    {
        return Status(ErrorCode::kSyntaxError, "RAISE needs a message");
    }
    MAPSQL_ASSIGN_OR_RETURN(const Value value, Evaluate(exprs[0]));
    if (value.IsNull())
    {
        return Status(ErrorCode::kRaised, "NULL");
    }
    if (!CanCast(value.Type(), LogicalType::Text()))
    {
        return Status(ErrorCode::kTypeError, "RAISE needs a message it can turn into TEXT, not " +
                                                 value.Type().ToString());
    }
    MAPSQL_ASSIGN_OR_RETURN(const Value text, CastValue(value, LogicalType::Text()));
    return Status(ErrorCode::kRaised, std::string(text.GetBytes()));
}

Status Interpreter::Call(const SyntaxNode *statement, const ResultSink &emit)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, RoutineName(statement));
    const RoutineSchema *routine = database_.FindRoutine(name);
    if (routine == nullptr || routine->is_function)
    {
        return Status(ErrorCode::kNotFound,
                      routine != nullptr ? name +
                                               " is a function; use it in an expression, as in "
                                               "SELECT " +
                                               name + "(...)"
                                         : "there is no procedure " + name);
    }
    const SyntaxNode *list = statement->ChildOfKind(NodeKind::kArgList);
    const std::vector<const SyntaxNode *> arguments =
        list != nullptr ? Expressions(list) : std::vector<const SyntaxNode *>{};
    if (arguments.size() != routine->parameters.size())
    {
        return Status(ErrorCode::kTypeError,
                      "the procedure " + name + " takes " +
                          std::to_string(routine->parameters.size()) +
                          (routine->parameters.size() == 1 ? " argument" : " arguments") +
                          ", not " + std::to_string(arguments.size()));
    }
    std::vector<Value> values;
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        const RoutineParameter &parameter = routine->parameters[i];
        MAPSQL_ASSIGN_OR_RETURN(Value value,
                                Evaluate(arguments[i], &parameter.type,
                                         "the parameter " + parameter.name + " of " + name));
        values.push_back(std::move(value));
    }
    const RoutineSchema copy = *routine; // the call may replace or drop it
    return Invoke(copy, values, emit).GetStatus();
}

Result<Value> Interpreter::CallFunction(std::string_view name, std::span<const Value> arguments)
{
    const RoutineSchema *routine = Function(name);
    if (routine == nullptr)
    {
        return Status(ErrorCode::kNotFound, "there is no function " + std::string(name));
    }
    const RoutineSchema copy = *routine;
    return Invoke(copy, arguments, [](StatementResult) {});
}

Result<Value> Interpreter::Invoke(const RoutineSchema &routine, std::span<const Value> arguments,
                                  const ResultSink &emit)
{
    if (frames_.size() > kMaxCallDepth)
    {
        return Status(ErrorCode::kResourceExhausted,
                      "functions and procedures call each other more than " +
                          std::to_string(kMaxCallDepth) + " deep");
    }
    // The body, parsed once per text.
    auto &cached = bodies_[routine.name];
    if (cached.second == nullptr || cached.first != routine.body)
    {
        MAPSQL_ASSIGN_OR_RETURN(SyntaxTree tree, ParseScript(routine.body));
        if (tree.HasErrors())
        {
            return Status(ErrorCode::kCorruption, "the body of " + routine.name + " doesn't parse");
        }
        cached = {routine.body, std::make_shared<SyntaxTree>(std::move(tree))};
    }
    const std::shared_ptr<SyntaxTree> body = cached.second;
    auto frame = std::make_unique<Frame>();
    frame->routine = &routine;
    frame->blocks.emplace_back();
    for (std::size_t i = 0; i < arguments.size(); ++i)
    {
        Slot parameter;
        parameter.type = routine.parameters[i].type;
        parameter.value = arguments[i].IsNull() ? Value::Null(parameter.type) : arguments[i];
        frame->blocks.back().emplace(routine.parameters[i].name, std::move(parameter));
    }
    frames_.push_back(std::move(frame));
    return_value_ = Value();
    Result<Flow> flow = Flow::kNext;
    for (const SyntaxNode *statement : ast::Script(body->Root()).Statements())
    {
        flow = Run(statement, emit);
        if (!flow.IsOk() || *flow != Flow::kNext)
        {
            break;
        }
    }
    frames_.pop_back();
    const std::string what =
        std::string(routine.is_function ? "the function " : "the procedure ") + routine.name;
    if (!flow.IsOk())
    {
        // The error's place is in the body's text, not the statement being run: say where
        // instead. A RAISE's message stays as it was.
        const Status &status = flow.GetStatus();
        if (status.Code() == ErrorCode::kRaised || status.Message().starts_with("in "))
        {
            return Status(status.Code(), status.Message());
        }
        return Status(status.Code(), "in " + what + ": " + status.Message());
    }
    if (*flow == Flow::kBreak || *flow == Flow::kContinue)
    {
        return Status(ErrorCode::kSyntaxError, "in " + what + ": " +
                                                   (*flow == Flow::kBreak ? "BREAK" : "CONTINUE") +
                                                   " can only be used inside a loop");
    }
    if (routine.is_function && *flow != Flow::kReturn)
    {
        return Status(ErrorCode::kDataError, what + " ended without RETURN");
    }
    return return_value_;
}

Status Interpreter::CreateRoutine(const SyntaxNode *statement, const ResultSink &emit)
{
    if (!database_.Allowed(database_.User(), "", Privilege::kCreate))
    {
        return PermissionDenied(database_.User(), "CREATE in this database");
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, RoutineName(statement));
    RoutineSchema routine;
    routine.name = name;
    routine.is_function = statement->Kind() == NodeKind::kCreateFunctionStmt;
    const char *kind = routine.is_function ? "function" : "procedure";
    if (IsBuiltIn(name))
    {
        return Status(ErrorCode::kAlreadyExists, name + " is a built-in function");
    }
    if (const SyntaxNode *list = statement->ChildOfKind(NodeKind::kParamList))
    {
        for (const SyntaxNode *parameter : list->ChildrenOfKind(NodeKind::kParam))
        {
            RoutineParameter declared{NameOf(parameter), {}};
            MAPSQL_ASSIGN_OR_RETURN(declared.type,
                                    TypeOf(parameter->ChildOfKind(NodeKind::kTypeName)));
            for (const RoutineParameter &earlier : routine.parameters)
            {
                if (earlier.name == declared.name)
                {
                    return Status(ErrorCode::kAlreadyExists,
                                  "the parameter " + declared.name + " appears twice");
                }
            }
            routine.parameters.push_back(std::move(declared));
        }
    }
    if (routine.is_function)
    {
        const SyntaxNode *returns = statement->ChildOfKind(NodeKind::kReturnsClause);
        if (returns == nullptr)
        {
            return Status(ErrorCode::kSyntaxError, "a function needs RETURNS and a type");
        }
        MAPSQL_ASSIGN_OR_RETURN(routine.returns, TypeOf(returns->ChildOfKind(NodeKind::kTypeName)));
    }
    const SyntaxNode *body = statement->ChildOfKind(NodeKind::kRoutineBody);
    const SyntaxNode *block = body != nullptr ? body->ChildOfKind(NodeKind::kBlock) : nullptr;
    if (block == nullptr)
    {
        return Status(ErrorCode::kSyntaxError, std::string("a ") + kind + " needs a body");
    }
    if (routine.is_function)
    {
        if (const SyntaxNode *forbidden = ForbiddenInFunction(block))
        {
            std::string text(forbidden->Text());
            if (text.size() > 40)
            {
                text = text.substr(0, 40) + "...";
            }
            return Status(ErrorCode::kNotSupported,
                          "a function can't run `" + text +
                              "`: functions only compute values (procedures may change data)")
                .WithSpan(forbidden->Span());
        }
    }
    routine.body = std::string(block->Text());
    const bool replace = statement->ChildOfKind(NodeKind::kOrReplace) != nullptr;
    if (const RoutineSchema *existing = database_.FindRoutine(name); existing != nullptr)
    {
        if (!replace)
        {
            return Status(ErrorCode::kAlreadyExists,
                          std::string(existing->is_function ? "the function " : "the procedure ") +
                              name + " already exists");
        }
        if (existing->is_function != routine.is_function)
        {
            return Status(ErrorCode::kAlreadyExists,
                          name + " is a " + (existing->is_function ? "function" : "procedure") +
                              "; OR REPLACE can't turn it into a " + kind);
        }
        // Replacing is dropping: for the owner or a superuser.
        if (!database_.IsSuperuser(database_.User()) &&
            database_.Owner(OwnedKind::kRoutine, name) != database_.User())
        {
            return PermissionDenied(database_.User(),
                                    std::string("replace the ") + kind + " " + name);
        }
        MAPSQL_RETURN_IF_ERROR(database_.DropRoutine(name));
    }
    const bool is_function = routine.is_function;
    const std::string created = routine.name;
    MAPSQL_RETURN_IF_ERROR(database_.CreateRoutine(std::move(routine)));
    if (database_.User())
    {
        MAPSQL_RETURN_IF_ERROR(database_.SetOwner(OwnedKind::kRoutine, created, database_.User()));
    }
    emit(StatementResult{
        {}, {}, {}, std::nullopt, is_function ? "CREATE FUNCTION" : "CREATE PROCEDURE"});
    return Status::Ok();
}

Status Interpreter::DropRoutine(const SyntaxNode *statement, const ResultSink &emit)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string name, RoutineName(statement));
    // DROP FUNCTION or DROP PROCEDURE: the word after DROP.
    bool function = true;
    for (const SyntaxElement &child : statement->Children())
    {
        if (child.token != nullptr && child.token->Kind() == TokenKind::kName)
        {
            std::string word(child.token->Text());
            std::transform(
                word.begin(), word.end(), word.begin(), [](char c)
                { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
            function = word == "function";
            break;
        }
    }
    const char *kind = function ? "function" : "procedure";
    const RoutineSchema *routine = database_.FindRoutine(name);
    if (routine == nullptr || routine->is_function != function)
    {
        if (statement->ChildOfKind(NodeKind::kIfExists) != nullptr && routine == nullptr)
        {
            emit(StatementResult{{},
                                 {},
                                 {},
                                 std::nullopt,
                                 std::string("the ") + kind + " " + name +
                                     " doesn't exist; nothing to do"});
            return Status::Ok();
        }
        return Status(ErrorCode::kNotFound,
                      routine != nullptr
                          ? name + " is a " + (routine->is_function ? "function" : "procedure") +
                                "; use DROP " + (routine->is_function ? "FUNCTION" : "PROCEDURE")
                          : std::string("there is no ") + kind + " " + name);
    }
    if (!database_.IsSuperuser(database_.User()) &&
        database_.Owner(OwnedKind::kRoutine, name) != database_.User())
    {
        return PermissionDenied(database_.User(), std::string("DROP the ") + kind + " " + name);
    }
    MAPSQL_RETURN_IF_ERROR(database_.DropRoutine(name));
    bodies_.erase(name);
    emit(StatementResult{{}, {}, {}, std::nullopt, function ? "DROP FUNCTION" : "DROP PROCEDURE"});
    return Status::Ok();
}

} // namespace mapsql
