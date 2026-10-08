--TEST--
sleep family: return values when the timer elapses and when the waiter wakes early
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

$wake = false;
FiberIo\enable(function ($stream, int $events, ?float $timeout) use (&$wake): bool {
    if ($wake) {
        return true; // woken early, immediately
    }
    return TestLoop::waiter($stream, $events, $timeout);
}, FiberIo\HOOK_ALL);

$out = [];
$f = new Fiber(function () use (&$out, &$wake): void {
    // Timer elapsed.
    $out['usleep'] = usleep(20000);
    $out['nanosleep'] = time_nanosleep(0, 20000000);
    $out['until'] = time_sleep_until(microtime(true) + 0.02);

    // Woken early: stock EINTR values.
    $wake = true;
    $out['sleep woken'] = sleep(5);
    $out['nanosleep woken'] = time_nanosleep(2, 500000000);
    $out['usleep woken'] = usleep(5000000);
    $out['until woken'] = time_sleep_until(microtime(true) + 0.05);
    $wake = false;
});
TestLoop::run([$f], 5.0);
var_dump($out['usleep'], $out['nanosleep'], $out['until']);
var_dump($out["sleep woken"] === 5 || $out["sleep woken"] === 4);
$a = $out['nanosleep woken'];
var_dump(is_array($a), array_keys($a), $a['seconds'] === 2 || $a['seconds'] === 1);
var_dump($out['usleep woken']);
var_dump($out['until woken']);

// sleep(0) and usleep(0) take the stock path.
$f = new Fiber(function (): void {
    var_dump(sleep(0), usleep(0));
});
TestLoop::run([$f], 2.0);
FiberIo\disable();
?>
--EXPECT--
NULL
bool(true)
bool(true)
bool(true)
bool(true)
array(2) {
  [0]=>
  string(7) "seconds"
  [1]=>
  string(11) "nanoseconds"
}
bool(true)
NULL
bool(true)
int(0)
NULL
