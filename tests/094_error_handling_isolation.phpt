--TEST--
An EH_THROW region (SplFileObject over http://) parked in the waiter does not leak into other fibers or outlive the overlapping regions
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--INI--
allow_url_fopen=1
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

FiberIo\enable(TestLoop::waiter(...));

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
stream_set_blocking($srv, false);
$addr = stream_socket_get_name($srv, false);

// Every request is answered with a 404 after 200 ms, so both
// SplFileObject constructors are parked in the waiter at the same time.
$conns = [];
$during = [];
$tick = function () use ($srv, &$conns, &$during): void {
    while ($c = @stream_socket_accept($srv, 0)) {
        stream_set_blocking($c, false);
        $conns[] = ['s' => $c, 'buf' => '', 'at' => null];
    }
    foreach ($conns as &$cn) {
        if ($cn['at'] === null) {
            $cn['buf'] .= (string) fread($cn['s'], 8192);
            if (str_contains($cn['buf'], "\r\n\r\n")) {
                $cn['at'] = microtime(true) + 0.2;
            }
        } elseif ($cn['at'] !== false && microtime(true) >= $cn['at']) {
            fwrite($cn['s'], "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            fclose($cn['s']);
            $cn['at'] = false;
        }
    }
    unset($cn);
    // Runs in the main context while the openers are parked.
    if (count(TestLoop::$waits) === 2) {
        $during[] = eh_probe();
    }
};

$opened = [];
$open = function (string $name) use ($addr, &$opened): void {
    try {
        new SplFileObject("http://$addr/$name");
        $opened[$name] = 'opened';
    } catch (Throwable $e) {
        // The failed open is still converted to an exception after resume:
        // the opener's own EH_THROW came back.
        $opened[$name] = $e::class . ': ' . (str_contains($e->getMessage(), '404 Not Found') ? '404' : $e->getMessage());
    }
};

var_dump(eh_probe());
TestLoop::run([new Fiber(fn () => $open('a')), new Fiber(fn () => $open('b'))], 5.0, $tick);
ksort($opened);
var_dump($opened);
var_dump(count($during) > 0, array_unique($during));
// Overlapping regions must not leave EH_THROW behind.
var_dump(eh_probe());
FiberIo\disable();
var_dump(eh_probe());
?>
--EXPECT--
string(7) "handler"
array(2) {
  ["a"]=>
  string(21) "RuntimeException: 404"
  ["b"]=>
  string(21) "RuntimeException: 404"
}
bool(true)
array(1) {
  [0]=>
  string(7) "handler"
}
string(7) "handler"
string(7) "handler"
