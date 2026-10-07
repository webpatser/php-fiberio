# php-fiberio

[![CI](https://github.com/webpatser/php-fiberio/actions/workflows/ci.yml/badge.svg)](https://github.com/webpatser/php-fiberio/actions/workflows/ci.yml)

A PHP extension that makes the `tcp://` and `unix://` stream transports
fiber-aware. When a socket read, write or connect would block inside a
Fiber, fiberio hands the wait to a userland waiter (typically the Revolt
event loop) and the fiber is suspended. Other fibers keep running. Outside
a fiber nothing changes: the socket blocks in `poll()` exactly as before.

The target is unmodified C clients built on PHP streams, first of all
`pdo_mysql` through mysqlnd. With fiberio enabled, two fibers each running
`SELECT SLEEP(1)` on their own PDO connection finish in one second instead
of two, and you keep real PDO behaviour: error codes, quoting, fetch modes.

> [!NOTE]
> v0.x: the API may change. TLS through fiberio is not implemented yet: while
> the hook is enabled, `stream_socket_enable_crypto()` and mysqlnd's SSL mode
> fail on `tcp://` streams. `ssl://` and `tls://` are not touched.

## Quickstart

```bash
phpize && ./configure --enable-fiberio && make
php -d extension=./modules/fiberio.so your-script.php
```

```php
use Revolt\EventLoop;

FiberIo\enable(new FiberIo\RevoltWaiter());

$a = EventLoop::queue(fn () => (new PDO($dsn, $user, $pass))->query('SELECT SLEEP(1)'));
$b = EventLoop::queue(fn () => (new PDO($dsn, $user, $pass))->query('SELECT SLEEP(1)'));
EventLoop::run(); // about 1 s, not 2 s
```

`FiberIo\RevoltWaiter` lives in `src/` and autoloads as `FiberIo\` through
Composer; it needs `revolt/event-loop`.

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
  so an event loop can watch the descriptor. Do not read from it or write to
  it. It is closed when the connection closes.
- `$events` is `READABLE`, `WRITABLE` or both.
- `$timeout` is the remaining stream timeout in seconds, or `null` for no
  limit.
- Return `true` once the stream is ready, `false` when the timeout expired.
  fiberio then turns the timeout into a failed operation with `timed_out`
  set, exactly as stock PHP does.

Pass a Closure or an invokable object. The waiter is called with no class
scope, so a `[$this, 'privateMethod']` array callable fails at call time;
use first-class callable syntax (`$this->wait(...)`) instead.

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
- pdo_mysql raises its own `PDOException`, and PHP chains the waiter's
  exception as its `getPrevious()`.
- A fiber destroyed while suspended in the waiter receives PHP's graceful
  exit, which unwinds the fiber (its `finally` blocks run) and leaves the
  connection intact and closable.

While that exception is pending, fiberio never calls the waiter again; any
further wait in the same C call chain falls back to `poll()`.

The stream is not marked as EOF after a waiter exception, so a caller that
catches it can retry.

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

- **TLS** is not implemented yet (see the note above).
- **DNS** resolution is still a blocking `getaddrinfo()`.
- **accept()** on a listening socket opened while enabled blocks like stock.
- **ZTS**: `enable()` throws on thread-safe builds, because the transport
  registry is process wide.
- **Sharing a stream between fibers**: closing a stream from one fiber while
  another fiber is suspended on it is a use-after-free in PHP's stream layer.
  Give every fiber its own connection.
- **udp://** and **udg://** are not hooked.

## Requirements

- PHP 8.5 (NTS for the hook; ZTS builds load the extension but `enable()`
  refuses)
- Linux or macOS (needs `MSG_DONTWAIT`)

## Build from source

```bash
phpize
./configure --enable-fiberio
make
make test
```

`make test` runs the phpt suite in `tests/`. CI also runs it under ASan +
UBSan and under Valgrind.

## License

MIT, see [LICENSE](LICENSE).
