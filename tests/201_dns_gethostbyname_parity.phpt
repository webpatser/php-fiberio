--TEST--
DNS: gethostbyname(l) and connect errors inside a fiber equal stock
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

function probe(): array
{
    $out = [
        gethostbyname('localhost'),
        gethostbynamel('localhost'),
        gethostbyname('fiberio-test.invalid'),
        gethostbynamel('fiberio-test.invalid'),
    ];
    // Too long: the stock handler warns, with or without the hook.
    $out[] = @gethostbyname(str_repeat('a', 256)) === str_repeat('a', 256);
    $out[] = error_get_last()['message'] ?? null;
    $out[] = @gethostbynamel(str_repeat('a', 256));
    $c = @stream_socket_client('tcp://fiberio-test.invalid:80', $errno, $errstr, 5);
    $out[] = [$c, $errno, $errstr];
    $out[] = error_get_last()['message'] ?? null;

    return $out;
}

$stock = probe();

FiberIo\enable(TestLoop::waiter(...));
$hooked = null;
TestLoop::run([new Fiber(function () use (&$hooked): void {
    $hooked = probe();
})], 20.0);

var_dump($hooked === $stock);
var_dump($stock[0], $stock[2], $stock[3]);
var_dump(str_starts_with($stock[7][2], 'php_network_getaddresses: getaddrinfo for fiberio-test.invalid failed: '));
// With the test delay every lookup is certain to have parked the fiber.
var_dump(!defined('FiberIo\TEST_DNS_DELAY_MS') || TestLoop::$calls >= 5);
FiberIo\disable();
?>
--EXPECT--
bool(true)
string(9) "127.0.0.1"
string(20) "fiberio-test.invalid"
bool(false)
bool(true)
bool(true)
