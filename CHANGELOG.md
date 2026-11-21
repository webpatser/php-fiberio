# Changelog

All notable changes to this project go here. Format follows
[Keep a Changelog 1.1][kac]. Versions follow [Semantic Versioning 2.0][semver]
once the project hits 1.0; until then, breaking changes can land in any 0.x
minor and are called out in the entry.

## [Unreleased]

## [0.4.0] - 2026-11-21

### Changed

- The waiter contract is loop-agnostic. The loop-fiber test (`tests/219`) now
  runs against `Fledge\Loop\FiberIoWaiter` from
  [webpatser/fledge-loop](https://github.com/webpatser/fledge-loop), the
  reference implementation, and reads `FIBERIO_LOOP_AUTOLOAD`; CI installs
  `webpatser/fledge-loop` instead of `revolt/event-loop`.
- PHP 8.6 is now required; PHP 8.5 is no longer supported. Breaking: the
  extension builds against the PHP 8.6 internals only (`offsetof()` replaces
  the removed `XtOffsetOf()`, `zend_char_has_nul_byte()` replaces the removed
  `CHECK_NULL_PATH()`, the CA path INI values are read as `const char *`,
  and the waiter call initialises the new `zend_fcall_info.consumed_args`
  field, which left uninitialised lets PHP 8.6 treat the waiter arguments
  as consumed and corrupt the heap).
- Socket and TLS errors on fiberio streams go through the PHP 8.6 stream
  errors API with the error codes stock uses, so the `error_mode`,
  `error_store` and `error_handler` stream context options apply to them
  (a `StreamException` in exception mode instead of a plain warning), queued
  and reported at the end of the call as stock does. As in stock 8.6, a
  failed socket send is now an `E_WARNING` instead of an `E_NOTICE`, reported
  when `fwrite()` finishes, and a `StreamException` in exception mode.
- Every fiber gets its own stack of PHP 8.6 stream error operations (a
  fiber switch observer sets the left fiber's operations aside and restores
  the entered fiber's), also while the hook is off, so fibers already
  suspended inside stream calls when `enable()` runs keep theirs. Without it,
  a stream call parked by fiberio keeps its operation open on PHP's
  process-wide stack: errors landed in whichever fiber's call was on top,
  and with 1000 parked calls every further stream call warned "Stream error
  operation depth exceeded". A self-check at the first request start
  verifies that the running PHP hands out operations as fiberio expects; if
  not, the swap stays off for the process (stock behaviour), `enable()` warns
  once and `phpinfo()` shows "per-fiber stream error stacks => off".
- README states the latest-PHP-only support policy

### Added

- The PHP 8.6 socket context options `so_keepalive`, `tcp_keepidle`,
  `tcp_keepintvl`, `tcp_keepcnt`, `so_linger`, `so_rcvbuf`, `so_sndbuf`
  and `so_reuseaddr` on fiberio connect, bind and accept sockets, with the
  stock validation errors for the buffer sizes.
- `stream_socket_get_crypto_status()` on fiberio streams: TLS streams
  report `STREAM_CRYPTO_STATUS_WANT_READ` / `_WANT_WRITE` after a
  non-blocking handshake step or I/O that could not complete, as stock does.
  Asking does not count as using a stream another fiber is parked on.
- The `session_reused` key in the `crypto` meta data of fiberio TLS streams.
- The `session_stream` ssl context option for `ssl://` connects, and the
  PHP 8.6 session stream semantics (the new stream shares the session
  stream's `SSL_CTX`, with the 8.6 warnings).
- `Io\Poll`: a `StreamPollHandle` accepts fiberio tcp, unix and TLS streams.
  `stream_copy_to_stream()` keeps using the read and write ops instead of
  the new fd-level copy, which would block the process.

### Fixed

- Listening sockets opened through fiberio lost `SO_REUSEADDR`: PHP 8.6
  made it a flag of `php_network_bind_socket_to_local_addr()`, so a server
  restarted while its old connections sat in `TIME_WAIT` failed to bind.
- A port outside 0 to 65535 in a tcp address fails with "Failed to parse
  port of address" as on stock 8.6 instead of wrapping around.
- The PHP 8.6 TLS client options `session_data`, `session_new_cb`,
  `psk_client_cb` and `early_data` are no longer ignored: `ssl://` streams
  that set one go to the stock transport, and enabling crypto on a fiberio
  `tcp://` stream with one fails with a warning that names the option. Such
  a stock stream blocks the whole process in `poll()` for its connect,
  handshake and every read and write (see the README limitations).
- TLS peer verification follows the PHP 8.6 texts: a `peer_fingerprint`
  of the wrong length reports "peer_fingerprint length doesn't match a md5
  or sha1 hash", every fingerprint failure is reported once, and the CN
  check reads the raw `commonName` entry (no 1023 byte limit).

- The TLS liveness check (`fiberio_tls_alive()`) now waits only for the
  event OpenSSL asked for (readable for `WANT_READ`, writable for
  `WANT_WRITE`) and treats an expired deadline in a retryable state as
  alive instead of EOF. A timed liveness check can no longer busy-spin or
  report a healthy idle connection as closed.

## [0.3.0] - 2026-11-08

### Removed

- `FiberIo\RevoltWaiter` and the Composer `FiberIo\` PSR-4 autoload (plus
  the `revolt/event-loop` suggestion). Breaking: php-fiberio is now the C
  extension and its stub only. For Revolt, use
  `Fledge\Fiber\Database\Native\RevoltWaiter` from
  [webpatser/fledge-fiber](https://github.com/webpatser/fledge-fiber), or
  write your own against the waiter contract in the README. The C extension
  is unchanged.

## [0.2.1] - 2026-10-08

### Fixed

- `FiberIo\RevoltWaiter` no longer suspends the Revolt event loop's own
  fiber. With `HOOK_SLEEP` on, fiberio also hooks the `usleep()` the loop
  makes while it idles until the next timer; the waiter then called
  `EventLoop::getSuspension()` from the loop fiber, which trips Revolt's
  assertion and, with assertions off, parks the loop on itself and hangs.
  The waiter now detects the loop fiber and blocks there instead.

## [0.2.0] - 2026-10-08

### Added

- `FiberIo\enable(callable $waiter, int $hooks = FiberIo\HOOK_DEFAULT)` and
  the `FiberIo\HOOK_SLEEP`, `FiberIo\HOOK_DNS`, `FiberIo\HOOK_SSL`,
  `FiberIo\HOOK_ALL` and `FiberIo\HOOK_DEFAULT` bits selecting the optional
  hooks. `HOOK_DEFAULT` is `HOOK_DNS | HOOK_SSL`: the sleep hook is opt-in
  because it adds timer calls to the waiter (see Changed); pass `HOOK_ALL`
  (or include `HOOK_SLEEP`) to enable it.
- Sleep hook (`HOOK_SLEEP`): `sleep()`, `usleep()`, `time_nanosleep()` and
  `time_sleep_until()` (float or int timestamp) park the fiber through the
  waiter instead of blocking the process. Return values after an early wake
  are the stock EINTR ones. Arguments that stock would reject or coerce
  (`sleep(-1)` ValueError, strings, floats for `sleep()`) go to the original
  handler, so errors and warnings are unchanged. The handlers are installed
  once at module startup (opcache's JIT may call them directly) and put back
  at module shutdown when still ours.
- DNS hook (`HOOK_DNS`): inside a fiber, `gethostbyname()`,
  `gethostbynamel()` and the lookup of a `tcp://` (and `ssl://`/`tls://`)
  connect run `getaddrinfo()` in a detached helper thread while the fiber
  parks on a pipe through the waiter. The system resolver semantics stay
  (`/etc/hosts`, nsswitch, the macOS resolver). At most 64 lookups are in
  flight; beyond that, and for numeric hosts, without a waiter or outside a
  fiber, the stock blocking path runs. A forked child (pcntl) wakes fibers
  that were parked on a lookup and falls back to blocking for those. The
  helper threads never call PHP APIs. Module shutdown waits up to 2 s for
  running lookups. After the first threaded lookup the shared object stays
  loaded until the process exits, so a helper thread never runs unmapped
  code.
- `ssl://`, `tls://` and `tlsv1.0` to `tlsv1.3://` client transports
  (`HOOK_SSL`): connect, handshake, reads and writes park the fiber, using
  the same TLS engine as `stream_socket_enable_crypto()` on `tcp://`. The
  protocol maps to the crypto method as in `xp_ssl.c` (`ssl` any,
  `tls` TLS, `tlsv1.x` exact), and a failed handshake reports the
  `Failed to enable crypto` warning and the OpenSSL errors of stock.
  Persistent `ssl://` streams and server streams (`ssl://` listeners) are
  handed to the stock transport. Hooked streams report `tcp_socket/fiberio`
  as `stream_type`.
- `php --ri fiberio` rows for `transports`, `sleep` and `DNS`; a build with
  `-DFIBERIO_TEST_DNS_DELAY_MS=N` makes every helper thread lookup sleep N
  ms first (used by CI to prove other fibers run during a lookup) and adds
  a `DNS test delay (ms)` row.

### Changed

- Waiter contract: besides socket waits, the waiter is called for a timer as
  `$waiter(null, 0, float $timeout)`. It must return false once the timeout
  elapsed and true when woken early. Breaking for v0.1 waiters: one that
  types the first parameter as a non-nullable resource, or hands it to an
  event loop or `stream_get_meta_data()` unconditionally, throws a TypeError
  on a timer call. Only `HOOK_SLEEP` produces timer calls (the DNS hook
  waits on a real stream). `FiberIo\RevoltWaiter` already handles it. Because
  `enable($waiter)` without `$hooks` leaves `HOOK_SLEEP` off, a v0.1 call
  site keeps working unchanged; fledge-fiber passes `$hooks` explicitly.
- `enable()` now also swaps the `ssl`, `tls` and `tlsv1.x` transport
  factories (when registered and TLS is available) and `disable()` restores
  them.
- Deadlines (stream timeouts, connect timeouts, sleeps) run on
  `CLOCK_MONOTONIC`, so a wall clock step neither cuts a wait short nor
  stretches it. `time_sleep_until()` still targets wall clock time.
- A waiter that keeps returning before a sleep's deadline is retried once;
  after that the rest is slept blocking instead of spinning the CPU.
- The descriptors handed to the waiter are duplicated with `FD_CLOEXEC`
  (`F_DUPFD_CLOEXEC`), so child processes do not inherit them.
- Documented deviations from stock with the hook on: on
  non-Linux platforms `gethostbynamel()` lists each IPv4 address once
  (`getaddrinfo()`, as macOS stock does; on Linux it uses
  `gethostbyname_r()` and matches stock exactly); time spent in a lookup is deducted from the
  connect timeout, and a lookup that eats it fails with the stock
  `getaddrinfo for ... failed` timeout text; when the waiter throws during
  a TLS handshake the exception is thrown and the `Failed to enable crypto`
  warning is omitted.

### Fixed

- A repeated `enable()` no longer overwrites the saved original transport
  factory when another extension replaced fiberio's in between, so
  `disable()` restores the true original.
- DNS lookups work for non-blocking connects (`STREAM_CLIENT_ASYNC_CONNECT`)
  and zero connect timeouts, and survive `fork()` with lookups in flight.

### Known limitations

- `dns_get_record()`, `checkdnsrr()` and `getmxrr()` still block.
- curl (`ext/curl`) is not hooked.
- `enable()` throws on ZTS builds.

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

[0.4.0]: https://github.com/webpatser/php-fiberio/compare/v0.3.0...v0.4.0
[0.3.0]: https://github.com/webpatser/php-fiberio/compare/v0.2.1...v0.3.0
[0.2.1]: https://github.com/webpatser/php-fiberio/compare/v0.2.0...v0.2.1
[0.2.0]: https://github.com/webpatser/php-fiberio/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/webpatser/php-fiberio/releases/tag/v0.1.0

[kac]: https://keepachangelog.com/en/1.1.0/
[semver]: https://semver.org/spec/v2.0.0.html
