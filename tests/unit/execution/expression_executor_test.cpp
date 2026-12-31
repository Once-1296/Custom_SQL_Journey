#include "execution/expression_executor.h"

#include "execution/functions.h"
#include "planner/logical_plan.h"

#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <string>
#include <vector>

// These tests cover what evaluating batches adds to the expression semantics: selections, which
// parts of an expression run for which rows, column references, enclosing rows and subqueries.
// The semantics of each operator are specified by the golden files in tests/expressions/.

namespace mapsql
{
namespace
{

// ----- Building expressions -------------------------------------------------------------------

constexpr std::uint32_t kInputTable = 7; // the table index of the test input's columns

ExprPtr Constant(Value value, SourceSpan span = {})
{
    return std::make_unique<BoundConstant>(std::move(value), span);
}

ExprPtr Int(std::int64_t value)
{
    return Constant(Value::BigInt(value));
}

// Column `column` of the input, which the tests name x, y, ... in that order.
ExprPtr Column(std::uint32_t column, LogicalType type = LogicalType::BigInt())
{
    return std::make_unique<BoundColumnRef>(ColumnBinding{kInputTable, column}, type,
                                            std::string(1, static_cast<char>('x' + column)));
}

ExprPtr X()
{
    return Column(0);
}

ExprPtr Binary(BinaryOp op, ExprPtr left, ExprPtr right, SourceSpan span = {})
{
    LogicalType type = IsComparison(op) || op == BinaryOp::kAnd || op == BinaryOp::kOr
                           ? LogicalType::Boolean()
                           : left->Type();
    return std::make_unique<BoundBinary>(op, std::move(left), std::move(right), type, span);
}

ExprPtr Case(ExprPtr condition, ExprPtr result, ExprPtr otherwise)
{
    const LogicalType type = result->Type();
    std::vector<ExprPtr> children;
    children.push_back(std::move(condition));
    children.push_back(std::move(result));
    children.push_back(std::move(otherwise));
    return std::make_unique<BoundCase>(std::move(children), type);
}

ExprPtr InList(ExprPtr operand, std::vector<ExprPtr> list, bool negated = false)
{
    list.insert(list.begin(), std::move(operand));
    return std::make_unique<BoundInList>(std::move(list), negated);
}

std::vector<ExprPtr> List(ExprPtr a, ExprPtr b)
{
    std::vector<ExprPtr> list;
    list.push_back(std::move(a));
    list.push_back(std::move(b));
    return list;
}

ExprPtr Subquery(SubqueryKind kind, bool correlated, LogicalType type, ExprPtr operand = nullptr)
{
    std::vector<ExprPtr> children;
    if (operand != nullptr)
    {
        children.push_back(std::move(operand));
    }
    return std::make_unique<BoundSubquery>(kind, std::make_unique<SingleRowPlan>(),
                                           std::move(children), type, correlated);
}

// ----- Inputs and results ---------------------------------------------------------------------

Value Null()
{
    return Value::Null(LogicalType::BigInt());
}

// A batch with the given columns, each a list of BIGINT values or NULLs.
DataChunk Input(std::vector<std::vector<Value>> columns)
{
    DataChunk chunk;
    for (const std::vector<Value> &values : columns)
    {
        Vector column(values.empty() ? LogicalType::BigInt() : values[0].Type());
        for (const Value &value : values)
        {
            column.Append(value);
        }
        chunk.size = values.size();
        chunk.columns.push_back(std::move(column));
    }
    return chunk;
}

std::vector<ColumnBinding> Layout(std::size_t columns)
{
    std::vector<ColumnBinding> layout;
    for (std::uint32_t i = 0; i < columns; ++i)
    {
        layout.push_back({kInputTable, i});
    }
    return layout;
}

// "TYPE: v1, v2, ..." for the selected rows of the result, or "error: message".
std::string Evaluate(const BoundExpr &expr, const DataChunk &input, const Selection &rows,
                     ExecutionContext &context)
{
    const std::vector<ColumnBinding> layout = Layout(input.columns.size());
    Result<ExpressionEvaluator> evaluator = ExpressionEvaluator::Create(expr, layout, context);
    if (!evaluator.IsOk())
    {
        return "error: " + evaluator.GetStatus().Message();
    }
    const Result<const Vector *> result = evaluator->Evaluate(input, rows);
    if (!result.IsOk())
    {
        return "error: " + result.GetStatus().Message();
    }
    std::string text = (*result)->Type().ToString() + ":";
    for (std::size_t i = 0; i < rows.Count(); ++i)
    {
        text += (i > 0 ? ", " : " ") + (*result)->GetValue(rows[i]).ToString();
    }
    return text;
}

std::string Evaluate(const BoundExpr &expr, const DataChunk &input)
{
    ExecutionContext context;
    return Evaluate(expr, input, Selection::All(input.size), context);
}

constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();

// ----- Columns and selections -----------------------------------------------------------------

TEST(ExpressionEvaluatorTest, AColumnReferenceReturnsTheInputColumnItself)
{
    const DataChunk input = Input({{Value::BigInt(1)}, {Value::BigInt(2)}});
    const ExprPtr y = Column(1);
    ExecutionContext context;
    const std::vector<ColumnBinding> layout = Layout(2);
    Result<ExpressionEvaluator> evaluator = ExpressionEvaluator::Create(*y, layout, context);
    ASSERT_TRUE(evaluator.IsOk());
    const Result<const Vector *> result = evaluator->Evaluate(input);
    ASSERT_TRUE(result.IsOk());
    EXPECT_EQ(*result, &input.columns[1]);
}

TEST(ExpressionEvaluatorTest, ComputesOnlyTheSelectedRows)
{
    // x + 1 would overflow on the middle row, which isn't selected.
    const DataChunk input = Input({{Value::BigInt(1), Value::BigInt(kMax), Value::BigInt(3)}});
    const ExprPtr expr = Binary(BinaryOp::kAdd, X(), Int(1));
    ExecutionContext context;
    EXPECT_EQ(Evaluate(*expr, input, Selection::Of({0, 2}), context), "BIGINT: 2, 4");
    EXPECT_EQ(Evaluate(*expr, input, Selection::All(3), context),
              "error: 9223372036854775807 + 1 is out of range for BIGINT "
              "(-9223372036854775808 to 9223372036854775807)");
}

TEST(ExpressionEvaluatorTest, EvaluatesTheSameBatchAgainAndTheNextBatch)
{
    const ExprPtr expr = Binary(BinaryOp::kMultiply, X(), Int(10));
    ExecutionContext context;
    const std::vector<ColumnBinding> layout = Layout(1);
    Result<ExpressionEvaluator> evaluator = ExpressionEvaluator::Create(*expr, layout, context);
    ASSERT_TRUE(evaluator.IsOk());
    const DataChunk first = Input({{Value::BigInt(1), Null(), Value::BigInt(3)}});
    const DataChunk second = Input({{Value::BigInt(-2)}});
    for (int round = 0; round < 2; ++round)
    {
        const Result<const Vector *> a = evaluator->Evaluate(first);
        ASSERT_TRUE(a.IsOk());
        EXPECT_EQ((*a)->GetValue(0), Value::BigInt(10));
        EXPECT_TRUE((*a)->IsNull(1));
        EXPECT_EQ((*a)->GetValue(2), Value::BigInt(30));
        const Result<const Vector *> b = evaluator->Evaluate(second);
        ASSERT_TRUE(b.IsOk());
        EXPECT_EQ((*b)->GetValue(0), Value::BigInt(-20));
    }
}

// x > 0 OR TRUE over batches of 2, 1 and 2 rows: in the middle one x > 0 decides every row, so
// the constant isn't evaluated there. The third batch's second row must still read TRUE (the
// SQLite differential found it NULL: the constant's rows counted as filled past the batch before).
TEST(ExpressionEvaluatorTest, AConstantSkippedOnASmallerBatchFillsTheRowsABiggerOneBringsBack)
{
    const ExprPtr expr = Binary(BinaryOp::kOr, Binary(BinaryOp::kGreater, X(), Int(0)),
                                Constant(Value::Boolean(true)));
    ExecutionContext context;
    const std::vector<ColumnBinding> layout = Layout(1);
    Result<ExpressionEvaluator> evaluator = ExpressionEvaluator::Create(*expr, layout, context);
    ASSERT_TRUE(evaluator.IsOk());
    const std::vector<DataChunk> batches = {Input({{Value::BigInt(-1), Value::BigInt(-2)}}),
                                            Input({{Value::BigInt(5)}}),
                                            Input({{Value::BigInt(-3), Value::BigInt(-4)}})};
    for (const DataChunk &batch : batches)
    {
        const Result<const Vector *> result = evaluator->Evaluate(batch);
        ASSERT_TRUE(result.IsOk());
        for (std::size_t row = 0; row < batch.size; ++row)
        {
            EXPECT_EQ((*result)->GetValue(row), Value::Boolean(true)) << "row " << row;
        }
    }
}

TEST(ExpressionEvaluatorTest, AConstantHasItsValueOnEveryRow)
{
    const DataChunk input = Input({{Value::BigInt(1), Value::BigInt(2), Value::BigInt(3)}});
    EXPECT_EQ(Evaluate(*Constant(Value::Text("hi")), input), "TEXT: hi, hi, hi");
    EXPECT_EQ(Evaluate(*Constant(Value()), input), "NULL: NULL, NULL, NULL");
}

TEST(ExpressionEvaluatorTest, AnExpressionWithoutColumnsWorksOnABatchWithoutColumns)
{
    DataChunk one_row;
    one_row.size = 1;
    EXPECT_EQ(Evaluate(*Binary(BinaryOp::kAdd, Int(1), Int(2)), one_row), "BIGINT: 3");
}

TEST(ExpressionEvaluatorTest, AColumnTheInputLacksIsAnInternalError)
{
    const DataChunk input = Input({{Value::BigInt(1)}});
    const BoundColumnRef w(ColumnBinding{kInputTable, 3}, LogicalType::BigInt(), "w");
    EXPECT_EQ(Evaluate(w, input), "error: the input has no column w (#7.3)");
}

TEST(ExpressionEvaluatorTest, AnAggregateLeftInAnExpressionIsAnInternalError)
{
    std::vector<ExprPtr> arguments;
    arguments.push_back(X());
    const BoundAggregate sum(AggregateKind::kSum, std::move(arguments), false,
                             LogicalType::BigInt());
    const DataChunk input = Input({{Value::BigInt(1)}});
    EXPECT_EQ(Evaluate(sum, input), "error: the aggregate sum(x) was left in an expression");
}

// ----- What runs for which rows ---------------------------------------------------------------

TEST(ExpressionEvaluatorTest, CaseEvaluatesEachResultOnlyForTheRowsItGivesTheValueOf)
{
    // CASE WHEN x = 0 THEN 0 ELSE 100 / x END never divides by zero.
    const ExprPtr expr = Case(Binary(BinaryOp::kEqual, X(), Int(0)), Int(0),
                              Binary(BinaryOp::kDivide, Int(100), X()));
    const DataChunk input =
        Input({{Value::BigInt(0), Value::BigInt(5), Null(), Value::BigInt(-4)}});
    EXPECT_EQ(Evaluate(*expr, input), "BIGINT: 0, 20, NULL, -25");
}

TEST(ExpressionEvaluatorTest, CaseTriesConditionsInOrder)
{
    // CASE WHEN x > 10 THEN 2 WHEN x > 0 THEN 1 ELSE 0 END
    std::vector<ExprPtr> children;
    children.push_back(Binary(BinaryOp::kGreater, X(), Int(10)));
    children.push_back(Int(2));
    children.push_back(Binary(BinaryOp::kGreater, X(), Int(0)));
    children.push_back(Int(1));
    children.push_back(Int(0));
    const BoundCase expr(std::move(children), LogicalType::BigInt());
    const DataChunk input =
        Input({{Value::BigInt(50), Value::BigInt(5), Value::BigInt(-5), Null()}});
    EXPECT_EQ(Evaluate(expr, input), "BIGINT: 2, 1, 0, 0");
}

TEST(ExpressionEvaluatorTest, AndEvaluatesItsRightSideOnlyWhereTheLeftIsNotFalse)
{
    // x <> 0 AND 100 / x > 10
    const ExprPtr expr =
        Binary(BinaryOp::kAnd, Binary(BinaryOp::kNotEqual, X(), Int(0)),
               Binary(BinaryOp::kGreater, Binary(BinaryOp::kDivide, Int(100), X()), Int(10)));
    const DataChunk input = Input({{Value::BigInt(0), Value::BigInt(5), Value::BigInt(50)}});
    EXPECT_EQ(Evaluate(*expr, input), "BOOLEAN: FALSE, TRUE, FALSE");
}

TEST(ExpressionEvaluatorTest, OrEvaluatesItsRightSideOnlyWhereTheLeftIsNotTrue)
{
    // x = 0 OR 100 / x > 10
    const ExprPtr expr =
        Binary(BinaryOp::kOr, Binary(BinaryOp::kEqual, X(), Int(0)),
               Binary(BinaryOp::kGreater, Binary(BinaryOp::kDivide, Int(100), X()), Int(10)));
    const DataChunk input = Input({{Value::BigInt(0), Value::BigInt(5), Value::BigInt(50)}});
    EXPECT_EQ(Evaluate(*expr, input), "BOOLEAN: TRUE, TRUE, FALSE");
}

TEST(ExpressionEvaluatorTest, AndAndOrUseThreeValuedLogicOnEveryRowOfABatch)
{
    // Every pair of TRUE, FALSE and NULL, as the types chapter's table lists them.
    const Value t = Value::Boolean(true);
    const Value f = Value::Boolean(false);
    const Value n = Value::Null(LogicalType::Boolean());
    const DataChunk input = Input({{t, t, t, f, f, f, n, n, n}, {t, f, n, t, f, n, t, f, n}});
    const LogicalType boolean = LogicalType::Boolean();
    EXPECT_EQ(Evaluate(*Binary(BinaryOp::kAnd, Column(0, boolean), Column(1, boolean)), input),
              "BOOLEAN: TRUE, FALSE, NULL, FALSE, FALSE, FALSE, NULL, FALSE, NULL");
    EXPECT_EQ(Evaluate(*Binary(BinaryOp::kOr, Column(0, boolean), Column(1, boolean)), input),
              "BOOLEAN: TRUE, TRUE, TRUE, TRUE, FALSE, NULL, TRUE, NULL, NULL");
}

TEST(ExpressionEvaluatorTest, InEvaluatesEachElementOnlyWhereNoEarlierOneMatched)
{
    // x IN (1, 20 / (x - 1)): the division only runs where x isn't 1.
    const ExprPtr expr = InList(
        X(),
        List(Int(1), Binary(BinaryOp::kDivide, Int(20), Binary(BinaryOp::kSubtract, X(), Int(1)))));
    const DataChunk input = Input({{Value::BigInt(1), Value::BigInt(5), Value::BigInt(3)}});
    EXPECT_EQ(Evaluate(*expr, input), "BOOLEAN: TRUE, TRUE, FALSE");
}

TEST(ExpressionEvaluatorTest, InIsNullWithoutAMatchWhenTheOperandOrAnElementIsNull)
{
    const DataChunk input = Input({{Value::BigInt(1), Value::BigInt(2), Null()}});
    EXPECT_EQ(Evaluate(*InList(X(), List(Int(1), Constant(Null()))), input),
              "BOOLEAN: TRUE, NULL, NULL");
    EXPECT_EQ(Evaluate(*InList(X(), List(Int(1), Constant(Null())), true), input),
              "BOOLEAN: FALSE, NULL, NULL");
    EXPECT_EQ(Evaluate(*InList(X(), List(Int(1), Int(3)), true), input),
              "BOOLEAN: FALSE, TRUE, NULL");
}

TEST(ExpressionEvaluatorTest, AFunctionIsNullWhereAnArgumentIsNullAndItsKernelSeesTheOtherRows)
{
    // abs() of the smallest BIGINT fails, so the kernel must not see the NULL row's payload.
    std::vector<ExprPtr> arguments;
    arguments.push_back(X());
    const BoundFunction abs(*FindScalarFunction("abs"), std::move(arguments),
                            LogicalType::BigInt());
    const DataChunk input = Input({{Value::BigInt(-3), Null(), Value::BigInt(4)}});
    EXPECT_EQ(Evaluate(abs, input), "BIGINT: 3, NULL, 4");
}

TEST(ExpressionEvaluatorTest, LikeCompilesEachPatternItMeets)
{
    const LogicalType text = LogicalType::Text();
    std::vector<ExprPtr> children;
    children.push_back(Column(0, text));
    children.push_back(Column(1, text));
    const BoundLike like(std::move(children), false);
    const DataChunk input = Input(
        {{Value::Text("apple"), Value::Text("apple"), Value::Text("berry"), Value::Text("kiwi")},
         {Value::Text("a%"), Value::Text("b%"), Value::Text("b%"), Value::Text("_i_i")}});
    EXPECT_EQ(Evaluate(like, input), "BOOLEAN: TRUE, FALSE, TRUE, TRUE");
}

// ----- Errors ---------------------------------------------------------------------------------

TEST(ExpressionEvaluatorTest, AnErrorPointsAtTheOperationThatFailed)
{
    // (x + 1) / (x - 1), with spans as the binder would set them for "(x + 1) / (x - 1)".
    const ExprPtr expr =
        Binary(BinaryOp::kDivide, Binary(BinaryOp::kAdd, X(), Int(1), SourceSpan{1, 5}),
               Binary(BinaryOp::kSubtract, X(), Int(1), SourceSpan{12, 5}), SourceSpan{0, 17});
    ExecutionContext context;
    const std::vector<ColumnBinding> layout = Layout(1);
    Result<ExpressionEvaluator> evaluator = ExpressionEvaluator::Create(*expr, layout, context);
    ASSERT_TRUE(evaluator.IsOk());

    const Result<const Vector *> division = evaluator->Evaluate(Input({{Value::BigInt(1)}}));
    EXPECT_EQ(division.GetStatus().Message(), "division by zero");
    EXPECT_EQ(division.GetStatus().Span(), (SourceSpan{0, 17}));

    const Result<const Vector *> overflow = evaluator->Evaluate(Input({{Value::BigInt(kMax)}}));
    EXPECT_EQ(overflow.GetStatus().Code(), ErrorCode::kDataError);
    EXPECT_EQ(overflow.GetStatus().Span(), (SourceSpan{1, 5}));
}

// ----- Enclosing rows and subqueries ----------------------------------------------------------

// A plan runner for tests: each run calls `produce` with the context, and passes the batches it
// returns to the consumer until it says stop. It counts runs and the batches consumed.
struct FakeRunner
{
    std::function<std::vector<DataChunk>(ExecutionContext &)> produce;
    int runs = 0;
    int batches_consumed = 0;

