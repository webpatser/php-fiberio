# Changelog

All notable changes to this project go here. Format follows
[Keep a Changelog 1.1][kac]. Versions follow [Semantic Versioning 2.0][semver]
once the project hits 1.0; until then, breaking changes can land in any 0.x
minor and are called out in the entry.

## [0.1.0] - Unreleased

### Added

- `FiberIo\enable(callable $waiter)`, `FiberIo\disable()` and
  `FiberIo\enabled()`, plus the `FiberIo\READABLE` and `FiberIo\WRITABLE`
  event bits.
- Fiber-aware `tcp://` and `unix://` transports. Reads, writes and connects
  that would block inside a running fiber call the waiter; everywhere else
  they block in `poll()` like stock PHP. Stream timeouts and the connect
  timeout are honoured on both paths.
- The previous transport factories (openssl's `tcp` factory when loaded)
  are saved by `enable()` and restored by `disable()` and at request
  shutdown.
- The waiter receives a stream resource wrapping a `dup()` of the socket,
  freed when the connection closes.
- `FiberIo\RevoltWaiter`, a ready-made waiter on the Revolt event loop.
- A waiter exception fails the stream operation and stays pending, so it
  is thrown when control returns to PHP (and chained as the previous
  exception of pdo_mysql's `PDOException`).

### Notes

- TLS (`PHP_STREAM_OPTION_CRYPTO_API`) is not implemented yet on fiberio
  streams.
- DNS resolution stays a blocking `getaddrinfo()`.
- `enable()` throws on ZTS builds.

[0.1.0]: https://github.com/webpatser/php-fiberio/releases/tag/v0.1.0

[kac]: https://keepachangelog.com/en/1.1.0/
[semver]: https://semver.org/spec/v2.0.0.html
