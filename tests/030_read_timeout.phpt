--TEST--
Read timeout through the waiter matches stock PHP (failed read, timed_out set)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

function timed_read($c): array
{
    stream_set_timeout($c, 0, 200000);
    $t = microtime(true);
    $r = fread($c, 10);
    $elapsed = microtime(true) - $t;

    return [$r, stream_get_meta_data($c)['timed_out'], $elapsed >= 0.15 && $elapsed < 1.0];
}

// Stock reference.
[$c, $s] = tcp_pair();
$stock = timed_read($c);
fclose($c);
fclose($s);

FiberIo\enable(TestLoop::waiter(...));

// Inside a fiber: the waiter gets the timeout and reports it expired.
[$c, $s] = tcp_pair();
$fiberResult = null;
TestLoop::run([new Fiber(function () use ($c, &$fiberResult): void {
    $fiberResult = timed_read($c);
})]);
var_dump($fiberResult === $stock);
var_dump(count(TestLoop::$timeouts), abs(end(TestLoop::$timeouts) - 0.2) < 0.05);

// The timed out stream stays usable.
fwrite($s, "late\n");
$after = null;
TestLoop::run([new Fiber(function () use ($c, &$after): void {
    stream_set_timeout($c, 2);
    $after = fgets($c);
})]);
var_dump($after);

// Outside a fiber the hooked transport times out in poll(), same result.
$calls = TestLoop::$calls;
var_dump(timed_read($c) === $stock, TestLoop::$calls === $calls);

fclose($c);
fclose($s);
FiberIo\disable();
var_dump($stock[1], $stock[2]);
?>
--EXPECT--
bool(true)
int(1)
bool(true)
string(5) "late
"
bool(true)
bool(true)
bool(true)
bool(true)
