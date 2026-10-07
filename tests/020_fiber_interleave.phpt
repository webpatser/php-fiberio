--TEST--
Two fibers waiting on a local stream_socket_server interleave instead of blocking each other
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

FiberIo\enable(TestLoop::waiter(...));

// The server runs in the main context, opened through the hooked transport.
$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
stream_set_blocking($srv, false);
$addr = stream_socket_get_name($srv, false);

$conns = [];
$tick = function () use ($srv, &$conns): void {
    while ($c = @stream_socket_accept($srv, 0)) {
        stream_set_blocking($c, false);
        $conns[] = ['s' => $c, 'buf' => '', 'at' => null];
    }
    foreach ($conns as &$cn) {
        if ($cn['at'] === null) {
            $cn['buf'] .= (string) fread($cn['s'], 100);
            if (str_contains($cn['buf'], "\n")) {
                $cn['at'] = microtime(true) + 0.3; // every reply takes 300 ms
            }
        } elseif ($cn['at'] !== false && microtime(true) >= $cn['at']) {
            fwrite($cn['s'], 'pong:' . $cn['buf']);
            $cn['at'] = false;
        }
    }
};

$log = [];
$client = function (string $name) use ($addr, &$log): void {
    $c = stream_socket_client("tcp://$addr", $errno, $errstr, 2);
    stream_set_timeout($c, 2);
    fwrite($c, "$name\n");
    $log[] = trim(fgets($c));
    fclose($c);
};

$start = microtime(true);
TestLoop::run([new Fiber(fn () => $client('a')), new Fiber(fn () => $client('b'))], 5.0, $tick);
$elapsed = microtime(true) - $start;

sort($log);
var_dump($log);
// Sequential would take at least 0.6 s.
var_dump($elapsed >= 0.29 && $elapsed < 0.55);
var_dump(TestLoop::$calls >= 2);
var_dump(TestLoop::$waits);
FiberIo\disable();
?>
--EXPECT--
array(2) {
  [0]=>
  string(6) "pong:a"
  [1]=>
  string(6) "pong:b"
}
bool(true)
bool(true)
array(0) {
}
