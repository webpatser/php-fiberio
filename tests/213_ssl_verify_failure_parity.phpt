--TEST--
ssl://: certificate verification failures give the same results, errno/errstr and warning texts as stock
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
$addr = $server->addr;

$scenarios = [
    'ssl, default verify_peer' => ['client', 'ssl', ['peer_name' => 'fiberio.test']],
    'tls, peer name mismatch' => ['client', 'tls', ['cafile' => $ca, 'peer_name' => 'wrong.test']],
    'ssl, address host mismatch' => ['client', 'ssl', ['cafile' => $ca]],
    'tlsv1.2, missing cafile' => ['client', 'tlsv1.2', ['cafile' => '/nonexistent/fiberio-ca.pem', 'peer_name' => 'fiberio.test']],
    'ssl, async connect' => ['async', 'ssl', ['peer_name' => 'fiberio.test']],
    'https, default verify_peer' => ['https', 'https', ['peer_name' => 'fiberio.test']],
    'https, peer name mismatch' => ['https', 'https', ['cafile' => $ca, 'peer_name' => 'wrong.test']],
];

function attempt(string $addr, string $kind, string $proto, array $ssl): array
{
    $ctx = stream_context_create(['ssl' => $ssl]);
    [$r, $warnings] = tls_capture(function () use ($addr, $kind, $proto, $ctx, &$errno, &$errstr) {
        if ($kind === 'https') {
            return file_get_contents("https://$addr/x", false, $ctx);
        }
        $flags = $kind === 'async' ? STREAM_CLIENT_ASYNC_CONNECT : STREAM_CLIENT_CONNECT;
        return stream_socket_client("$proto://$addr", $errno, $errstr, 5, $flags, $ctx);
    });
    if (is_resource($r)) {
        fclose($r);
        $r = 'resource';
    }

    return ['result' => $r, 'errno' => $errno, 'errstr' => $errstr, 'warnings' => $warnings];
}

$stock = $hook = $fiber = [];
foreach ($scenarios as $name => [$kind, $proto, $ssl]) {
    $stock[$name] = attempt($addr, $kind, $proto, $ssl);
}

FiberIo\enable(TestLoop::waiter(...));
foreach ($scenarios as $name => [$kind, $proto, $ssl]) {
    $hook[$name] = attempt($addr, $kind, $proto, $ssl);
    $fiber[$name] = tls_in_fiber(fn () => attempt($addr, $kind, $proto, $ssl));
}
var_dump(TestLoop::$calls > 0);
FiberIo\disable();
$server->stop();

foreach ($scenarios as $name => $_) {
    $ok = $stock[$name] === $hook[$name] && $stock[$name] === $fiber[$name];
    printf("%-28s %s\n", $name, $ok ? 'same' : 'DIFFERENT');
    if (!$ok) {
        var_export(['stock' => $stock[$name], 'hook' => $hook[$name], 'fiber' => $fiber[$name]]);
        echo "\n";
    }
}

// What stock says, so the comparison is known to cover the failures.
foreach (['ssl, default verify_peer', 'tls, peer name mismatch', 'https, peer name mismatch'] as $name) {
    echo "$name:\n";
    var_dump($stock[$name]['result']);
    foreach ($stock[$name]['warnings'] as $w) {
        echo "  $w\n";
    }
}
?>
--EXPECTF--
bool(true)
ssl, default verify_peer     same
tls, peer name mismatch      same
ssl, address host mismatch   same
tlsv1.2, missing cafile      same
ssl, async connect           same
https, default verify_peer   same
https, peer name mismatch    same
ssl, default verify_peer:
bool(false)
  stream_socket_client(): SSL operation failed with code 1. OpenSSL Error messages:
error:%s:certificate verify failed
  stream_socket_client(): Failed to enable crypto
  stream_socket_client(): Unable to connect to ssl://%s (Unknown error)
tls, peer name mismatch:
bool(false)
  stream_socket_client(): Peer certificate CN=`fiberio.test' did not match expected CN=`wrong.test'
  stream_socket_client(): Failed to enable crypto
  stream_socket_client(): Unable to connect to tls://%s (Unknown error)
https, peer name mismatch:
bool(false)
  file_get_contents(): Peer certificate CN=`fiberio.test' did not match expected CN=`wrong.test'
  file_get_contents(): Failed to enable crypto
  file_get_contents(%s): Failed to open stream: operation failed
