--TEST--
Loop: the event loop fiber idles on timers with the sleep hook on, through a waiter that never suspends there
--EXTENSIONS--
fiberio
--SKIPIF--
<?php
if (PHP_ZTS) die('skip NTS only');
$autoload = getenv('FIBERIO_LOOP_AUTOLOAD');
if (!$autoload || !is_file($autoload)) die('skip set FIBERIO_LOOP_AUTOLOAD to a composer autoload.php with webpatser/fledge-loop');
require $autoload;
if (!class_exists(Fledge\Loop::class)) die('skip fledge-loop not available');
?>
--FILE--
<?php
require getenv('FIBERIO_LOOP_AUTOLOAD');

use Fledge\Loop;
use Fledge\Loop\FiberIoWaiter;

/*
 * Counting wrapper around the shipped waiter, Fledge\Loop\FiberIoWaiter from
 * fledge-loop. It classifies each call with the public Loop::inLoopFiber()
 * and delegates, so the extension is tested against the waiter that ships.
 * From the loop fiber the real waiter never suspends; the wrapper only counts.
 */
final class CountingWaiter
{
    public int $loopTimerCalls = 0;
    public int $fiberTimerCalls = 0;
    public bool $forceEarly = false;
    private FiberIoWaiter $inner;

    public function __construct()
    {
        $this->inner = new FiberIoWaiter();
    }

    public function __invoke($stream, int $events, ?float $timeout): bool
    {
        if ($stream === null && $events === 0) {
            if (Loop::inLoopFiber()) {
                $this->loopTimerCalls++;
            } else {
                $this->fiberTimerCalls++;
                if ($this->forceEarly) {
                    // "Woken early": time_sleep_until() keeps sleeping.
                    return true;
                }
            }
        }

        return ($this->inner)($stream, $events, $timeout);
    }
}

$waiter = new CountingWaiter();
FiberIo\enable($waiter, FiberIo\HOOK_ALL);

// 1. A fiber sleeping through the hook while the loop itself idles on
// usleep() until the next timer: fiberio calls the waiter from the loop
// fiber, which answers without suspending, and fiberio sleeps the rest
// blocking after one retry.
$start = microtime(true);
$order = [];

Loop::queue(function () use (&$order) {
    usleep(100000);
    $order[] = 'usleep';
});
Loop::delay(0.1, function () use (&$order) {
    $order[] = 'delay';
});

Loop::run();
$elapsed = microtime(true) - $start;

sort($order);
echo implode(',', $order), "\n";
var_dump($elapsed >= 0.09 && $elapsed < 0.5);
// A handful of calls is fine; a spin would be tens of thousands.
var_dump($waiter->loopTimerCalls > 0 && $waiter->loopTimerCalls <= 4);
var_dump($waiter->fiberTimerCalls > 0);

// 2. A timer wait answered with true by time_sleep_until() (which keeps
// sleeping on a wake) calls the waiter again on every wake. Wakes that gain
// less than 1 ms cost a blocking pause of at most 1 ms each, so the call
// still ends at the requested time without spinning on the waiter.
$waiter->forceEarly = true;
$waiter->fiberTimerCalls = 0;
$result = null;
Loop::queue(function () use (&$result) {
    $t = microtime(true);
    $ok = time_sleep_until($t + 0.15);
    $result = [$ok, microtime(true) - $t];
});
Loop::run();
var_dump($result[0]);
var_dump($result[1] >= 0.14 && $result[1] < 0.5);
var_dump($waiter->fiberTimerCalls >= 2 && $waiter->fiberTimerCalls <= 300);

FiberIo\disable();
?>
--EXPECT--
delay,usleep
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
