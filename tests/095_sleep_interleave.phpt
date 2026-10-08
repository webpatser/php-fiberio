--TEST--
sleep family: two fibers sleeping 0.3 s run concurrently under the hook
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

FiberIo\enable('TestLoop::waiter', FiberIo\HOOK_ALL);

$cases = [
    'usleep' => fn () => usleep(300000),
    'time_nanosleep' => fn () => time_nanosleep(0, 300000000),
    'time_sleep_until' => fn () => time_sleep_until(microtime(true) + 0.3),
    'nanosleep sec' => fn () => time_nanosleep(1, 0),
    'sleep' => fn () => sleep(1),
];

foreach ($cases as $name => $sleeper) {
    // The 1 s variants only prove they park: cut the whole run short.
    $long = in_array($name, ['nanosleep sec', 'sleep'], true);
    $t = microtime(true);
    $fibers = [new Fiber($sleeper), new Fiber($sleeper)];
    TestLoop::run($fibers, 5.0);
    $elapsed = microtime(true) - $t;
    $limit = $long ? 1.45 : 0.45;
    $min = $long ? 0.95 : 0.29;
    echo $name, ': ', ($elapsed < $limit && $elapsed >= $min) ? 'concurrent' : "bad $elapsed", "\n";
    var_dump($fibers[0]->isTerminated(), $fibers[1]->isTerminated());
}
echo TestLoop::$calls >= 10 ? "waiter used\n" : "waiter not used\n";
var_dump(TestLoop::$timeouts[0] > 0.25 && TestLoop::$timeouts[0] <= 0.3);
FiberIo\disable();
?>
--EXPECT--
usleep: concurrent
bool(true)
bool(true)
time_nanosleep: concurrent
bool(true)
bool(true)
time_sleep_until: concurrent
bool(true)
bool(true)
nanosleep sec: concurrent
bool(true)
bool(true)
sleep: concurrent
bool(true)
bool(true)
waiter used
bool(true)
