--TEST--
A second fiber reading (or writing) a stream another fiber is parked on gets an Error instead of corrupting the read buffer
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
$srv = stream_socket_server('tcp://127.0.0.1:0', $e, $es);
$addr = stream_socket_get_name($srv, false);
FiberIo\enable(fn ($s, $ev, $t) => Fiber::suspend('wait'));
$cli = stream_socket_client("tcp://$addr");
$peer = stream_socket_accept($srv);

$try = function (Closure $fn): string {
    try {
        return var_export($fn(), true);
    } catch (Error $e) {
        return get_class($e) . ': ' . $e->getMessage();
    }
};

// Two readers.
$a = new Fiber(function () use ($cli) { return strlen(fread($cli, 8192)); });
$b = new Fiber(function () use ($cli, $try) { return $try(fn () => fread($cli, 8192)); });
$a->start();
$b->start();
echo "B: ", $b->getReturn(), "\n";
echo "main: ", $try(fn () => fread($cli, 10)), "\n";
fwrite($peer, str_repeat('x', 8192));
usleep(50000);
$a->resume(true);
echo "A: ", $a->getReturn(), "\n";

// A reader and a writer on a plain socket do not collide.
$a = new Fiber(function () use ($cli) { return fread($cli, 100); });
$a->start();
echo "write while reader parked: ", fwrite($cli, "ping\n"), "\n";
echo "peer got: ", fgets($peer);
fwrite($peer, "pong\n");
usleep(50000);
$a->resume(true);
echo "A: ", $a->getReturn();

// Two writers: fill the socket buffers so the first one parks.
$big = str_repeat('y', 16 * 1024 * 1024);
$w = new Fiber(function () use ($cli, $big) { return fwrite($cli, $big); });
$w->start();
var_dump($w->isSuspended());
echo "second writer: ", $try(fn () => fwrite($cli, "z")), "\n";
stream_set_blocking($peer, false);
$got = 0;
while (!$w->isTerminated()) {
    while (($chunk = fread($peer, 1 << 20)) !== '' && $chunk !== false) {
        $got += strlen($chunk);
    }
    $w->resume(true);
}
echo "writer returned: ", $w->getReturn() > 0 ? 'bytes' : 'nothing', "\n";
echo "done\n";
FiberIo\disable();
?>
--EXPECT--
B: Error: stream is in use by another fiber
main: Error: stream is in use by another fiber
A: 8192
write while reader parked: 5
peer got: ping
A: pong
bool(true)
second writer: Error: stream is in use by another fiber
writer returned: bytes
done
