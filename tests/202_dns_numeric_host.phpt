--TEST--
DNS: numeric hosts take the stock path without parking the fiber
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

function probe(): array
{
    return [
        gethostbyname('127.0.0.1'),
        gethostbynamel('127.0.0.1'),
        gethostbyname('127.1'),
        gethostbyname('::1'),
        gethostbynamel('::1'),
        gethostbyname(''),
    ];
}

$stock = probe();

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
$addr = stream_socket_get_name($srv, false);

FiberIo\enable(TestLoop::waiter(...));
$hooked = null;
$callsBeforeConnect = null;
$connected = null;
TestLoop::run([new Fiber(function () use (&$hooked, &$callsBeforeConnect, &$connected, $addr): void {
    $hooked = probe();
    $callsBeforeConnect = TestLoop::$calls;
    $c = stream_socket_client("tcp://$addr", $errno, $errstr, 5);
    $connected = is_resource($c);
})], 5.0);

var_dump($hooked === $stock);
var_dump($stock[0], $stock[1]);
var_dump($callsBeforeConnect);
var_dump($connected);
FiberIo\disable();
?>
--EXPECT--
bool(true)
string(9) "127.0.0.1"
array(1) {
  [0]=>
  string(9) "127.0.0.1"
}
int(0)
bool(true)
