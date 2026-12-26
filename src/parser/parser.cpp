#include "parser/parser.h"

#include "parser/lexer.h"

#include <algorithm>
#include <cassert>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mapsql
{
namespace
{

// Binding powers for expressions: a higher number binds tighter. These follow the precedence
// table in docs/reference/expressions.md.
enum BindingPower : int
{
    kLowest = 0,
    kOrPower = 10,
    kAndPower = 20,
    kNotPower = 30,
    kIsPower = 40,
    kComparisonPower = 50,
    kPredicatePower = 60, // BETWEEN, IN, LIKE
    kConcatPower = 70,
    kBitOrPower = 80,
    kBitXorPower = 90,
    kBitAndPower = 100,
    kShiftPower = 110,
    kAdditivePower = 120,
    kMultiplicativePower = 130,
    kUnaryPower = 140,
    kPowerPower = 150, // **
    kCastPower = 160,
};

struct InfixOperator
{
    int power;
    bool right_to_left; // only **
};

std::optional<InfixOperator> BinaryOperator(TokenKind kind)
{
    switch (kind)
    {
    case TokenKind::kKwOr:
        return InfixOperator{kOrPower, false};
    case TokenKind::kKwAnd:
        return InfixOperator{kAndPower, false};
    case TokenKind::kEqual:
    case TokenKind::kNotEqual:
    case TokenKind::kLess:
    case TokenKind::kLessEqual:
    case TokenKind::kGreater:
    case TokenKind::kGreaterEqual:
        return InfixOperator{kComparisonPower, false};
    case TokenKind::kConcat:
        return InfixOperator{kConcatPower, false};
    case TokenKind::kPipe:
        return InfixOperator{kBitOrPower, false};
    case TokenKind::kCaret:
        return InfixOperator{kBitXorPower, false};
    case TokenKind::kAmpersand:
        return InfixOperator{kBitAndPower, false};
    case TokenKind::kShiftLeft:
    case TokenKind::kShiftRight:
        return InfixOperator{kShiftPower, false};
    case TokenKind::kPlus:
    case TokenKind::kMinus:
        return InfixOperator{kAdditivePower, false};
    case TokenKind::kStar:
    case TokenKind::kSlash:
    case TokenKind::kPercent:
        return InfixOperator{kMultiplicativePower, false};
    case TokenKind::kStarStar:
        return InfixOperator{kPowerPower, true};
    default:
        return std::nullopt;
    }
}

// Levels whose operators can't be chained: `a < b < c` is an error.
bool IsNonChaining(int power)
{
    return power == kComparisonPower || power == kPredicatePower || power == kIsPower;
}

char ToLowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// True if `text` is `word` in any letter case; `word` must be lowercase.
bool IsWord(std::string_view text, std::string_view word)
{
    if (text.size() != word.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (ToLowerAscii(text[i]) != word[i])
        {
            return false;
        }
    }
    return true;
}

std::string Backticked(std::string_view text)
{
    std::string out = "`";
    out += text;
    out += '`';
    return out;
}

class Parser
{
public:
    Parser(std::string_view source, const std::vector<Token> &tokens, Arena &arena)
        : source_(source), tokens_(tokens), builder_(arena)
    {
        for (std::size_t i = 0; i < tokens_.size(); ++i)
        {
            const TokenKind kind = tokens_[i].kind;
            // Lexer error tokens are skipped like trivia: the lexer already reported them.
            if (!IsTrivia(kind) && kind != TokenKind::kError)
            {
                significant_.push_back(i);
            }
        }
        assert(!significant_.empty() && tokens_.back().kind == TokenKind::kEndOfInput);
    }

    void ParseScriptRoot()
    {
        builder_.StartNode(NodeKind::kScript); // leading trivia belongs inside the root
        while (!AtEnd())
        {
            if (At(TokenKind::kSemicolon))
            {
                Bump(); // an empty statement
                continue;
            }
            ParseStatement(true);
        }
        FinishRoot();
    }

    void ParseExpressionRoot()
    {
        builder_.StartNode(NodeKind::kScript); // leading trivia belongs inside the root
        ParseExpr(kLowest);
        if (!AtEnd())
        {
            ErrorExpected("the end of the expression");
            StartNode(NodeKind::kError);
            while (!AtEnd())
            {
                Bump();
            }
            FinishNode();
        }
        FinishRoot();
    }

    const GreenNode *Finish() { return builder_.Finish(); }
    std::vector<Diagnostic> TakeDiagnostics() { return std::move(diagnostics_); }
    bool EndedEarly() const { return ended_early_; }

private:
    // ----- The token cursor --------------------------------------------------------------

    const Token &TokenAt(std::size_t n) const
    {
        const std::size_t index = std::min(position_ + n, significant_.size() - 1);
        return tokens_[significant_[index]];
    }
    TokenKind Nth(std::size_t n) const { return TokenAt(n).kind; }
    TokenKind Current() const { return Nth(0); }
    std::string_view TextAt(std::size_t n) const { return TokenAt(n).Text(source_); }
    bool At(TokenKind kind) const { return Current() == kind; }
    bool AtEnd() const { return Current() == TokenKind::kEndOfInput; }
    bool NthIsName(std::size_t n) const
    {
        return Nth(n) == TokenKind::kName || Nth(n) == TokenKind::kQuotedName;
    }
    // A contextual keyword: an unquoted name spelled `word` (lowercase) in any letter case.
    bool NthIsWord(std::size_t n, std::string_view word) const
    {
        return Nth(n) == TokenKind::kName && IsWord(TextAt(n), word);
    }
    bool AtWord(std::string_view word) const { return NthIsWord(0, word); }
    bool NthStartsQuery(std::size_t n) const
    {
        const TokenKind kind = Nth(n);
        return kind == TokenKind::kKwSelect || kind == TokenKind::kKwWith ||
               kind == TokenKind::kKwValues;
    }

    // Adds the trivia (and lexer error tokens) before the current token to the tree.
    void AddPendingTrivia()
    {
        const std::size_t until = significant_[position_];
        for (; next_token_ < until; ++next_token_)
        {
            AddTokenToTree(tokens_[next_token_]);
        }
    }

    void AddTokenToTree(const Token &token) { builder_.AddToken(token.kind, token.Text(source_)); }

    void Bump()
    {
        assert(!AtEnd() && "Bump() at the end of input");
        AddPendingTrivia();
        AddTokenToTree(tokens_[significant_[position_]]);
        next_token_ = significant_[position_] + 1;
        ++position_;
    }

    bool Eat(TokenKind kind)
    {
        if (!At(kind))
        {
            return false;
        }
        Bump();
        return true;
    }

    bool EatWord(std::string_view word)
    {
        if (!AtWord(word))
        {
            return false;
        }
        Bump();
        return true;
    }

    void StartNode(NodeKind kind)
    {
        AddPendingTrivia();
        builder_.StartNode(kind);
    }
    void FinishNode() { builder_.FinishNode(); }
    GreenBuilder::Checkpoint Checkpoint()
    {
        AddPendingTrivia();
        return builder_.MakeCheckpoint();
    }
    void StartNodeAt(GreenBuilder::Checkpoint checkpoint, NodeKind kind)
    {
        builder_.StartNodeAt(checkpoint, kind);
    }

    void FinishRoot()
    {
        // Whatever trails the last statement, and the end-of-input token, belong to the root.
        for (; next_token_ < tokens_.size(); ++next_token_)
        {
            AddTokenToTree(tokens_[next_token_]);
        }
        FinishNode();
    }

    // ----- Errors ------------------------------------------------------------------------

    std::string DescribeCurrent() const
    {
        if (AtEnd())
        {
            return "end of input";
        }
        std::string_view text = TextAt(0);
        if (text.size() > 24)
        {
            return Backticked(text.substr(0, 24)) + "…";
        }
        return Backticked(text);
    }

    // Reports a problem at the current token. At the end of input the problem points just past
    // the last token, and the tree is marked as having ended early.
    void Error(std::string message)
    {
        if (abandoned_)
        {
            return;
        }
        SourceSpan span = TokenAt(0).span;
        if (AtEnd())
        {
            ended_early_ = true;
            std::uint32_t end = 0;
            if (position_ > 0)
            {
                end = tokens_[significant_[position_ - 1]].span.End();
            }
            span = SourceSpan{end, 0};
        }
        // One problem per position: a second one there is almost always a consequence.
        if (!diagnostics_.empty() && diagnostics_.back().span.offset == span.offset)
        {
            return;
        }
        diagnostics_.push_back(Diagnostic{span, std::move(message)});
    }

    void ErrorExpected(std::string_view what)
    {
        Error("expected " + std::string(what) + ", found " + DescribeCurrent());
    }

    void Expect(TokenKind kind)
    {
        if (!Eat(kind))
        {
            ErrorExpected(Backticked(TokenKindName(kind)));
        }
    }

    void ExpectWord(std::string_view word)
    {
        if (!EatWord(word))
        {
            std::string upper(word);
            std::transform(upper.begin(), upper.end(), upper.begin(),
                           [](char c) { return static_cast<char>(c - 'a' + 'A'); });
            ErrorExpected(Backticked(upper));
        }
    }

    bool AtBlockEnd() const
    {
        return At(TokenKind::kKwEnd) || At(TokenKind::kKwElse) || AtWord("elseif") ||
               AtWord("catch");
    }

    // Nesting guard for the recursive parts of the grammar. Past the limit, the rest of the input
    // goes into one error node and parsing unwinds quietly.
    bool EnterNesting()
    {
        if (++depth_ <= kMaxNestingDepth)
        {
            return true;
        }
        --depth_;
        if (!abandoned_)
        {
            Error("nested too deeply (the limit is " + std::to_string(kMaxNestingDepth) +
                  " levels)");
            abandoned_ = true;
            StartNode(NodeKind::kError);
            while (!AtEnd())
            {
                Bump();
            }
            FinishNode();
        }
        return false;
    }
    void LeaveNesting() { --depth_; }

    // ----- Statements --------------------------------------------------------------------

    void ParseStatement(bool top_level)
    {
        switch (Current())
        {
        case TokenKind::kKwSelect:
        case TokenKind::kKwWith:
        case TokenKind::kKwValues:
        case TokenKind::kLeftParen:
            return ParseQueryStmt(top_level);
        case TokenKind::kKwInsert:
            return ParseInsert(top_level);
        case TokenKind::kKwUpdate:
            return ParseUpdate(top_level);
        case TokenKind::kKwDelete:
            return ParseDelete(top_level);
        case TokenKind::kKwCreate:
            return ParseCreate(top_level);
        case TokenKind::kKwDrop:
            return ParseDrop(top_level);
        case TokenKind::kKwAlter:
            return ParseAlter(top_level);
        case TokenKind::kKwSet:
            return ParseSetVariable(top_level);
        case TokenKind::kName:
            break;
        default:
            return UnknownStatement();
        }
        const std::string_view word = TextAt(0);
        using Handler = void (Parser::*)(bool);
        static constexpr std::pair<std::string_view, Handler> kWordStatements[] = {
            {"truncate", &Parser::ParseTruncate},
            {"vacuum", &Parser::ParseVacuum},
            {"begin", &Parser::ParseBegin},
            {"commit", &Parser::ParseCommit},
            {"rollback", &Parser::ParseRollback},
            {"savepoint", &Parser::ParseSavepoint},
            {"release", &Parser::ParseRelease},
            {"grant", &Parser::ParseGrant},
            {"revoke", &Parser::ParseRevoke},
            {"let", &Parser::ParseLet},
            {"if", &Parser::ParseIf},
            {"while", &Parser::ParseWhile},
            {"for", &Parser::ParseFor},
            {"break", &Parser::ParseBreak},
            {"continue", &Parser::ParseContinue},
            {"return", &Parser::ParseReturn},
            {"raise", &Parser::ParseRaise},
            {"try", &Parser::ParseTry},
            {"call", &Parser::ParseCall},
            {"show", &Parser::ParseShow},
            {"explain", &Parser::ParseExplain},
        };
        for (const auto &[name, handler] : kWordStatements)
        {
            if (IsWord(word, name))
            {
                return (this->*handler)(top_level);
            }
        }
        UnknownStatement();
    }

    // Reserved words that can only start a statement: error recovery stops at them, so after a
    // missing `;` the next statement still parses.
    bool AtStatementKeyword() const
    {
        switch (Current())
        {
        case TokenKind::kKwSelect:
        case TokenKind::kKwWith:
        case TokenKind::kKwValues:
        case TokenKind::kKwInsert:
        case TokenKind::kKwUpdate:
        case TokenKind::kKwDelete:
        case TokenKind::kKwCreate:
        case TokenKind::kKwDrop:
        case TokenKind::kKwAlter:
            return true;
        default:
            return false;
        }
    }

    void UnknownStatement()
    {
        ErrorExpected("a statement");
        if (AtEnd())
        {
            return;
        }
        // Skip to the end of the statement so the next one parses cleanly.
        StartNode(NodeKind::kError);
        do
        {
            Bump();
        } while (!AtEnd() && !At(TokenKind::kSemicolon) && !AtBlockEnd() && !AtStatementKeyword());
        FinishNode();
        Eat(TokenKind::kSemicolon);
    }

    // Ends a statement: its `;` (optional for the last statement of a script). Anything else
    // before the `;` is reported and skipped into an error node inside the statement.
    void ParseStatementEnd(bool top_level)
    {
        if (Eat(TokenKind::kSemicolon) || (top_level && AtEnd()))
        {
            return;
        }
        if (!top_level && AtBlockEnd())
        {
            ErrorExpected("`;`");
            return;
        }
        ErrorExpected("`;`");
        if (AtEnd() || AtStatementKeyword())
        {
            return; // a missing `;` before the next statement: nothing to skip
        }
        StartNode(NodeKind::kError);
        while (!AtEnd() && !At(TokenKind::kSemicolon) && (top_level || !AtBlockEnd()) &&
               !AtStatementKeyword())
        {
            Bump();
        }
        FinishNode();
        Eat(TokenKind::kSemicolon);
    }

    void ParseBlock()
    {
        StartNode(NodeKind::kBlock);
        if (EnterNesting())
        {
            while (!AtEnd() && !AtBlockEnd())
            {
                if (At(TokenKind::kSemicolon))
                {
                    Bump();
                    continue;
                }
                ParseStatement(false);
            }
            LeaveNesting();
        }
        FinishNode();
    }

    void ParseName()
    {
        if (NthIsName(0))
        {
            StartNode(NodeKind::kName);
            Bump();
            FinishNode();
            return;
        }
        ErrorExpected("a name");
    }

    void ParseNameChain()
    {
        StartNode(NodeKind::kNameChain);
        ParseName();
        while (At(TokenKind::kDot) && NthIsName(1))
        {
            Bump();
            ParseName();
        }
        FinishNode();
    }

    void ParseColumnList()
    {
        StartNode(NodeKind::kColumnList);
        Expect(TokenKind::kLeftParen);
        ParseName();
        while (Eat(TokenKind::kComma))
        {
            ParseName();
        }
        Expect(TokenKind::kRightParen);
        FinishNode();
    }

    void ParseTypeName()
    {
        StartNode(NodeKind::kTypeName);
        ParseName();
        if (Eat(TokenKind::kLeftParen))
        {
            Expect(TokenKind::kInteger);
            if (Eat(TokenKind::kComma))
            {
                Expect(TokenKind::kInteger);
            }
            Expect(TokenKind::kRightParen);
        }
        FinishNode();
    }

    void ParseIfNotExists()
    {
        if (AtWord("if") && Nth(1) == TokenKind::kKwNot && Nth(2) == TokenKind::kKwExists)
        {
            StartNode(NodeKind::kIfNotExists);
            Bump();
            Bump();
            Bump();
            FinishNode();
        }
    }

    void ParseIfExists()
    {
        if (AtWord("if") && Nth(1) == TokenKind::kKwExists)
        {
            StartNode(NodeKind::kIfExists);
            Bump();
            Bump();
            FinishNode();
        }
    }

    void ParseOrReplace()
    {
        if (At(TokenKind::kKwOr) && NthIsWord(1, "replace"))
        {
            StartNode(NodeKind::kOrReplace);
            Bump();
            Bump();
            FinishNode();
        }
    }

    // `[AS] name`. Without AS, only a name that can't start the next clause is an alias.
    void ParseOptionalAlias()
    {
        if (At(TokenKind::kKwAs))
        {
            StartNode(NodeKind::kAlias);
            Bump();
            ParseName();
            FinishNode();
        }
        else if (NthIsName(0) && !AtWord("returning"))
        {
            StartNode(NodeKind::kAlias);
            ParseName();
            FinishNode();
        }
    }

    // ----- Queries -----------------------------------------------------------------------

    void ParseQueryStmt(bool top_level)
    {
        StartNode(NodeKind::kQueryStmt);
        ParseQuery();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseQuery()
    {
        StartNode(NodeKind::kQuery);
        if (EnterNesting())
        {
            if (At(TokenKind::kKwWith))
            {
                ParseWithClause();
            }
            ParseCompound(0);
            if (At(TokenKind::kKwOrder))
            {
                StartNode(NodeKind::kOrderByClause);
                Bump();
                Expect(TokenKind::kKwBy);
                ParseOrderItem();
                while (Eat(TokenKind::kComma))
                {
                    ParseOrderItem();
                }
                FinishNode();
            }
            if (At(TokenKind::kKwLimit))
            {
                StartNode(NodeKind::kLimitClause);
                Bump();
                ParseExpr(kLowest);
                FinishNode();
            }
            if (At(TokenKind::kKwOffset))
            {
                StartNode(NodeKind::kOffsetClause);
                Bump();
                ParseExpr(kLowest);
                FinishNode();
            }
            LeaveNesting();
        }
        FinishNode();
    }

    void ParseWithClause()
    {
        StartNode(NodeKind::kWithClause);
        Bump(); // WITH
        EatWord("recursive");
        do
        {
            StartNode(NodeKind::kCte);
            ParseName();
            if (At(TokenKind::kLeftParen))
            {
                ParseColumnList();
            }
            Expect(TokenKind::kKwAs);
            Expect(TokenKind::kLeftParen);
            ParseQuery();
            Expect(TokenKind::kRightParen);
            FinishNode();
        } while (Eat(TokenKind::kComma));
        FinishNode();
    }

    // Set operations: INTERSECT (power 2) binds tighter than UNION and EXCEPT (power 1).
    void ParseCompound(int min_power)
    {
        const GreenBuilder::Checkpoint checkpoint = Checkpoint();
        ParseQueryOperand();
        while (true)
        {
            int power = 0;
            if (At(TokenKind::kKwUnion) || At(TokenKind::kKwExcept))
            {
                power = 1;
            }
            else if (At(TokenKind::kKwIntersect))
            {
                power = 2;
            }
            if (power == 0 || power * 2 < min_power)
            {
                return;
            }
            StartNodeAt(checkpoint, NodeKind::kSetOperation);
            Bump();
            Eat(TokenKind::kKwAll);
            ParseCompound(power * 2 + 1);
            FinishNode();
        }
    }

    void ParseQueryOperand()
    {
        if (At(TokenKind::kKwSelect))
        {
            return ParseSelectCore();
        }
        if (At(TokenKind::kKwValues))
        {
            StartNode(NodeKind::kValuesCore);
            Bump();
            do
            {
                ParseRow();
            } while (Eat(TokenKind::kComma));
            FinishNode();
            return;
        }
        if (At(TokenKind::kLeftParen))
        {
            StartNode(NodeKind::kParenQuery);
            Bump();
            ParseQuery();
            Expect(TokenKind::kRightParen);
            FinishNode();
            return;
        }
        ErrorExpected("`SELECT`, `VALUES` or `(`");
    }

    void ParseRow()
    {
        StartNode(NodeKind::kRow);
        Expect(TokenKind::kLeftParen);
        ParseExpr(kLowest);
        while (Eat(TokenKind::kComma))
        {
            ParseExpr(kLowest);
        }
        Expect(TokenKind::kRightParen);
        FinishNode();
    }

    void ParseSelectCore()
    {
        StartNode(NodeKind::kSelectCore);
        Bump(); // SELECT
        if (!Eat(TokenKind::kKwDistinct))
        {
            Eat(TokenKind::kKwAll);
        }
        ParseSelectItem();
        while (Eat(TokenKind::kComma))
        {
            ParseSelectItem();
        }
        if (At(TokenKind::kKwFrom))
        {
            StartNode(NodeKind::kFromClause);
            Bump();
            ParseTableRef();
            while (Eat(TokenKind::kComma))
            {
                ParseTableRef();
            }
            FinishNode();
        }
        if (At(TokenKind::kKwWhere))
        {
            ParseWhereClause();
        }
        if (At(TokenKind::kKwGroup))
        {
            StartNode(NodeKind::kGroupByClause);
            Bump();
            Expect(TokenKind::kKwBy);
            ParseExpr(kLowest);
            while (Eat(TokenKind::kComma))
            {
                ParseExpr(kLowest);
            }
            FinishNode();
        }
        if (At(TokenKind::kKwHaving))
        {
            StartNode(NodeKind::kHavingClause);
            Bump();
            ParseExpr(kLowest);
            FinishNode();
        }
        FinishNode();
    }

    void ParseWhereClause()
    {
        StartNode(NodeKind::kWhereClause);
        Bump(); // WHERE
        ParseExpr(kLowest);
        FinishNode();
    }

    void ParseSelectItem()
    {
        StartNode(NodeKind::kSelectItem);
        if (At(TokenKind::kStar))
        {
            StartNode(NodeKind::kWildcard);
            Bump();
            FinishNode();
        }
        else if (NthIsName(0) && Nth(1) == TokenKind::kDot && Nth(2) == TokenKind::kStar)
        {
            StartNode(NodeKind::kWildcard);
            ParseName();
            Bump(); // .
            Bump(); // *
            FinishNode();
        }
        else
        {
            ParseExpr(kLowest);
            ParseOptionalAlias();
        }
        FinishNode();
    }

    bool AtJoin() const
    {
        switch (Current())
        {
        case TokenKind::kKwJoin:
        case TokenKind::kKwInner:
        case TokenKind::kKwLeft:
        case TokenKind::kKwRight:
        case TokenKind::kKwFull:
        case TokenKind::kKwCross:
            return true;
        default:
            return false;
        }
    }

    void ParseTableRef()
    {
        if (!EnterNesting())
        {
            return;
        }
        const GreenBuilder::Checkpoint checkpoint = Checkpoint();
        ParseTablePrimary();
        while (AtJoin())
        {
            StartNodeAt(checkpoint, NodeKind::kJoin);
            const bool cross = At(TokenKind::kKwCross);
            if (cross)
            {
                Bump();
            }
            else if (At(TokenKind::kKwLeft) || At(TokenKind::kKwRight) || At(TokenKind::kKwFull))
            {
                Bump();
                Eat(TokenKind::kKwOuter);
            }
            else
            {
                Eat(TokenKind::kKwInner);
            }
            Expect(TokenKind::kKwJoin);
            ParseTablePrimary();
            if (!cross)
            {
                if (At(TokenKind::kKwOn))
                {
                    StartNode(NodeKind::kOnClause);
                    Bump();
                    ParseExpr(kLowest);
                    FinishNode();
                }
                else if (At(TokenKind::kKwUsing))
                {
                    StartNode(NodeKind::kUsingClause);
                    Bump();
                    ParseColumnList();
                    FinishNode();
                }
                else
                {
                    ErrorExpected("`ON` or `USING`");
                }
            }
            FinishNode();
        }
        LeaveNesting();
    }

    void ParseTablePrimary()
    {
        if (At(TokenKind::kLeftParen))
        {
            if (NthStartsQuery(1))
            {
                StartNode(NodeKind::kSubqueryRef);
                Bump();
                ParseQuery();
                Expect(TokenKind::kRightParen);
                ParseOptionalAlias();
                FinishNode();
            }
            else
            {
                StartNode(NodeKind::kParenJoin);
                Bump();
                ParseTableRef();
                Expect(TokenKind::kRightParen);
                FinishNode();
            }
            return;
        }
        if (NthIsName(0))
        {
            StartNode(NodeKind::kTableRef);
            ParseNameChain();
            ParseOptionalAlias();
            FinishNode();
            return;
        }
        ErrorExpected("a table name or `(`");
    }

    void ParseOrderItem()
    {
        StartNode(NodeKind::kOrderItem);
        ParseExpr(kLowest);
        if (!Eat(TokenKind::kKwAsc))
        {
            Eat(TokenKind::kKwDesc);
        }
        if (EatWord("nulls"))
        {
            if (!EatWord("first") && !EatWord("last"))
            {
                ErrorExpected("`FIRST` or `LAST`");
            }
        }
        FinishNode();
    }

    void ParseReturning()
    {
        if (!AtWord("returning"))
        {
            return;
        }
        StartNode(NodeKind::kReturningClause);
        Bump();
        ParseSelectItem();
        while (Eat(TokenKind::kComma))
        {
            ParseSelectItem();
        }
        FinishNode();
    }

    // ----- Changing data -----------------------------------------------------------------

    void ParseInsert(bool top_level)
    {
        StartNode(NodeKind::kInsertStmt);
        Bump(); // INSERT
        Expect(TokenKind::kKwInto);
        ParseNameChain();
        // `(a, b)` is a column list; `(SELECT ...)` is a query.
        if (At(TokenKind::kLeftParen) && !NthStartsQuery(1) && Nth(1) != TokenKind::kLeftParen)
        {
            ParseColumnList();
        }
        if (At(TokenKind::kKwDefault) && Nth(1) == TokenKind::kKwValues)
        {
            StartNode(NodeKind::kDefaultValues);
            Bump();
            Bump();
            FinishNode();
        }
        else
        {
            ParseQuery();
        }
        ParseReturning();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseUpdate(bool top_level)
    {
        StartNode(NodeKind::kUpdateStmt);
        Bump(); // UPDATE
        ParseNameChain();
        ParseOptionalAlias();
        Expect(TokenKind::kKwSet);
        do
        {
            StartNode(NodeKind::kAssignment);
            ParseName();
            Expect(TokenKind::kEqual);
            ParseExpr(kLowest);
            FinishNode();
        } while (Eat(TokenKind::kComma));
        if (At(TokenKind::kKwWhere))
        {
            ParseWhereClause();
        }
        ParseReturning();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseDelete(bool top_level)
    {
        StartNode(NodeKind::kDeleteStmt);
        Bump(); // DELETE
        Expect(TokenKind::kKwFrom);
        ParseNameChain();
        ParseOptionalAlias();
        if (At(TokenKind::kKwWhere))
        {
            ParseWhereClause();
        }
        ParseReturning();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseTruncate(bool top_level)
    {
        StartNode(NodeKind::kTruncateStmt);
        Bump(); // TRUNCATE
        Eat(TokenKind::kKwTable);
        ParseNameChain();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    // VACUUM [table]
    void ParseVacuum(bool top_level)
    {
        StartNode(NodeKind::kVacuumStmt);
        Bump(); // VACUUM
        if (NthIsName(0))
        {
            ParseNameChain();
        }
        ParseStatementEnd(top_level);
        FinishNode();
    }

    // ----- Tables, indexes and views -----------------------------------------------------

    void ParseCreate(bool top_level)
    {
        std::size_t i = 1;
        if (Nth(1) == TokenKind::kKwOr && NthIsWord(2, "replace"))
        {
            i = 3;
        }
        if (Nth(i) == TokenKind::kKwTable)
        {
            return ParseCreateTable(top_level);
        }
        if (Nth(i) == TokenKind::kKwUnique || NthIsWord(i, "index"))
        {
            return ParseCreateIndex(top_level);
        }
        if (NthIsWord(i, "view"))
        {
            return ParseCreateView(top_level);
        }
        if (NthIsWord(i, "user"))
        {
            return ParseCreateUserOrRole(top_level, NodeKind::kCreateUserStmt);
        }
        if (NthIsWord(i, "role"))
        {
            return ParseCreateUserOrRole(top_level, NodeKind::kCreateRoleStmt);
        }
        if (NthIsWord(i, "function") || NthIsWord(i, "procedure"))
        {
            return ParseCreateRoutine(top_level);
        }
        UnknownStatementAfter(
            "`TABLE`, `INDEX`, `VIEW`, `USER`, `ROLE`, `FUNCTION` or `PROCEDURE`");
    }

    // A statement whose first word is known but whose second isn't: reports what was expected
    // there and skips the whole statement, up to and including its `;`, as one error node.
    void UnknownStatementAfter(std::string_view expected)
    {
        StartNode(NodeKind::kError);
        Bump(); // CREATE or DROP
        ErrorExpected(expected);
        while (!AtEnd() && !At(TokenKind::kSemicolon) && !AtBlockEnd() && !AtStatementKeyword())
        {
            Bump();
        }
        FinishNode();
        Eat(TokenKind::kSemicolon);
    }

    void ParseCreateTable(bool top_level)
    {
        StartNode(NodeKind::kCreateTableStmt);
        Bump(); // CREATE
        Bump(); // TABLE
        ParseIfNotExists();
        ParseNameChain();
        Expect(TokenKind::kLeftParen);
        do
        {
            ParseTableElement();
        } while (Eat(TokenKind::kComma));
        Expect(TokenKind::kRightParen);
        if ((At(TokenKind::kKwWith) && NthIsWord(1, "layout")) || At(TokenKind::kKwUsing))
        {
            ParseLayoutClause();
        }
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseLayoutClause()
    {
        StartNode(NodeKind::kLayoutClause);
        if (Eat(TokenKind::kKwWith))
        {
            Bump(); // LAYOUT
            Expect(TokenKind::kString);
        }
        else
        {
            Bump(); // USING
            ParseName();
        }
        FinishNode();
    }

    bool AtTableConstraint() const
    {
        switch (Current())
        {
        case TokenKind::kKwConstraint:
        case TokenKind::kKwPrimary:
        case TokenKind::kKwUnique:
        case TokenKind::kKwCheck:
        case TokenKind::kKwForeign:
            return true;
        default:
            return false;
        }
    }

    void ParseTableElement()
    {
        if (AtTableConstraint())
        {
            return ParseTableConstraint();
        }
        ParseColumnDef();
    }

    void ParseColumnDef()
    {
        StartNode(NodeKind::kColumnDef);
        ParseName();
        ParseTypeName();
        while (ParseColumnConstraint())
        {
        }
        FinishNode();
    }

    void ParseConstraintName()
    {
        StartNode(NodeKind::kConstraintName);
        Bump(); // CONSTRAINT
        ParseName();
        FinishNode();
    }

    // One column constraint, if there is one here.
    bool ParseColumnConstraint()
    {
        const GreenBuilder::Checkpoint checkpoint = Checkpoint();
        const bool named = At(TokenKind::kKwConstraint);
        if (named)
        {
            ParseConstraintName();
        }
        switch (Current())
        {
        case TokenKind::kKwNot:
            StartNodeAt(checkpoint, NodeKind::kNotNullConstraint);
            Bump();
            Expect(TokenKind::kKwNull);
            break;
        case TokenKind::kKwNull:
            StartNodeAt(checkpoint, NodeKind::kNullConstraint);
            Bump();
            break;
        case TokenKind::kKwPrimary:
            StartNodeAt(checkpoint, NodeKind::kPrimaryKeyConstraint);
            Bump();
            ExpectWord("key");
            break;
        case TokenKind::kKwUnique:
            StartNodeAt(checkpoint, NodeKind::kUniqueConstraint);
            Bump();
            break;
        case TokenKind::kKwDefault:
            StartNodeAt(checkpoint, NodeKind::kDefaultConstraint);
            Bump();
            ParseExpr(kLowest);
            break;
        case TokenKind::kKwCheck:
            StartNodeAt(checkpoint, NodeKind::kCheckConstraint);
            Bump();
            Expect(TokenKind::kLeftParen);
            ParseExpr(kLowest);
            Expect(TokenKind::kRightParen);
            break;
        case TokenKind::kKwReferences:
            StartNodeAt(checkpoint, NodeKind::kForeignKeyConstraint);
            ParseReferences();
            break;
        default:
            if (named)
            {
                ErrorExpected("a constraint");
                // The orphaned CONSTRAINT name stays in the column definition.
            }
            return false;
        }
        FinishNode();
        return true;
    }

    void ParseTableConstraint()
    {
        const GreenBuilder::Checkpoint checkpoint = Checkpoint();
        if (At(TokenKind::kKwConstraint))
        {
            ParseConstraintName();
        }
        switch (Current())
        {
        case TokenKind::kKwPrimary:
            StartNodeAt(checkpoint, NodeKind::kPrimaryKeyConstraint);
            Bump();
            ExpectWord("key");
            ParseColumnList();
            break;
        case TokenKind::kKwUnique:
            StartNodeAt(checkpoint, NodeKind::kUniqueConstraint);
            Bump();
            ParseColumnList();
            break;
        case TokenKind::kKwCheck:
            StartNodeAt(checkpoint, NodeKind::kCheckConstraint);
            Bump();
            Expect(TokenKind::kLeftParen);
            ParseExpr(kLowest);
            Expect(TokenKind::kRightParen);
            break;
        case TokenKind::kKwForeign:
            StartNodeAt(checkpoint, NodeKind::kForeignKeyConstraint);
            Bump();
            ExpectWord("key");
            ParseColumnList();
            ParseReferences();
            break;
        default:
            StartNodeAt(checkpoint, NodeKind::kError);
            ErrorExpected("`PRIMARY KEY`, `UNIQUE`, `CHECK` or `FOREIGN KEY`");
            break;
        }
        FinishNode();
    }

    void ParseReferences()
    {
        StartNode(NodeKind::kReferences);
        Expect(TokenKind::kKwReferences);
        ParseNameChain();
        if (At(TokenKind::kLeftParen))
        {
            ParseColumnList();
        }
        while (At(TokenKind::kKwOn))
        {
            StartNode(NodeKind::kReferentialAction);
            Bump(); // ON
            if (!Eat(TokenKind::kKwDelete) && !Eat(TokenKind::kKwUpdate))
            {
                ErrorExpected("`DELETE` or `UPDATE`");
            }
            if (EatWord("cascade") || EatWord("restrict"))
            {
            }
            else if (Eat(TokenKind::kKwSet))
            {
                if (!Eat(TokenKind::kKwNull) && !Eat(TokenKind::kKwDefault))
                {
                    ErrorExpected("`NULL` or `DEFAULT`");
                }
            }
            else if (EatWord("no"))
            {
                ExpectWord("action");
            }
            else
            {
                ErrorExpected("`CASCADE`, `RESTRICT`, `SET NULL`, `SET DEFAULT` or `NO ACTION`");
            }
            FinishNode();
        }
        FinishNode();
    }

    void ParseDrop(bool top_level)
    {
        const TokenKind what = Nth(1);
        NodeKind kind = NodeKind::kError;
        bool allows_list = false;
        if (what == TokenKind::kKwTable)
        {
            kind = NodeKind::kDropTableStmt;
            allows_list = true;
        }
        else if (NthIsWord(1, "view"))
        {
            kind = NodeKind::kDropViewStmt;
            allows_list = true;
        }
        else if (NthIsWord(1, "index"))
        {
            kind = NodeKind::kDropIndexStmt;
        }
        else if (NthIsWord(1, "user"))
        {
            kind = NodeKind::kDropUserStmt;
        }
        else if (NthIsWord(1, "role"))
        {
            kind = NodeKind::kDropRoleStmt;
        }
        else if (NthIsWord(1, "function") || NthIsWord(1, "procedure"))
        {
            kind = NodeKind::kDropRoutineStmt;
        }
        if (kind == NodeKind::kError)
        {
            return UnknownStatementAfter(
                "`TABLE`, `VIEW`, `INDEX`, `USER`, `ROLE`, `FUNCTION` or `PROCEDURE`");
        }
        StartNode(kind);
        Bump(); // DROP
        Bump(); // TABLE, VIEW, ...
        ParseIfExists();
        if (kind == NodeKind::kDropTableStmt || kind == NodeKind::kDropViewStmt ||
            kind == NodeKind::kDropRoutineStmt)
        {
            ParseNameChain();
            while (allows_list && Eat(TokenKind::kComma))
            {
                ParseNameChain();
            }
        }
        else
        {
            ParseName();
        }
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseAlter(bool top_level)
    {
        if (NthIsWord(1, "user"))
        {
            StartNode(NodeKind::kAlterUserStmt);
            Bump(); // ALTER
            Bump(); // USER
            ParseName();
            ParseUserOptions();
            ParseStatementEnd(top_level);
            FinishNode();
            return;
        }
        StartNode(NodeKind::kAlterTableStmt);
        Bump(); // ALTER
        Expect(TokenKind::kKwTable);
        ParseNameChain();
        ParseAlterAction();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseAlterAction()
    {
        switch (Current())
        {
        case TokenKind::kKwDrop:
            StartNode(NodeKind::kDropColumn);
            Bump();
            EatWord("column");
            ParseName();
            FinishNode();
            return;
        case TokenKind::kKwAlter:
            return ParseAlterColumn();
        case TokenKind::kKwSet:
            StartNode(NodeKind::kSetLayout);
            Bump();
            ExpectWord("layout");
            if (!Eat(TokenKind::kString))
            {
                if (Eat(TokenKind::kKwUsing))
                {
                    ParseName();
                }
                else
                {
                    ErrorExpected("a layout string or `USING`");
                }
            }
            FinishNode();
            return;
        default:
            break;
        }
        if (AtWord("add"))
        {
            switch (Nth(1))
            {
            case TokenKind::kKwConstraint:
            case TokenKind::kKwPrimary:
            case TokenKind::kKwUnique:
            case TokenKind::kKwCheck:
            case TokenKind::kKwForeign:
                StartNode(NodeKind::kAddConstraint);
                Bump();
                ParseTableConstraint();
                FinishNode();
                return;
            default:
                StartNode(NodeKind::kAddColumn);
                Bump();
                EatWord("column");
                ParseColumnDef();
                FinishNode();
                return;
            }
        }
        if (AtWord("rename"))
        {
            if (NthIsWord(1, "to"))
            {
                StartNode(NodeKind::kRenameTable);
                Bump();
                Bump();
                ParseName();
                FinishNode();
                return;
            }
            StartNode(NodeKind::kRenameColumn);
            Bump();
            EatWord("column");
            ParseName();
            ExpectWord("to");
            ParseName();
            FinishNode();
            return;
        }
        ErrorExpected("`ADD`, `DROP`, `RENAME`, `ALTER` or `SET`");
    }

    void ParseAlterColumn()
    {
        StartNode(NodeKind::kAlterColumn);
        Bump(); // ALTER
        EatWord("column");
        ParseName();
        if (Eat(TokenKind::kKwSet))
        {
            if (Eat(TokenKind::kKwDefault))
            {
                ParseExpr(kLowest);
            }
            else if (Eat(TokenKind::kKwNot))
            {
                Expect(TokenKind::kKwNull);
            }
            else
            {
                ErrorExpected("`DEFAULT` or `NOT NULL`");
            }
        }
        else if (Eat(TokenKind::kKwDrop))
        {
            if (!Eat(TokenKind::kKwDefault))
            {
                if (Eat(TokenKind::kKwNot))
                {
                    Expect(TokenKind::kKwNull);
                }
                else
                {
                    ErrorExpected("`DEFAULT` or `NOT NULL`");
                }
            }
        }
        else if (EatWord("type"))
        {
            ParseTypeName();
        }
        else
        {
            ErrorExpected("`SET`, `DROP` or `TYPE`");
        }
        FinishNode();
    }

    void ParseCreateIndex(bool top_level)
    {
        StartNode(NodeKind::kCreateIndexStmt);
        Bump(); // CREATE
        Eat(TokenKind::kKwUnique);
        ExpectWord("index");
        ParseIfNotExists();
        ParseName();
        Expect(TokenKind::kKwOn);
        ParseNameChain();
        if (Eat(TokenKind::kKwUsing))
        {
            ParseName();
        }
        Expect(TokenKind::kLeftParen);
        do
        {
            StartNode(NodeKind::kIndexColumn);
            ParseName();
            if (!Eat(TokenKind::kKwAsc))
            {
                Eat(TokenKind::kKwDesc);
            }
            FinishNode();
        } while (Eat(TokenKind::kComma));
        Expect(TokenKind::kRightParen);
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseCreateView(bool top_level)
    {
        StartNode(NodeKind::kCreateViewStmt);
        Bump(); // CREATE
        ParseOrReplace();
        ExpectWord("view");
        ParseIfNotExists();
        ParseNameChain();
        if (At(TokenKind::kLeftParen))
        {
            ParseColumnList();
        }
        Expect(TokenKind::kKwAs);
        ParseQuery();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    // ----- Transactions ------------------------------------------------------------------

    void ParseBegin(bool top_level) { ParseSimpleTransaction(top_level, NodeKind::kBeginStmt); }
    void ParseCommit(bool top_level) { ParseSimpleTransaction(top_level, NodeKind::kCommitStmt); }

    void ParseSimpleTransaction(bool top_level, NodeKind kind)
    {
        StartNode(kind);
        Bump();
        EatWord("transaction");
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseRollback(bool top_level)
    {
        StartNode(NodeKind::kRollbackStmt);
        Bump(); // ROLLBACK
        EatWord("transaction");
        if (EatWord("to"))
        {
            EatWord("savepoint");
            ParseName();
        }
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseSavepoint(bool top_level)
    {
        StartNode(NodeKind::kSavepointStmt);
        Bump(); // SAVEPOINT
        ParseName();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseRelease(bool top_level)
    {
        StartNode(NodeKind::kReleaseStmt);
        Bump(); // RELEASE
        EatWord("savepoint");
        ParseName();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    // ----- Users, roles and privileges ---------------------------------------------------

    void ParseCreateUserOrRole(bool top_level, NodeKind kind)
    {
        StartNode(kind);
        Bump(); // CREATE
        Bump(); // USER or ROLE
        ParseIfNotExists();
        ParseName();
        if (kind == NodeKind::kCreateUserStmt && At(TokenKind::kKwWith))
        {
            ParseUserOptions();
        }
        ParseStatementEnd(top_level);
        FinishNode();
    }

    // WITH and one or more of PASSWORD 'text', SUPERUSER and NOSUPERUSER.
    void ParseUserOptions()
    {
        StartNode(NodeKind::kUserOptions);
        Expect(TokenKind::kKwWith);
        bool any = false;
        while (true)
        {
            if (AtWord("password"))
            {
                StartNode(NodeKind::kPasswordOption);
                Bump();
                Expect(TokenKind::kString);
                FinishNode();
            }
            else if (AtWord("superuser") || AtWord("nosuperuser"))
            {
                StartNode(NodeKind::kSuperuserOption);
                Bump();
                FinishNode();
            }
            else
            {
                break;
            }
            any = true;
        }
        if (!any)
        {
            ErrorExpected("`PASSWORD`, `SUPERUSER` or `NOSUPERUSER`");
        }
        FinishNode();
    }

    bool AtPrivilegeKeyword() const
    {
        switch (Current())
        {
        case TokenKind::kKwSelect:
        case TokenKind::kKwInsert:
        case TokenKind::kKwUpdate:
        case TokenKind::kKwDelete:
        case TokenKind::kKwCreate:
        case TokenKind::kKwAlter:
        case TokenKind::kKwDrop:
        case TokenKind::kKwReferences:
            return true;
        default:
            return false;
        }
    }

    void ParseGrant(bool top_level) { ParseGrantOrRevoke(top_level, true); }
    void ParseRevoke(bool top_level) { ParseGrantOrRevoke(top_level, false); }

    void ParseGrantOrRevoke(bool top_level, bool grant)
    {
        StartNode(grant ? NodeKind::kGrantStmt : NodeKind::kRevokeStmt);
        Bump(); // GRANT or REVOKE
        StartNode(NodeKind::kPrivilegeList);
        do
        {
            StartNode(NodeKind::kPrivilege);
            if (Eat(TokenKind::kKwAll))
            {
                EatWord("privileges");
            }
            else if (AtPrivilegeKeyword())
            {
                Bump();
                if (At(TokenKind::kLeftParen))
                {
                    ParseColumnList(); // SELECT (a, b): some columns only
                }
            }
            else
            {
                ParseName(); // a privilege written as a name (TRUNCATE) or a role
            }
            FinishNode();
        } while (Eat(TokenKind::kComma));
        FinishNode();
        if (Eat(TokenKind::kKwOn))
        {
            if (!AtWord("database"))
            {
                Eat(TokenKind::kKwTable);
            }
            StartNode(NodeKind::kObjectList);
            if (!EatWord("database"))
            {
                ParseNameChain();
                while (Eat(TokenKind::kComma))
                {
                    ParseNameChain();
                }
            }
            FinishNode();
        }
        if (grant)
        {
            ExpectWord("to");
        }
        else
        {
            Expect(TokenKind::kKwFrom);
        }
        StartNode(NodeKind::kGranteeList);
        ParseName();
        while (Eat(TokenKind::kComma))
        {
            ParseName();
        }
        FinishNode();
        if (grant && At(TokenKind::kKwWith))
        {
            StartNode(NodeKind::kGrantOption);
            Bump();
            ExpectWord("grant");
            ExpectWord("option");
            FinishNode();
        }
        ParseStatementEnd(top_level);
        FinishNode();
    }

    // ----- Scripting ---------------------------------------------------------------------

    void ParseLet(bool top_level)
    {
        StartNode(NodeKind::kLetStmt);
        Bump(); // LET
        ParseName();
        if (!At(TokenKind::kEqual))
        {
            ParseTypeName();
        }
        Expect(TokenKind::kEqual);
        ParseExpr(kLowest);
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseSetVariable(bool top_level)
    {
        StartNode(NodeKind::kSetVariableStmt);
        Bump(); // SET
        ParseName();
        Expect(TokenKind::kEqual);
        ParseExpr(kLowest);
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseIf(bool top_level)
    {
        StartNode(NodeKind::kIfStmt);
        Bump(); // IF
        ParseExpr(kLowest);
        Expect(TokenKind::kKwThen);
        ParseBlock();
        while (AtWord("elseif"))
        {
            StartNode(NodeKind::kElseIfBranch);
            Bump();
            ParseExpr(kLowest);
            Expect(TokenKind::kKwThen);
            ParseBlock();
            FinishNode();
        }
        if (At(TokenKind::kKwElse))
        {
            StartNode(NodeKind::kElseBranch);
            Bump();
            ParseBlock();
            FinishNode();
        }
        Expect(TokenKind::kKwEnd);
        ExpectWord("if");
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseWhile(bool top_level)
    {
        StartNode(NodeKind::kWhileStmt);
        Bump(); // WHILE
        ParseExpr(kLowest);
        ExpectWord("do");
        ParseBlock();
        Expect(TokenKind::kKwEnd);
        ExpectWord("while");
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseFor(bool top_level)
    {
        StartNode(NodeKind::kForStmt);
        Bump(); // FOR
        ParseName();
        Expect(TokenKind::kKwIn);
        if (At(TokenKind::kLeftParen) && NthStartsQuery(1))
        {
            StartNode(NodeKind::kParenQuery);
            Bump();
            ParseQuery();
            Expect(TokenKind::kRightParen);
            FinishNode();
        }
        else
        {
            StartNode(NodeKind::kForRange);
            ParseExpr(kLowest);
            ExpectWord("to");
            ParseExpr(kLowest);
            FinishNode();
        }
        ExpectWord("do");
        ParseBlock();
        Expect(TokenKind::kKwEnd);
        ExpectWord("for");
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseKeywordOnly(bool top_level, NodeKind kind)
    {
        StartNode(kind);
        Bump();
        ParseStatementEnd(top_level);
        FinishNode();
    }
    void ParseBreak(bool top_level) { ParseKeywordOnly(top_level, NodeKind::kBreakStmt); }
    void ParseContinue(bool top_level) { ParseKeywordOnly(top_level, NodeKind::kContinueStmt); }

    void ParseReturn(bool top_level)
    {
        StartNode(NodeKind::kReturnStmt);
        Bump(); // RETURN
        if (!At(TokenKind::kSemicolon) && !AtEnd() && !AtBlockEnd())
        {
            ParseExpr(kLowest);
        }
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseRaise(bool top_level)
    {
        StartNode(NodeKind::kRaiseStmt);
        Bump(); // RAISE
        ParseExpr(kLowest);
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseTry(bool top_level)
    {
        StartNode(NodeKind::kTryStmt);
        Bump(); // TRY
        ParseBlock();
        StartNode(NodeKind::kCatchBranch);
        ExpectWord("catch");
        ParseBlock();
        FinishNode();
        Expect(TokenKind::kKwEnd);
        ExpectWord("try");
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseCall(bool top_level)
    {
        StartNode(NodeKind::kCallStmt);
        Bump(); // CALL
        ParseNameChain();
        ParseArgList(false);
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseCreateRoutine(bool top_level)
    {
        // CREATE [OR REPLACE] FUNCTION|PROCEDURE: which one decides the node kind.
        const std::size_t keyword = Nth(1) == TokenKind::kKwOr ? 3 : 1;
        const bool function = NthIsWord(keyword, "function");
        StartNode(function ? NodeKind::kCreateFunctionStmt : NodeKind::kCreateProcedureStmt);
        Bump(); // CREATE
        ParseOrReplace();
        Bump(); // FUNCTION or PROCEDURE
        ParseNameChain();
        StartNode(NodeKind::kParamList);
        Expect(TokenKind::kLeftParen);
        if (!At(TokenKind::kRightParen))
        {
            do
            {
                StartNode(NodeKind::kParam);
                ParseName();
                ParseTypeName();
                FinishNode();
            } while (Eat(TokenKind::kComma));
        }
        Expect(TokenKind::kRightParen);
        FinishNode();
        if (function)
        {
            StartNode(NodeKind::kReturnsClause);
            ExpectWord("returns");
            ParseTypeName();
            FinishNode();
        }
        Expect(TokenKind::kKwAs);
        StartNode(NodeKind::kRoutineBody);
        ExpectWord("begin");
        ParseBlock();
        Expect(TokenKind::kKwEnd);
        FinishNode();
        ParseStatementEnd(top_level);
        FinishNode();
    }

    // ----- Utility statements ------------------------------------------------------------

    void ParseShow(bool top_level)
    {
        StartNode(NodeKind::kShowStmt);
        Bump(); // SHOW
        if (EatWord("tables"))
        {
        }
        else if (EatWord("columns"))
        {
            Expect(TokenKind::kKwFrom);
            ParseNameChain();
        }
        else if (EatWord("layout"))
        {
            ParseNameChain();
        }
        else if (EatWord("indexes"))
        {
            if (Eat(TokenKind::kKwFrom))
            {
                ParseNameChain();
            }
        }
        else
        {
            ErrorExpected("`TABLES`, `COLUMNS`, `LAYOUT` or `INDEXES`");
        }
        ParseStatementEnd(top_level);
        FinishNode();
    }

    void ParseExplain(bool top_level)
    {
        StartNode(NodeKind::kExplainStmt);
        Bump(); // EXPLAIN
        if (AtEnd())
        {
            ErrorExpected("a statement");
        }
        else if (EnterNesting())
        {
            ParseStatement(top_level); // the explained statement brings its own `;`
            LeaveNesting();
        }
        FinishNode();
    }

    // ----- Expressions -------------------------------------------------------------------

    // Parses an expression whose operators bind at least as tightly as `min_power`.
    void ParseExpr(int min_power)
    {
        if (!EnterNesting())
        {
            return;
        }
        const GreenBuilder::Checkpoint checkpoint = Checkpoint();
        ParsePrefix();
        int previous_power = -1; // the level of the operator applied last, to catch chains
        while (true)
        {
            int power = 0;
            if (At(TokenKind::kColonColon))
            {
                if (kCastPower < min_power)
                {
                    break;
                }
                StartNodeAt(checkpoint, NodeKind::kCastExpr);
                Bump();
                ParseTypeName();
                FinishNode();
                previous_power = kCastPower;
                continue;
            }
            const bool negated = At(TokenKind::kKwNot) &&
                                 (Nth(1) == TokenKind::kKwBetween || Nth(1) == TokenKind::kKwIn ||
                                  Nth(1) == TokenKind::kKwLike);
            const TokenKind op = negated ? Nth(1) : Current();
            if (op == TokenKind::kKwIs)
            {
                power = kIsPower;
            }
            else if (op == TokenKind::kKwBetween || op == TokenKind::kKwIn ||
                     op == TokenKind::kKwLike)
            {
                power = kPredicatePower;
            }
            else if (const std::optional<InfixOperator> binary = BinaryOperator(op))
            {
                power = binary->power;
            }
            else
            {
                break;
            }
            if (power < min_power)
            {
                break;
            }
            if (IsNonChaining(power) && power == previous_power)
            {
                Error("comparisons can't be chained; combine them with AND, as in "
                      "`a < b AND b < c`");
            }
            switch (op)
            {
            case TokenKind::kKwIs:
                ParseIsTail(checkpoint);
                break;
            case TokenKind::kKwBetween:
                ParseBetweenTail(checkpoint, negated);
                break;
            case TokenKind::kKwIn:
                ParseInTail(checkpoint, negated);
                break;
            case TokenKind::kKwLike:
                ParseLikeTail(checkpoint, negated);
                break;
            default:
            {
                const InfixOperator binary = *BinaryOperator(op);
                StartNodeAt(checkpoint, NodeKind::kBinaryExpr);
                Bump();
                // Left-to-right operators parse their right side one level tighter.
                ParseExpr(binary.right_to_left ? binary.power : binary.power + 1);
                FinishNode();
                break;
            }
            }
            previous_power = power;
        }
        LeaveNesting();
    }

    void ParseIsTail(GreenBuilder::Checkpoint checkpoint)
    {
        StartNodeAt(checkpoint, NodeKind::kIsExpr);
        Bump(); // IS
        Eat(TokenKind::kKwNot);
        if (Eat(TokenKind::kKwNull) || Eat(TokenKind::kKwTrue) || Eat(TokenKind::kKwFalse))
        {
        }
        else if (Eat(TokenKind::kKwDistinct))
        {
            Expect(TokenKind::kKwFrom);
            ParseExpr(kIsPower + 1);
        }
        else
        {
            ErrorExpected("`NULL`, `TRUE`, `FALSE` or `DISTINCT FROM`");
        }
        FinishNode();
    }

    void ParseBetweenTail(GreenBuilder::Checkpoint checkpoint, bool negated)
    {
        StartNodeAt(checkpoint, NodeKind::kBetweenExpr);
        if (negated)
        {
            Bump(); // NOT
        }
        Bump(); // BETWEEN
        // The bounds can't contain a top-level AND: it separates them.
        ParseExpr(kPredicatePower + 1);
        Expect(TokenKind::kKwAnd);
        ParseExpr(kPredicatePower + 1);
        FinishNode();
    }

    void ParseInTail(GreenBuilder::Checkpoint checkpoint, bool negated)
    {
        StartNodeAt(checkpoint, NodeKind::kInExpr);
        if (negated)
        {
            Bump(); // NOT
        }
        Bump(); // IN
        if (At(TokenKind::kLeftParen) && NthStartsQuery(1))
        {
            StartNode(NodeKind::kSubqueryExpr);
            Bump();
            ParseQuery();
            Expect(TokenKind::kRightParen);
            FinishNode();
        }
        else
        {
            StartNode(NodeKind::kInList);
            Expect(TokenKind::kLeftParen);
            ParseExpr(kLowest);
            while (Eat(TokenKind::kComma))
            {
                ParseExpr(kLowest);
            }
            Expect(TokenKind::kRightParen);
            FinishNode();
        }
        FinishNode();
    }

    void ParseLikeTail(GreenBuilder::Checkpoint checkpoint, bool negated)
    {
        StartNodeAt(checkpoint, NodeKind::kLikeExpr);
        if (negated)
        {
            Bump(); // NOT
        }
        Bump(); // LIKE
        ParseExpr(kPredicatePower + 1);
        if (EatWord("escape"))
        {
            ParseExpr(kPredicatePower + 1);
        }
        FinishNode();
    }

    // An expression that starts with a prefix operator or is a primary expression.
    void ParsePrefix()
    {
        switch (Current())
        {
        case TokenKind::kInteger:
        case TokenKind::kDecimal:
        case TokenKind::kString:
        case TokenKind::kBlob:
        case TokenKind::kKwTrue:
        case TokenKind::kKwFalse:
        case TokenKind::kKwNull:
            StartNode(NodeKind::kLiteral);
            Bump();
            FinishNode();
            return;
        case TokenKind::kParameter:
        case TokenKind::kNamedParameter:
            StartNode(NodeKind::kParameterExpr);
            Bump();
            FinishNode();
            return;
        case TokenKind::kMinus:
        case TokenKind::kPlus:
        case TokenKind::kTilde:
            StartNode(NodeKind::kPrefixExpr);
            Bump();
            ParseExpr(kUnaryPower);
            FinishNode();
            return;
        case TokenKind::kKwNot:
            StartNode(NodeKind::kPrefixExpr);
            Bump();
            ParseExpr(kNotPower);
            FinishNode();
            return;
        case TokenKind::kLeftParen:
            if (NthStartsQuery(1))
            {
                StartNode(NodeKind::kSubqueryExpr);
                Bump();
                ParseQuery();
                Expect(TokenKind::kRightParen);
                FinishNode();
            }
            else
            {
                StartNode(NodeKind::kParenExpr);
                Bump();
                ParseExpr(kLowest);
                Expect(TokenKind::kRightParen);
                FinishNode();
            }
            return;
        case TokenKind::kKwCase:
            return ParseCase();
        case TokenKind::kKwCast:
            StartNode(NodeKind::kCastExpr);
            Bump();
            Expect(TokenKind::kLeftParen);
            ParseExpr(kLowest);
            Expect(TokenKind::kKwAs);
            ParseTypeName();
            Expect(TokenKind::kRightParen);
            FinishNode();
            return;
        case TokenKind::kKwExists:
            StartNode(NodeKind::kExistsExpr);
            Bump();
            Expect(TokenKind::kLeftParen);
            ParseQuery();
            Expect(TokenKind::kRightParen);
            FinishNode();
            return;
        case TokenKind::kName:
        case TokenKind::kQuotedName:
            return ParseNameOrCall();
        default:
            // Not consumed: the enclosing construct decides how to resynchronise.
            ErrorExpected("an expression");
            return;
        }
    }

    void ParseNameOrCall()
    {
        const GreenBuilder::Checkpoint checkpoint = Checkpoint();
        ParseName();
        while (At(TokenKind::kDot) && NthIsName(1))
        {
            Bump();
            ParseName();
        }
        if (At(TokenKind::kLeftParen))
        {
            StartNodeAt(checkpoint, NodeKind::kCallExpr);
            ParseArgList(true);
        }
        else
        {
            StartNodeAt(checkpoint, NodeKind::kNameRef);
        }
        FinishNode();
    }

    // `(args)`. In a function call, `*` and a leading DISTINCT are allowed too.
    void ParseArgList(bool call)
    {
        StartNode(NodeKind::kArgList);
        Expect(TokenKind::kLeftParen);
        if (call && At(TokenKind::kStar))
        {
            Bump();
        }
        else if (!At(TokenKind::kRightParen))
        {
            if (call)
            {
                Eat(TokenKind::kKwDistinct);
            }
            ParseExpr(kLowest);
            while (Eat(TokenKind::kComma))
            {
                ParseExpr(kLowest);
            }
        }
        Expect(TokenKind::kRightParen);
        FinishNode();
    }

    void ParseCase()
    {
        StartNode(NodeKind::kCaseExpr);
        Bump(); // CASE
        if (!At(TokenKind::kKwWhen))
        {
            ParseExpr(kLowest); // the simple form's operand
        }
        if (!At(TokenKind::kKwWhen))
        {
            ErrorExpected("`WHEN`");
        }
        while (At(TokenKind::kKwWhen))
        {
            StartNode(NodeKind::kWhenClause);
            Bump();
            ParseExpr(kLowest);
            Expect(TokenKind::kKwThen);
            ParseExpr(kLowest);
            FinishNode();
        }
        if (At(TokenKind::kKwElse))
        {
            StartNode(NodeKind::kCaseElse);
            Bump();
            ParseExpr(kLowest);
            FinishNode();
        }
        Expect(TokenKind::kKwEnd);
        FinishNode();
    }

    std::string_view source_;
    const std::vector<Token> &tokens_;
    std::vector<std::size_t> significant_; // indices of the tokens the grammar sees
    std::size_t position_ = 0;             // the current token, as an index into significant_
    std::size_t next_token_ = 0;           // the next token to add to the tree
    GreenBuilder builder_;
    std::vector<Diagnostic> diagnostics_;
    int depth_ = 0;
    bool abandoned_ = false;
    bool ended_early_ = false;
};

enum class Entry
{
    kScript,
    kExpression
};

Result<SyntaxTree> Parse(std::string_view text, Entry entry)
{
    Arena arena;
    // The tree owns a copy of the text, so its tokens stay valid wherever the tree goes.
    const std::string_view source = arena.CopyString(text);
    MAPSQL_ASSIGN_OR_RETURN(LexedSource lexed, Lex(source));

    Parser parser(source, lexed.tokens, arena);
    if (entry == Entry::kScript)
    {
        parser.ParseScriptRoot();
    }
    else
    {
        parser.ParseExpressionRoot();
    }
    const GreenNode *root = parser.Finish();
    const bool ended_early = parser.EndedEarly();

    std::vector<Diagnostic> diagnostics = std::move(lexed.diagnostics);
    for (Diagnostic &diagnostic : parser.TakeDiagnostics())
    {
        diagnostics.push_back(std::move(diagnostic));
    }
    std::stable_sort(diagnostics.begin(), diagnostics.end(),
                     [](const Diagnostic &a, const Diagnostic &b)
                     { return a.span.offset < b.span.offset; });
    return SyntaxTree::Build(std::move(arena), source, root, std::move(diagnostics), ended_early);
}

} // namespace

Result<SyntaxTree> ParseScript(std::string_view source)
{
    return Parse(source, Entry::kScript);
}

Result<SyntaxTree> ParseExpression(std::string_view source)
{
    return Parse(source, Entry::kExpression);
}

} // namespace mapsql
