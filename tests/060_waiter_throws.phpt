--TEST--
A throwing waiter fails the stream operation, the exception reaches the caller, nothing crashes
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
});

[$c, $s] = tcp_pair();

$fiber = new Fiber(function () use ($c, &$throw): void {
    try {
        fread($c, 10);
        echo "no exception\n";
    } catch (RuntimeException $e) {
        echo 'caught: ', $e->getMessage(), "\n";
    }
    $meta = stream_get_meta_data($c);
    var_dump($meta['eof'], $meta['timed_out']);

    // The stream is not poisoned: the next read waits normally.
    $throw = false;
    stream_set_timeout($c, 2);
    var_dump(fgets($c));

    // Uncaught: the exception leaves the fiber like any other.
    $throw = true;
    fgets($c);
});

$sent = false;
try {
    TestLoop::run([$fiber], 3.0, function () use ($s, &$sent): void {
        if (!$sent && TestLoop::$waits) {
            fwrite($s, "data\n");
            $sent = true;
        }
    });
} catch (RuntimeException $e) {
    echo 'propagated: ', $e->getMessage(), "\n";
}

// A failed connect: the waiter throws while the connect is pending. Connecting
// to a non-routable address keeps it in progress.
$throw = true;
$result = null;
$f = new Fiber(function () use (&$result): void {
    try {
        $r = @stream_socket_client('tcp://10.255.255.1:9', $errno, $errstr, 2);
        $result = ['no exception', $r, $errno, $errstr];
    } catch (RuntimeException $e) {
        $result = ['caught', $e->getMessage()];
    }
});
$f->start();
var_dump($f->isTerminated(), $result[0]);

fclose($c);
fclose($s);
FiberIo\disable();
echo "done\n";
?>
--EXPECTF--
caught: waiter failed
bool(false)
bool(false)
string(5) "data
"
propagated: waiter failed
bool(true)
string(%d) "%s"
done
