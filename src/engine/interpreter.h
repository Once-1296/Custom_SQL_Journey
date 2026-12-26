#pragma once

// The scripting runtime (docs/reference/statements.md, "Scripting"): variables, IF, WHILE, FOR,
// BREAK, CONTINUE, RETURN, RAISE, TRY ... CATCH, and functions and procedures written in SQL.
//
// The interpreter walks the parsed statements. Statements of other kinds (queries, changes,
// definitions) go to the session, with the interpreter as their ScriptNames, so the binder sees
// the variables: each statement is bound when it runs, and a variable binds as a constant with
// its current value. Every result a statement produces, at any depth, goes to the sink.
//
// Variables live in blocks: a LET lasts until the end of the block it is in (an IF, WHILE, FOR
// or TRY body, a routine's body), and top-level LETs last for the session. A function or
// procedure runs in a frame of its own, seeing only its parameters and its own variables.
// Functions may read but not change data; procedures may do anything.

#include "binder/expression_binder.h"
#include "catalog/database.h"
#include "common/status.h"
#include "engine/parameters.h"
#include "parser/syntax_tree.h"
#include "types/value.h"

#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

struct StatementResult;
using ResultSink = std::function<void(StatementResult)>;

class Interpreter final : public ScriptNames
{
public:
    // Runs a statement that isn't a scripting one (or a query node, for FOR), with the script's
    // names; the session provides this.
    using StatementRunner =
        std::function<Result<StatementResult>(const SyntaxNode *statement, const ScriptNames *)>;

    Interpreter(Database &database, StatementRunner run);
    ~Interpreter() override;

    // Runs one statement of any kind, passing what it produces to `emit`. `parameters` are a
    // prepared statement's values, which its parameter tokens bind to (not those of routine
    // bodies it calls).
    Status Execute(const SyntaxNode *statement, const ResultSink &emit,
                   const StatementParameters *parameters = nullptr);

    // Calls a function written in SQL; ExecutionContext's FunctionCaller.
    Result<Value> CallFunction(std::string_view name, std::span<const Value> arguments);

    // ScriptNames
    const Value *Variable(std::string_view name) const override;
    bool IsRow(std::string_view name) const override;
    const Value *Field(std::string_view row, std::string_view field) const override;
    const Status *CaughtError() const override;
    const RoutineSchema *Function(std::string_view name) const override;
    const Value *Parameter(std::uint32_t offset) const override;
    // Whether no variable, FOR row or caught error is in scope: then a statement's binding
    // depends on nothing of the script's, and its plan can be kept.
    bool HasNoScriptNames() const noexcept;

private:
    enum class Flow
    {
        kNext,
        kBreak,
        kContinue,
        kReturn,
    };

    struct Slot;
    struct Frame;
    struct BlockGuard;

    Result<Flow> Run(const SyntaxNode *statement, const ResultSink &emit);
    Result<Flow> RunBlock(const SyntaxNode *block, const ResultSink &emit);
    Result<Flow> RunIf(const SyntaxNode *statement, const ResultSink &emit);
    Result<Flow> RunWhile(const SyntaxNode *statement, const ResultSink &emit);
    Result<Flow> RunFor(const SyntaxNode *statement, const ResultSink &emit);
    Result<Flow> RunTry(const SyntaxNode *statement, const ResultSink &emit);
    Status Let(const SyntaxNode *statement);
    Status Set(const SyntaxNode *statement);
    Result<Flow> Return(const SyntaxNode *statement);
    Status Raise(const SyntaxNode *statement);
    Status Call(const SyntaxNode *statement, const ResultSink &emit);
    Status CreateRoutine(const SyntaxNode *statement, const ResultSink &emit);
    Status DropRoutine(const SyntaxNode *statement, const ResultSink &emit);

    // Binds an expression with the script's names (converted to `type` if given, as an
    // assignment to `target`) and evaluates it.
    Result<Value> Evaluate(const SyntaxNode *expr, const LogicalType *type = nullptr,
                           std::string_view target = {});
    Result<bool> Condition(const SyntaxNode *expr, std::string_view clause);
    // Runs a routine's body in a frame of its own; a function's RETURN value, or NULL.
    Result<Value> Invoke(const RoutineSchema &routine, std::span<const Value> arguments,
                         const ResultSink &emit);

    Slot *FindVariable(std::string_view name);
    const Slot *FindVariable(std::string_view name) const;

    Database &database_;
    StatementRunner run_;
    std::vector<std::unique_ptr<Frame>> frames_; // frames_[0] is the session's
    Value return_value_;
    const StatementParameters *parameters_ = nullptr;
    // Routine bodies, parsed once: by name, with the text they were parsed from.
    std::map<std::string, std::pair<std::string, std::shared_ptr<SyntaxTree>>, std::less<>> bodies_;
};

} // namespace mapsql
