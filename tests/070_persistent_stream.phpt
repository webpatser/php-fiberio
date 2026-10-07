--TEST--
Persistent streams (pfsockopen) wait through a per-wait waiter resource
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

FiberIo\enable(TestLoop::waiter(...));

$srv = stream_socket_server('tcp://127.0.0.1:0');
[, $port] = explode(':', stream_socket_get_name($srv, false));

$lines = [];
$fiber = new Fiber(function () use ($port, &$lines): void {
    $c = pfsockopen('127.0.0.1', (int) $port, $errno, $errstr, 2);
    stream_set_timeout($c, 2);
    $lines[] = stream_get_meta_data($c)['stream_type'];
    $lines[] = fgets($c);
    $lines[] = fgets($c);
});

$peer = null;
$step = 0;
$at = 0.0;
TestLoop::run([$fiber], 3.0, function () use ($srv, &$peer, &$step, &$at): void {
    if ($peer === null && ($peer = @stream_socket_accept($srv, 0)) === false) {
        $peer = null;
        return;
    }
    // Write twice with a pause so the fiber waits twice.
    if ($step < 2 && TestLoop::$waits && microtime(true) >= $at) {
        fwrite($peer, 'line' . ++$step . "\n");
        $at = microtime(true) + 0.05;
    }
});

var_dump($lines, TestLoop::$calls >= 2, TestLoop::$waits);
?>
--EXPECT--
array(3) {
  [0]=>
  string(18) "tcp_socket/fiberio"
  [1]=>
  string(6) "line1
"
  [2]=>
  string(6) "line2
"
}
bool(true)
array(0) {
}
