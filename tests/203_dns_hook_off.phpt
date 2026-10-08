--TEST--
DNS: without HOOK_DNS lookups inside a fiber stay stock and never park
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

function probe(): array
{
    $c = @stream_socket_client('tcp://fiberio-test.invalid:80', $errno, $errstr, 5);

    return [
        gethostbyname('localhost'),
        gethostbynamel('localhost'),
        gethostbyname('fiberio-test.invalid'),
        gethostbynamel('fiberio-test.invalid'),
        [$c, $errno, $errstr],
    ];
}

$stock = probe();

FiberIo\enable(TestLoop::waiter(...), FiberIo\HOOK_ALL & ~FiberIo\HOOK_DNS);
$hooked = null;
TestLoop::run([new Fiber(function () use (&$hooked): void {
    $hooked = probe();
})], 20.0);

var_dump($hooked === $stock);
var_dump(TestLoop::$calls);
FiberIo\disable();
?>
--EXPECT--
bool(true)
int(0)
