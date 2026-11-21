--TEST--
sleep family: time_sleep_until() woken early repeatedly keeps parking instead of blocking the process
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
// A waiter that parks the fiber; the test decides how it is resumed.
$calls = 0;
FiberIo\enable(function ($stream, int $events, ?float $timeout) use (&$calls): bool {
    $calls++;
    return Fiber::suspend();
}, FiberIo\HOOK_ALL);

// Three early wakes (true) in a row: every one must park the fiber again,
// none may fall back to a blocking nanosleep for the rest of the interval.
$f = new Fiber(function (): void {
    var_dump(time_sleep_until(microtime(true) + 0.5));
});
$t = microtime(true);
$f->start();
for ($i = 0; $i < 3; $i++) {
    $f->resume(true);
}
$elapsed = microtime(true) - $t;
var_dump($calls === 4, $f->isSuspended(), $elapsed < 0.25 ? 'not blocked' : "blocked $elapsed");

// Once the time is reached, the timer fires (false) and the call returns true.
usleep(600000);
$f->resume(false);
var_dump($f->isTerminated());

// A broken waiter that returns true at once, every time: the call still ends
// at the requested time and does not call the waiter in a tight loop.
$calls = 0;
FiberIo\enable(function ($stream, int $events, ?float $timeout) use (&$calls): bool {
    $calls++;
    return true;
}, FiberIo\HOOK_ALL);
$f = new Fiber(function () use (&$calls): void {
    $t = microtime(true);
    $ret = time_sleep_until(microtime(true) + 0.1);
    $elapsed = microtime(true) - $t;
    var_dump($ret, $elapsed >= 0.095 ? 'full' : "short $elapsed", $calls <= 300 ? 'bounded' : "spun $calls");
});
$f->start();
var_dump($f->isTerminated());

// A wake that gains 1 ms or more resets the stall count. Calls 1 and 2 return
// true at once (two stalls), so call 3 is preceded by the 1 ms pause; call 3
// then busy-waits 3 ms before returning true, which resets the count, so
// call 4 runs without a pause. The pattern repeats every three calls. The
// gaps before calls 3, 6, ... are paused (nanosleep never returns early);
// before calls 4, 7, ... there is no pause, so most of them stay well under
// 1 ms even on a loaded machine. Without the reset every gap would be paused.
// The pause is owed only after two wakes that each gained less than 1 ms. On
// a very slow run (valgrind) the instant calls 1 and 2 can themselves take
// 1 ms or more, which counts as progress, and the loop is then already paced
// at 1 ms per wake without the pause. So a gap before call 3k must be paused
// unless the two wakes before it took 1 ms or more together; on a normal run
// they take microseconds and every one of these gaps must be paused.
$calls = 0;
$enter = $leave = [];
FiberIo\enable(function ($stream, int $events, ?float $timeout) use (&$calls, &$enter, &$leave): bool {
    $calls++;
    $enter[$calls] = hrtime(true);
    if ($calls % 3 === 0) {
        $until = hrtime(true) + 3_000_000;
        while (hrtime(true) < $until) {
        }
    }
    $leave[$calls] = hrtime(true);
    return true;
}, FiberIo\HOOK_ALL);
$f = new Fiber(function (): void {
    var_dump(time_sleep_until(microtime(true) + 0.2));
});
$f->start();
$paced = $unpaused = 0;
for ($k = 1; $k <= 5; $k++) {
    $p = 3 * $k;
    $u = 3 * $k + 1;
    if ($enter[$p] - $leave[$p - 1] >= 1_000_000 || $enter[$p] - $enter[$p - 2] >= 1_000_000) {
        $paced++;
    }
    if ($enter[$u] - $leave[$u - 1] < 900_000) {
        $unpaused++;
    }
}
var_dump($f->isTerminated(), $paced === 5, $unpaused >= 3 ? 'reset' : "not reset $unpaused");
FiberIo\disable();
?>
--EXPECT--
bool(true)
bool(true)
string(11) "not blocked"
bool(true)
bool(true)
bool(true)
string(4) "full"
string(7) "bounded"
bool(true)
bool(true)
bool(true)
bool(true)
string(5) "reset"
