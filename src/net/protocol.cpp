#include "net/protocol.h"

#include <bit>
#include <cstring>

namespace mapsql
{
namespace
{

Status Malformed()
{
    return Status(ErrorCode::kIoError, "a malformed message arrived");
}

} // namespace

void MessageWriter::U32(std::uint32_t value)
{
    for (int i = 0; i < 4; ++i)
    {
        bytes_.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }
}

void MessageWriter::SetU32At(std::size_t at, std::uint32_t value)
{
    assert(at + 4 <= bytes_.size());
    for (int i = 0; i < 4; ++i)
    {
        bytes_[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

void MessageWriter::U64(std::uint64_t value)
{
    for (int i = 0; i < 8; ++i)
    {
        bytes_.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }
}

void MessageWriter::Bytes(std::string_view bytes)
{
    U32(static_cast<std::uint32_t>(bytes.size()));
    bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
}

// A value: its type ("NULL" for the type of an untyped NULL), whether it is NULL, then its
// payload (an integer, a double's bits, or bytes).
void MessageWriter::Write(const Value &value)
{
    Bytes(value.Type().ToString());
    U8(value.IsNull() ? 1 : 0);
    if (value.IsNull())
    {
        return;
    }
    switch (value.Type().Id())
    {
    case TypeId::kBoolean:
        U8(value.GetBoolean() ? 1 : 0);
        return;
    case TypeId::kReal:
    case TypeId::kDouble:
        U64(std::bit_cast<std::uint64_t>(value.GetDouble()));
        return;
    case TypeId::kText:
    case TypeId::kVarchar:
    case TypeId::kBlob:
        Bytes(value.GetBytes());
        return;
    case TypeId::kDecimal:
        if (value.Type().IsWideDecimal())
        {
            Bytes(value.GetBytes()); // Int128::Encode's 16 bytes
            return;
        }
        U64(static_cast<std::uint64_t>(value.GetInteger()));
        return;
    default:
        U64(static_cast<std::uint64_t>(value.GetInteger()));
        return;
    }
}

void MessageWriter::Write(const StatementResult &result)
{
    U32(static_cast<std::uint32_t>(result.columns.size()));
    for (std::size_t i = 0; i < result.columns.size(); ++i)
    {
        Bytes(result.columns[i]);
        Bytes(i < result.types.size() ? result.types[i].ToString() : std::string("NULL"));
    }
    U32(static_cast<std::uint32_t>(result.rows.size()));
    for (const std::vector<Value> &row : result.rows)
    {
        for (const Value &value : row)
        {
            Write(value);
        }
    }
    U8(result.changed ? 1 : 0);
    U64(result.changed.value_or(0));
    Bytes(result.text);
}

Status MessageReader::Need(std::size_t count) const
{
    return bytes_.size() - at_ < count ? Malformed() : Status::Ok();
}

Result<std::uint8_t> MessageReader::U8()
{
    MAPSQL_RETURN_IF_ERROR(Need(1));
    return bytes_[at_++];
}

Result<std::uint32_t> MessageReader::U32()
{
    MAPSQL_RETURN_IF_ERROR(Need(4));
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i)
    {
        value |= std::uint32_t{bytes_[at_++]} << (8 * i);
    }
    return value;
}

Result<std::uint64_t> MessageReader::U64()
{
    MAPSQL_RETURN_IF_ERROR(Need(8));
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
    {
        value |= std::uint64_t{bytes_[at_++]} << (8 * i);
    }
    return value;
}

Result<std::string> MessageReader::Bytes()
{
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t size, U32());
    MAPSQL_RETURN_IF_ERROR(Need(size));
    std::string bytes(reinterpret_cast<const char *>(bytes_.data() + at_), size);
    at_ += size;
    return bytes;
}

Result<Value> MessageReader::ReadValue()
{
    MAPSQL_ASSIGN_OR_RETURN(const std::string type_text, Bytes());
    MAPSQL_ASSIGN_OR_RETURN(const std::uint8_t null, U8());
    LogicalType type;
    if (type_text != "NULL")
    {
        Result<LogicalType> parsed = LogicalType::Parse(type_text);
        if (!parsed.IsOk())
        {
            return Malformed();
        }
        type = *parsed;
    }
    if (null != 0 || !type.IsValid())
    {
        return Value::Null(type);
    }
    switch (type.Id())
    {
    case TypeId::kBoolean:
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::uint8_t value, U8());
        return Value::Boolean(value != 0);
    }
    case TypeId::kReal:
    case TypeId::kDouble:
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t bits, U64());
        const double value = std::bit_cast<double>(bits);
        return type.Id() == TypeId::kReal ? Value::Real(static_cast<float>(value))
                                          : Value::Double(value);
    }
    case TypeId::kText:
    case TypeId::kVarchar:
    {
        MAPSQL_ASSIGN_OR_RETURN(std::string text, Bytes());
        return Value::Text(std::move(text), type);
    }
    case TypeId::kBlob:
    {
        MAPSQL_ASSIGN_OR_RETURN(std::string bytes, Bytes());
        return Value::Blob(std::move(bytes));
    }
    case TypeId::kDecimal:
        if (type.IsWideDecimal())
        {
            MAPSQL_ASSIGN_OR_RETURN(const std::string bytes, Bytes());
            if (bytes.size() != 16)
            {
                return Malformed();
            }
            const Int128 unscaled = Int128::Decode(bytes);
            if (!unscaled.HasAtMostDigits(type.Precision()))
            {
                return Malformed();
            }
            return Value::WideDecimal(unscaled, type);
        }
        break;
    default:
        break;
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t raw, U64());
    const auto value = static_cast<std::int64_t>(raw);
    switch (type.Id())
    {
    case TypeId::kSmallInt:
        return Value::SmallInt(static_cast<std::int16_t>(value));
    case TypeId::kInteger:
        return Value::Integer(static_cast<std::int32_t>(value));
    case TypeId::kBigInt:
        return Value::BigInt(value);
    case TypeId::kDecimal:
        return Value::Decimal(value, type);
    case TypeId::kDate:
        return Value::Date(static_cast<std::int32_t>(value));
    case TypeId::kTime:
        return Value::Time(value);
    case TypeId::kTimestamp:
        return Value::Timestamp(value);
    default:
        return Malformed();
    }
}

