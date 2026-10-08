--TEST--
sleep family: a v0.1-style waiter that expects a stream resource fails loudly on the timer call
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

// v0.1 contract: always a stream resource, never null.
FiberIo\enable(function ($stream, int $events, ?float $timeout): bool {
    $meta = stream_get_meta_data($stream);

    return TestLoop::waiter($stream, $events, $timeout);
});

$f = new Fiber(function (): void {
    try {
        usleep(10000);
        echo "no exception\n";
    } catch (TypeError $e) {
        echo 'TypeError: ', $e->getMessage(), "\n";
    }
    try {
        sleep(1);
    } catch (TypeError $e) {
        echo "TypeError again\n";
    }
});
$f->start();
var_dump($f->isTerminated());

// Sockets keep working with the same waiter.
[$c, $s] = tcp_pair();
$f = new Fiber(function () use ($c): void {
    echo fgets($c);
});
$f->start();
fwrite($s, "still fine\n");
TestLoop::run([$f], 2.0);
FiberIo\disable();
?>
--EXPECT--
TypeError: stream_get_meta_data(): Argument #1 ($stream) must be of type resource, null given
TypeError again
bool(true)
still fine
