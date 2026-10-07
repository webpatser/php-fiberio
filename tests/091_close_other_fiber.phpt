--TEST--
fclose() of a stream another fiber is parked on is refused; the parked fiber still gets its data and the stream closes afterwards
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

$a = new Fiber(function () use ($cli) { var_dump(fread($cli, 100)); });
$a->start();
var_dump(fclose($cli));
fwrite($peer, "hello");
usleep(50000);
$a->resume(true);
var_dump(fclose($cli));

// A stream the fiber is no longer parked on closes normally, and the flag
// is not left behind on a stream that never had it.
$cli2 = stream_socket_client("tcp://$addr");
$peer2 = stream_socket_accept($srv);
$b = new Fiber(function () use ($cli2) { return fgets($cli2); });
$b->start();
fwrite($peer2, "x\n");
usleep(50000);
$b->resume(true);
var_dump($b->getReturn(), fclose($cli2));
echo "done\n";
FiberIo\disable();
?>
--EXPECTF--
Warning: fclose(): %s provided stream, as it must not be manually closed in %s on line %d
bool(false)
string(5) "hello"
bool(true)
string(2) "x
"
bool(true)
done
