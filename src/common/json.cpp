#include "common/json.h"

#include "common/float_text.h"
#include "common/utf8.h"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cmath>
#include <set>

namespace mapsql
{

JsonValue JsonValue::Boolean(bool value)
{
    JsonValue json;
    json.kind_ = Kind::kBoolean;
    json.boolean_ = value;
    return json;
}

JsonValue JsonValue::Number(double value)
{
    assert(std::isfinite(value));
    JsonValue json;
    json.kind_ = Kind::kNumber;
    json.number_ = value;
    return json;
}

JsonValue JsonValue::Integer(std::int64_t value)
{
    JsonValue json;
    json.kind_ = Kind::kNumber;
    json.is_integer_ = true;
    json.integer_ = value;
    json.number_ = static_cast<double>(value);
    return json;
}

JsonValue JsonValue::String(std::string value)
{
    JsonValue json;
    json.kind_ = Kind::kString;
    json.string_ = std::move(value);
    return json;
}

JsonValue JsonValue::MakeArray(Array items)
{
    JsonValue json;
    json.kind_ = Kind::kArray;
    json.array_ = std::move(items);
    return json;
}

JsonValue JsonValue::MakeObject(Object members)
{
    JsonValue json;
    json.kind_ = Kind::kObject;
    json.object_ = std::move(members);
    return json;
}

bool JsonValue::AsBoolean() const noexcept
{
    assert(IsBoolean());
    return boolean_;
}

double JsonValue::AsNumber() const noexcept
{
    assert(IsNumber());
    return number_;
}

std::int64_t JsonValue::AsInteger() const noexcept
{
    assert(IsInteger());
    return integer_;
}

const std::string &JsonValue::AsString() const noexcept
{
    assert(IsString());
    return string_;
}

const JsonValue::Array &JsonValue::AsArray() const noexcept
{
    assert(IsArray());
    return array_;
}

const JsonValue::Object &JsonValue::AsObject() const noexcept
{
    assert(IsObject());
    return object_;
}

JsonValue::Array &JsonValue::MutableArray() noexcept
{
    assert(IsArray());
    return array_;
}

JsonValue::Object &JsonValue::MutableObject() noexcept
{
    assert(IsObject());
    return object_;
}

const JsonValue *JsonValue::Find(std::string_view key) const noexcept
{
    if (!IsObject())
    {
        return nullptr;
    }
    for (const Member &member : object_)
    {
        if (member.first == key)
        {
            return &member.second;
        }
    }
    return nullptr;
}

bool JsonValue::operator==(const JsonValue &other) const noexcept
{
    if (kind_ != other.kind_)
    {
        return false;
    }
    switch (kind_)
    {
    case Kind::kNull:
        return true;
    case Kind::kBoolean:
        return boolean_ == other.boolean_;
    case Kind::kNumber:
        return is_integer_ == other.is_integer_ &&
               (is_integer_ ? integer_ == other.integer_ : number_ == other.number_);
    case Kind::kString:
        return string_ == other.string_;
    case Kind::kArray:
        return array_ == other.array_;
    case Kind::kObject:
        return object_ == other.object_;
    }
    return false;
}

std::string_view JsonValue::KindName(Kind kind) noexcept
{
    switch (kind)
    {
    case Kind::kNull:
        return "null";
    case Kind::kBoolean:
        return "a boolean";
    case Kind::kNumber:
        return "a number";
    case Kind::kString:
        return "a string";
    case Kind::kArray:
        return "an array";
    case Kind::kObject:
        return "an object";
    }
    return "a value";
}

namespace
{

constexpr int kMaxDepth = 200;

class JsonParser
{
public:
    explicit JsonParser(std::string_view text) : text_(text)
    {
        if (text_.starts_with("\xEF\xBB\xBF"))
        {
            pos_ = 3;
        }
    }

    Result<JsonValue> Parse()
    {
        SkipSpace();
        MAPSQL_ASSIGN_OR_RETURN(JsonValue value, ParseValue(0));
        SkipSpace();
        if (pos_ < text_.size())
        {
            return Error("unexpected text after the JSON value");
        }
        return value;
    }

private:
    bool AtEnd() const { return pos_ >= text_.size(); }
    char Peek() const { return AtEnd() ? '\0' : text_[pos_]; }

