--TEST--
DNS: the connect timeout bounds a lookup in flight (EAI_AGAIN error text)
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
FiberIo\enable(TestLoop::waiter(...));

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
$port = parse_url('tcp://' . stream_socket_get_name($srv, false), PHP_URL_PORT);

$result = [];
TestLoop::run([new Fiber(function () use (&$result, $port, $delay): void {
    $start = microtime(true);
    $c = stream_socket_client("tcp://localhost:$port", $errno, $errstr, $delay / 3);
    $result['elapsed'] = microtime(true) - $start;
    $result['c'] = $c;
    $result['errno'] = $errno;
    $result['errstr'] = $errstr;

    // With room for the lookup the same connect succeeds.
    $c = stream_socket_client("tcp://localhost:$port", $errno, $errstr, $delay * 5);
    $result['retry'] = is_resource($c);
})], 10.0);

var_dump($result['c'], $result['errno']);
var_dump(str_starts_with($result['errstr'], 'php_network_getaddresses: getaddrinfo for localhost failed: '));
var_dump($result['elapsed'] < $delay * 0.9);
var_dump($result['retry']);
FiberIo\disable();
?>
--EXPECTF--
Warning: stream_socket_client(): php_network_getaddresses: getaddrinfo for localhost failed: %s in %s on line %d

Warning: stream_socket_client(): Unable to connect to tcp://localhost:%d (php_network_getaddresses: getaddrinfo for localhost failed: %s) in %s on line %d
bool(false)
int(0)
bool(true)
bool(true)
bool(true)
