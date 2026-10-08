# php-fiberio

[![CI](https://github.com/webpatser/php-fiberio/actions/workflows/ci.yml/badge.svg)](https://github.com/webpatser/php-fiberio/actions/workflows/ci.yml)
![PHP 8.5](https://img.shields.io/badge/PHP-8.5-777BB4?logo=php&logoColor=white)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

A PHP extension that makes stock `pdo_mysql` and other `tcp://`, `unix://`
and TLS stream I/O fiber-aware. When a socket read, write or connect would
block inside a Fiber, fiberio hands the wait to a userland waiter (typically
the Revolt event loop) and suspends the fiber instead of blocking the
process. Other fibers keep running. Outside a fiber nothing changes: the
socket blocks in `poll()` exactly as before.

The target is unmodified C clients built on PHP streams, first of all
`pdo_mysql` through mysqlnd. With fiberio enabled, two fibers each running
`SELECT SLEEP(1)` on their own PDO connection finish in one second instead
of two, and you keep real PDO behaviour: error codes, quoting, fetch modes.

> [!NOTE]
> v0.x: the API may change. TLS on hooked `tcp://` streams (mysqlnd's SSL
> mode, `stream_socket_enable_crypto()`) runs through fiberio's own
> non-blocking OpenSSL loop. The `ssl://` and `tls://` transports are not
> touched and keep blocking.

## Requirements

- PHP 8.5, non-thread-safe (NTS). ZTS builds load the extension but
  `enable()` throws.
- Linux or macOS (needs `MSG_DONTWAIT`).
- OpenSSL >= 1.1.1 at build time for TLS support (optional); `ext/openssl`
  loaded at runtime for TLS.
- `revolt/event-loop` if you use `FiberIo\RevoltWaiter`.

## Installation

With [PIE](https://github.com/php/pie):

```bash
pie install webpatser/php-fiberio
```

From source:

```bash
phpize
./configure --enable-fiberio
make
sudo make install
```

Then load it in `php.ini`:

```ini
extension=fiberio
```

Or try it without installing: `php -d extension=./modules/fiberio.so your-script.php`.

## Usage

```php
use Revolt\EventLoop;

FiberIo\enable(new FiberIo\RevoltWaiter());

$a = EventLoop::queue(fn () => (new PDO($dsn, $user, $pass))->query('SELECT SLEEP(1)'));
$b = EventLoop::queue(fn () => (new PDO($dsn, $user, $pass))->query('SELECT SLEEP(1)'));
EventLoop::run(); // about 1 s, not 2 s
```

`FiberIo\RevoltWaiter` lives in `src/` and autoloads as `FiberIo\` through
Composer; it needs `revolt/event-loop`.

Loading the extension does nothing by itself: the hook is inert until
`FiberIo\enable()` is called, so other applications on the same PHP are not
affected.

## Userland API

```php
namespace FiberIo;

const READABLE = 1;
const WRITABLE = 2;

function enable(callable $waiter): void;
function disable(): void;
function enabled(): bool;
```

- `enable($waiter)` swaps the `tcp` and `unix` transport factories for
  fiberio's and stores the waiter. Calling it again only replaces the
  waiter.
- `disable()` puts the previous factories back (openssl's `tcp` factory
  when openssl is loaded). It also runs automatically at request shutdown.
  Streams opened while enabled keep working; they block in `poll()` from
  then on.
- `enabled()` reports whether the hook is active.

### The waiter

```php
function (resource $stream, int $events, ?float $timeout): bool
```

- `$stream` is a stream resource wrapping a `dup()` of the socket. It exists
  so an event loop can watch the descriptor. Do not read from it, write to
  it, or change its blocking mode (`stream_set_blocking()`): the dup shares
  the file status flags with the real socket. It is closed when the
  connection closes.
- `$events` is `READABLE`, `WRITABLE` or both.
- `$timeout` is the remaining stream timeout in seconds, or `null` for no
  limit.
- Return `true` once the stream is ready, `false` when the timeout expired.
  fiberio then turns the timeout into a failed operation with `timed_out`
  set, exactly as stock PHP does.

Any callable works: a Closure, an invokable object, `'Class::method'`, or
`[$this, 'privateMethod']` from inside the class. `enable()` turns it into
a Closure in the caller's scope and resolves it once, so a wait costs no
callable lookup. The waiter (and the object it is bound to) is held until
`disable()` or the end of the request.

## One operation per stream at a time

A fiber parked in the waiter owns the stream until it resumes:

- Another read of the same stream while a read is parked, or another write
  while a write is parked, throws `Error("stream is in use by another
  fiber")` instead of sharing PHP's read buffer. On a plain socket one
  reader and one writer may be parked at the same time. On a TLS stream any
  second operation, including `stream_socket_enable_crypto()`, throws.
- `fclose()` of a parked stream from another fiber is refused with PHP's
  warning (`cannot close the provided stream, as it must not be manually
  closed`) and returns `false`. Close it after the parked fiber resumed.

## When the waiter is called

Only when all of these hold; otherwise fiberio blocks in `poll()` like stock
PHP:

- the hook is enabled;
- the code runs inside a fiber that is running and not being destroyed;
- fiber switching is allowed (not inside a GC destructor run);
- no exception is pending;
- the request is not shutting down (this includes `register_shutdown_function`
  callbacks).

## Errors and exceptions

A timeout or a throwing waiter fails the read, write or connect, which is
what mysqlnd already reports as `2006 MySQL server has gone away` or
`2013 Lost connection`.

When the waiter throws, fiberio **leaves the exception pending** and fails
the stream operation. The exception is thrown as soon as control returns
to PHP code:

- `fread()`, `fgets()` and friends throw the waiter's exception.
- pdo_mysql (`$pdo->query()`, `exec()`, `execute()` and friends) throws
  the waiter's exception itself: there is no `PDOException` and nothing
  is chained through `getPrevious()`. Catch the waiter's exception type
  around PDO calls if the waiter can throw.
- A fiber destroyed while suspended in the waiter receives PHP's graceful
  exit, which unwinds the fiber (its `finally` blocks run) and leaves the
  connection intact and closable.

While that exception is pending, fiberio never calls the waiter again; any
further wait in the same C call chain falls back to `poll()`.

The stream is not marked as EOF after a waiter exception, so a caller that
catches it can retry.

## TLS

When a hooked `tcp://` stream enables crypto (pdo_mysql with
`PDO::MYSQL_ATTR_SSL_*`, mysqli SSL, or `stream_socket_enable_crypto()` as a
client), fiberio runs the handshake, reads and writes itself with its own
`SSL_CTX` and `SSL`. The socket is driven through a BIO that never blocks;
every `SSL_ERROR_WANT_READ` or `WANT_WRITE` goes to the waiter inside a
fiber and to `poll()` outside one, so a slow TLS server parks the fiber,
not the process.

- **Same options, same defaults as ext/openssl.** The `ssl` context options
  follow PHP's `xp_ssl.c`: `verify_peer` and `verify_peer_name` default to
  true for clients, `cafile`/`capath` fall back to `openssl.cafile` /
  `openssl.capath` and then to OpenSSL's default CA paths, SNI is sent for
  the peer name, and the default cipher list is PHP's. Supported:
  `verify_peer`, `verify_peer_name`, `peer_name`, `allow_self_signed`,
  `verify_depth`, `peer_fingerprint`, `cafile`, `capath`, `local_cert`,
  `local_pk`, `passphrase`, `ciphers`, `security_level`, `SNI_enabled`,
  `disable_compression`, `no_ticket`, `alpn_protocols`,
  `min_proto_version`, `max_proto_version`, `capture_peer_cert` and
  `capture_peer_cert_chain`, plus the `crypto_method` of the call.
- **Same errors.** Warning texts are those of `xp_ssl.c` (`SSL operation
  failed with code 1. OpenSSL Error messages: ...`, `Peer certificate
  CN=... did not match expected CN=...`, `Could not verify peer`, ...), so
  pdo_mysql reports the same `2002` SSL errors with the hook on and off.
  `stream_get_meta_data()` carries the same `crypto` array.
- **Timeouts.** The handshake is bounded by the connect timeout, reads and
  writes by the stream timeout, exactly as in `xp_ssl.c`.
- **Waits.** Data that OpenSSL already decrypted (`SSL_pending()`) is
  returned without waiting. A write that needs a read and a read that needs
  a write (renegotiation, TLS 1.3 key updates and session tickets) wait for
  the direction OpenSSL asked for.
- **Close.** `fclose()` sends one `close_notify` (`SSL_shutdown`) without
  waiting for the peer's, as stock does.

TLS needs OpenSSL at build time and `ext/openssl` loaded at runtime. With
`ext/openssl` absent, crypto on a fiberio stream reports "not supported",
exactly like a stock `tcp://` stream without ext/openssl.

## Behaviour with the hook off

`disable()` writes the saved factory pointers back into the transport
registry; no hash keys are allocated or freed. With the hook off, PHP runs
its own transport code, byte for byte. The test suite compares
`fsockopen` and `stream_socket_client` results (stream types, round trips,
timeouts, refused connections, unix sockets) before `enable()` and after
`disable()`.

While enabled, fiberio's streams report `tcp_socket/fiberio` and
`unix_socket/fiberio` as their `stream_type`. Everything else (return
values, `eof`, `timed_out`, notices, error texts) follows PHP's
`xp_socket.c` and `network.c`.

## Limitations

- **Persistent streams** (`pfsockopen()`, `PDO::ATTR_PERSISTENT`) are not
  hooked: a persistent connection outlives the request and with it the
  hook, so fiberio hands it to the transport that was registered before
  `enable()`. Such connections block like stock PHP.
- **TLS server side**: enabling crypto as a server on a stream accepted
  from a listener opened while the hook was enabled fails with a warning.
  Open listening sockets before `enable()`, or use `ssl://`.
- **TLS cipher list**: without a `ciphers` option fiberio always uses PHP's
  default cipher list, also on a PHP built with `--with-system-ciphers`
  (where stock leaves OpenSSL's system default in place).
- **TLS peer certificate capture** (`capture_peer_cert`,
  `capture_peer_cert_chain`) builds the certificate objects with
  `openssl_x509_read()`; with that function in `disable_functions` nothing
  is captured.
- **TLS session resumption** across streams (`stream_socket_enable_crypto()`
  with a session stream) only works between fiberio streams.
- **TLS streams** report `tcp_socket/fiberio`, not `tcp_socket/ssl`, as
  their `stream_type`.
- **DNS** resolution is still a blocking `getaddrinfo()`.
- **accept()** on a listening socket opened while enabled blocks like stock.
- **v0.x and NTS only**: the API may change before 1.0. `enable()` throws on
  thread-safe builds, because the transport registry is process wide.
- **No event loop, no benefit**: fiberio only parks fibers. Without a waiter
  backed by an event loop, calls block as in stock PHP.
- **Sharing a connection object between fibers**: `fclose()` is guarded
  (see above), but C code that frees its stream directly is not. Destroying
  a PDO or mysqli object in one fiber while another fiber is parked in a
  query on it is not supported. Give every fiber its own connection.
- **udp://** and **udg://** are not hooked.

## Build notes

OpenSSL (>= 1.1.1) is found with `pkg-config`. On macOS, `configure` also
looks at Homebrew's keg-only `openssl@3` (`brew --prefix openssl@3`). Use
`--with-fiberio-openssl=DIR` for another prefix, or
`--without-fiberio-openssl` to build without TLS. When OpenSSL is not found,
the build continues without TLS and `configure` prints a warning; `php
--ri fiberio` shows whether TLS is compiled in.

Linux needs the OpenSSL headers (`libssl-dev` on Debian and Ubuntu,
`openssl-devel` on Fedora) and `pkg-config`.

## Testing

```bash
phpize && ./configure --enable-fiberio && make
make test
```

`make test` runs the phpt suite in `tests/`. The `tests/1*` cases talk to
real servers (MySQL and MariaDB) and skip when none answers. Configure them
with `FIBERIO_MYSQL_HOST`, `FIBERIO_MYSQL_PORT` (MySQL), `FIBERIO_MARIADB_PORT`,
`FIBERIO_MYSQL_USER`, `FIBERIO_MYSQL_PASSWORD` and `FIBERIO_MYSQL_DB`. The unix
socket test uses `FIBERIO_MYSQL_SOCKET` (plus `FIBERIO_MYSQL_SOCKET_USER` and
`FIBERIO_MYSQL_SOCKET_PASSWORD`), and the TLS verify test uses
`FIBERIO_MYSQL_SSL_CA`. Set `FIBERIO_SKIP_DB=1` to skip all database cases.

`make test` runs PHP with `-n`, which drops the system's `pdo_mysql`. To run
the database cases, call `run-tests.php` directly, as CI does:

```bash
php run-tests.php -P -q --show-diff -d extension="$PWD/modules/fiberio.so" tests/
```

CI (`.github/workflows/ci.yml`) runs the full suite on Linux x86_64 and
arm64 against MySQL 8.0 and MariaDB 11, the non-DB suite on macOS, a ZTS
build-and-load check, and the C-level suite under Valgrind and ASan + UBSan.

## License

MIT, see [LICENSE](LICENSE).
