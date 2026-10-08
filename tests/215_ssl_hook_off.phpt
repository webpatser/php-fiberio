--TEST--
ssl://: without FiberIo\HOOK_SSL the crypto transports stay stock; enable() again switches them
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
$ctx = stream_context_create(['ssl' => ['cafile' => $ca, 'peer_name' => 'fiberio.test']]);
$transports = stream_get_transports();

$use = function (string $proto) use ($server, $ctx): string {
    $types = [];
    foreach (['tcp', $proto] as $p) {
        // Only the crypto transports count for the waits below.
        $calls = TestLoop::$calls;
        $s = stream_socket_client("$p://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
        $types[] = stream_get_meta_data($s)['stream_type'];
        fclose($s);
    }
    $https = file_get_contents("https://{$server->addr}/x", false, $ctx) !== false;

    return implode(' ', $types) . ' https=' . ($https ? 'ok' : 'failed') . ' ' . (TestLoop::$calls > $calls ? 'waited' : 'no waits');
};

$ssl = $use('ssl');
echo "stock: $ssl\n";

FiberIo\enable(TestLoop::waiter(...), FiberIo\HOOK_ALL & ~FiberIo\HOOK_SSL);
// tcp:// is always hooked; ssl:// and https:// block in the stock transport.
foreach (['ssl', 'tls', 'tlsv1.2'] as $p) {
    echo "no HOOK_SSL, fiber, $p: ", tls_in_fiber(fn () => $use($p)), "\n";
}

FiberIo\enable(TestLoop::waiter(...));
echo "HOOK_ALL, fiber, ssl: ", tls_in_fiber(fn () => $use('ssl')), "\n";

FiberIo\enable(TestLoop::waiter(...), FiberIo\HOOK_SLEEP);
echo "HOOK_SLEEP only, fiber, ssl: ", tls_in_fiber(fn () => $use('ssl')), "\n";

FiberIo\disable();
echo "disabled: ", $use('ssl'), "\n";
var_dump(stream_get_transports() === $transports);
$server->stop();
?>
--EXPECT--
stock: tcp_socket/ssl tcp_socket/ssl https=ok no waits
no HOOK_SSL, fiber, ssl: tcp_socket/fiberio tcp_socket/ssl https=ok no waits
no HOOK_SSL, fiber, tls: tcp_socket/fiberio tcp_socket/ssl https=ok no waits
no HOOK_SSL, fiber, tlsv1.2: tcp_socket/fiberio tcp_socket/ssl https=ok no waits
HOOK_ALL, fiber, ssl: tcp_socket/fiberio tcp_socket/fiberio https=ok waited
HOOK_SLEEP only, fiber, ssl: tcp_socket/fiberio tcp_socket/ssl https=ok no waits
disabled: tcp_socket/ssl tcp_socket/ssl https=ok no waits
bool(true)
