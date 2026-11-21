--TEST--
TLS: crypto status asked while another fiber is parked on the stream; a session stream closed before the stream sharing its SSL_CTX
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
$ctx = stream_context_create(['ssl' => ['cafile' => $ca, 'peer_name' => 'fiberio.test']]);

FiberIo\enable(TestLoop::waiter(...));

// 1. Fiber A parks in fgets() (the server answers PING after 300 ms); fiber B
//    asks for the crypto status meanwhile. Asking is not a use of the stream:
//    no "in use by another fiber" error, and A's read still completes.
$s = stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
var_dump(stream_get_meta_data($s)['stream_type']);
$log = [];
$a = new Fiber(function () use ($s, &$log): void {
    fwrite($s, "PING a\n");
    $log[] = 'A read ' . trim(fgets($s));
    $log[] = 'A status after read ' . stream_socket_get_crypto_status($s);
});
$b = new Fiber(function () use ($s, &$log): void {
    try {
        $log[] = 'B status while A is parked ' . stream_socket_get_crypto_status($s)
            . ', A parked: ' . count(TestLoop::$waits);
    } catch (Throwable $t) {
        $log[] = 'B threw ' . get_class($t) . ': ' . $t->getMessage();
    }
});
TestLoop::run([$a, $b], 5);
echo implode("\n", $log), "\n";
fclose($s);

// 2. The first stream lends its SSL_CTX to the second (session_stream) and is
//    closed first: the second keeps working and closes cleanly.
$out = tls_in_fiber(function () use ($server, $ca): array {
    $base = ['cafile' => $ca, 'peer_name' => 'fiberio.test'];
    $first = stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT,
        stream_context_create(['ssl' => $base]));
    [$second, $w] = tls_capture(fn () => stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5,
        STREAM_CLIENT_CONNECT, stream_context_create(['ssl' => $base + ['session_stream' => $first]])));
    fclose($first);
    fwrite($second, "PING b\n");
    $reply = trim(fgets($second));
    fwrite($second, "SEND 50000\n");
    $ok = tls_read_exact($second, 50000) === tls_payload(50000);
    $type = stream_get_meta_data($second)['stream_type'];
    fclose($second);

    return [$type, $w, $reply, $ok];
});
var_dump($out);

FiberIo\disable();
$server->stop();
echo "done\n";
?>
--EXPECT--
string(18) "tcp_socket/fiberio"
B status while A is parked 1, A parked: 1
A read pong:a
A status after read 0
array(4) {
  [0]=>
  string(18) "tcp_socket/fiberio"
  [1]=>
  array(0) {
  }
  [2]=>
  string(6) "pong:b"
  [3]=>
  bool(true)
}
done
