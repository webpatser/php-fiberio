--TEST--
sleep family: time_sleep_until() with an int timestamp parks, and a waiter returning early does not spin
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

FiberIo\enable('TestLoop::waiter', FiberIo\HOOK_ALL);

// time_sleep_until(time() + 1): an int argument is hooked like a float.
$f = new Fiber(function (): void {
    var_dump(time_sleep_until(time() + 1));
});
$f->start();
var_dump(TestLoop::$calls === 1, $f->isSuspended());
TestLoop::run([$f], 3.0);
var_dump($f->isTerminated());

// A waiter that returns false (elapsed) at once: retried once, then the
// rest is slept blocking instead of calling the waiter in a tight loop.
$calls = 0;
FiberIo\enable(function ($stream, int $events, ?float $timeout) use (&$calls): bool {
    $calls++;
    return false;
}, FiberIo\HOOK_ALL);
$f = new Fiber(function () use (&$calls): void {
    foreach ([
        'usleep' => fn () => usleep(100000),
        'time_nanosleep' => fn () => time_nanosleep(0, 100000000),
        'time_sleep_until' => fn () => time_sleep_until(microtime(true) + 0.1),
    ] as $name => $call) {
        $calls = 0;
        $t = microtime(true);
        $ret = $call();
        $elapsed = microtime(true) - $t;
        echo $name, ': ', var_export($ret, true), ', calls ', $calls, ', ',
            $elapsed >= 0.095 ? 'full' : "short $elapsed", "\n";
    }
});
$f->start();
var_dump($f->isTerminated());
FiberIo\disable();
?>
--EXPECT--
bool(true)
bool(true)
bool(true)
bool(true)
usleep: NULL, calls 2, full
time_nanosleep: true, calls 2, full
time_sleep_until: true, calls 2, full
bool(true)