    void SkipSpace()
    {
        while (!AtEnd() && (Peek() == ' ' || Peek() == '\t' || Peek() == '\n' || Peek() == '\r'))
        {
            ++pos_;
        }
    }

    Status Error(std::string_view message) const
    {
        // Columns count characters, as in the rest of MapSQL's messages.
        std::size_t line = 1;
        std::size_t column = 1;
        for (std::size_t i = 0; i < pos_ && i < text_.size(); i += DecodeUtf8(text_, i).length)
        {
            if (text_[i] == '\n')
            {
                ++line;
                column = 1;
            }
            else
            {
                ++column;
            }
        }
        return Status(ErrorCode::kSyntaxError, std::to_string(line) + ":" + std::to_string(column) +
                                                   ": " + std::string(message));
    }

    std::string Found() const
    {
        if (AtEnd())
        {
            return "the end of the text";
        }
        const Utf8Char c = DecodeUtf8(text_, pos_);
        if (!c.valid || c.code_point < 0x20)
        {
            return "a byte that can't start a value";
        }
        return "`" + std::string(text_.substr(pos_, c.length)) + "`";
    }

    Result<JsonValue> ParseValue(int depth)
    {
        if (depth > kMaxDepth)
        {
            return Error("nested too deeply (the limit is 200 levels)");
        }
        switch (Peek())
        {
        case '{':
            return ParseObject(depth);
        case '[':
            return ParseArray(depth);
        case '"':
        {
            MAPSQL_ASSIGN_OR_RETURN(std::string text, ParseString());
            return JsonValue::String(std::move(text));
        }
        case 't':
            return ParseWord("true", JsonValue::Boolean(true));
        case 'f':
            return ParseWord("false", JsonValue::Boolean(false));
        case 'n':
            return ParseWord("null", JsonValue());
        default:
            if (Peek() == '-' || (Peek() >= '0' && Peek() <= '9'))
            {
                return ParseNumber();
            }
            return Error("expected a JSON value, found " + Found());
        }
    }

    Result<JsonValue> ParseWord(std::string_view word, JsonValue value)
    {
        if (text_.substr(pos_, word.size()) != word)
        {
            return Error("expected a JSON value, found " + Found());
        }
        pos_ += word.size();
        return value;
    }

    Result<JsonValue> ParseObject(int depth)
    {
        ++pos_; // {
        JsonValue::Object members;
        std::set<std::string, std::less<>> keys;
        SkipSpace();
        if (Peek() == '}')
        {
            ++pos_;
            return JsonValue::MakeObject(std::move(members));
        }
        while (true)
        {
            SkipSpace();
            if (Peek() != '"')
            {
                return Error("expected a key in double quotes, found " + Found());
            }
            const std::size_t key_start = pos_;
            MAPSQL_ASSIGN_OR_RETURN(std::string key, ParseString());
            if (!keys.insert(key).second)
            {
                pos_ = key_start;
                return Error("the key \"" + key + "\" appears twice");
            }
            SkipSpace();
            if (Peek() != ':')
            {
                return Error("expected `:` after the key, found " + Found());
            }
            ++pos_;
            SkipSpace();
            MAPSQL_ASSIGN_OR_RETURN(JsonValue value, ParseValue(depth + 1));
            members.emplace_back(std::move(key), std::move(value));
            SkipSpace();
            if (Peek() == ',')
            {
                ++pos_;
                continue;
            }
            if (Peek() == '}')
            {
                ++pos_;
                return JsonValue::MakeObject(std::move(members));
            }
            return Error("expected `,` or `}`, found " + Found());
        }
    }