Result<StatementResult> MessageReader::ReadResult()
{
    StatementResult result;
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t columns, U32());
    // Counts are checked against the bytes left before anything is allocated for them: a column
    // takes at least 8 bytes (its name and type) and a value at least 5 (its type and NULL flag).
    if (std::uint64_t{columns} * 8 > Remaining())
    {
        return Malformed();
    }
    for (std::uint32_t i = 0; i < columns; ++i)
    {
        MAPSQL_ASSIGN_OR_RETURN(std::string name, Bytes());
        MAPSQL_ASSIGN_OR_RETURN(const std::string type_text, Bytes());
        LogicalType type;
        if (type_text != "NULL")
        {
            Result<LogicalType> parsed = LogicalType::Parse(type_text);
            if (!parsed.IsOk())
            {
                return Malformed();
            }
            type = *parsed;
        }
        result.columns.push_back(std::move(name));
        result.types.push_back(type);
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t rows, U32());
    // Rows of no columns take no bytes, so only a count that fits the rest can be believed.
    if ((columns == 0 && rows != 0) || std::uint64_t{rows} * columns * 5 > Remaining())
    {
        return Malformed();
    }
    for (std::uint32_t r = 0; r < rows; ++r)
    {
        std::vector<Value> row;
        for (std::uint32_t c = 0; c < columns; ++c)
        {
            MAPSQL_ASSIGN_OR_RETURN(Value value, ReadValue());
            row.push_back(std::move(value));
        }
        result.rows.push_back(std::move(row));
    }
    MAPSQL_ASSIGN_OR_RETURN(const std::uint8_t changed, U8());
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t count, U64());
    if (changed != 0)
    {
        result.changed = count;
    }
    MAPSQL_ASSIGN_OR_RETURN(result.text, Bytes());
    return result;
}

