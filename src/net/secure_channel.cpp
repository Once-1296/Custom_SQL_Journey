#include "net/secure_channel.h"

#include <algorithm>
#include <cstring>

namespace mapsql
{
namespace
{

std::string_view AsChars(std::span<const std::uint8_t> bytes)
{
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

int KeyHexDigit(char c)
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

std::vector<std::uint8_t> HandshakePrologue(std::uint32_t version)
{
    std::vector<std::uint8_t> prologue = {'M', 'A', 'P', 'S', 'Q', 'L'};
    for (int i = 0; i < 4; ++i)
    {
        prologue.push_back(static_cast<std::uint8_t>(version >> (8 * i)));
    }
    return prologue;
}

Status SecureChannel::Seal(MessageType type, const MessageWriter &payload,
                           std::vector<std::uint8_t> &out)
{
    // The frame's header and payload are sealed as if they were one run of bytes, without
    // copying a large payload into a frame first.
    std::vector<std::uint8_t> header;
    AppendFrame(header, type);
    const auto size = static_cast<std::uint32_t>(payload.Payload().size());
    for (std::size_t i = 0; i < 4; ++i)
    {
        header[1 + i] = static_cast<std::uint8_t>(size >> (8 * i));
    }
    return SealBytes(header, payload.Payload(), out);
}

Status SecureChannel::SealBytes(std::span<const std::uint8_t> first,
                                std::span<const std::uint8_t> second,
                                std::vector<std::uint8_t> &out)
{
    const std::size_t total = first.size() + second.size();
    std::vector<std::uint8_t> chunk;
    for (std::size_t at = 0; at < total;)
    {
        const std::size_t take = std::min(kMaxRecordPlaintext, total - at);
        chunk.clear();
        for (std::size_t i = at; i < at + take;)
        {
            const bool in_first = i < first.size();
            const std::span<const std::uint8_t> part =
                in_first ? first.subspan(i) : second.subspan(i - first.size());
            const std::size_t count = std::min(part.size(), at + take - i);
            chunk.insert(chunk.end(), part.begin(),
                         part.begin() + static_cast<std::ptrdiff_t>(count));
            i += count;
        }
        const std::size_t length_at = out.size();
        out.push_back(0);
        out.push_back(0);
        MAPSQL_RETURN_IF_ERROR(transport_.send.Encrypt({}, chunk, out));
        const std::size_t length = out.size() - length_at - 2;
        out[length_at] = static_cast<std::uint8_t>(length);
        out[length_at + 1] = static_cast<std::uint8_t>(length >> 8);
        at += take;
    }
    return Status::Ok();
}

Status SecureChannel::Open(ByteQueue &raw, ByteQueue &plain)
{
    while (raw.Size() >= 2)
    {
        const std::span<const std::uint8_t> data = raw.Data();
        const std::size_t length = std::size_t{data[0]} | (std::size_t{data[1]} << 8);
        if (length < kAeadTagSize)
        {
            return Status(ErrorCode::kIoError, "a record too short to be encrypted arrived");
        }
        if (data.size() - 2 < length)
        {
            break;
        }
        MAPSQL_RETURN_IF_ERROR(
            transport_.receive.Decrypt({}, data.subspan(2, length), plain.Back()));
        raw.Consume(2 + length);
    }
    return Status::Ok();
}

Result<SecureStream> SecureStream::Connect(const std::string &host, std::uint16_t port,
                                           const std::optional<X25519Key> &server_key)
{
    MAPSQL_ASSIGN_OR_RETURN(Socket socket, Socket::Connect(host, port));
    MAPSQL_ASSIGN_OR_RETURN(const X25519KeyPair ephemeral, MakeX25519KeyPair());
    NoiseHandshake handshake =
        NoiseHandshake::Client(HandshakePrologue(kProtocolVersion), ephemeral);
    MessageWriter first;
    first.U32(kProtocolVersion);
    first.Bytes(AsChars(handshake.WriteFirst({})));
    MAPSQL_RETURN_IF_ERROR(WriteMessage(socket, MessageType::kHandshake, first));
    MAPSQL_ASSIGN_OR_RETURN(Message reply, ReadMessage(socket, kMaxLoginFrameSize));
    if (reply.type == MessageType::kError)
    {
        return ReadError(reply.reader);
    }
    if (reply.type != MessageType::kHandshakeReply)
    {
        return Status(ErrorCode::kIoError, "the server sent an unexpected message");
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::string second, reply.reader.Bytes());
    MAPSQL_RETURN_IF_ERROR(handshake.ReadSecond(AsBytes(second)).GetStatus());
    NoiseTransport transport = handshake.Finish();
    if (server_key && transport.server_key != *server_key)
    {
        return Status(ErrorCode::kPermissionDenied,
                      "the server's key is " + ServerKeyText(transport.server_key) +
                          ", not the one the URI names: it may not be the server it claims to be");
    }
    return SecureStream(std::move(socket), SecureChannel(std::move(transport)));
}

Status SecureStream::Write(MessageType type, const MessageWriter &payload)
{
    std::vector<std::uint8_t> records;
    MAPSQL_RETURN_IF_ERROR(channel_.Seal(type, payload, records));
    return socket_.SendAll(records);
}

Result<Message> SecureStream::Read()
{
    std::vector<std::uint8_t> buffer(64 * 1024);
    while (true)
    {
        MAPSQL_ASSIGN_OR_RETURN(std::optional<Message> message, TakeFrame(plain_, kMaxFrameSize));
        if (message)
        {
            return std::move(*message);
        }
        MAPSQL_ASSIGN_OR_RETURN(const std::size_t count, socket_.ReceiveSome(buffer));
        raw_.Append(std::span(buffer).first(count));
        MAPSQL_RETURN_IF_ERROR(channel_.Open(raw_, plain_));
    }
}

std::string ServerKeyText(const X25519Key &key)
{
    return ToHex(key);
}

std::optional<X25519Key> ParseServerKey(std::string_view text)
{
    if (text.size() != 64)
    {
        return std::nullopt;
    }
    X25519Key key{};
    for (std::size_t i = 0; i < key.size(); ++i)
    {
        const int high = KeyHexDigit(text[2 * i]);
        const int low = KeyHexDigit(text[2 * i + 1]);
        if (high < 0 || low < 0)
        {
            return std::nullopt;
        }
        key[i] = static_cast<std::uint8_t>(high * 16 + low);
    }
    return key;
}

} // namespace mapsql
