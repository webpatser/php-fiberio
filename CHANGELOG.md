# Changelog

All notable changes to this project go here. Format follows
[Keep a Changelog 1.1][kac]. Versions follow [Semantic Versioning 2.0][semver]
once the project hits 1.0; until then, breaking changes can land in any 0.x
minor and are called out in the entry.

## [Unreleased]

### Added

- `FiberIo\enable(callable $waiter, int $hooks = FiberIo\HOOK_DEFAULT)` and
  the `FiberIo\HOOK_SLEEP`, `FiberIo\HOOK_DNS`, `FiberIo\HOOK_SSL`,
  `FiberIo\HOOK_ALL` and `FiberIo\HOOK_DEFAULT` bits selecting the optional
  hooks. `HOOK_DEFAULT` is `HOOK_DNS | HOOK_SSL`: the sleep hook is opt-in,
  pass `HOOK_ALL` (or include `HOOK_SLEEP`) to enable it.
- `sleep()`, `usleep()`, `time_nanosleep()` and `time_sleep_until()` (float
  or int timestamp) park the fiber with `HOOK_SLEEP`. The handlers are put
  back at module shutdown when still ours.

### Changed

- Waiter contract: besides socket waits, the waiter can now be called for a
  timer as `$waiter(null, 0, float $timeout)`. It must return false once the
  timeout elapsed and true when woken early. Waiters that type the first
  parameter as a non-nullable resource, or that pass it to an event loop
  unconditionally, need updating before they opt into `HOOK_SLEEP`;
  `FiberIo\RevoltWaiter` already handles it. Timer calls only happen with
  `HOOK_SLEEP`, which `enable($waiter)` without `$hooks` leaves off, so a
  v0.1 call site keeps working unchanged. fledge-fiber passes `$hooks`
  explicitly.
- Deadlines (stream timeouts, connect timeouts, sleeps) run on
  `CLOCK_MONOTONIC`, so a wall clock step neither cuts a wait short nor
  stretches it. `time_sleep_until()` still targets wall clock time.
- A waiter that keeps returning before a sleep's deadline is retried once;
  after that the rest is slept blocking instead of spinning the CPU.
- The descriptors handed to the waiter are duplicated with `FD_CLOEXEC`
  (`F_DUPFD_CLOEXEC`), so child processes do not inherit them.

### Fixed

- A repeated `enable()` no longer overwrites the saved original transport
  factory when another extension replaced fiberio's in between, so
  `disable()` restores the true original.

## [0.1.0] - 2026-10-08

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
  is thrown when control returns to PHP. pdo_mysql calls throw the
  waiter's exception itself, with no `PDOException` around it.
- TLS on hooked `tcp://` client streams (`PHP_STREAM_OPTION_CRYPTO_API`):
  own `SSL_CTX`/`SSL` over a non-blocking socket BIO, handshake, reads and
  writes wait through the waiter inside a fiber and `poll()` outside. The
  `ssl` context options, their defaults (peer and peer name verification
  on, system CA paths, SNI) and the warning texts follow `xp_ssl.c`, so
  mysqlnd sees the same errors with the hook on and off.
- `--with-fiberio-openssl[=DIR]`: OpenSSL found with pkg-config, including
  Homebrew's `openssl@3` on macOS; the extension still builds without it.
- A second read (or write) of a stream another fiber is parked on throws
  `Error("stream is in use by another fiber")`; on TLS streams any second
  operation does. `fclose()` of a parked stream is refused with a warning.
- `enable()` accepts any callable in the caller's scope (including private
  methods) and resolves it once into a Closure.
- The waiter, and every fiber that runs while one is parked, sees
  `EH_NORMAL` error handling. A caller parked inside an `EH_THROW` region
  (the PDO constructor during connect, `SplFileObject` over `http://`)
  gets its own mode back on resume, also when the waiter throws. Before,
  that region leaked into other fibers (warnings became exceptions,
  `set_error_handler()` was bypassed), and overlapping connects could
  leave `EH_THROW` on for the rest of the request.

### Known limitations

- Persistent streams opened while enabled use the previous (stock)
  transport, so they never outlive the hook.
- Server-side TLS on streams accepted from a hooked listener is not
  supported.
- DNS resolution stays a blocking `getaddrinfo()`.
- `enable()` throws on ZTS builds.

[Unreleased]: https://github.com/webpatser/php-fiberio/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/webpatser/php-fiberio/releases/tag/v0.1.0

[kac]: https://keepachangelog.com/en/1.1.0/
[semver]: https://semver.org/spec/v2.0.0.html
