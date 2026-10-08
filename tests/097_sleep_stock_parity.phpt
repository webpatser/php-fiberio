--TEST--
sleep family: hooks without HOOK_SLEEP, outside fibers, bad arguments and coercion behave like stock
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

function probe(string $label): void
{
    echo "== $label\n";
    foreach ([
        fn () => sleep(-1),
        fn () => usleep(-1),
        fn () => time_nanosleep(-1, 0),
        fn () => time_nanosleep(0, -1),
        fn () => time_nanosleep(0, 1000000000),
        fn () => time_sleep_until(1.0),
        fn () => sleep('abc'),
        fn () => usleep([]),
        fn () => sleep(0),
        fn () => usleep(0),
        fn () => time_nanosleep(0, 0),
        fn () => sleep('0'),
        fn () => usleep(1.0),
    ] as $i => $call) {
        try {
            var_dump($call());
        } catch (Throwable $e) {
            echo $i, ' ', get_class($e), ': ', $e->getMessage(), "\n";
        }
    }
}

set_error_handler(function ($no, $str) { echo "warning: $str\n"; return true; });

probe('stock');

// Enabled outside a fiber: no waiter may run.
FiberIo\enable('TestLoop::waiter', FiberIo\HOOK_ALL);
probe('enabled, main');
$t = microtime(true);
usleep(100000);
echo TestLoop::$calls === 0 ? "no waiter call\n" : "waiter called\n";
echo microtime(true) - $t >= 0.09 ? "blocked\n" : "too short\n";

// Enabled without HOOK_SLEEP: a fiber blocks like stock.
FiberIo\enable('TestLoop::waiter', FiberIo\HOOK_DNS | FiberIo\HOOK_SSL);
$f = new Fiber(function (): void {
    probe('fiber, no HOOK_SLEEP');
    usleep(50000);
});
$f->start();
echo TestLoop::$calls === 0 ? "no waiter call\n" : "waiter called\n";

// Hooked fiber: invalid arguments still take the stock path.
FiberIo\enable('TestLoop::waiter', FiberIo\HOOK_ALL);
$f = new Fiber(function (): void {
    probe('fiber, hooked');
});
$f->start();
echo TestLoop::$calls === 0 ? "no waiter call\n" : "waiter called\n";

// disable() restores stock behaviour.
FiberIo\disable();
$f = new Fiber(function (): void {
    probe('disabled');
});
$f->start();
?>
--EXPECT--
== stock
0 ValueError: sleep(): Argument #1 ($seconds) must be greater than or equal to 0
1 ValueError: usleep(): Argument #1 ($microseconds) must be greater than or equal to 0
2 ValueError: time_nanosleep(): Argument #1 ($seconds) must be greater than or equal to 0
3 ValueError: time_nanosleep(): Argument #2 ($nanoseconds) must be greater than or equal to 0
4 ValueError: Nanoseconds was not in the range 0 to 999 999 999 or seconds was negative
warning: time_sleep_until(): Argument #1 ($timestamp) must be greater than or equal to the current time
bool(false)
6 TypeError: sleep(): Argument #1 ($seconds) must be of type int, string given
7 TypeError: usleep(): Argument #1 ($microseconds) must be of type int, array given
int(0)
NULL
bool(true)
int(0)
NULL
== enabled, main
0 ValueError: sleep(): Argument #1 ($seconds) must be greater than or equal to 0
1 ValueError: usleep(): Argument #1 ($microseconds) must be greater than or equal to 0
2 ValueError: time_nanosleep(): Argument #1 ($seconds) must be greater than or equal to 0
3 ValueError: time_nanosleep(): Argument #2 ($nanoseconds) must be greater than or equal to 0
4 ValueError: Nanoseconds was not in the range 0 to 999 999 999 or seconds was negative
warning: time_sleep_until(): Argument #1 ($timestamp) must be greater than or equal to the current time
bool(false)
6 TypeError: sleep(): Argument #1 ($seconds) must be of type int, string given
7 TypeError: usleep(): Argument #1 ($microseconds) must be of type int, array given
int(0)
NULL
bool(true)
int(0)
NULL
no waiter call
blocked
== fiber, no HOOK_SLEEP
0 ValueError: sleep(): Argument #1 ($seconds) must be greater than or equal to 0
1 ValueError: usleep(): Argument #1 ($microseconds) must be greater than or equal to 0
2 ValueError: time_nanosleep(): Argument #1 ($seconds) must be greater than or equal to 0
3 ValueError: time_nanosleep(): Argument #2 ($nanoseconds) must be greater than or equal to 0
4 ValueError: Nanoseconds was not in the range 0 to 999 999 999 or seconds was negative
warning: time_sleep_until(): Argument #1 ($timestamp) must be greater than or equal to the current time
bool(false)
6 TypeError: sleep(): Argument #1 ($seconds) must be of type int, string given
7 TypeError: usleep(): Argument #1 ($microseconds) must be of type int, array given
int(0)
NULL
bool(true)
int(0)
NULL
no waiter call
== fiber, hooked
0 ValueError: sleep(): Argument #1 ($seconds) must be greater than or equal to 0
1 ValueError: usleep(): Argument #1 ($microseconds) must be greater than or equal to 0
2 ValueError: time_nanosleep(): Argument #1 ($seconds) must be greater than or equal to 0
3 ValueError: time_nanosleep(): Argument #2 ($nanoseconds) must be greater than or equal to 0
4 ValueError: Nanoseconds was not in the range 0 to 999 999 999 or seconds was negative
warning: time_sleep_until(): Argument #1 ($timestamp) must be greater than or equal to the current time
bool(false)
6 TypeError: sleep(): Argument #1 ($seconds) must be of type int, string given
7 TypeError: usleep(): Argument #1 ($microseconds) must be of type int, array given
int(0)
NULL
bool(true)
int(0)
NULL
no waiter call
== disabled
0 ValueError: sleep(): Argument #1 ($seconds) must be greater than or equal to 0
1 ValueError: usleep(): Argument #1 ($microseconds) must be greater than or equal to 0
2 ValueError: time_nanosleep(): Argument #1 ($seconds) must be greater than or equal to 0
3 ValueError: time_nanosleep(): Argument #2 ($nanoseconds) must be greater than or equal to 0
4 ValueError: Nanoseconds was not in the range 0 to 999 999 999 or seconds was negative
warning: time_sleep_until(): Argument #1 ($timestamp) must be greater than or equal to the current time
bool(false)
6 TypeError: sleep(): Argument #1 ($seconds) must be of type int, string given
7 TypeError: usleep(): Argument #1 ($microseconds) must be of type int, array given
int(0)
NULL
bool(true)
int(0)
NULL
