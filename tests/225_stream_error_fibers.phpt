--TEST--
Stream errors API: an error raised in one fiber is reported in that fiber, never in another fiber parked in a stream call
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';

/*
 * A parks in fread() on a fiberio tcp stream. B then opens ssl:// with an
 * invalid security_level (a warning raised before the handshake) against a
 * server that never speaks TLS, so B parks in the handshake with that
 * warning raised. Data for A arrives first. A's fread() must return the data
 * without B's errors; B's errors belong to B's stream_socket_client().
 */
function run(string $mode): array
{
    $log = [];
    $fa = $fb = null;
    $who = function () use (&$fa, &$fb): string {
        return match (Fiber::getCurrent()) { $fa => 'A', $fb => 'B', default => 'main' };
    };
    $streamOpts = match ($mode) {
        'exception' => ['error_mode' => StreamErrorMode::Exception],
        'silent' => ['error_mode' => StreamErrorMode::Silent],
        default => [],
    };
    $streamOpts['error_handler'] = function (array $errors) use (&$log, $who): void {
        foreach ($errors as $e) {
            $log[] = $who() . ' error_handler: ' . $e->message;
        }
    };
    set_error_handler(function (int $no, string $str) use (&$log, $who): bool {
        $log[] = $who() . ' warning: ' . $str;
        return true;
    });

    $srvA = stream_socket_server('tcp://127.0.0.1:0');
    $addrA = stream_socket_get_name($srvA, false);
    $srvB = stream_socket_server('tcp://127.0.0.1:0');
    $addrB = stream_socket_get_name($srvB, false);

    $fa = new Fiber(function () use ($addrA, $streamOpts, &$log): void {
        $ctx = stream_context_create(['stream' => $streamOpts]);
        $c = stream_socket_client("tcp://$addrA", $errno, $errstr, 2, STREAM_CLIENT_CONNECT, $ctx);
        $log[] = 'A type: ' . stream_get_meta_data($c)['stream_type'];
        try {
            $log[] = 'A fread: ' . var_export(fread($c, 10), true);
        } catch (Throwable $t) {
            $log[] = 'A fread threw ' . get_class($t) . ': ' . $t->getMessage();
        }
    });
    $fb = new Fiber(function () use ($addrB, $streamOpts, &$log): void {
        $ctx = stream_context_create([
            'ssl' => ['verify_peer' => false, 'security_level' => -1],
            'stream' => $streamOpts,
        ]);
        try {
            $s = stream_socket_client("ssl://$addrB", $errno, $errstr, 0.6, STREAM_CLIENT_CONNECT, $ctx);
            $log[] = 'B returned ' . var_export($s, true);
        } catch (Throwable $t) {
            $log[] = 'B threw ' . get_class($t) . ': ' . $t->getMessage();
        }
    });

    $t0 = microtime(true);
    $peer = null;
    TestLoop::run([$fa, $fb], 5, function () use (&$peer, &$log, $srvA, $t0): void {
        if ($peer === null && microtime(true) - $t0 > 0.2) {
            $peer = stream_socket_accept($srvA, 0);
            fwrite($peer, 'hello');
            $log[] = 'main wrote to A';
        }
    });
    restore_error_handler();

    // Plain str_replace, not preg_replace: the PCRE JIT's vectorised scans
    // read uninitialised bytes on purpose, which valgrind reports.
    return str_replace([$addrA, $addrB], 'ADDR', $log);
}

FiberIo\enable(TestLoop::waiter(...));
foreach (['default', 'exception', 'silent'] as $mode) {
    echo "== $mode\n";
    echo implode("\n", run($mode)), "\n";
}
FiberIo\disable();
?>
--EXPECT--
== default
A type: tcp_socket/fiberio
main wrote to A
A fread: 'hello'
B warning: stream_socket_client(): Security level must be between 0 and 5
B warning: stream_socket_client(): SSL: Handshake timed out
B warning: stream_socket_client(): Failed to enable crypto
B error_handler: Security level must be between 0 and 5
B error_handler: SSL: Handshake timed out
B error_handler: Failed to enable crypto
B warning: stream_socket_client(): Unable to connect to ssl://ADDR (Unknown error)
B returned false
== exception
A type: tcp_socket/fiberio
main wrote to A
A fread: 'hello'
B threw StreamException: Security level must be between 0 and 5
== silent
A type: tcp_socket/fiberio
main wrote to A
A fread: 'hello'
B error_handler: Security level must be between 0 and 5
B error_handler: SSL: Handshake timed out
B error_handler: Failed to enable crypto
B warning: stream_socket_client(): Unable to connect to ssl://ADDR (Unknown error)
B returned false