    Result<JsonValue> ParseArray(int depth)
    {
        ++pos_; // [
        JsonValue::Array items;
        SkipSpace();
        if (Peek() == ']')
        {
            ++pos_;
            return JsonValue::MakeArray(std::move(items));
        }
        while (true)
        {
            SkipSpace();
            MAPSQL_ASSIGN_OR_RETURN(JsonValue value, ParseValue(depth + 1));
            items.push_back(std::move(value));
            SkipSpace();
            if (Peek() == ',')
            {
                ++pos_;
                continue;
            }
            if (Peek() == ']')
            {
                ++pos_;
                return JsonValue::MakeArray(std::move(items));
            }
            return Error("expected `,` or `]`, found " + Found());
        }
    }

    Result<std::uint32_t> ParseHex4()
    {
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i)
        {
            if (AtEnd())
            {
                return Error("a \\u escape needs four hex digits");
            }
            const char c = text_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9')
            {
                value |= static_cast<std::uint32_t>(c - '0');
            }
            else if (c >= 'a' && c <= 'f')
            {
                value |= static_cast<std::uint32_t>(c - 'a' + 10);
            }
            else if (c >= 'A' && c <= 'F')
            {
                value |= static_cast<std::uint32_t>(c - 'A' + 10);
            }
            else
            {
                --pos_;
                return Error("a \\u escape needs four hex digits");
            }
        }
        return value;
    }

    Result<std::string> ParseString()
    {
        const std::size_t start = pos_;
        ++pos_; // "
        std::string out;
        while (true)
        {
            if (AtEnd())
            {
                pos_ = start;
                return Error("this string is never closed");
            }
            const char c = Peek();
            if (c == '"')
            {
                ++pos_;
                return out;
            }
            if (static_cast<unsigned char>(c) < 0x20)
            {
                return Error("strings can't contain control characters; write them as escapes "
                             "such as \\n");
            }
            if (c != '\\')
            {
                const Utf8Char decoded = DecodeUtf8(text_, pos_);
                if (!decoded.valid)
                {
                    return Error("the text is not valid UTF-8");
                }
                out.append(text_.substr(pos_, decoded.length));
                pos_ += decoded.length;
                continue;
            }
            const std::size_t escape = pos_;
            ++pos_;
            if (AtEnd())
            {
                pos_ = start;
                return Error("this string is never closed");
            }
            switch (Peek())
            {
            case '"':
            case '\\':
            case '/':
                out += Peek();
                ++pos_;
                break;
            case 'b':
                out += '\b';
                ++pos_;
                break;
            case 'f':
                out += '\f';
                ++pos_;
                break;
            case 'n':
                out += '\n';
                ++pos_;
                break;
            case 'r':
                out += '\r';
                ++pos_;
                break;
            case 't':
                out += '\t';
                ++pos_;
                break;
            case 'u':
            {
                ++pos_;
                MAPSQL_ASSIGN_OR_RETURN(std::uint32_t code, ParseHex4());
                if (code >= 0xDC00 && code <= 0xDFFF)
                {
                    pos_ = escape;
                    return Error("a \\u escape is half of a surrogate pair without its first half");
                }
                if (code >= 0xD800 && code <= 0xDBFF)
                {
                    if (text_.substr(pos_, 2) != "\\u")
                    {
                        pos_ = escape;
                        return Error("a \\u escape is half of a surrogate pair without its second "
                                     "half");
                    }
                    pos_ += 2;
                    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t low, ParseHex4());
                    if (low < 0xDC00 || low > 0xDFFF)
                    {
                        pos_ = escape;
                        return Error("a \\u escape is half of a surrogate pair without its second "
                                     "half");
                    }
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                }
                AppendUtf8(out, static_cast<char32_t>(code));
                break;
            }
            default:
                pos_ = escape;
                return Error("unknown escape `\\" + std::string(1, text_[escape + 1]) + "`");
            }
        }
    }

