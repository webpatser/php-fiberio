--TEST--
Revolt: the event loop fiber idles on timers with the sleep hook on, through a waiter that never suspends there
--EXTENSIONS--
fiberio
--SKIPIF--
<?php
if (PHP_ZTS) die('skip NTS only');
$autoload = getenv('FIBERIO_REVOLT_AUTOLOAD');
if (!$autoload || !is_file($autoload)) die('skip set FIBERIO_REVOLT_AUTOLOAD to a composer autoload.php with revolt/event-loop');
require $autoload;
if (!class_exists(Revolt\EventLoop::class)) die('skip revolt/event-loop not available');
?>
--FILE--
<?php
require getenv('FIBERIO_REVOLT_AUTOLOAD');

use Revolt\EventLoop;
use Revolt\EventLoop\Internal\AbstractDriver;

/*
 * Minimal Revolt waiter, mirroring the loop fiber detection of the reference
 * implementation (Fledge\Fiber\Database\Native\RevoltWaiter in fledge-fiber).
 * It counts calls from the loop fiber, which it answers without suspending.
 */
final class LoopAwareWaiter
{
    public int $loopTimerCalls = 0;
    public int $fiberTimerCalls = 0;
    public bool $forceEarly = false;

    public function __invoke($stream, int $events, ?float $timeout): bool
    {
        $inLoop = self::inLoopFiber();

        if ($stream === null && $events === 0) {
            if ($inLoop) {
                $this->loopTimerCalls++;
                // Never suspend here. "Elapsed" before the deadline makes
                // fiberio retry once and then sleep the rest blocking; "woken
                // early" (true) would end usleep() at once and spin the loop.
                return false;
            }
            $this->fiberTimerCalls++;
            if ($this->forceEarly) {
                return true;
            }
        } elseif ($inLoop) {
            $read = ($events & FiberIo\READABLE) ? [$stream] : null;
            $write = ($events & FiberIo\WRITABLE) ? [$stream] : null;
            $except = null;
            $s = $timeout === null ? null : (int) $timeout;
            $us = $timeout === null ? null : (int) (($timeout - $s) * 1_000_000);
            return (int) @stream_select($read, $write, $except, $s, $us) > 0;
        }

        $suspension = EventLoop::getSuspension();
        $done = false;
        $ids = [];
        $resume = static function (bool $value) use ($suspension, &$done): void {
            if (!$done) {
                $done = true;
                $suspension->resume($value);
            }
        };

        try {
            if ($events & FiberIo\READABLE) {
                $ids[] = EventLoop::onReadable($stream, fn () => $resume(true));
            }
            if ($events & FiberIo\WRITABLE) {
                $ids[] = EventLoop::onWritable($stream, fn () => $resume(true));
            }
            if ($timeout !== null) {
                $ids[] = EventLoop::delay(max(0.0, $timeout), fn () => $resume(false));
            }

            return $suspension->suspend();
        } finally {
            foreach ($ids as $id) {
                EventLoop::cancel($id);
            }
        }
    }

    private static function inLoopFiber(): bool
    {
        $current = Fiber::getCurrent();
        $driver = EventLoop::getDriver();

        if ($current === null || !$driver instanceof AbstractDriver) {
            return false;
        }

        $loopFiber = Closure::bind(
            static fn (AbstractDriver $driver): ?Fiber => $driver->fiber ?? null,
            null,
            AbstractDriver::class,
        );

        return $loopFiber($driver) === $current;
    }
}

$waiter = new LoopAwareWaiter();
FiberIo\enable($waiter, FiberIo\HOOK_ALL);

// 1. A fiber sleeping through the hook while the loop itself idles on
// usleep() until the next timer: fiberio calls the waiter from the loop
// fiber, which answers without suspending, and fiberio sleeps the rest
// blocking after one retry.
$start = microtime(true);
$order = [];

EventLoop::queue(function () use (&$order) {
    usleep(100000);
    $order[] = 'usleep';
});
EventLoop::delay(0.1, function () use (&$order) {
    $order[] = 'delay';
});

EventLoop::run();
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
EventLoop::queue(function () use (&$result) {
    $t = microtime(true);
    $ok = time_sleep_until($t + 0.15);
    $result = [$ok, microtime(true) - $t];
});
EventLoop::run();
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
