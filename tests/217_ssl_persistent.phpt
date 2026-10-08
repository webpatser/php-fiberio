--TEST--
ssl://: persistent ssl:// streams opened while enabled use the stock transport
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

$out = tls_in_fiber(function () use ($server, $ctx): array {
    $flags = STREAM_CLIENT_CONNECT | STREAM_CLIENT_PERSISTENT;
    $p = stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, $flags, $ctx);
    $calls = TestLoop::$calls;
    fwrite($p, "PING p\n");
    $reply = trim(fgets($p));
    $type = stream_get_meta_data($p)['stream_type'];
    $waited = TestLoop::$calls > $calls;

    // The same persistent id hands back the same stock stream.
    $again = stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, $flags, $ctx);
    $same = $again === $p;

    // A non-persistent one next to it is a fiberio stream.
    $n = stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
    $ntype = stream_get_meta_data($n)['stream_type'];
    fclose($n);

    fwrite($p, "CLOSE\n");
    fread($p, 10);
    fclose($p);

    return [$type, $reply, $waited, $same, $ntype];
});
var_dump($out);

FiberIo\disable();
$server->stop();
?>
--EXPECT--
array(5) {
  [0]=>
  string(14) "tcp_socket/ssl"
  [1]=>
  string(6) "pong:p"
  [2]=>
  bool(false)
  [3]=>
  bool(true)
  [4]=>
  string(18) "tcp_socket/fiberio"
}
