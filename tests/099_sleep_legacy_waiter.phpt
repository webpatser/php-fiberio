--TEST--
sleep family: a v0.1-style waiter keeps working with enable() defaults and fails loudly only with HOOK_SLEEP
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

// v0.1 contract: always a stream resource, never null.
$legacy = function ($stream, int $events, ?float $timeout): bool {
    $meta = stream_get_meta_data($stream);

    return TestLoop::waiter($stream, $events, $timeout);
};

// No $hooks: HOOK_SLEEP is off, sleeps block like stock and never call the waiter.
FiberIo\enable($legacy);
$f = new Fiber(function (): void {
    $t = microtime(true);
    var_dump(usleep(20000));
    var_dump(time_nanosleep(0, 20000000));
    echo microtime(true) - $t >= 0.035 ? "blocked\n" : "too short\n";
});
$f->start();
var_dump($f->isTerminated(), TestLoop::$calls);

// Sockets keep working with the same waiter.
[$c, $s] = tcp_pair();
$f = new Fiber(function () use ($c): void {
    echo fgets($c);
});
$f->start();
fwrite($s, "still fine\n");
TestLoop::run([$f], 2.0);

// HOOK_ALL opts into timer calls, which this waiter cannot handle.
FiberIo\enable($legacy, FiberIo\HOOK_ALL);
$f = new Fiber(function (): void {
    try {
        usleep(10000);
        echo "no exception\n";
    } catch (TypeError $e) {
        echo 'TypeError: ', $e->getMessage(), "\n";
    }
});
$f->start();
var_dump($f->isTerminated());
FiberIo\disable();
?>
--EXPECT--
NULL
bool(true)
blocked
bool(true)
int(0)
still fine
TypeError: stream_get_meta_data(): Argument #1 ($stream) must be of type resource, null given
bool(true)
