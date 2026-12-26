# Running a server

`mapsqld` serves one database file to clients over the network, every connection encrypted.

```bash
mapsqld shop.db --add-user ada --superuser       # reads ada's password from stdin
mapsqld shop.db                                    # 127.0.0.1:5480, this machine only
mapsqld shop.db --listen 0.0.0.0 --port 5480       # every address
mapsqld shop.db --show-key                         # the server's public key
```

Clients connect with `mapsql://ada@host:5480/shop` and the password; every binding takes the
same URI. Adding `?server_key=KEY` pins the server's key, so a client knows it reaches this server
and no other (as checking a TLS certificate would).

- **Encryption**: a Noise NX handshake (X25519, ChaCha20-Poly1305, SHA-256), then SCRAM-SHA-256
  login bound to the handshake.
- **Connections**: each client gets a connection of its own to the database, with its own
  transactions and snapshots; one writes at a time.
- **Limits**: connection counts, login attempts per address (slowed down after failures), and
  message sizes before login are limited, so one client can't take the server down.
- **Files**: database files are created readable by their owner only; `mapsqld` warns about a
  file others can reach.

The [server reference](../reference/server.md) has every detail, and
[the protocol](../internals/protocol.md) every message.
