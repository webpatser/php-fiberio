--TEST--
Persistent streams (pfsockopen) opened while enabled use the stock transport, so they never outlive the hook
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

$srv = stream_socket_server('tcp://127.0.0.1:0');
[, $port] = explode(':', stream_socket_get_name($srv, false));

// The stream type stock PHP gives a plain tcp:// stream (tcp_socket/ssl with ext/openssl).
$plain = stream_socket_client("tcp://127.0.0.1:$port");
$stockType = stream_get_meta_data($plain)['stream_type'];
fclose($plain);
fclose(stream_socket_accept($srv, 1));

FiberIo\enable(TestLoop::waiter(...));

$out = [];
$fiber = new Fiber(function () use ($port, $srv, $stockType, &$out): void {
    $c = pfsockopen('127.0.0.1', (int) $port, $errno, $errstr, 2);
    $out[] = stream_get_meta_data($c)['stream_type'] === $stockType;
    $peer = stream_socket_accept($srv, 1);
    fwrite($peer, "line1\n");
    $out[] = fgets($c);
    fclose($peer);
});
TestLoop::run([$fiber], 3.0);

// A plain (non-persistent) stream is still hooked.
$c = stream_socket_client("tcp://127.0.0.1:$port");
$out[] = stream_get_meta_data($c)['stream_type'];

var_dump($out, TestLoop::$calls);
FiberIo\disable();
?>
--EXPECT--
array(3) {
  [0]=>
  bool(true)
  [1]=>
  string(6) "line1
"
  [2]=>
  string(18) "tcp_socket/fiberio"
}
int(0)
