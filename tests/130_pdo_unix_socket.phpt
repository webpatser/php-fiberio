--TEST--
pdo_mysql over a unix socket: fibers interleave with the hook, results match with the hook off
--EXTENSIONS--
fiberio
--SKIPIF--
<?php require __DIR__ . '/_mysql.inc'; fiberio_mysql_skipif('socket'); ?>
--FILE--
<?php
require __DIR__ . '/_mysql.inc';

$off = fiberio_sleep_pair('socket', false);
$calls = TestLoop::$calls;
$on = fiberio_sleep_pair('socket', true, true);
if (getenv('FIBERIO_TEST_VERBOSE')) {
    fprintf(STDERR, "socket: hook off %.3fs, hook on %.3fs\n", $off, $on);
}
var_dump($calls === 0);
var_dump(TestLoop::$calls - $calls >= 2);
var_dump($off >= 1.9);
var_dump($on < 1.5);

FiberIo\enable(TestLoop::waiter(...));
$type = null;
$f = new Fiber(function () use (&$type): void {
    $pdo = fiberio_pdo('socket');
    $type = $pdo->getAttribute(PDO::ATTR_CONNECTION_STATUS);
});
TestLoop::run([$f]);
FiberIo\disable();
echo $type, "\n";

var_dump(fiberio_parity('socket', true) === fiberio_parity('socket', false));
?>
--EXPECTF--
bool(true)
bool(true)
bool(true)
bool(true)
%s via UNIX socket
bool(true)
