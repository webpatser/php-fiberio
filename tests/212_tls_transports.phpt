--TEST--
ssl://: tls://, tlsv1.2://, tlsv1.3:// and ssl.crypto_method pick the protocol as stock does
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
$base = ['cafile' => $ca, 'peer_name' => 'fiberio.test'];

$cases = [
    'ssl' => ['ssl', $base],
    'tls' => ['tls', $base],
    'tlsv1.2' => ['tlsv1.2', $base],
    'tlsv1.3' => ['tlsv1.3', $base],
    'tls, crypto_method 1.2' => ['tls', $base + ['crypto_method' => STREAM_CRYPTO_METHOD_TLSv1_2_CLIENT]],
    'ssl, crypto_method 1.3' => ['ssl', $base + ['crypto_method' => STREAM_CRYPTO_METHOD_TLSv1_3_CLIENT]],
];

function probe(string $addr, string $proto, array $ssl): array
{
    [$s, $warnings] = tls_capture(fn () => stream_socket_client("$proto://$addr", $errno, $errstr, 5,
        STREAM_CLIENT_CONNECT, stream_context_create(['ssl' => $ssl])));
    if ($s === false) {
        return ['ok' => false, 'warnings' => $warnings, 'errstr' => $errstr];
    }
    $meta = stream_get_meta_data($s);
    fwrite($s, "PING x\n");
    $out = ['ok' => true, 'warnings' => $warnings, 'protocol' => $meta['crypto']['protocol'] ?? null, 'reply' => trim(fgets($s))];
    fclose($s);

    return $out;
}

$stock = [];
foreach ($cases as $name => [$proto, $ssl]) {
    $stock[$name] = probe($server->addr, $proto, $ssl);
}

FiberIo\enable(TestLoop::waiter(...));
foreach ($cases as $name => [$proto, $ssl]) {
    $calls = TestLoop::$calls;
    $fiber = tls_in_fiber(function () use ($server, $proto, $ssl): array {
        $s = stream_socket_client("$proto://{$server->addr}", $errno, $errstr, 5,
            STREAM_CLIENT_CONNECT, stream_context_create(['ssl' => $ssl]));
        $type = stream_get_meta_data($s)['stream_type'];
        fclose($s);

        return [probe($server->addr, $proto, $ssl), $type];
    });
    printf("%-24s %-8s %s %s %s\n", $name, $fiber[0]['protocol'] ?? '-', $fiber[1],
        $fiber[0] === $stock[$name] ? 'same' : 'DIFFERENT', TestLoop::$calls > $calls ? 'waited' : 'blocked');
    if ($fiber[0] !== $stock[$name]) {
        var_export(['stock' => $stock[$name], 'fiber' => $fiber[0]]);
        echo "\n";
    }
}
FiberIo\disable();
$server->stop();
?>
--EXPECT--
ssl                      TLSv1.3  tcp_socket/fiberio same waited
tls                      TLSv1.3  tcp_socket/fiberio same waited
tlsv1.2                  TLSv1.2  tcp_socket/fiberio same waited
tlsv1.3                  TLSv1.3  tcp_socket/fiberio same waited
tls, crypto_method 1.2   TLSv1.2  tcp_socket/fiberio same waited
ssl, crypto_method 1.3   TLSv1.3  tcp_socket/fiberio same waited
