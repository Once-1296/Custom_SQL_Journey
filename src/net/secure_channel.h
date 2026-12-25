#pragma once

// The encrypted part of a connection. After the handshake (net/noise.h), everything either side
// sends is a stream of messages (net/protocol.h) cut into records:
//
//   length (2 bytes, little-endian) | ciphertext (length bytes: the encrypted bytes, then a tag)
//
// A record holds up to 65519 bytes of the stream, so it fits Noise's limit of 65535 bytes per
// message. Each direction has its own key and counts its records, so a record that is changed,
// dropped, replayed or moved fails to decrypt and ends the connection.

#include "common/status.h"
#include "common/x25519.h"
#include "net/byte_queue.h"
#include "net/noise.h"
#include "net/protocol.h"
#include "net/socket.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace mapsql
{

inline constexpr std::size_t kMaxRecordPlaintext = 65535 - kAeadTagSize;

// What both sides put into the handshake's prologue, so they agree on the protocol version.
std::vector<std::uint8_t> HandshakePrologue(std::uint32_t version);

class SecureChannel
{
public:
    explicit SecureChannel(NoiseTransport transport) : transport_(std::move(transport)) {}

    // Encrypts the message's frame as records, appended to `out`.
    Status Seal(MessageType type, const MessageWriter &payload, std::vector<std::uint8_t> &out);
    // Encrypts bytes of the stream as they are, whole frames or not (the fuzzer sends any bytes).
    Status SealRaw(std::span<const std::uint8_t> bytes, std::vector<std::uint8_t> &out)
    {
        return SealBytes(bytes, {}, out);
    }
    // Decrypts every whole record at the front of `raw` into `plain`. kIoError if a record
    // doesn't authenticate or is too short to.
    Status Open(ByteQueue &raw, ByteQueue &plain);

    // The handshake hash, which the login signs (channel binding).
    const Sha256Digest &Binding() const noexcept { return transport_.handshake_hash; }
    const X25519Key &ServerKey() const noexcept { return transport_.server_key; }

private:
    Status SealBytes(std::span<const std::uint8_t> first, std::span<const std::uint8_t> second,
                     std::vector<std::uint8_t> &out);

    NoiseTransport transport_;
};

// The client's end of an encrypted connection: whole messages, written and read blocking.
class SecureStream
{
public:
    // Connects and runs the handshake. When `server_key` is set, the server must have that key:
    // kPermissionDenied if it doesn't. An Error the server sends instead of its reply (too many
    // connections, another protocol version) comes back as that error.
    static Result<SecureStream> Connect(const std::string &host, std::uint16_t port,
                                        const std::optional<X25519Key> &server_key);

    Status Write(MessageType type, const MessageWriter &payload = {});
    Result<Message> Read();

    const SecureChannel &Channel() const noexcept { return channel_; }

private:
    SecureStream(Socket socket, SecureChannel channel)
        : socket_(std::move(socket)), channel_(std::move(channel))
    {
    }

    Socket socket_;
    SecureChannel channel_;
    ByteQueue raw_;
    ByteQueue plain_;
};

// A server key as 64 hexadecimal digits, and back (nullopt for anything else).
std::string ServerKeyText(const X25519Key &key);
std::optional<X25519Key> ParseServerKey(std::string_view text);

} // namespace mapsql
