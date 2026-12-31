# Security policy

## Reporting a vulnerability

Please don't open a public issue. Report it privately through GitHub: the repository's
**Security** tab, then **Report a vulnerability**. Include the version, the platform, what an
attacker needs (network access to `mapsqld`, a login, a crafted database file, SQL they can run)
and a reproduction.

You will get an answer within a week. A confirmed problem is fixed in a release, and the
advisory credits you unless you ask otherwise.

## Supported versions

| Version | Security fixes |
|---|---|
| 3.0.x | yes |
| 2.2.x | until 3.1 is released |
| older | no |

## What counts

The threat model is in the server reference (`docs/reference/server.md`, "Keeping the file safe") and
`docs/guide/access-control.md`. In short:

- **`mapsqld` reachable from a network** is the main surface: the handshake and encryption, login
  (SCRAM), the protocol's frames, and statements from a logged-in user that hold the server or
  exhaust its memory despite the statement time limit and the connection limits.
- **A database file is trusted input**: embedded mode has no authentication, and whoever can
  write the file can change any data. A crash or memory error from a damaged file is still a bug
  worth reporting (as a normal issue, unless it gives code execution).
- **The bindings** must not read or write outside the values the C API returns.
