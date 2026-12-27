# The wire protocol

Clients (`src/client/remote.cpp`) and the server (`src/server/server_connection.cpp`) talk over
TCP in messages defined in `src/net/protocol.h`. The protocol is version 2. Version 1 had no
encryption; a version 1 client is told which version the server speaks.

A connection has three stages:

1. **The handshake**, in the clear: two messages that give both sides keys nobody else knows
   ([Noise](https://noiseprotocol.org/noise.html)'s NX pattern, `src/net/noise.h`).
2. **The login**, encrypted: SCRAM-SHA-256, bound to the handshake.
3. **Statements**, encrypted.

## Frames

Every message is a frame:

| Bytes | Holds |
|---|---|
| 1 | the message type |
| 4 | the payload's length, little-endian (at most 64 KiB before logging in, 1 GiB after) |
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

## The handshake

The protocol is `Noise_NX_25519_ChaChaPoly_SHA256`: X25519 for the key exchange,
ChaCha20-Poly1305 for encryption and SHA-256 for hashing, all written in `src/common/` and
checked against their RFCs' test vectors (RFC 7748, RFC 8439) and, for the handshake, against
another implementation of Noise.

```text
client                                   server
Handshake(2, e)                    →
                                   ←     HandshakeReply(e, encrypted s)
```

- The client sends a fresh public key `e`.
- The server answers with a fresh public key of its own and, encrypted with a key derived from
  the two fresh keys, its **long-term key** `s`, which is kept in the database file and printed
  by `mapsqld` (`server key: …`).
- Both mix the Diffie-Hellman results (the two fresh keys together, and the client's fresh key
  with the server's long-term key) into one secret and split it into two keys, one for each
  direction. Everything they exchanged goes into the **handshake hash**.

Both sides first put the prologue `MAPSQL` plus the version (u32) into the hash, so a client and
a server of different versions can't finish a handshake by accident. The fresh keys are thrown
away afterwards: a long-term key stolen later can't decrypt a recorded connection.

**What protects against a man in the middle.** Someone in the middle can run one handshake with
the client and another with the server, but the two handshake hashes then differ. The login signs
the hash (below), so the client's proof fails at the server, and the server's signature (which
needs the user's keys, kept only in the database file) fails at the client: the client stops
before sending any statement. What such an attacker can still do is collect a proof and try to
guess the password from it offline, as with any password login. A client that **pins** the
server's key (`mapsql://ada@host?server_key=…`) refuses a server with any other key before it
logs in, so it gives away nothing.

## Records

After the handshake, everything either side sends is a stream of frames cut into records:

| Bytes | Holds |
|---|---|
| 2 | the record's length, little-endian (at most 65535) |
| length | the encrypted bytes, then a 16-byte tag |

A record holds up to 65519 bytes of the stream. Each direction counts its records, and the count
is the encryption's nonce, so a record that is changed, dropped, replayed or moved fails to
decrypt, and the connection ends.

## Messages

| Type | Name | Direction | Payload |
|---|---|---|---|
| 7 | Handshake | client, in the clear | u32 protocol version, bytes the handshake's first message |
| 70 | HandshakeReply | server, in the clear | bytes the handshake's second message |
| 1 | Hello | client | bytes user, bytes client nonce |
| 2 | Proof | client | bytes the SCRAM client proof |
| 3 | Prepare | client | bytes SQL |
| 4 | Execute | client | bytes SQL, u32 count, then that many values (the parameters, by number) |
| 5 | Script | client | bytes SQL |
| 6 | Goodbye | client | nothing |
| 8 | Batch | client (2.2) | bytes SQL, u32 rows, then each row's u32 count and that many values |
| 64 | Challenge | server | bytes salt, u32 iterations, bytes server nonce |
| 65 | Welcome | server | bytes the SCRAM server signature, then (from 2.2) u32 the features it has |
| 66 | Error | server | u8 code (the C API's), bytes message, u32 offset and u32 length of the place in the statement (offset 0xFFFFFFFF for none); after login, then u8 whether a transaction is open |
| 67 | Parameters | server | u32 count, then each parameter's name (bytes; empty for a positional one) |
| 68 | Results | server | u32 count, then that many results, then u8 whether a transaction is open |
| 69 | Changed | server | u8 whether the script changed rows, u64 the last count, u8 whether a transaction is open |

An Error can also come in the clear instead of a HandshakeReply: when the server has too many
connections, or the client speaks another version.

### Features

Version 2 grows without a new version number: a 2.2 server ends its Welcome with a u32 of flags
for what it does beyond 2.0's protocol, and a client uses only what the flags name. A client from
before 2.2 doesn't read past the signature; a server from before 2.2 sends no flags, which a
client reads as none.

| Flag | Feature |
|---|---|
| 1 | **Batch** (2.2): one statement run once per row of parameters, as one statement (every row, or none). Its answer is Results with that one result. A client without it sends a statement per row inside a savepoint. |

A client splits a batch into Batch messages of about 16 MiB of values, so neither side holds a
huge message; a batch that needs more than one runs inside a savepoint (or a transaction, when
none is open), so it is still all or nothing.

## A conversation

```text
client                         server
Handshake(2, e)          →
                         ←     HandshakeReply(e, s)       or Error, and the connection closes
                               (encrypted from here on)
Hello("ada", Nc)         →
                         ←     Challenge(salt, iterations, Ns)
Proof(proof)             →
                         ←     Welcome(signature)         or Error, and the connection closes
Execute("SELECT ?", [5]) →
                         ←     Results([...])             or Error, and the connection stays open
Goodbye                  →     (closes)
```

Both sides sign the same text, built by `ScramAuthMessage` in `src/common/scram.cpp`:
`MAPSQL-SCRAM-SHA-256-PLUS`, then the user, both nonces, the salt, the iteration count and the
handshake hash, each with its length in front, so no two different exchanges can sign the same
bytes. Signing the hash is SCRAM's *channel binding*, as `SCRAM-SHA-256-PLUS` does with TLS.

The server closes the connection on anything out of order: a statement before logging in, a
second Hello, a message type it doesn't know, a payload that doesn't parse, a record that doesn't
decrypt, a frame over the size limit (as soon as its header arrives). After logging in, an error
in a statement is an Error message and the connection carries on. A client refuses a challenge
asking for more than 10 000 000 iterations, so a fake server can't make it spin.

The server answers one message at a time per connection: it reads the next one only once its
answer to the last is sent, so a client that sends many requests without reading the answers
can't make the server hold many answers at once.

Answers wait for **group commit**: in each round of its loop the server handles the request that
has arrived on each connection, syncs the log once for every commit they made, and only then
sends the answers ([the server chapter](../reference/server.md#group-commit)).
