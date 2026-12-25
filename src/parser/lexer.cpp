#include "parser/lexer.h"

#include "common/utf8.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace mapsql
{
namespace
{

constexpr int kEnd = -1; // what Scanner::Peek() returns past the end of the source

bool IsDigit(int c) noexcept
{
    return c >= '0' && c <= '9';
}
bool IsNameStart(int c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
bool IsNameChar(int c) noexcept
{
    return IsNameStart(c) || IsDigit(c);
}
bool IsHexDigit(int c) noexcept
{
    return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
bool IsOctalDigit(int c) noexcept
{
    return c >= '0' && c <= '7';
}
bool IsBinaryDigit(int c) noexcept
{
    return c == '0' || c == '1';
}
bool IsWhitespace(int c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
int LowerCodePoint(int c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

std::string InBackticks(std::string_view text)
{
    std::string quoted = "`";
    quoted += text;
    quoted += '`';
    return quoted;
}

// How a message names one character: `@` for printable ASCII, `é` (U+00E9) for other visible
// characters, and only the code point for the rest (control characters, spaces, the backtick).
std::string DescribeCharacter(char32_t c)
{
    if (c > 0x20 && c < 0x7F && c != '`')
    {
        return InBackticks(std::string(1, static_cast<char>(c)));
    }
    if (c >= 0xA0 && !IsNonAsciiSpace(c))
    {
        std::string text;
        AppendUtf8(text, c);
        return InBackticks(text) + " (" + FormatCodePoint(c) + ")";
    }
    return FormatCodePoint(c);
}

using DigitTest = bool (*)(int) noexcept;

class Scanner
{
public:
    explicit Scanner(std::string_view source) noexcept
        : source_(source), size_(static_cast<std::uint32_t>(source.size()))
    {
    }

    LexedSource Run()
    {
        if (source_.starts_with("\xEF\xBB\xBF"))
        {
            // A byte-order mark at the very start is ignored: it joins the leading whitespace.
            Advance(3);
            SkipWhitespace();
            Emit(TokenKind::kWhitespace, 0);
        }
        while (pos_ < size_)
        {
            ScanToken();
        }
        Emit(TokenKind::kEndOfInput, pos_);
        // A problem at the start of a token can be found after problems inside it (a string is
        // only known to be unterminated at the end), so put the diagnostics in source order.
        std::stable_sort(result_.diagnostics.begin(), result_.diagnostics.end(),
                         [](const Diagnostic &a, const Diagnostic &b)
                         { return a.span.offset < b.span.offset; });
        return std::move(result_);
    }

private:
    // The byte `ahead` places after the current one, or kEnd past the end of the source.
    int Peek(std::uint32_t ahead = 0) const noexcept
    {
        const std::uint64_t at = std::uint64_t{pos_} + ahead;
        return at < size_ ? static_cast<unsigned char>(source_[static_cast<std::size_t>(at)])
                          : kEnd;
    }

    void Advance(std::uint32_t count = 1) noexcept { pos_ += count; }

    std::string_view TextFrom(std::uint32_t start) const
    {
        return source_.substr(start, pos_ - start);
    }

    void Emit(TokenKind kind, std::uint32_t start)
    {
        result_.tokens.push_back(Token{kind, SourceSpan{start, pos_ - start}});
    }

    void EmitPunctuator(TokenKind kind, std::uint32_t start, std::uint32_t length)
    {
        Advance(length);
        Emit(kind, start);
    }

    void Report(std::uint32_t offset, std::uint32_t length, std::string message)
    {
        result_.diagnostics.push_back(Diagnostic{SourceSpan{offset, length}, std::move(message)});
    }

    void SkipWhitespace() noexcept
    {
        while (IsWhitespace(Peek()))
        {
            Advance();
        }
    }

    void ScanToken()
    {
        const std::uint32_t start = pos_;
        const int c = Peek();
        switch (c)
        {
        case ' ':
        case '\t':
        case '\n':
        case '\r':
        case '\f':
        case '\v':
            SkipWhitespace();
            return Emit(TokenKind::kWhitespace, start);
        case '-':
            if (Peek(1) == '-')
            {
                return ScanLineComment(start);
            }
            return EmitPunctuator(TokenKind::kMinus, start, 1);
        case '/':
            if (Peek(1) == '*')
            {
                return ScanBlockComment(start);
            }
            return EmitPunctuator(TokenKind::kSlash, start, 1);
        case '\'':
            return ScanString(start);
        case '"':
            return ScanQuotedName(start);
        case '?':
            return ScanPositionalParameter(start);
        case ':':
            if (Peek(1) == ':')
            {
                return EmitPunctuator(TokenKind::kColonColon, start, 2);
            }
            if (IsNameStart(Peek(1)))
            {
                return ScanNamedParameter(start);
            }
            return ScanUnexpected(start);
        case '.':
            if (IsDigit(Peek(1)))
            {
                return ScanNumber(start);
            }
            return EmitPunctuator(TokenKind::kDot, start, 1);
        case '*':
            if (Peek(1) == '*')
            {
                return EmitPunctuator(TokenKind::kStarStar, start, 2);
            }
            return EmitPunctuator(TokenKind::kStar, start, 1);
        case '<':
            if (Peek(1) == '=')
            {
                return EmitPunctuator(TokenKind::kLessEqual, start, 2);
            }
            if (Peek(1) == '>')
            {
                return EmitPunctuator(TokenKind::kNotEqual, start, 2);
            }
            if (Peek(1) == '<')
            {
                return EmitPunctuator(TokenKind::kShiftLeft, start, 2);
            }
            return EmitPunctuator(TokenKind::kLess, start, 1);
        case '>':
            if (Peek(1) == '=')
            {
                return EmitPunctuator(TokenKind::kGreaterEqual, start, 2);
            }
            if (Peek(1) == '>')
            {
                return EmitPunctuator(TokenKind::kShiftRight, start, 2);
            }
            return EmitPunctuator(TokenKind::kGreater, start, 1);
        case '!':
            if (Peek(1) == '=')
            {
                return EmitPunctuator(TokenKind::kNotEqual, start, 2);
            }
            return ScanUnexpected(start);
        case '|':
            if (Peek(1) == '|')
            {
                return EmitPunctuator(TokenKind::kConcat, start, 2);
            }
            return EmitPunctuator(TokenKind::kPipe, start, 1);
        case '+':
            return EmitPunctuator(TokenKind::kPlus, start, 1);
        case '%':
            return EmitPunctuator(TokenKind::kPercent, start, 1);
        case '=':
            return EmitPunctuator(TokenKind::kEqual, start, 1);
        case '&':
            return EmitPunctuator(TokenKind::kAmpersand, start, 1);
        case '^':
            return EmitPunctuator(TokenKind::kCaret, start, 1);
        case '~':
            return EmitPunctuator(TokenKind::kTilde, start, 1);
        case '(':
            return EmitPunctuator(TokenKind::kLeftParen, start, 1);
        case ')':
            return EmitPunctuator(TokenKind::kRightParen, start, 1);
        case ',':
            return EmitPunctuator(TokenKind::kComma, start, 1);
        case ';':
            return EmitPunctuator(TokenKind::kSemicolon, start, 1);
        default:
            break;
        }
        if (IsDigit(c))
        {
            return ScanNumber(start);
        }
        if ((c == 'x' || c == 'X') && Peek(1) == '\'')
        {
            return ScanBlob(start);
        }
        if (IsNameStart(c))
        {
            return ScanName(start);
        }
        if (c >= 0x80)
        {
            return ScanNonAscii(start);
        }
        return ScanUnexpected(start); // NUL, control characters and unused punctuation
    }

    // Consumes one character of a string, quoted name, blob or comment, reporting NUL and invalid
    // UTF-8. A run of either becomes a single diagnostic.
    void ConsumeContentCharacter()
    {
        const std::uint32_t start = pos_;
        const int c = Peek();
        if (c == 0)
        {
            while (Peek() == 0)
            {
                Advance();
            }
            return Report(start, pos_ - start, "NUL characters are not allowed");
        }
        if (c < 0x80)
        {
            return Advance();
        }
        const Utf8Char character = DecodeUtf8(source_, pos_);
        if (character.valid)
        {
            return Advance(character.length);
        }
        while (Peek() >= 0x80 && !DecodeUtf8(source_, pos_).valid)
        {
            Advance();
        }
        Report(start, pos_ - start, "invalid UTF-8");
    }

    void ScanLineComment(std::uint32_t start)
    {
        Advance(2); // --
        while (Peek() != kEnd && Peek() != '\n' && Peek() != '\r')
        {
            ConsumeContentCharacter();
        }
        Emit(TokenKind::kLineComment, start);
    }

    void ScanBlockComment(std::uint32_t start)
    {
        Advance(2); // /*
        int depth = 1;
        while (Peek() != kEnd)
        {
            if (Peek() == '/' && Peek(1) == '*')
            {
                Advance(2);
                ++depth;
            }
            else if (Peek() == '*' && Peek(1) == '/')
            {
                Advance(2);
                if (--depth == 0)
                {
                    return Emit(TokenKind::kBlockComment, start);
                }
            }
            else
            {
                ConsumeContentCharacter();
            }
        }
        Report(start, 2, "unterminated block comment");
        Emit(TokenKind::kBlockComment, start);
    }

    void ScanString(std::uint32_t start)
    {
        Advance(); // the opening quote
        while (Peek() != kEnd)
        {
            if (Peek() == '\'')
            {
                Advance();
                if (Peek() != '\'')
                {
                    return Emit(TokenKind::kString, start); // that was the closing quote
                }
                Advance(); // '' stands for '
            }
            else
            {
                ConsumeContentCharacter();
            }
        }
        Report(start, 1, "unterminated string literal");
        Emit(TokenKind::kString, start);
    }

    void ScanQuotedName(std::uint32_t start)
    {
        Advance(); // the opening quote
        std::size_t name_bytes = 0;
        while (Peek() != kEnd)
        {
            if (Peek() == '"')
            {
                Advance();
                if (Peek() != '"')
                {
                    // That was the closing quote.
                    if (name_bytes == 0)
                    {
                        Report(start, pos_ - start, "empty quoted name");
                    }
                    else if (name_bytes > kMaxNameBytes)
                    {
                        Report(start, pos_ - start, "name longer than 255 bytes");
                    }
                    return Emit(TokenKind::kQuotedName, start);
                }
                Advance(); // "" stands for "
                ++name_bytes;
            }
            else
            {
                const std::uint32_t before = pos_;
                ConsumeContentCharacter();
                name_bytes += pos_ - before;
            }
        }
        Report(start, 1, "unterminated quoted name");
        Emit(TokenKind::kQuotedName, start);
    }

    void ScanName(std::uint32_t start)
    {
        while (IsNameChar(Peek()))
        {
            Advance();
        }
        const std::string_view word = TextFrom(start);
        if (word.size() > kMaxNameBytes)
        {
            Report(start, pos_ - start, "name longer than 255 bytes");
        }
        Emit(LookupKeyword(word).value_or(TokenKind::kName), start);
    }

    void ScanPositionalParameter(std::uint32_t start)
    {
        Advance(); // ?
        if (IsDigit(Peek()))
        {
            std::uint32_t number = 0;
            bool too_big = false;
            while (IsDigit(Peek()))
            {
                if (!too_big)
                {
                    number = number * 10 + static_cast<std::uint32_t>(Peek() - '0');
                    too_big = number > 65535;
                }
                Advance();
            }
            if (number == 0 || too_big)
            {
                Report(start, pos_ - start, "parameter numbers run from 1 to 65535");
            }
        }
        Emit(TokenKind::kParameter, start);
    }

    void ScanNamedParameter(std::uint32_t start)
    {
        Advance(); // :
        while (IsNameChar(Peek()))
        {
            Advance();
        }
        if (pos_ - start - 1 > kMaxNameBytes)
        {
            Report(start, pos_ - start, "name longer than 255 bytes");
        }
        Emit(TokenKind::kNamedParameter, start);
    }

    // Records the first problem in the number being scanned; later ones would only be noise.
    void NoteNumberProblem(std::uint32_t offset, std::uint32_t length, std::string message)
    {
        if (!number_problem_)
        {
            number_problem_ = Diagnostic{SourceSpan{offset, length}, std::move(message)};
        }
    }

    // Consumes digits that pass `is_digit`, with single underscores between them. Any other
    // underscore is consumed too, and noted as a problem.
    void ScanDigits(DigitTest is_digit)
    {
        while (true)
        {
            if (is_digit(Peek()))
            {
                Advance();
            }
            else if (Peek() == '_')
            {
                const bool after_digit = pos_ > 0 && is_digit(Before());
                if (!after_digit || !is_digit(Peek(1)))
                {
                    NoteNumberProblem(pos_, 1, "`_` in a number must be between two digits");
                }
                Advance();
            }
            else
            {
                return;
            }
        }
    }

    // The byte before the current one.
    int Before() const noexcept { return static_cast<unsigned char>(source_[pos_ - 1]); }

    void ScanNumber(std::uint32_t start)
    {
        number_problem_.reset();
        TokenKind kind = TokenKind::kInteger;
        const int prefix = Peek() == '0' ? LowerCodePoint(Peek(1)) : kEnd;
        if (prefix == 'x' || prefix == 'o' || prefix == 'b')
        {
            const DigitTest is_digit = prefix == 'x'   ? IsHexDigit
                                       : prefix == 'o' ? IsOctalDigit
                                                       : IsBinaryDigit;
            const char *base = prefix == 'x' ? "hexadecimal" : prefix == 'o' ? "octal" : "binary";
            Advance(2);
            if (Peek() == '_')
            {
                Advance(); // allowed right after the prefix
            }
            const std::uint32_t digits_start = pos_;
            ScanDigits(is_digit);
            if (IsDigit(Peek()))
            {
                NoteNumberProblem(pos_, 1,
                                  "invalid digit " +
                                      InBackticks(std::string(1, static_cast<char>(Peek()))) +
                                      " in " + base + " number");
            }
            else if (pos_ == digits_start)
            {
                NoteNumberProblem(start, pos_ - start,
                                  "missing digits after " + InBackticks(source_.substr(start, 2)));
            }
        }
        else
        {
            if (Peek() != '.')
            {
                ScanDigits(IsDigit);
            }
            if (Peek() == '.')
            {
                kind = TokenKind::kDecimal;
                Advance();
                if (IsDigit(Peek()))
                {
                    ScanDigits(IsDigit);
                }
            }
            if (LowerCodePoint(Peek()) == 'e')
            {
                kind = TokenKind::kDecimal;
                const std::uint32_t exponent_start = pos_;
                Advance();
                if (Peek() == '+' || Peek() == '-')
                {
                    Advance();
                }
                if (IsDigit(Peek()))
                {
                    ScanDigits(IsDigit);
                }
                else
                {
                    NoteNumberProblem(exponent_start, pos_ - exponent_start,
                                      "missing digits in exponent");
                }
            }
        }
        // A number can't run straight into a name: take the rest of the word along.
        if (IsNameChar(Peek()))
        {
            while (IsNameChar(Peek()))
            {
                Advance();
            }
            NoteNumberProblem(start, pos_ - start,
                              "invalid number " + InBackticks(TextFrom(start)));
        }
        Emit(kind, start);
        if (number_problem_)
        {
            result_.diagnostics.push_back(std::move(*number_problem_));
        }
    }

    void ScanBlob(std::uint32_t start)
    {
        Advance(2); // X'
        std::uint32_t digits = 0;
        bool reported = false;
        while (Peek() != kEnd && Peek() != '\'')
        {
            const std::uint32_t at = pos_;
            const int c = Peek();
            if (IsHexDigit(c))
            {
                ++digits;
                Advance();
                continue;
            }
            if (c >= 0x80 || c == 0)
            {
                const std::size_t problems_before = result_.diagnostics.size();
                ConsumeContentCharacter(); // reports NUL and invalid UTF-8 itself
                if (result_.diagnostics.size() > problems_before)
                {
                    reported = true;
                    continue;
                }
            }
            else
            {
                Advance();
            }
            if (!reported)
            {
                const Utf8Char character = DecodeUtf8(source_, at);
                Report(at, pos_ - at,
                       "invalid character " + DescribeCharacter(character.code_point) +
                           " in blob literal");
                reported = true;
            }
        }
        if (Peek() == kEnd)
        {
            Report(start, 2, "unterminated blob literal");
            return Emit(TokenKind::kBlob, start);
        }
        Advance(); // the closing quote
        if (!reported && digits % 2 != 0)
        {
            Report(start, pos_ - start, "a blob needs two hex digits per byte");
        }
        Emit(TokenKind::kBlob, start);
    }

    // A run of non-ASCII characters outside literals and comments: invalid UTF-8, space-like
    // characters such as U+00A0, or anything else (usually letters that belong in a quoted name).
    void ScanNonAscii(std::uint32_t start)
    {
        const Utf8Char first = DecodeUtf8(source_, pos_);
        if (!first.valid)
        {
            while (Peek() >= 0x80 && !DecodeUtf8(source_, pos_).valid)
            {
                Advance();
            }
            Report(start, pos_ - start, "invalid UTF-8");
            return Emit(TokenKind::kError, start);
        }
        const bool spaces = IsNonAsciiSpace(first.code_point);
        std::uint32_t count = 0;
        while (Peek() >= 0x80)
        {
            const Utf8Char next = DecodeUtf8(source_, pos_);
            if (!next.valid || IsNonAsciiSpace(next.code_point) != spaces)
            {
                break;
            }
            Advance(next.length);
            ++count;
        }
        if (spaces)
        {
            Report(start, pos_ - start,
                   "unexpected space-like character " + FormatCodePoint(first.code_point) +
                       "; use an ordinary space");
        }
        else if (count == 1)
        {
            Report(start, pos_ - start,
                   "unexpected character " + DescribeCharacter(first.code_point) +
                       "; quote names that use non-ASCII letters");
        }
        else
        {
            Report(start, pos_ - start,
                   "unexpected characters " + InBackticks(TextFrom(start)) +
                       "; quote names that use non-ASCII letters");
        }
        Emit(TokenKind::kError, start);
    }

    // An ASCII character that starts no token: NUL, a control character or unused punctuation.
    void ScanUnexpected(std::uint32_t start)
    {
        const int c = Peek();
        if (c == 0)
        {
            while (Peek() == 0)
            {
                Advance();
            }
            Report(start, pos_ - start, "NUL characters are not allowed");
            return Emit(TokenKind::kError, start);
        }
        Advance();
        std::string message = "unexpected character " + DescribeCharacter(static_cast<char32_t>(c));
        if (c == '!')
        {
            message += " (use NOT to negate, or != for \"not equal\")";
        }
        Report(start, 1, std::move(message));
        Emit(TokenKind::kError, start);
    }

    std::string_view source_;
    std::uint32_t size_;
    std::uint32_t pos_ = 0;
    LexedSource result_;
    std::optional<Diagnostic> number_problem_;
};

} // namespace

Result<LexedSource> Lex(std::string_view source)
{
    if (source.size() > std::numeric_limits<std::uint32_t>::max())
    {
        return Status(ErrorCode::kInvalidArgument, "can't lex a source text of 4 GiB or more");
    }
    return Scanner(source).Run();
}

} // namespace mapsql
