--TEST--
A fiber destroyed while suspended in the waiter unwinds cleanly and the connection still closes
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

FiberIo\enable(TestLoop::waiter(...));
[$c, $s] = tcp_pair();

$fiber = new Fiber(function () use ($c): void {
    try {
        fread($c, 10);
        echo "after read: must not run\n";
    } finally {
        echo "fiber finally\n";
    }
});
$fiber->start();
var_dump($fiber->isSuspended(), count(TestLoop::$waits));

// TestLoop holds the fiber only weakly: this destroys it while suspended.
unset($fiber);
echo "destroyed\n";
var_dump(count(TestLoop::$waits));

// The connection survived the unwind and still works from the main context.
fwrite($s, "late");
var_dump(fread($c, 10));
var_dump(fclose($c));
stream_set_timeout($s, 1);
var_dump(fread($s, 10), feof($s));
fclose($s);

// Same, but destroyed at shutdown while still suspended.
[$c2, $s2] = tcp_pair();
$keep = new Fiber(function () use ($c2): void {
    fread($c2, 10);
});
$keep->start();
echo "end of script\n";
?>
--EXPECT--
bool(true)
int(1)
fiber finally
destroyed
int(0)
string(4) "late"
bool(true)
string(0) ""
bool(true)
end of script