    PlanRunner Runner()
    {
        return [this](const LogicalPlan &, ExecutionContext &context, BatchConsumer consume,
                      std::unique_ptr<KeptRun> *) -> Status
        {
            ++runs;
            for (const DataChunk &batch : produce(context))
            {
                ++batches_consumed;
                MAPSQL_ASSIGN_OR_RETURN(const bool more, consume(batch));
                if (!more)
                {
                    break;
                }
            }
            return Status::Ok();
        };
    }
};

// The batches a subquery returns: one per list, each of one BIGINT column.
std::vector<DataChunk> Batches(std::vector<std::vector<Value>> batches)
{
    std::vector<DataChunk> chunks;
    for (std::vector<Value> &values : batches)
    {
        chunks.push_back(Input({std::move(values)}));
    }
    return chunks;
}

TEST(ExpressionEvaluatorTest, AnOuterColumnReadsTheEnclosingQuerysCurrentRow)
{
    // x + o, where o is column 0 of the enclosing query (depth 1).
    const ExprPtr outer = std::make_unique<BoundColumnRef>(
        ColumnBinding{3, 0}, LogicalType::BigInt(), "o", SourceSpan{}, 1);
    const ExprPtr expr = Binary(BinaryOp::kAdd, X(), outer->Clone());
    const DataChunk outer_rows = Input({{Value::BigInt(100), Value::BigInt(200)}});
    const std::vector<ColumnBinding> outer_layout = {{3, 0}};
    ExecutionContext context;
    context.PushOuterRow({&outer_rows, 1, outer_layout});
    const DataChunk input = Input({{Value::BigInt(1), Value::BigInt(2)}});
    EXPECT_EQ(Evaluate(*expr, input, Selection::All(2), context), "BIGINT: 201, 202");
}

TEST(ExpressionEvaluatorTest, AnUncorrelatedSubqueryRunsOnceForAllBatches)
{
    FakeRunner runner{[](ExecutionContext &) { return Batches({{Value::BigInt(42)}}); }};
    ExecutionContext context(nullptr, runner.Runner());
    const ExprPtr expr =
        Binary(BinaryOp::kAdd, X(), Subquery(SubqueryKind::kScalar, false, LogicalType::BigInt()));
    const std::vector<ColumnBinding> layout = Layout(1);
    Result<ExpressionEvaluator> evaluator = ExpressionEvaluator::Create(*expr, layout, context);
    ASSERT_TRUE(evaluator.IsOk());
    for (int batch = 0; batch < 3; ++batch)
    {
        const Result<const Vector *> result =
            evaluator->Evaluate(Input({{Value::BigInt(1), Value::BigInt(2)}}));
        ASSERT_TRUE(result.IsOk());
        EXPECT_EQ((*result)->GetValue(1), Value::BigInt(44));
    }
    EXPECT_EQ(runner.runs, 1);
}

TEST(ExpressionEvaluatorTest, ACorrelatedSubqueryRunsForEachRowAndSeesThatRow)
{
    // The subquery returns ten times the enclosing row's x.
    FakeRunner runner{[](ExecutionContext &context)
                      {
                          const OuterRow &row = context.OuterRows().back();
                          const Value x = row.chunk->columns[0].GetValue(row.row);
                          return Batches({{x.IsNull() ? x : Value::BigInt(x.GetInteger() * 10)}});
                      }};
    ExecutionContext context(nullptr, runner.Runner());
    const ExprPtr expr = Subquery(SubqueryKind::kScalar, true, LogicalType::BigInt());
    const DataChunk input = Input({{Value::BigInt(1), Value::BigInt(2), Value::BigInt(3)}});
    EXPECT_EQ(Evaluate(*expr, input, Selection::Of({0, 2}), context), "BIGINT: 10, 30");
    EXPECT_EQ(runner.runs, 2);
    EXPECT_TRUE(context.OuterRows().empty());
}

TEST(ExpressionEvaluatorTest, AScalarSubqueryIsNullWithoutRowsAndAnErrorWithSeveral)
{
    const DataChunk input = Input({{Value::BigInt(1)}});
    const ExprPtr expr = Subquery(SubqueryKind::kScalar, false, LogicalType::BigInt());

    FakeRunner empty{[](ExecutionContext &) { return Batches({{}, {}}); }};
    ExecutionContext no_rows(nullptr, empty.Runner());
    EXPECT_EQ(Evaluate(*expr, input, Selection::All(1), no_rows), "BIGINT: NULL");

    FakeRunner two{[](ExecutionContext &)
                   { return Batches({{Value::BigInt(1)}, {Value::BigInt(2)}}); }};
    ExecutionContext two_rows(nullptr, two.Runner());
    EXPECT_EQ(Evaluate(*expr, input, Selection::All(1), two_rows),
              "error: a subquery used as a value returned more than one row");
}

TEST(ExpressionEvaluatorTest, ExistsStopsTheSubqueryAtItsFirstRow)
{
    FakeRunner runner{[](ExecutionContext &)
                      { return Batches({{}, {Value::BigInt(1)}, {Value::BigInt(2)}}); }};
    ExecutionContext context(nullptr, runner.Runner());
    const ExprPtr expr = Subquery(SubqueryKind::kExists, false, LogicalType::Boolean());
    EXPECT_EQ(Evaluate(*expr, Input({{Value::BigInt(1)}}), Selection::All(1), context),
              "BOOLEAN: TRUE");
    EXPECT_EQ(runner.batches_consumed, 2);

    FakeRunner nothing{[](ExecutionContext &) { return Batches({}); }};
    ExecutionContext empty(nullptr, nothing.Runner());
    EXPECT_EQ(Evaluate(*expr, Input({{Value::BigInt(1)}}), Selection::All(1), empty),
              "BOOLEAN: FALSE");
}

TEST(ExpressionEvaluatorTest, InASubqueryIsNullWithoutAMatchWhenTheSubqueryHadANull)
{
    const DataChunk input = Input({{Value::BigInt(1), Value::BigInt(2), Null()}});
    FakeRunner with_null{[](ExecutionContext &)
                         { return Batches({{Value::BigInt(1)}, {Null(), Value::BigInt(5)}}); }};
    ExecutionContext context(nullptr, with_null.Runner());
    EXPECT_EQ(Evaluate(*Subquery(SubqueryKind::kIn, false, LogicalType::Boolean(), X()), input,
                       Selection::All(3), context),
              "BOOLEAN: TRUE, NULL, NULL");
    EXPECT_EQ(Evaluate(*Subquery(SubqueryKind::kNotIn, false, LogicalType::Boolean(), X()), input,
                       Selection::All(3), context),
              "BOOLEAN: FALSE, NULL, NULL");

    FakeRunner without_null{[](ExecutionContext &) { return Batches({{Value::BigInt(1)}}); }};
    ExecutionContext no_null(nullptr, without_null.Runner());
    EXPECT_EQ(Evaluate(*Subquery(SubqueryKind::kNotIn, false, LogicalType::Boolean(), X()), input,
                       Selection::All(3), no_null),
              "BOOLEAN: FALSE, TRUE, NULL");
}

TEST(ExpressionEvaluatorTest, InAnEmptySubqueryIsFalseEvenForNull)
{
    FakeRunner runner{[](ExecutionContext &) { return Batches({}); }};
    ExecutionContext context(nullptr, runner.Runner());
    const DataChunk input = Input({{Value::BigInt(1), Null()}});
    EXPECT_EQ(Evaluate(*Subquery(SubqueryKind::kIn, false, LogicalType::Boolean(), X()), input,
                       Selection::All(2), context),
              "BOOLEAN: FALSE, FALSE");
    EXPECT_EQ(Evaluate(*Subquery(SubqueryKind::kNotIn, false, LogicalType::Boolean(), X()), input,
                       Selection::All(2), context),
              "BOOLEAN: TRUE, TRUE");
}

TEST(ExpressionEvaluatorTest, ASubqueryWithoutAnExecutorIsAnInternalError)
{
    const ExprPtr expr = Subquery(SubqueryKind::kExists, false, LogicalType::Boolean());
    EXPECT_EQ(Evaluate(*expr, Input({{Value::BigInt(1)}})),
              "error: subqueries can't run without an executor");
}

TEST(ExpressionEvaluatorTest, ASubqueryDoesNotRunForNoRows)
{
    FakeRunner runner{[](ExecutionContext &) { return Batches({}); }};
    ExecutionContext context(nullptr, runner.Runner());
    // x <> x AND EXISTS (...): the left side is never NULL here, and FALSE on every row.
    const ExprPtr expr = Binary(BinaryOp::kAnd, Binary(BinaryOp::kNotEqual, X(), X()),
                                Subquery(SubqueryKind::kExists, false, LogicalType::Boolean()));
    EXPECT_EQ(Evaluate(*expr, Input({{Value::BigInt(1)}}), Selection::All(1), context),
              "BOOLEAN: FALSE");
    EXPECT_EQ(runner.runs, 0);
}

// ----- Helpers --------------------------------------------------------------------------------

TEST(EvaluateConstantTest, EvaluatesAnExpressionForOneRow)
{
    ExecutionContext context;
    const Result<Value> value =
        EvaluateConstant(*Binary(BinaryOp::kMultiply, Int(6), Int(7)), context);
    ASSERT_TRUE(value.IsOk());
    EXPECT_EQ(*value, Value::BigInt(42));
    EXPECT_EQ(
        EvaluateConstant(*Binary(BinaryOp::kModulo, Int(6), Int(0)), context).GetStatus().Message(),
        "division by zero");
}

Vector Conditions(std::initializer_list<std::optional<bool>> values)
{
    Vector condition(LogicalType::Boolean());
    for (const std::optional<bool> value : values)
    {
        condition.Append(value ? Value::Boolean(*value) : Value::Null(LogicalType::Boolean()));
    }
    return condition;
}

TEST(KeepTrueTest, KeepsTheRowsWhereTheConditionIsTrue)
{
    const Vector condition = Conditions({true, false, std::nullopt, true, true});
    Selection rows = Selection::Of({1, 2, 3, 4});
    KeepTrue(condition, rows);
    ASSERT_EQ(rows.Count(), 2u);
    EXPECT_EQ(rows[0], 3u);
    EXPECT_EQ(rows[1], 4u);
}

TEST(KeepTrueTest, AllRowsStayAllWhenEveryOneIsTrue)
{
    Selection rows = Selection::All(3);
    KeepTrue(Conditions({true, true, true}), rows);
    EXPECT_TRUE(rows.IsAll());
    EXPECT_EQ(rows.Count(), 3u);
}

TEST(KeepTrueTest, AllRowsBecomeAListWhenOneIsNotTrue)
{
    Selection rows = Selection::All(5);
    KeepTrue(Conditions({true, true, std::nullopt, false, true}), rows);
    EXPECT_FALSE(rows.IsAll());
    ASSERT_EQ(rows.Count(), 3u);
    EXPECT_EQ(rows[0], 0u);
    EXPECT_EQ(rows[1], 1u);
    EXPECT_EQ(rows[2], 4u);
}

TEST(KeepTrueTest, ASelectionUsedAgainStartsFromAllItsRows)
{
    Selection rows = Selection::All(3);
    KeepTrue(Conditions({false, true, false}), rows);
    ASSERT_EQ(rows.Count(), 1u);
    rows.SelectAll(4);
    KeepTrue(Conditions({true, false, true, true}), rows);
    ASSERT_EQ(rows.Count(), 3u);
    EXPECT_EQ(rows[0], 0u);
    EXPECT_EQ(rows[1], 2u);
    EXPECT_EQ(rows[2], 3u);
}

} // namespace
} // namespace mapsql
