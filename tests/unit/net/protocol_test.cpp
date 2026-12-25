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
    ASSERT_TRUE(SendMessage(*client, MessageType::kHello, hello).IsOk());
    Result<Message> received = ReceiveMessage(*server);
    ASSERT_TRUE(received.IsOk()) << received.GetStatus();
    EXPECT_EQ(received->type, MessageType::kHello);
    EXPECT_EQ(received->reader.U32().Value(), kProtocolVersion);
    EXPECT_EQ(received->reader.Bytes().Value(), "ada");

    ASSERT_TRUE(
        SendError(*server, Status(ErrorCode::kNotFound, "there is no column nope").WithSpan({7, 4}))
            .IsOk());
    Result<Message> error = ReceiveMessage(*client);
    ASSERT_TRUE(error.IsOk());
    ASSERT_EQ(error->type, MessageType::kError);
    const Status status = ReadError(error->reader);
    EXPECT_EQ(status.Code(), ErrorCode::kNotFound);
    EXPECT_EQ(status.Message(), "there is no column nope");
    ASSERT_TRUE(status.Span().has_value());
    EXPECT_EQ(status.Span()->offset, 7u);
    EXPECT_EQ(status.Span()->length, 4u);

    server->Close();
    EXPECT_EQ(ReceiveMessage(*client).GetStatus().Message(), "the connection was closed");
}

} // namespace
} // namespace mapsql