    Result<JsonValue> ParseNumber()
    {
        const std::size_t start = pos_;
        const auto digits = [&]
        {
            const std::size_t first = pos_;
            while (!AtEnd() && Peek() >= '0' && Peek() <= '9')
            {
                ++pos_;
            }
            return pos_ - first;
        };
        if (Peek() == '-')
        {
            ++pos_;
        }
        const std::size_t integer_start = pos_;
        const std::size_t integer_digits = digits();
        if (integer_digits == 0)
        {
            return Error("expected digits after `-`");
        }
        if (integer_digits > 1 && text_[integer_start] == '0')
        {
            pos_ = integer_start;
            return Error("numbers can't have leading zeros");
        }
        bool is_integer = true;
        if (Peek() == '.')
        {
            is_integer = false;
            ++pos_;
            if (digits() == 0)
            {
                return Error("expected digits after the decimal point");
            }
        }
        if (Peek() == 'e' || Peek() == 'E')
        {
            is_integer = false;
            ++pos_;
            if (Peek() == '+' || Peek() == '-')
            {
                ++pos_;
            }
            if (digits() == 0)
            {
                return Error("expected digits in the exponent");
            }
        }
        const char *first = text_.data() + start;
        const char *last = text_.data() + pos_;
        if (is_integer)
        {
            std::int64_t value = 0;
            const auto [end, error] = std::from_chars(first, last, value);
            if (error == std::errc() && end == last)
            {
                return JsonValue::Integer(value);
            }
        }
        const double value =
            ParseFloatText(std::string_view(first, static_cast<std::size_t>(last - first)));
        if (!std::isfinite(value))
        {
            pos_ = start;
            return Error("this number is too large");
        }
        return JsonValue::Number(value);
    }

    std::string_view text_;
    std::size_t pos_ = 0;
};

void WriteString(std::string &out, std::string_view text)
{
    out += '"';
    for (const char c : text)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\u00";
                out += kHex[(c >> 4) & 0xF];
                out += kHex[c & 0xF];
            }
            else
            {
                out += c;
            }
        }
    }
    out += '"';
}

bool IsPlain(const JsonValue &value)
{
    return !value.IsArray() && !value.IsObject();
}

void Write(std::string &out, const JsonValue &value, bool pretty, int indent)
{
    const auto newline = [&](int level)
    {
        if (pretty)
        {
            out += '\n';
            out.append(static_cast<std::size_t>(2 * level), ' ');
        }
    };
    switch (value.GetKind())
    {
    case JsonValue::Kind::kNull:
        out += "null";
        return;
    case JsonValue::Kind::kBoolean:
        out += value.AsBoolean() ? "true" : "false";
        return;
    case JsonValue::Kind::kNumber:
    {
        if (value.IsInteger())
        {
            out += std::to_string(value.AsInteger());
            return;
        }
        char text[64];
        const auto [end, error] = std::to_chars(text, text + sizeof(text), value.AsNumber());
        assert(error == std::errc());
        const std::string_view number(text, static_cast<std::size_t>(end - text));
        out += number;
        if (number.find_first_of(".e") == std::string_view::npos)
        {
            out += ".0";
        }
        return;
    }
    case JsonValue::Kind::kString:
        WriteString(out, value.AsString());
        return;
    case JsonValue::Kind::kArray:
    {
        const JsonValue::Array &items = value.AsArray();
        const bool one_line = !pretty || std::all_of(items.begin(), items.end(), IsPlain);
        out += '[';
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            if (i > 0)
            {
                out += pretty && one_line ? ", " : ",";
            }
            if (!one_line)
            {
                newline(indent + 1);
            }
            Write(out, items[i], pretty, indent + 1);
        }
        if (!one_line && !items.empty())
        {
            newline(indent);
        }
        out += ']';
        return;
    }
    case JsonValue::Kind::kObject:
    {
        const JsonValue::Object &members = value.AsObject();
        out += '{';
        for (std::size_t i = 0; i < members.size(); ++i)
        {
            if (i > 0)
            {
                out += ',';
            }
            newline(indent + 1);
            WriteString(out, members[i].first);
            out += pretty ? ": " : ":";
            Write(out, members[i].second, pretty, indent + 1);
        }
        if (!members.empty())
        {
            newline(indent);
        }
        out += '}';
        return;
    }
    }
}

} // namespace

Result<JsonValue> ParseJson(std::string_view text)
{
    return JsonParser(text).Parse();
}

std::string WriteJson(const JsonValue &value, bool pretty)
{
    std::string out;
    Write(out, value, pretty, 0);
    return out;
}

} // namespace mapsql
