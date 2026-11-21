# php-fiberio

[![CI](https://github.com/webpatser/php-fiberio/actions/workflows/ci.yml/badge.svg)](https://github.com/webpatser/php-fiberio/actions/workflows/ci.yml)
![PHP 8.6](https://img.shields.io/badge/PHP-8.6-777BB4?logo=php&logoColor=white)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

A PHP extension that makes stock `pdo_mysql` and other `tcp://`, `unix://`,
`ssl://` and TLS stream I/O fiber-aware. When a socket read, write or
connect would block inside a Fiber, fiberio hands the wait to a userland
waiter (typically an event loop such as fledge-loop) and suspends the fiber instead of
blocking the process. Optional hooks do the same for `sleep()` and friends
and for DNS lookups. Other fibers keep running. Outside a fiber nothing
changes: the socket blocks in `poll()` exactly as before.

The target is unmodified C clients built on PHP streams, first of all
`pdo_mysql` through mysqlnd. With fiberio enabled, two fibers each running
`SELECT SLEEP(1)` on their own PDO connection finish in one second instead
of two, and you keep real PDO behaviour: error codes, quoting, fetch modes.

> [!NOTE]
> v0.x: the API may change. TLS on hooked `tcp://` streams (mysqlnd's SSL
> mode, `stream_socket_enable_crypto()`) and on the `ssl://`, `tls://` and
> `tlsv1.x://` client transports runs through fiberio's own non-blocking
> OpenSSL loop.

## Requirements

- PHP 8.6 (8.5 is no longer supported since 0.4.0), non-thread-safe (NTS).
  ZTS builds load the extension but `enable()` throws.
- Linux or macOS (needs `MSG_DONTWAIT`).
- OpenSSL >= 1.1.1 at build time for TLS support (optional); `ext/openssl`
  loaded at runtime for TLS.

## PHP version policy

This extension supports only the latest stable PHP release. When a new PHP version is released, the next release of this extension requires it and support for the previous PHP version ends. Currently: PHP 8.6.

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
use Fledge\Loop;
use Fledge\Loop\FiberIoWaiter; // or any waiter, see "Waiter contract"

FiberIo\enable(new FiberIoWaiter());

$a = EventLoop::queue(fn () => (new PDO($dsn, $user, $pass))->query('SELECT SLEEP(1)'));
$b = EventLoop::queue(fn () => (new PDO($dsn, $user, $pass))->query('SELECT SLEEP(1)'));
EventLoop::run(); // about 1 s, not 2 s
```

### Waiter contract

fiberio ships no PHP classes (only `fiberio.stub.php` for IDEs): you pass it
a waiter, any callable of this shape.

```php
function __invoke(?resource $stream, int $events, ?float $timeout): bool
```

- Stream wait (`$stream` set, `$events` is `READABLE`, `WRITABLE` or both):
  park the current fiber until the stream is ready, then return `true`;
  return `false` when `$timeout` (seconds, `null` for no limit) expired.
- Timer wait (`HOOK_SLEEP` only, called as `(null, 0, $timeout)`): return
  `false` once the timeout elapsed, `true` when the fiber was woken early
  (`sleep()`, `usleep()` and `time_nanosleep()` then return early like on
  a signal). A `false` before the deadline is retried once, then the rest
  is slept blocking.
- The waiter must not suspend when it is called from the event loop's own
  fiber (with `HOOK_SLEEP`, the loop's idle `usleep()` is hooked too); it
  must block there instead (for a timer call, return `false` at once).

The contract is loop-agnostic. The reference implementation is
`Fledge\Loop\FiberIoWaiter` in
[webpatser/fledge-loop](https://github.com/webpatser/fledge-loop). The
full details are under [The waiter](#the-waiter).

`enable()` takes an optional `$hooks` bitmask, see [Hooks](#hooks).

Loading the extension does nothing by itself: the hook is inert until
`FiberIo\enable()` is called, so other applications on the same PHP are not
affected.

## Userland API

```php
namespace FiberIo;

const READABLE = 1;
const WRITABLE = 2;

const HOOK_SLEEP = 1;
const HOOK_DNS = 2;
const HOOK_SSL = 4;
const HOOK_ALL = 7;
const HOOK_DEFAULT = 6; // HOOK_DNS | HOOK_SSL

function enable(callable $waiter, int $hooks = HOOK_DEFAULT): void;
function disable(): void;
function enabled(): bool;
```

- `enable($waiter, $hooks)` swaps the `tcp` and `unix` transport factories
  (and, with `HOOK_SSL`, the `ssl`, `tls` and `tlsv1.x` ones) for fiberio's
  and stores the waiter and the hook mask. Calling it again only replaces
  the waiter and the mask.
- `disable()` puts the previous factories back (openssl's `tcp` factory
  when openssl is loaded). It also runs automatically at request shutdown.
  Streams opened while enabled keep working; they block in `poll()` from
  then on.
- `enabled()` reports whether the hook is active.

### The waiter

```php
function (?resource $stream, int $events, ?float $timeout): bool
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
- **Timer calls (v0.2).** With `HOOK_SLEEP` the waiter is also called as
  `$waiter(null, 0, float $timeout)` to wait for a pure delay: there is no
  stream and no event to watch. Return `false` once the timeout elapsed and
  `true` when the fiber was woken early; fiberio then returns the stock
  interrupted values and loops on short returns. A v0.1 waiter that types
  `$stream` as a non-nullable resource, or passes it to an event loop or
  `stream_get_meta_data()` unconditionally, throws a TypeError on a timer
  call and must be updated before it opts into `HOOK_SLEEP`.
  Without `HOOK_SLEEP` the waiter never
  sees a null stream, so v0.1 waiters keep working.
- **Never suspend the event loop's own fiber.** With `HOOK_SLEEP` on,
  fiberio also hooks the `usleep()` an event loop makes in its own fiber
  while it idles until the next timer, so the waiter can be called from that
  fiber. A waiter must not suspend there (the loop would park on itself:
  an assertion in the loop, a hang otherwise); it must block instead. For a
  timer call, return `false` at once: a `false` before the deadline is
  retried once, then fiberio sleeps the rest blocking. Returning `true`
  there ends `sleep()`, `usleep()` and `time_nanosleep()` early (only
  `time_sleep_until()` keeps sleeping), so the loop would spin on its idle
  wait. For a stream call, wait with `stream_select()`.

Any callable works: a Closure, an invokable object, `'Class::method'`, or
`[$this, 'privateMethod']` from inside the class. `enable()` turns it into
a Closure in the caller's scope and resolves it once, so a wait costs no
callable lookup. The waiter (and the object it is bound to) is held until
`disable()` or the end of the request.

## Hooks

The second argument of `enable()` selects what is hooked besides `tcp://`
and `unix://`:

| Constant | Value | Hooks |
|---|---|---|
| `HOOK_SLEEP` | 1 | `sleep()`, `usleep()`, `time_nanosleep()`, `time_sleep_until()` |
| `HOOK_DNS` | 2 | `gethostbyname()`, `gethostbynamel()` and the lookup in `tcp://`, `ssl://`, `tls://` connects |
| `HOOK_SSL` | 4 | `ssl://`, `tls://`, `tlsv1.0` to `tlsv1.3://` client streams |
| `HOOK_ALL` | 7 | all of the above |
| `HOOK_DEFAULT` | 6 | `HOOK_DNS \| HOOK_SSL` |

`enable($waiter)` uses `HOOK_DEFAULT`. The sleep hook is opt-in because it
is the only one that calls the waiter without a stream (see the timer
calls above), so a v0.1 waiter would break on it. Pass `HOOK_ALL` once your
waiter handles `null`. Every hook falls back to the stock behaviour outside
a fiber, when the waiter cannot be called (see
[When the waiter is called](#when-the-waiter-is-called)) and when its bit is
off.

### Sleep (`HOOK_SLEEP`)

Inside a fiber, `sleep()`, `usleep()`, `time_nanosleep()` and
`time_sleep_until()` (float or int timestamp) park the fiber through the
waiter instead of blocking the process, so two fibers sleeping one second
each finish together. Stock parity:

- Arguments stock would reject or coerce (negative values, strings, floats
  for `sleep()`, zero) go to the original handler, so `ValueError`s,
  warnings and deprecations are the stock ones.
- A wake before the deadline returns what stock returns on `EINTR`:
  `sleep()` the remaining seconds rounded up, `time_nanosleep()` the
  `seconds`/`nanoseconds` array, `time_sleep_until()` keeps waiting like
  stock's retry loop.
- Deadlines run on the monotonic clock, so a wall clock step does not
  change how long a sleep takes. `time_sleep_until()` still targets wall
  clock time.
- A wake (`true`) inside `time_sleep_until()` parks the fiber again until
  the deadline. Repeated wakes that each gain less than 1 ms cost a
  blocking pause of at most 1 ms each, so a waiter that always returns
  `true` cannot spin. A waiter that returns `false` before the deadline is
  retried once; the rest is then slept blocking instead of spinning.
- A throwing waiter leaves its exception pending, as everywhere else.

The handlers are installed once at module startup, because opcache's JIT may
call an internal function's handler directly, and put back at module
shutdown. While `HOOK_SLEEP` is off they pass straight to the stock handler.

### DNS (`HOOK_DNS`)

Inside a fiber, a host name lookup runs `getaddrinfo()` in a detached helper
thread and the fiber parks on a pipe the thread writes to when it is done.
That keeps the system resolver semantics (`/etc/hosts`, nsswitch, the macOS
resolver). It covers:

- `gethostbyname()` and `gethostbynamel()`;
- the lookup in `tcp://`, `ssl://` and `tls://` connects, including
  `STREAM_CLIENT_ASYNC_CONNECT`.

Details:

- The helper thread only calls `getaddrinfo()`, `malloc`/`free`, `write` and
  `close`; it never touches PHP.
- At most 64 lookups are in flight. Beyond that, and for numeric hosts, with
  no waiter or outside a fiber, the lookup blocks as in stock PHP.
- The time a lookup takes is deducted from the connect timeout. A lookup
  that uses it up fails with the stock `getaddrinfo for ... failed` error.
- A fiber that gives up (timeout, throwing waiter, destroyed fiber) does not
  wait for the thread; the thread frees its own result later.
- `fork()` (`pcntl_fork()`): the child has no helper threads, so fibers that
  were parked on a lookup there are woken and the lookup falls back to
  blocking; new lookups in the child start new threads.
- Module shutdown waits up to 2 s for running lookups.
- After the first threaded lookup the extension's shared object stays
  loaded until the process exits (PHP's `dlclose()` leaves it mapped), so a
  late helper thread never runs unmapped code.

Deviations from stock, all only while the hook is active in a fiber:

- `gethostbyname()`/`gethostbynamel()` match stock on Linux (the helper
  thread uses `gethostbyname_r()`, so order and duplicates are identical).
  On other platforms they use `getaddrinfo(AF_INET)`: same name service,
  but `gethostbynamel()` lists each address once (as macOS stock does).
  Failure return values are the stock ones.
- `dns_get_record()`, `checkdnsrr()` and `getmxrr()` are not hooked, see
  Limitations.

### ssl:// and tls:// (`HOOK_SSL`)

With `HOOK_SSL` (and `ext/openssl` loaded and OpenSSL compiled in), the
client transports `ssl://`, `tls://` and `tlsv1.0://` to `tlsv1.3://` are
fiber-aware: connect, handshake, reads and writes park the fiber and use
the [TLS](#tls) engine below. The protocol selects the crypto method like
`xp_ssl.c` does (`ssl` any client version, `tls` TLS client, `tlsv1.x`
exactly that version), SNI, `connect_timeout` and the `ssl` context options
are the same as for `tcp://` plus `stream_socket_enable_crypto()`. A failed
handshake reports the stock `Failed to enable crypto` warning and the
OpenSSL errors; if the waiter throws during the handshake its exception is
thrown and the warning is left out.

Persistent streams (`pfsockopen("ssl://...")`) and server streams
(`stream_socket_server("ssl://...")`) are handed to the stock transport.
Hooked streams report `tcp_socket/fiberio` as `stream_type`, not
`tcp_socket/ssl`.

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

One deliberate divergence: the TLS liveness check polls for writability
(for the remaining time) only when OpenSSL asked to write; when OpenSSL asked
to read it does not wait, it probes readability with a zero timeout and treats
nothing readable as alive. An expired deadline in a retryable state also counts
as alive and does not set the `timed_out` flag.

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
  with a session stream, or the `session_stream` context option) only works
  between fiberio streams.
- **PHP 8.6 TLS client features** (the `session_data`, `session_new_cb`,
  `psk_client_cb` and `early_data` ssl context options) are not implemented
  by fiberio's TLS engine. An `ssl://` / `tls://` stream whose context sets
  one of them is handed to the stock transport, which **blocks the whole
  process** in `poll()` for the connect, the handshake and every read and
  write (each up to `default_socket_timeout` or the stream timeout). If the
  peer is served by a fiber in the same process, that stream hangs until the
  timeout, because no other fiber runs while it blocks. Enabling crypto with
  one of these options on a hooked `tcp://` stream fails with a warning that
  names the option.
- **Stream errors API (PHP 8.6)**: PHP keeps the error operations of stream
  calls on one process-wide stack. fiberio gives every fiber its own: on each
  fiber switch the operations of the fiber being left are set aside and those
  of the fiber being entered are put back, also while the hook is off, so
  fibers that were already suspended inside stream calls when `enable()` ran
  keep theirs. A stream error is therefore queued and reported as on stock,
  at the end of the call that raised it, in that fiber, with that call's
  `error_mode`, `error_store` and `error_handler`; any number of parked
  stream calls is fine (stock PHP's limit of 1000 nested operations applies
  per fiber). The swap relies on how PHP 8.6's `stream_errors.c` hands out
  operations; the build refuses other minor versions and a self-check at
  the first request start verifies the running PHP. If the check fails, the
  swap stays off for the whole process (`php --ri fiberio` shows
  "per-fiber stream error stacks => off", and `enable()` warns once): PHP's
  stock behaviour then applies, where an error raised in a fiber parked in a
  stream call can be reported in another fiber's call, and more than 1000
  concurrently parked stream calls make every further stream call warn
  "Stream error operation depth exceeded".
- **DNS**: `dns_get_record()`, `checkdnsrr()` and `getmxrr()` still block
  (they query the resolver directly, not through `getaddrinfo()`).
- **curl** (`ext/curl`) is not hooked: it does its own I/O and name
  resolution.
- **Server-side `ssl://`** listeners and persistent `ssl://` streams use the
  stock transport.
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

## php --ri fiberio

`php --ri fiberio` (the MINFO output) shows:

| Row | Meaning |
|---|---|
| `version` | extension version |
| `transports` | `tcp, unix` plus `ssl, tls, tlsv1.0` to `tlsv1.3` when TLS is available |
| `hook active` | `yes` between `enable()` and `disable()` |
| `sleep` | the hooked sleep functions (opt-in via `HOOK_SLEEP`) |
| `DNS` | the DNS paths served by helper threads |
| `DNS test delay (ms)` | only in a `-DFIBERIO_TEST_DNS_DELAY_MS` test build |
| `TLS`, `OpenSSL library` | whether TLS is enabled, compiled-in OpenSSL version (`TLS: not compiled in` without OpenSSL) |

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

`tests/2*` cover DNS and `ssl://`; the DNS interleave test (`200`) needs an
extension built with `CFLAGS="-O2 -DFIBERIO_TEST_DNS_DELAY_MS=300"`, which
makes every helper thread lookup sleep that long first so the test can see
other fibers run meanwhile (the build defines `FiberIo\TEST_DNS_DELAY_MS`;
the test skips on a normal build). CI builds both variants.

`make test` runs PHP with `-n`, which drops the system's `pdo_mysql`. To run
the database cases, call `run-tests.php` directly, as CI does:

```bash
php run-tests.php -P -q --show-diff -d extension="$PWD/modules/fiberio.so" tests/
```

CI (`.github/workflows/ci.yml`) runs the full suite on Linux x86_64 and
arm64 against MySQL 8.0 and MariaDB 11, the non-DB suite on macOS, a ZTS
build-and-load check, and the C-level suite under Valgrind and ASan + UBSan.

## Origins

Fledge's async layer started as a port of [amphp](https://amphp.org) and its event loop as a port of [Revolt](https://revolt.run), both MIT licensed. Those projects showed how far fibers can take PHP, and Fledge builds on that work. Fledge has since gone its own way: PHP 8.6 only, shaped around Laravel, and maintained independently, so it does not track either project.

## License

MIT, see [LICENSE](LICENSE).
