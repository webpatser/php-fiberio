--TEST--
ssl://: SNI comes from peer_name or the address host, SNI_enabled=false turns it off, as stock
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';

// The server presents CN=sni.test only to clients sending SNI "sni.test",
// CN=fiberio.test otherwise.
$server = new TlsServer(sni: true);
[, $ca] = tls_make_cert();
[, $sniCa] = tls_make_cert('sni.test');
$port = (int) substr(strrchr($server->addr, ':'), 1);

$scenarios = [
    'peer_name sni.test' => ["ssl://127.0.0.1:$port", ['cafile' => $sniCa, 'peer_name' => 'sni.test', 'capture_peer_cert' => true]],
    'peer_name fiberio.test' => ["ssl://127.0.0.1:$port", ['cafile' => $ca, 'peer_name' => 'fiberio.test', 'capture_peer_cert' => true]],
    // Without SNI the server presents CN=fiberio.test, which sni.test's CA rejects.
    'SNI off, peer_name sni.test' => ["ssl://127.0.0.1:$port", ['cafile' => $sniCa, 'peer_name' => 'sni.test', 'SNI_enabled' => false]],
    'host from address' => ["tls://localhost:$port", ['cafile' => $ca, 'capture_peer_cert' => true]],
    'host from address, verify name off' => ["tls://localhost:$port", ['cafile' => $ca, 'verify_peer_name' => false, 'capture_peer_cert' => true]],
];

function connect_cn(string $url, array $ssl): array
{
    $ctx = stream_context_create(['ssl' => $ssl]);
    [$s, $warnings] = tls_capture(fn () => stream_socket_client($url, $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    $out = ['ok' => $s !== false, 'warnings' => $warnings];
    if ($s !== false) {
        $cert = stream_context_get_options($s)['ssl']['peer_certificate'] ?? null;
        $out['cn'] = $cert ? openssl_x509_parse($cert)['subject']['CN'] : null;
        fclose($s);
    }

    return $out;
}

$stock = $fiber = [];
foreach ($scenarios as $name => [$url, $ssl]) {
    $stock[$name] = connect_cn($url, $ssl);
}

FiberIo\enable(TestLoop::waiter(...));
foreach ($scenarios as $name => [$url, $ssl]) {
    $fiber[$name] = tls_in_fiber(fn () => connect_cn($url, $ssl));
}
var_dump(TestLoop::$calls > 0);
FiberIo\disable();
$server->stop();

foreach ($scenarios as $name => $_) {
    $f = $fiber[$name];
    printf("%-36s %s %s %s\n", $name, $f['ok'] ? 'ok' : 'failed', $f['cn'] ?? '-', $f === $stock[$name] ? 'same' : 'DIFFERENT');
    foreach ($f['warnings'] as $w) {
        echo "  $w\n";
    }
    if ($f !== $stock[$name]) {
        var_export(['stock' => $stock[$name], 'fiber' => $f]);
        echo "\n";
    }
}
?>
--EXPECTF--
bool(true)
peer_name sni.test                   ok sni.test same
peer_name fiberio.test               ok fiberio.test same
SNI off, peer_name sni.test          failed - same
  stream_socket_client(): SSL operation failed with code 1. OpenSSL Error messages:
error:%s:certificate verify failed
  stream_socket_client(): Failed to enable crypto
  stream_socket_client(): Unable to connect to ssl://127.0.0.1:%d (Unknown error)
host from address                    failed - same
  stream_socket_client(): Peer certificate CN=`fiberio.test' did not match expected CN=`localhost'
  stream_socket_client(): Failed to enable crypto
  stream_socket_client(): Unable to connect to tls://localhost:%d (Unknown error)
host from address, verify name off   ok fiberio.test same
