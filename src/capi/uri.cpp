#include "capi/uri.h"

#include "net/secure_channel.h"
#ifndef MAPSQL_OMIT_NETWORK
#include "client/remote.h"
#endif

#include <charconv>

namespace mapsql
{
namespace
{

Status InvalidUri(std::string_view uri, std::string why)
{
    return Status(ErrorCode::kInvalidArgument,
                  "the URI " + std::string(uri) + " " + std::move(why));
}

int UriHexDigit(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

} // namespace

// Here rather than with the rest of the secure channel, so that a library built without the
// network (MAPSQL_OMIT_NETWORK) still checks URIs as one with it does.
std::optional<X25519Key> ParseServerKey(std::string_view text)
{
    if (text.size() != 64)
    {
        return std::nullopt;
    }
    X25519Key key{};
    for (std::size_t i = 0; i < key.size(); ++i)
    {
        const int high = UriHexDigit(text[2 * i]);
        const int low = UriHexDigit(text[2 * i + 1]);
        if (high < 0 || low < 0)
        {
            return std::nullopt;
        }
        key[i] = static_cast<std::uint8_t>(high * 16 + low);
    }
    return key;
}

Result<Uri> ParseUri(std::string_view text)
{
    Uri uri;
    if (text.starts_with("mapsql://"))
    {
        uri.remote = true;
        std::string_view rest = text.substr(9);
        if (const std::size_t question = rest.find('?'); question != std::string_view::npos)
        {
            std::string_view options = rest.substr(question + 1);
            rest = rest.substr(0, question);
            while (!options.empty())
            {
                const std::size_t amp = std::min(options.find('&'), options.size());
                const std::string_view option = options.substr(0, amp);
                options = amp < options.size() ? options.substr(amp + 1) : std::string_view();
                const std::size_t equals = option.find('=');
                const std::string_view key = option.substr(0, equals);
                const std::string_view value = equals == std::string_view::npos
                                                   ? std::string_view()
                                                   : option.substr(equals + 1);
                if (key != "server_key")
                {
                    return InvalidUri(text, "has an unknown option " + std::string(key));
                }
                uri.server_key = ParseServerKey(value);
                if (!uri.server_key)
                {
                    return InvalidUri(text, "has a server_key that isn't 64 hexadecimal digits");
                }
            }
        }
        if (const std::size_t slash = rest.find('/'); slash != std::string_view::npos)
        {
            rest = rest.substr(0, slash); // a database name is for later: the server has one
        }
        const std::size_t at = rest.find('@');
        if (at == std::string_view::npos || at == 0)
        {
            return InvalidUri(text, "needs a user: mapsql://USER@HOST[:PORT]");
        }
        uri.user = std::string(rest.substr(0, at));
        std::string_view host = rest.substr(at + 1);
        if (const std::size_t colon = host.rfind(':'); colon != std::string_view::npos)
        {
            const std::string_view port = host.substr(colon + 1);
            unsigned value = 0;
            const auto [end, error] =
                std::from_chars(port.data(), port.data() + port.size(), value);
            if (error != std::errc() || end != port.data() + port.size() || value == 0 ||
                value > 65535)
            {
                return InvalidUri(text, "has a port that isn't from 1 to 65535");
            }
            uri.port = static_cast<std::uint16_t>(value);
            host = host.substr(0, colon);
        }
        if (host.empty())
        {
            return InvalidUri(text, "needs a host: mapsql://USER@HOST[:PORT]");
        }
        uri.host = std::string(host);
        return uri;
    }
    std::string_view path = text.starts_with("file:") ? text.substr(5) : text;
    if (const std::size_t question = path.find('?'); question != std::string_view::npos)
    {
        std::string_view options = path.substr(question + 1);
        path = path.substr(0, question);
        while (!options.empty())
        {
            const std::size_t amp = std::min(options.find('&'), options.size());
            const std::string_view option = options.substr(0, amp);
            options = amp < options.size() ? options.substr(amp + 1) : std::string_view();
            const std::size_t equals = option.find('=');
            const std::string_view key = option.substr(0, equals);
            const std::string_view value =
                equals == std::string_view::npos ? std::string_view() : option.substr(equals + 1);
            if (key != "password_iterations" && key != "cache_pages" && key != "threads" &&
                key != "statement_timeout")
            {
                return InvalidUri(text, "has an unknown option " + std::string(key));
            }
            std::uint32_t number = 0;
            const auto [end, error] =
                std::from_chars(value.data(), value.data() + value.size(), number);
            if (error != std::errc() || end != value.data() + value.size() || number == 0)
            {
                return InvalidUri(text,
                                  "has " + std::string(key) + " that isn't a positive number");
            }
            if (key == "cache_pages")
            {
                uri.options.cache_pages = number;
            }
            else if (key == "threads")
            {
                uri.options.threads = number;
            }
            else if (key == "statement_timeout")
            {
                uri.options.statement_timeout = std::chrono::milliseconds(number);
            }
            else
            {
                uri.options.password_iterations = number;
            }
        }
    }
    if (path.empty())
    {
        return InvalidUri(text, "names no file; use :memory: for a database in memory");
    }
    if (path != ":memory:")
    {
        uri.path = std::string(path);
    }
    return uri;
}

Result<std::unique_ptr<Connection>> OpenUri(std::string_view text, std::string_view password)
{
    MAPSQL_ASSIGN_OR_RETURN(const Uri uri, ParseUri(text));
    if (uri.remote)
    {
#ifndef MAPSQL_OMIT_NETWORK
        return OpenRemote(uri.user, uri.host, uri.port, password, uri.server_key);
#else
        static_cast<void>(password);
        return Status(ErrorCode::kNotSupported,
                      "this MapSQL was built without the network (MAPSQL_OMIT_NETWORK), so it "
                      "opens files and :memory:, not " +
                          std::string(text));
#endif
    }
    return OpenEmbedded(uri.path, uri.options);
}

} // namespace mapsql
