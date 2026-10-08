--TEST--
DNS: an asynchronous connect to a hostname resolves (zero and non-zero timeout)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

FiberIo\enable(TestLoop::waiter(...));

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
$port = parse_url('tcp://' . stream_socket_get_name($srv, false), PHP_URL_PORT);

$result = [];
TestLoop::run([new Fiber(function () use (&$result, $port): void {
    foreach (['zero' => 0, 'timed' => 2.0] as $name => $timeout) {
        $start = microtime(true);
        $c = stream_socket_client("tcp://localhost:$port", $errno, $errstr, $timeout,
            STREAM_CLIENT_CONNECT | STREAM_CLIENT_ASYNC_CONNECT);
        $result[$name] = [
            'resource' => is_resource($c),
            'errstr' => $errstr,
            'fast' => microtime(true) - $start < 1.5,
        ];
        if (is_resource($c)) {
            fclose($c);
        }
    }
})], 10.0);

var_dump($result);
if (defined('FiberIo\TEST_DNS_DELAY_MS')) {
    // The lookups went through the helper and parked the fiber.
    $ok = TestLoop::$calls >= 2;
} else {
    $ok = true;
}
var_dump($ok);
var_dump(TestLoop::$waits);
FiberIo\disable();
?>
--EXPECT--
array(2) {
  ["zero"]=>
  array(3) {
    ["resource"]=>
    bool(true)
    ["errstr"]=>
    string(0) ""
    ["fast"]=>
    bool(true)
  }
  ["timed"]=>
  array(3) {
    ["resource"]=>
    bool(true)
    ["errstr"]=>
    string(0) ""
    ["fast"]=>
    bool(true)
  }
}
bool(true)
array(0) {
}
