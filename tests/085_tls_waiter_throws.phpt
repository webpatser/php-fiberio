--TEST--
TLS: a waiter that throws during the handshake or a read fails the operation, keeps the exception, and the stream closes cleanly
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';

$server = new TlsServer();
[, $ca] = tls_make_cert();
$ssl = ['cafile' => $ca, 'peer_name' => 'fiberio.test'];

$throwOn = PHP_INT_MAX;
FiberIo\enable(function ($stream, int $events, ?float $timeout) use (&$throwOn): bool {
    if (--$throwOn === 0) {
        throw new RuntimeException("waiter boom");
    }
    return TestLoop::waiter($stream, $events, $timeout);
});

// 1. Throw on the first wait of the handshake.
tls_in_fiber(function () use ($server, $ssl, &$throwOn): void {
    $ctx = stream_context_create(['ssl' => $ssl]);
    $s = stream_socket_client("tcp://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
    $throwOn = 1;
    try {
        stream_socket_enable_crypto($s, true, STREAM_CRYPTO_METHOD_TLS_CLIENT);
        echo "no exception\n";
    } catch (RuntimeException $e) {
        echo "handshake: ", $e->getMessage(), "\n";
    }
    var_dump(fclose($s));
});

// 2. Handshake fine, throw while waiting for a reply.
$throwOn = PHP_INT_MAX;
tls_in_fiber(function () use ($server, $ssl, &$throwOn): void {
    $c = tls_client($server->addr, $ssl);
    var_dump($c['crypto']);
    $throwOn = 1;
    fwrite($c['stream'], "PING z\n");
    try {
        fgets($c['stream']);
        echo "no exception\n";
    } catch (RuntimeException $e) {
        echo "read: ", $e->getMessage(), "\n";
    }
    // The connection is still usable after the failed wait.
    $throwOn = PHP_INT_MAX;
    var_dump(trim(fgets($c['stream'])));
    var_dump(fclose($c['stream']));
});

// 3. A fiber destroyed while suspended in a TLS read.
$throwOn = PHP_INT_MAX;
$fiber = new Fiber(function () use ($server, $ssl): void {
    $c = tls_client($server->addr, $ssl);
    fwrite($c['stream'], "SILENT\n");
    fgets($c['stream']);
});
$fiber->start();
for ($i = 0; $i < 50 && $fiber->isSuspended(); $i++) {
    TestLoop::once(0.01);
}
var_dump($fiber->isSuspended());
unset($fiber);
gc_collect_cycles();
echo "destroyed\n";

FiberIo\disable();
$server->stop();
?>
--EXPECT--
handshake: waiter boom
bool(true)
bool(true)
read: waiter boom
string(6) "pong:z"
bool(true)
bool(true)
destroyed
