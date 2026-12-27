#pragma once

// The wire protocol between the client (client/remote.h) and mapsqld (server/server.h),
// described in docs/internals/protocol.md. Every message is a frame:
//
//   type (1 byte) | payload length (4 bytes, little-endian) | payload
//
// Payloads are built from integers (little-endian), strings and blobs (a 4-byte length, then the
// bytes) and values (their type as SQL writes it, a NULL flag, then the payload).
//
// A connection starts with a handshake in the clear (Handshake, HandshakeReply: net/noise.h);
// every message after it travels encrypted (net/secure_channel.h).

#include "common/status.h"
#include "engine/session.h"
#include "net/byte_queue.h"
#include "net/socket.h"
#include "types/value.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

inline constexpr std::uint32_t kProtocolVersion = 2;
inline constexpr std::uint32_t kMaxFrameSize = 1u << 30;
// Before logging in, nobody needs more: the largest message is a Hello with a long user name.
inline constexpr std::uint32_t kMaxLoginFrameSize = 64 * 1024;

// What a server does beyond protocol 2 as 2.0 spoke it, said by the u32 at the end of its
// Welcome (a 2.0 or 2.1 server sends none: no features).
inline constexpr std::uint32_t kFeatureBatch = 1; // the Batch message

enum class MessageType : std::uint8_t
{
    // Client to server.
    kHello = 1,   // user, client nonce
    kProof = 2,   // the SCRAM client proof
    kPrepare = 3, // SQL
    kExecute = 4, // SQL, parameter values
    kScript = 5,  // SQL
    kGoodbye = 6,
    kHandshake = 7, // in the clear: protocol version, the Noise handshake's first message
    kBatch = 8,     // SQL, then rows of parameter values (if the server has kFeatureBatch)
    // Server to client.
    kChallenge = 64,      // salt, iterations, server nonce
    kWelcome = 65,        // the SCRAM server signature, then the features (from 2.2)
    kError = 66,          // code, message, offset in the statement (-1 for none)
    kParameters = 67,     // parameter names
    kResults = 68,        // the results of an execution
    kChanged = 69,        // a script's last changed-row count, if it had one
    kHandshakeReply = 70, // in the clear: the Noise handshake's second message
};

class MessageWriter
{
public:
    void U8(std::uint8_t value) { bytes_.push_back(value); }
    void U32(std::uint32_t value);
    void U64(std::uint64_t value);
    void Bytes(std::string_view bytes);
    void Write(const Value &value);
    void Write(const StatementResult &result);
    const std::vector<std::uint8_t> &Payload() const noexcept { return bytes_; }
    std::size_t Size() const noexcept { return bytes_.size(); }
    // Writes `value` over the u32 at `at`, for a count known only after what it counts.
    void SetU32At(std::size_t at, std::uint32_t value);

private:
    std::vector<std::uint8_t> bytes_;
};

// Reads a payload; every read fails with kIoError ("the server sent a malformed message")
// rather than reading past the end.
class MessageReader
{
public:
    explicit MessageReader(std::vector<std::uint8_t> payload) : bytes_(std::move(payload)) {}

    Result<std::uint8_t> U8();
    Result<std::uint32_t> U32();
    Result<std::uint64_t> U64();
    Result<std::string> Bytes();
    Result<Value> ReadValue();
    Result<StatementResult> ReadResult();
    bool AtEnd() const noexcept { return at_ == bytes_.size(); }
    std::size_t Remaining() const noexcept { return bytes_.size() - at_; }

private:
    Status Need(std::size_t count) const;

    std::vector<std::uint8_t> bytes_;
    std::size_t at_ = 0;
};

struct Message
{
    MessageType type;
    MessageReader reader;
};

// Appends a message's frame to `out`.
void AppendFrame(std::vector<std::uint8_t> &out, MessageType type,
                 const MessageWriter &payload = {});
// Takes the frame at the front of `bytes` once all of it has arrived (nullopt until then).
// kIoError for a frame whose length is over `limit`, as soon as its header is in.
Result<std::optional<Message>> TakeFrame(ByteQueue &bytes, std::uint32_t limit);

// Frames over a blocking socket, in the clear: the handshake and its errors. Not SendMessage and
// ReceiveMessage: windows.h makes SendMessage a macro, which would rename it in part of the
// amalgamation.
Status WriteMessage(Socket &socket, MessageType type, const MessageWriter &payload = {});
Result<Message> ReadMessage(Socket &socket, std::uint32_t limit = kMaxFrameSize);

// An error as a kError message's payload, and back.
MessageWriter ErrorPayload(const Status &status);
Status ReadError(MessageReader &reader);

} // namespace mapsql
