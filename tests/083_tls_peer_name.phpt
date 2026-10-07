--TEST--
TLS: peer name verification (peer_name option, address host as default, fingerprints)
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
$fp = openssl_x509_fingerprint(file_get_contents($ca), 'sha256');

FiberIo\enable(TestLoop::waiter(...));

$cases = [
    'matching peer_name' => ['cafile' => $ca, 'peer_name' => 'fiberio.test'],
    'wildcard-free mismatch' => ['cafile' => $ca, 'peer_name' => 'wrong.test'],
    'default is the address host' => ['cafile' => $ca],
    'verify_peer_name off' => ['cafile' => $ca, 'verify_peer_name' => false],
    'fingerprint ok' => ['verify_peer' => false, 'verify_peer_name' => false, 'peer_fingerprint' => ['sha256' => $fp]],
    'fingerprint wrong' => ['verify_peer' => false, 'verify_peer_name' => false, 'peer_fingerprint' => ['sha256' => str_repeat('0', 64)]],
];

foreach ($cases as $label => $ssl) {
    $c = tls_in_fiber(fn () => tls_client($server->addr, $ssl));
    echo "$label: ";
    var_dump($c['crypto']);
    foreach ($c['warnings'] as $w) {
        echo "  $w\n";
    }
    if ($c['stream']) {
        fclose($c['stream']);
    }
}

FiberIo\disable();
$server->stop();
?>
--EXPECT--
matching peer_name: bool(true)
wildcard-free mismatch: bool(false)
  stream_socket_enable_crypto(): Peer certificate CN=`fiberio.test' did not match expected CN=`wrong.test'
default is the address host: bool(false)
  stream_socket_enable_crypto(): Peer certificate CN=`fiberio.test' did not match expected CN=`127.0.0.1'
verify_peer_name off: bool(true)
fingerprint ok: bool(true)
fingerprint wrong: bool(false)
  stream_socket_enable_crypto(): peer_fingerprint match failure
