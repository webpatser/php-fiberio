--TEST--
TLS: verify_peer is on by default, so a self-signed server certificate fails, inside and outside a fiber
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';

$server = new TlsServer();

FiberIo\enable(TestLoop::waiter(...));

$show = function (string $label, array $c): void {
    echo "$label: ";
    var_dump($c['crypto']);
    foreach ($c['warnings'] as $w) {
        echo "  $w\n";
    }
    if ($c['stream']) {
        fclose($c['stream']);
    }
};

// No cafile: the system CA store is used and does not know this certificate.
$show('fiber, defaults', tls_in_fiber(fn () => tls_client($server->addr, ['peer_name' => 'fiberio.test'])));
$show('blocking, defaults', tls_client($server->addr, ['peer_name' => 'fiberio.test']));

// verify_peer_name alone does not disable chain verification.
$show('fiber, verify_peer_name off', tls_in_fiber(fn () => tls_client($server->addr, ['verify_peer_name' => false])));

// allow_self_signed accepts it, verify_peer=false skips verification.
$show('fiber, allow_self_signed', tls_in_fiber(fn () => tls_client($server->addr, ['allow_self_signed' => true, 'peer_name' => 'fiberio.test'])));
$show('fiber, verify off', tls_in_fiber(fn () => tls_client($server->addr, ['verify_peer' => false, 'verify_peer_name' => false])));

var_dump(TestLoop::$calls > 0);

FiberIo\disable();
$server->stop();
?>
--EXPECTF--
fiber, defaults: bool(false)
  stream_socket_enable_crypto(): SSL operation failed with code 1. OpenSSL Error messages:
error:%s:certificate verify failed
blocking, defaults: bool(false)
  stream_socket_enable_crypto(): SSL operation failed with code 1. OpenSSL Error messages:
error:%s:certificate verify failed
fiber, verify_peer_name off: bool(false)
  stream_socket_enable_crypto(): SSL operation failed with code 1. OpenSSL Error messages:
error:%s:certificate verify failed
fiber, allow_self_signed: bool(true)
fiber, verify off: bool(true)
bool(true)
