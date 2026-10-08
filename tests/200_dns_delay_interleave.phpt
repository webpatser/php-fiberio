--TEST--
DNS: a delayed lookup in one fiber lets other fibers and the loop run
--EXTENSIONS--
fiberio
--SKIPIF--
<?php
if (PHP_ZTS) die('skip NTS only');
if (!defined('FiberIo\TEST_DNS_DELAY_MS')) die('skip needs a build with -DFIBERIO_TEST_DNS_DELAY_MS');
?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

$delay = FiberIo\TEST_DNS_DELAY_MS / 1000;
// The stock list, before the hook: glibc repeats 127.0.0.1 for /etc/hosts
// with "multi on" (::1 localhost maps to it), macOS lists it once.
$stockList = gethostbynamel('localhost');
FiberIo\enable(TestLoop::waiter(...));

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
$port = parse_url('tcp://' . stream_socket_get_name($srv, false), PHP_URL_PORT);

$done = [];
$fibers = [
    new Fiber(function () use (&$done): void {
        $done['gethostbyname'] = gethostbyname('localhost');
    }),
    new Fiber(function () use (&$done): void {
        $done['gethostbynamel'] = gethostbynamel('localhost');
    }),
    new Fiber(function () use (&$done, $port): void {
        $c = stream_socket_client("tcp://localhost:$port", $errno, $errstr, 5);
        $done['connect'] = is_resource($c);
    }),
];

$ticks = 0;
$start = microtime(true);
TestLoop::run($fibers, 10.0, function () use (&$ticks): void {
    $ticks++;
});
$elapsed = microtime(true) - $start;

ksort($done);
var_dump($done['gethostbynamel'] === $stockList);
$done['gethostbynamel'] = array_values(array_unique($done['gethostbynamel']));
var_dump($done);
// Every lookup sleeps $delay in its helper thread; the three overlap.
var_dump($elapsed >= $delay * 0.9);
var_dump($elapsed < $delay * 1.8);
// The loop kept ticking while the lookups were in flight.
var_dump($ticks >= 5);
var_dump(TestLoop::$calls >= 3);
var_dump(TestLoop::$waits);
FiberIo\disable();
?>
--EXPECT--
bool(true)
array(3) {
  ["connect"]=>
  bool(true)
  ["gethostbyname"]=>
  string(9) "127.0.0.1"
  ["gethostbynamel"]=>
  array(1) {
    [0]=>
    string(9) "127.0.0.1"
  }
}
bool(true)
bool(true)
bool(true)
bool(true)
array(0) {
}
