--TEST--
TLS: results and warning texts with the hook on (blocking and in a fiber) equal stock ext/openssl with the hook off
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

$scenarios = [
    'verified' => [['cafile' => $ca, 'peer_name' => 'fiberio.test'], true],
    'verified, non-blocking handshake' => [['cafile' => $ca, 'peer_name' => 'fiberio.test'], false],
    'default verify_peer' => [['peer_name' => 'fiberio.test'], true],
    'peer name mismatch' => [['cafile' => $ca, 'peer_name' => 'wrong.test'], true],
    'address host mismatch' => [['cafile' => $ca], true],
    'allow_self_signed' => [['allow_self_signed' => true, 'peer_name' => 'fiberio.test'], true],
    'verify_depth 0' => [['cafile' => $ca, 'peer_name' => 'fiberio.test', 'verify_depth' => 0], true],
    'fingerprint' => [['verify_peer' => false, 'verify_peer_name' => false, 'peer_fingerprint' => ['sha256' => $fp]], true],
    'fingerprint mismatch' => [['verify_peer' => false, 'verify_peer_name' => false, 'peer_fingerprint' => str_repeat('a', 40)], true],
    'missing cafile' => [['cafile' => '/nonexistent/fiberio-ca.pem', 'peer_name' => 'fiberio.test'], true],
    'capture_peer_cert' => [['cafile' => $ca, 'peer_name' => 'fiberio.test', 'capture_peer_cert' => true, 'capture_peer_cert_chain' => true], true],
    'TLS 1.2 only' => [['cafile' => $ca, 'peer_name' => 'fiberio.test', 'max_proto_version' => STREAM_CRYPTO_PROTO_TLSv1_2], true],
];

function observe(string $addr, array $ssl, bool $blocking): array
{
    $c = tls_client($addr, $ssl, $blocking);
    $out = ['crypto' => $c['crypto'], 'warnings' => $c['warnings']];
    $s = $c['stream'];
    if ($s === false || $c['crypto'] !== true) {
        if ($s) {
            fclose($s);
        }
        return $out;
    }

    $meta = stream_get_meta_data($s);
    $out['protocol'] = $meta['crypto']['protocol'] ?? null;
    $out['cipher'] = $meta['crypto']['cipher_name'] ?? null;

    $opts = stream_context_get_options($s)['ssl'] ?? [];
    if (isset($opts['peer_certificate'])) {
        $out['peer_certificate'] = openssl_x509_parse($opts['peer_certificate'])['subject']['CN'] ?? null;
    }
    if (isset($opts['peer_certificate_chain'])) {
        $out['peer_certificate_chain'] = count($opts['peer_certificate_chain']);
    }

    fwrite($s, "PING p\n");
    $out['ping'] = fgets($s);

    stream_set_timeout($s, 0, 200000);
    fwrite($s, "SILENT\n");
    $out['timeout_read'] = fread($s, 10);
    $out['timed_out'] = stream_get_meta_data($s)['timed_out'];

    stream_set_timeout($s, 5);
    fwrite($s, "SEND 100000\n");
    $out['send'] = md5(tls_read_exact($s, 100000)) === md5(tls_payload(100000));

    fwrite($s, "CLOSE\n");
    $out['eof_read'] = fread($s, 10);
    $out['feof'] = feof($s);
    fclose($s);

    return $out;
}

$stock = $hookBlocking = $hookFiber = [];

foreach ($scenarios as $name => [$ssl, $blocking]) {
    $stock[$name] = observe($server->addr, $ssl, $blocking);
}

FiberIo\enable(TestLoop::waiter(...));
foreach ($scenarios as $name => [$ssl, $blocking]) {
    $hookBlocking[$name] = observe($server->addr, $ssl, $blocking);
    $hookFiber[$name] = tls_in_fiber(fn () => observe($server->addr, $ssl, $blocking));
}
FiberIo\disable();
$server->stop();

foreach ($scenarios as $name => $_) {
    $ok = $stock[$name] === $hookBlocking[$name] && $stock[$name] === $hookFiber[$name];
    printf("%-34s %s\n", $name, $ok ? 'same' : 'DIFFERENT');
    if (!$ok) {
        var_export(['stock' => $stock[$name], 'hook' => $hookBlocking[$name], 'fiber' => $hookFiber[$name]]);
        echo "\n";
    }
}

// Sanity: the scenarios really cover success and each failure kind.
echo json_encode(array_map(fn ($o) => $o['crypto'], $stock)), "\n";
var_dump(TestLoop::$calls > 0);
?>
--EXPECT--
verified                           same
verified, non-blocking handshake   same
default verify_peer                same
peer name mismatch                 same
address host mismatch              same
allow_self_signed                  same
verify_depth 0                     same
fingerprint                        same
fingerprint mismatch               same
missing cafile                     same
capture_peer_cert                  same
TLS 1.2 only                       same
{"verified":true,"verified, non-blocking handshake":true,"default verify_peer":false,"peer name mismatch":false,"address host mismatch":false,"allow_self_signed":true,"verify_depth 0":true,"fingerprint":true,"fingerprint mismatch":false,"missing cafile":false,"capture_peer_cert":true,"TLS 1.2 only":true}
bool(true)
