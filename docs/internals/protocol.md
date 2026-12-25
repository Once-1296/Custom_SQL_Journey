# The wire protocol

Clients (`src/client/remote.cpp`) and the server (`src/server/server.cpp`) talk over TCP in
messages defined in `src/net/protocol.h`. The protocol is version 1.

## Frames

Every message is a frame:

| Bytes | Holds |
|---|---|
| 1 | the message type |
| 4 | the payload's length, little-endian (at most 1 GiB) |
| length | the payload |

Payloads are made of:

- **u8, u32, u64**: integers, little-endian.
- **bytes**: a u32 length, then that many bytes (strings are UTF-8 bytes).
- **value**: its type as SQL writes it (bytes; `NULL` for an untyped NULL), a u8 that is 1 for
  NULL, then, unless NULL, the payload: a u8 for BOOLEAN, a u64 holding the bits of a double for
  REAL and DOUBLE, bytes for TEXT, VARCHAR and BLOB, and a u64 holding the integer for the others
  (DECIMAL's unscaled value, DATE's days, TIME and TIMESTAMP's microseconds).
- **result**: a u32 column count; for each column its name and type (bytes); a u32 row count; the
  rows' values, row by row; a u8 that is 1 when the statement changed rows, and the u64 count;
  and text (bytes) for statements that answer in text, such as `EXPLAIN`.

## Messages

| Type | Name | Direction | Payload |
|---|---|---|---|
| 1 | Hello | client | u32 protocol version, bytes user, bytes client nonce |
| 2 | Proof | client | bytes the SCRAM client proof |
| 3 | Prepare | client | bytes SQL |
| 4 | Execute | client | bytes SQL, u32 count, then that many values (the parameters, by number) |
| 5 | Script | client | bytes SQL |
| 6 | Goodbye | client | nothing |
| 64 | Challenge | server | bytes salt, u32 iterations, bytes server nonce |
| 65 | Welcome | server | bytes the SCRAM server signature |
| 66 | Error | server | u8 code (the C API's), bytes message, u32 offset and u32 length of the place in the statement (offset 0xFFFFFFFF for none) |
| 67 | Parameters | server | u32 count, then each parameter's name (bytes; empty for a positional one) |
| 68 | Results | server | u32 count, then that many results |
| 69 | Changed | server | u8 whether the script changed rows, u64 the last count |

## A conversation

```text
client                         server
Hello(1, "ada", Nc)      →
                         ←     Challenge(salt, iterations, Ns)
Proof(proof)             →
                         ←     Welcome(signature)       or Error, and the connection closes
Execute("SELECT ?", [5]) →
                         ←     Results([...])           or Error, and the connection stays open
Goodbye                  →     (closes)
```

Both sides sign the same text, built by `ScramAuthMessage` in `src/common/scram.cpp`:
`MAPSQL-SCRAM-SHA-256`, then the user, both nonces, the salt and the iteration count, each with
its length in front, so no two different exchanges can sign the same bytes.

The server closes the connection on anything out of order: a statement before logging in, a
second Hello, a message type it doesn't know, a payload that doesn't parse. After logging in, an
error in a statement is an Error message and the connection carries on. A client refuses a
challenge asking for more than 10 000 000 iterations, so a fake server can't make it spin.
