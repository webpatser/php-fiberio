--TEST--
RevoltWaiter: the event loop fiber idles on timers with the sleep hook on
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
require __DIR__ . '/../src/RevoltWaiter.php';

use Revolt\EventLoop;

FiberIo\enable(new FiberIo\RevoltWaiter(), FiberIo\HOOK_ALL);

$start = microtime(true);
$order = [];

// A fiber sleeping through the hook while the loop itself idles on usleep().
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
FiberIo\disable();
?>
--EXPECT--
delay,usleep
bool(true)
