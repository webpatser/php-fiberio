--TEST--
TLS: while a fiber is parked on a TLS stream, other reads, writes, crypto calls and fclose() are refused
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';

$server = new TlsServer();
[, $ca] = tls_make_cert();

FiberIo\enable(TestLoop::waiter(...));

$c = tls_in_fiber(fn () => tls_client($server->addr, ['cafile' => $ca, 'peer_name' => 'fiberio.test']));
var_dump($c['crypto']);
$s = $c['stream'];

$try = function (Closure $fn): string {
    try {
        return var_export($fn(), true);
    } catch (Error $e) {
        return $e->getMessage();
    }
};

$reply = null;
$a = new Fiber(function () use ($s, &$reply): void {
    fwrite($s, "PING a\n");
    $reply = trim(fgets($s));
});
$a->start();
var_dump($a->isSuspended());
echo "write: ", $try(fn () => fwrite($s, "PING b\n")), "\n";
echo "read: ", $try(fn () => fread($s, 10)), "\n";
echo "crypto off: ", $try(fn () => stream_socket_enable_crypto($s, false)), "\n";
echo "fclose: ", $try(fn () => @fclose($s)), "\n";

TestLoop::run([$a], 5.0);
var_dump($reply, fclose($s));

FiberIo\disable();
$server->stop();
?>
--EXPECT--
bool(true)
bool(true)
write: stream is in use by another fiber
read: stream is in use by another fiber
crypto off: stream is in use by another fiber
fclose: false
string(6) "pong:a"
bool(true)
