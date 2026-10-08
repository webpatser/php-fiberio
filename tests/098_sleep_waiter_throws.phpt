--TEST--
sleep family: a throwing waiter leaves the exception pending, the fiber stays usable
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

$throw = true;
FiberIo\enable(function ($stream, int $events, ?float $timeout) use (&$throw): bool {
    if ($throw) {
        throw new RuntimeException('waiter failed');
    }
    return TestLoop::waiter($stream, $events, $timeout);
}, FiberIo\HOOK_ALL);

$f = new Fiber(function () use (&$throw): void {
    foreach ([
        'sleep' => fn () => sleep(1),
        'usleep' => fn () => usleep(100000),
        'time_nanosleep' => fn () => time_nanosleep(0, 100000000),
        'time_sleep_until' => fn () => time_sleep_until(microtime(true) + 0.1),
    ] as $name => $call) {
        try {
            $call();
            echo "$name: no exception\n";
        } catch (RuntimeException $e) {
            echo "$name: ", $e->getMessage(), "\n";
        }
    }
    $throw = false;
    usleep(20000);
    echo "recovered\n";
    $throw = true;
    sleep(1);
    echo "not reached\n";
});

try {
    TestLoop::run([$f], 3.0);
} catch (RuntimeException $e) {
    echo 'propagated: ', $e->getMessage(), "\n";
}
var_dump($f->isTerminated());
FiberIo\disable();
?>
--EXPECT--
sleep: waiter failed
usleep: waiter failed
time_nanosleep: waiter failed
time_sleep_until: waiter failed
recovered
propagated: waiter failed
bool(true)
