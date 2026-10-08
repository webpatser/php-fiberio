--TEST--
DNS: with the hook enabled, lookups outside a fiber stay stock
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
$port = parse_url('tcp://' . stream_socket_get_name($srv, false), PHP_URL_PORT);

function probe(int $port): array
{
    $bad = @stream_socket_client('tcp://fiberio-test.invalid:80', $errno, $errstr, 5);
    $ok = stream_socket_client("tcp://localhost:$port", $e2, $s2, 5);

    return [
        gethostbyname('localhost'),
        gethostbynamel('localhost'),
        gethostbyname('fiberio-test.invalid'),
        gethostbynamel('fiberio-test.invalid'),
        [$bad, $errno, $errstr],
        is_resource($ok),
    ];
}

$stock = probe($port);

FiberIo\enable(TestLoop::waiter(...));
$hooked = probe($port);

var_dump($hooked === $stock);
var_dump($hooked[5]);
var_dump(TestLoop::$calls);
FiberIo\disable();
?>
--EXPECT--
bool(true)
bool(true)
int(0)
