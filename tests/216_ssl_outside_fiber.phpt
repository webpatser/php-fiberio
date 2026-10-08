--TEST--
ssl://: outside a fiber a hooked ssl:// or https:// stream never calls the waiter and behaves as stock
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

function session(string $addr, string $proto, array $ssl): array
{
    $ctx = stream_context_create(['ssl' => $ssl]);
    [$s, $warnings] = tls_capture(fn () => stream_socket_client("$proto://$addr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    $out = ['ok' => $s !== false, 'warnings' => $warnings];
    if ($s === false) {
        return $out;
    }
    $meta = stream_get_meta_data($s);
    $out['protocol'] = $meta['crypto']['protocol'] ?? null;
    $out['cipher'] = $meta['crypto']['cipher_name'] ?? null;

    fwrite($s, "PING p\n");
    $out['ping'] = fgets($s);

    stream_set_timeout($s, 0, 200000);
    fwrite($s, "SILENT\n");
    $out['timeout_read'] = fread($s, 10);
    $out['timed_out'] = stream_get_meta_data($s)['timed_out'];

    stream_set_timeout($s, 5);
    fwrite($s, "ECHO 300000\n");
    $data = random_bytes(300000);
    $out['echo'] = tls_write_all($s, $data) === 300000 && trim(fgets($s)) === md5($data);

    fwrite($s, "CLOSE\n");
    $out['eof_read'] = fread($s, 10);
    $out['feof'] = feof($s);
    fclose($s);

    [$body, $w] = tls_capture(fn () => file_get_contents("https://$addr/o", false, $ctx));
    $out['https'] = [$body, $w];

    return $out;
}

$scenarios = [
    'ssl, verified' => ['ssl', ['cafile' => $ca, 'peer_name' => 'fiberio.test']],
    'tlsv1.2, verified' => ['tlsv1.2', ['cafile' => $ca, 'peer_name' => 'fiberio.test']],
    'ssl, default verify_peer' => ['ssl', ['peer_name' => 'fiberio.test']],
];

$stock = $hook = [];
foreach ($scenarios as $name => [$proto, $ssl]) {
    $stock[$name] = session($server->addr, $proto, $ssl);
}

FiberIo\enable(TestLoop::waiter(...));
$s = stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT,
    stream_context_create(['ssl' => ['cafile' => $ca, 'peer_name' => 'fiberio.test']]));
echo stream_get_meta_data($s)['stream_type'], "\n";
fclose($s);
foreach ($scenarios as $name => [$proto, $ssl]) {
    $hook[$name] = session($server->addr, $proto, $ssl);
}
var_dump(TestLoop::$calls);
FiberIo\disable();
$server->stop();

foreach ($scenarios as $name => $_) {
    printf("%-26s %s\n", $name, $stock[$name] === $hook[$name] ? 'same' : 'DIFFERENT');
    if ($stock[$name] !== $hook[$name]) {
        var_export(['stock' => $stock[$name], 'hook' => $hook[$name]]);
        echo "\n";
    }
}
echo json_encode(array_map(fn ($o) => $o['ok'], $stock)), "\n";
?>
--EXPECT--
tcp_socket/fiberio
int(0)
ssl, verified              same
tlsv1.2, verified          same
ssl, default verify_peer   same
{"ssl, verified":true,"tlsv1.2, verified":true,"ssl, default verify_peer":false}