void AppendFrame(std::vector<std::uint8_t> &out, MessageType type, const MessageWriter &payload)
{
    const std::vector<std::uint8_t> &bytes = payload.Payload();
    out.push_back(static_cast<std::uint8_t>(type));
    const auto size = static_cast<std::uint32_t>(bytes.size());
    for (int i = 0; i < 4; ++i)
    {
        out.push_back(static_cast<std::uint8_t>(size >> (8 * i)));
    }
    out.insert(out.end(), bytes.begin(), bytes.end());
}

namespace
{

constexpr std::size_t kFrameHeaderSize = 5;

std::uint32_t FrameLength(std::span<const std::uint8_t> header)
{
    std::uint32_t size = 0;
    for (std::size_t i = 0; i < 4; ++i)
    {
        size |= std::uint32_t{header[1 + i]} << (8 * i);
    }
    return size;
}

Status FrameTooLarge(std::uint32_t limit)
{
    return Status(ErrorCode::kIoError,
                  limit == kMaxFrameSize ? "a message larger than 1 GiB arrived"
                                         : "a message larger than " + std::to_string(limit / 1024) +
                                               " KiB arrived before logging in");
}

} // namespace

Result<std::optional<Message>> TakeFrame(ByteQueue &bytes, std::uint32_t limit)
{
    if (bytes.Size() < kFrameHeaderSize)
    {
        return std::optional<Message>();
    }
    const std::span<const std::uint8_t> data = bytes.Data();
    const std::uint32_t size = FrameLength(data);
    if (size > limit)
    {
        return FrameTooLarge(limit);
    }
    if (data.size() - kFrameHeaderSize < size)
    {
        return std::optional<Message>();
    }
    std::vector<std::uint8_t> payload(data.begin() + kFrameHeaderSize,
                                      data.begin() + kFrameHeaderSize + size);
    const auto type = static_cast<MessageType>(data[0]);
    bytes.Consume(kFrameHeaderSize + size);
    return std::optional<Message>(Message{type, MessageReader(std::move(payload))});
}

Status WriteMessage(Socket &socket, MessageType type, const MessageWriter &payload)
{
    std::vector<std::uint8_t> frame;
    frame.reserve(kFrameHeaderSize + payload.Payload().size());
    AppendFrame(frame, type, payload);
    return socket.SendAll(frame);
}

Result<Message> ReadMessage(Socket &socket, std::uint32_t limit)
{
    std::uint8_t header[kFrameHeaderSize];
    MAPSQL_RETURN_IF_ERROR(socket.ReceiveAll(header));
    const std::uint32_t size = FrameLength(header);
    if (size > limit)
    {
        return FrameTooLarge(limit);
    }
    std::vector<std::uint8_t> payload(size);
    MAPSQL_RETURN_IF_ERROR(socket.ReceiveAll(payload));
    return Message{static_cast<MessageType>(header[0]), MessageReader(std::move(payload))};
}

MessageWriter ErrorPayload(const Status &status)
{
    MessageWriter writer;
    writer.U8(static_cast<std::uint8_t>(status.Code()));
    writer.Bytes(status.Message());
    writer.U32(status.Span() ? status.Span()->offset : 0xFFFF'FFFF);
    writer.U32(status.Span() ? status.Span()->length : 0);
    return writer;
}

Status ReadError(MessageReader &reader)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::uint8_t code, reader.U8());
    MAPSQL_ASSIGN_OR_RETURN(std::string message, reader.Bytes());
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t offset, reader.U32());
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t length, reader.U32());
    if (code == 0)
    {
        return Malformed();
    }
    Status status(static_cast<ErrorCode>(code), std::move(message));
    return offset == 0xFFFF'FFFF ? status : std::move(status).WithSpan({offset, length});
}

} // namespace mapsql
