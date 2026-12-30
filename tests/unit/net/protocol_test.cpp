#include "net/protocol.h"

#include <gtest/gtest.h>

#include <limits>

namespace mapsql
{
namespace
{

MessageReader ReaderOf(const MessageWriter &writer)
{
    return MessageReader(writer.Payload());
}

Value RoundTrip(const Value &value)
{
    MessageWriter writer;
    writer.Write(value);
    MessageReader reader = ReaderOf(writer);
    Result<Value> read = reader.ReadValue();
    EXPECT_TRUE(read.IsOk()) << read.GetStatus();
    EXPECT_TRUE(reader.AtEnd());
    return read.IsOk() ? *read : Value::Null(LogicalType());
}

TEST(ProtocolTest, EveryTypeOfValueCrossesUnchanged)
{
    const std::vector<Value> values = {
        Value::Boolean(true),
        Value::Boolean(false),
        Value::SmallInt(-32768),
        Value::Integer(std::numeric_limits<std::int32_t>::min()),
        Value::BigInt(std::numeric_limits<std::int64_t>::max()),
        Value::Real(1.5f),
        Value::Double(-0.1),
        Value::Decimal(-12345, LogicalType::Decimal(9, 3)),
        Value::WideDecimal(Int128::FromWords(0x5, 0x6BC75E2D63100000), // 10^20 * 1.0
                           LogicalType::Decimal(38, 2)),
        Value::WideDecimal(-7, LogicalType::Decimal(20, 6)),
        Value::Text("h\xC3\xA9llo"),
        Value::Text("abc", LogicalType::Varchar(5)),
        Value::Text(std::string("a\0b", 3)),
        Value::Blob(std::string("\x00\xFF", 2)),
        Value::Date(-719162),
        Value::Time(86'399'999'999),
        Value::Timestamp(-1),
    };
    for (const Value &value : values)
    {
        const Value read = RoundTrip(value);
        EXPECT_EQ(read, value);
        EXPECT_EQ(read.Type(), value.Type()) << value.Type().ToString();
    }
}

TEST(ProtocolTest, NullsKeepTheirTypes)
{
    EXPECT_EQ(RoundTrip(Value::Null(LogicalType::BigInt())).Type(), LogicalType::BigInt());
    EXPECT_TRUE(RoundTrip(Value::Null(LogicalType::BigInt())).IsNull());
    EXPECT_FALSE(RoundTrip(Value::Null(LogicalType())).Type().IsValid());
}

TEST(ProtocolTest, AResultCrossesWithItsColumnsRowsAndCount)
{
    StatementResult result;
    result.columns = {"id", "name"};
    result.types = {LogicalType::BigInt(), LogicalType::Text()};
    result.rows = {{Value::BigInt(1), Value::Text("ada")},
                   {Value::BigInt(2), Value::Null(LogicalType::Text())}};
    result.changed = 7;
    result.text = "notes";
    MessageWriter writer;
    writer.Write(result);
    MessageReader reader = ReaderOf(writer);
    const Result<StatementResult> read = reader.ReadResult();
    ASSERT_TRUE(read.IsOk()) << read.GetStatus();
    EXPECT_EQ(read->columns, result.columns);
    EXPECT_EQ(read->types, result.types);
    EXPECT_EQ(read->rows, result.rows);
    EXPECT_EQ(read->changed, std::optional<std::uint64_t>(7));
    EXPECT_EQ(read->text, "notes");
}

TEST(ProtocolTest, AShortOrGarbledPayloadIsAnErrorNotACrash)
{
    MessageWriter writer;
    writer.Write(Value::Text("hello"));
    std::vector<std::uint8_t> bytes = writer.Payload();
    for (std::size_t size = 0; size < bytes.size(); ++size)
    {
        MessageReader reader(
            std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + static_cast<long>(size)));
        EXPECT_EQ(reader.ReadValue().GetStatus().Code(), ErrorCode::kIoError) << size;
    }
    MessageWriter bad_type;
    bad_type.Bytes("NOT A TYPE");
    bad_type.U8(0);
    MessageReader reader = ReaderOf(bad_type);
    EXPECT_EQ(reader.ReadValue().GetStatus().Message(), "a malformed message arrived");
    // A length that runs past the end.
    MessageWriter long_bytes;
    long_bytes.U32(1000);
    MessageReader long_reader = ReaderOf(long_bytes);
    EXPECT_EQ(long_reader.Bytes().GetStatus().Code(), ErrorCode::kIoError);
}

// A wide DECIMAL's payload is its 16 bytes, of a number that fits its type.
TEST(ProtocolTest, AWideDecimalMustBeSixteenBytesThatFitItsType)
{
    const auto read = [](const std::string &type, const std::string &bytes)
    {
        MessageWriter writer;
        writer.Bytes(type);
        writer.U8(0);
        writer.Bytes(bytes);
        MessageReader reader = ReaderOf(writer);
        return reader.ReadValue();
    };
    EXPECT_EQ(read("DECIMAL(20, 0)", Int128(42).Encode())->ToString(), "42");
    EXPECT_EQ(read("DECIMAL(20, 0)", "short").GetStatus().Message(), "a malformed message arrived");
    EXPECT_EQ(read("DECIMAL(20, 0)", Int128::PowerOfTen(20).Encode()).GetStatus().Message(),
              "a malformed message arrived");
}

// Found by the server fuzzer: a result that claims four billion rows of no columns took no bytes
// to say so, and reading it ran out of memory. Counts must fit the bytes that follow.
TEST(ProtocolTest, CountsLargerThanTheirBytesAreRefusedBeforeAllocating)
{
    MessageWriter rows_of_nothing;
    rows_of_nothing.U32(0);           // columns
    rows_of_nothing.U32(0xFFFF'FFFF); // rows
    EXPECT_EQ(ReaderOf(rows_of_nothing).ReadResult().GetStatus().Message(),
              "a malformed message arrived");
    MessageWriter many_columns;
    many_columns.U32(1'000'000);
    many_columns.Bytes("only one");
    EXPECT_EQ(ReaderOf(many_columns).ReadResult().GetStatus().Message(),
              "a malformed message arrived");
    MessageWriter many_rows;
    many_rows.U32(1);
    many_rows.Bytes("a");
    many_rows.Bytes("BIGINT");
    many_rows.U32(1'000'000);
    EXPECT_EQ(ReaderOf(many_rows).ReadResult().GetStatus().Message(),
              "a malformed message arrived");
}

TEST(ProtocolTest, FramesAndErrorsCrossASocket)
{
    Result<Socket> listener = Socket::Listen("127.0.0.1", 0);
    ASSERT_TRUE(listener.IsOk()) << listener.GetStatus();
    Result<Socket> client = Socket::Connect("127.0.0.1", listener->LocalPort().Value());
    ASSERT_TRUE(client.IsOk()) << client.GetStatus();
    Result<Socket> server = listener->Accept();
    ASSERT_TRUE(server.IsOk()) << server.GetStatus();

    MessageWriter hello;
    hello.U32(kProtocolVersion);
    hello.Bytes("ada");
    ASSERT_TRUE(WriteMessage(*client, MessageType::kHello, hello).IsOk());
    Result<Message> received = ReadMessage(*server);
    ASSERT_TRUE(received.IsOk()) << received.GetStatus();
    EXPECT_EQ(received->type, MessageType::kHello);
    EXPECT_EQ(received->reader.U32().Value(), kProtocolVersion);
    EXPECT_EQ(received->reader.Bytes().Value(), "ada");

    ASSERT_TRUE(
        WriteMessage(
            *server, MessageType::kError,
            ErrorPayload(Status(ErrorCode::kNotFound, "there is no column nope").WithSpan({7, 4})))
            .IsOk());
    Result<Message> error = ReadMessage(*client);
    ASSERT_TRUE(error.IsOk());
    ASSERT_EQ(error->type, MessageType::kError);
    const Status status = ReadError(error->reader);
    EXPECT_EQ(status.Code(), ErrorCode::kNotFound);
    EXPECT_EQ(status.Message(), "there is no column nope");
    ASSERT_TRUE(status.Span().has_value());
    EXPECT_EQ(status.Span()->offset, 7u);
    EXPECT_EQ(status.Span()->length, 4u);

    server->Close();
    EXPECT_EQ(ReadMessage(*client).GetStatus().Message(), "the connection was closed");
}

// The server takes frames from what has arrived so far: nothing until a whole one is in.
TEST(ProtocolTest, AFrameIsTakenOnlyOnceAllOfItHasArrived)
{
    MessageWriter hello;
    hello.Bytes("ada");
    std::vector<std::uint8_t> frame;
    AppendFrame(frame, MessageType::kHello, hello);
    AppendFrame(frame, MessageType::kGoodbye);
    ByteQueue arrived;
    for (std::size_t i = 0; i < 11; ++i) // the first frame is 12 bytes: 5 of header, 7 of payload
    {
        arrived.Append(std::span(frame).subspan(i, 1));
        EXPECT_FALSE(TakeFrame(arrived, kMaxFrameSize).Value().has_value()) << i;
    }
    arrived.Append(std::span(frame).subspan(11));
    std::optional<Message> first = TakeFrame(arrived, kMaxFrameSize).Value();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->type, MessageType::kHello);
    EXPECT_EQ(first->reader.Bytes().Value(), "ada");
    std::optional<Message> second = TakeFrame(arrived, kMaxFrameSize).Value();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->type, MessageType::kGoodbye);
    EXPECT_TRUE(arrived.Empty());
}

// A frame over the limit is refused as soon as its header says so, before any of its payload has
// to arrive (or be allocated).
TEST(ProtocolTest, AFrameOverTheLimitIsRefusedFromItsHeader)
{
    ByteQueue arrived;
    arrived.Append(std::vector<std::uint8_t>{1, 0x01, 0x00, 0x01, 0x00}); // 65537 bytes
    EXPECT_EQ(TakeFrame(arrived, kMaxLoginFrameSize).GetStatus().Message(),
              "a message larger than 64 KiB arrived before logging in");
    EXPECT_FALSE(TakeFrame(arrived, kMaxFrameSize).Value().has_value()); // fine after logging in
    ByteQueue huge;
    huge.Append(std::vector<std::uint8_t>{1, 0x01, 0x00, 0x00, 0x40}); // 1 GiB + 1
    EXPECT_EQ(TakeFrame(huge, kMaxFrameSize).GetStatus().Message(),
              "a message larger than 1 GiB arrived");
}

} // namespace
} // namespace mapsql
