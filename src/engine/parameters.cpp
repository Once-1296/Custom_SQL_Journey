#include "engine/parameters.h"

#include <algorithm>
#include <charconv>

namespace mapsql
{
namespace
{

void Visit(const SyntaxNode *node, StatementParameters &parameters, std::uint32_t &largest,
           Status &status)
{
    for (const SyntaxElement &child : node->Children())
    {
        if (!status.IsOk())
        {
            return;
        }
        if (child.node != nullptr)
        {
            Visit(child.node, parameters, largest, status);
            continue;
        }
        const SyntaxToken *token = child.token;
        if (token->Kind() != TokenKind::kParameter && token->Kind() != TokenKind::kNamedParameter)
        {
            continue;
        }
        const std::string_view text = token->Text();
        std::uint32_t number = 0;
        if (token->Kind() == TokenKind::kNamedParameter)
        {
            number = parameters.Find(text);
            if (number == 0)
            {
                number = largest + 1;
            }
        }
        else if (text.size() == 1)
        {
            number = largest + 1;
        }
        else
        {
            const auto [end, error] =
                std::from_chars(text.data() + 1, text.data() + text.size(), number);
            if (error != std::errc() || end != text.data() + text.size() || number == 0 ||
                number > kMaxParameters)
            {
                status =
                    Status(ErrorCode::kSyntaxError, "parameter numbers run from 1 to 65535, not " +
                                                        std::string(text.substr(1)))
                        .WithSpan(token->Span());
                return;
            }
        }
        if (number > kMaxParameters)
        {
            status =
                Status(ErrorCode::kSyntaxError, "a statement can have at most 65535 parameters")
                    .WithSpan(token->Span());
            return;
        }
        largest = std::max(largest, number);
        if (parameters.names.size() < number)
        {
            parameters.names.resize(number);
        }
        if (token->Kind() == TokenKind::kNamedParameter)
        {
            parameters.names[number - 1] = std::string(text);
        }
        parameters.number_at[token->Span().offset] = number;
    }
}

} // namespace

std::uint32_t StatementParameters::Find(std::string_view name) const noexcept
{
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        if (names[i] == name)
        {
            return static_cast<std::uint32_t>(i + 1);
        }
    }
    return 0;
}

const Value *StatementParameters::At(std::uint32_t offset) const noexcept
{
    static const Value kNull;
    const auto found = number_at.find(offset);
    if (found == number_at.end())
    {
        return nullptr;
    }
    const std::uint32_t number = found->second;
    return number <= values.size() ? &values[number - 1] : &kNull;
}

Result<StatementParameters> NumberParameters(const SyntaxNode *statement)
{
    StatementParameters parameters;
    std::uint32_t largest = 0;
    Status status;
    Visit(statement, parameters, largest, status);
    MAPSQL_RETURN_IF_ERROR(status);
    return parameters;
}

} // namespace mapsql
