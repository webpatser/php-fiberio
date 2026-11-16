--TEST--
TLS: feof() on a healthy idle TLS 1.3 connection with a partial session ticket record pending returns false quickly, blocking and in a fiber
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--INI--
default_socket_timeout=3
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';
require __DIR__ . '/inc/tls_split_proxy.inc';

$server = new TlsServer();
$proxy = new TlsSplitProxy($server->addr);
[, $ca] = tls_make_cert();
$ssl = ['cafile' => $ca, 'peer_name' => 'fiberio.test', 'min_proto_version' => STREAM_CRYPTO_PROTO_TLSv1_3];

function observe(string $addr, array $ssl): array
{
    $c = tls_client($addr, $ssl, true);
    $s = $c['stream'];
    if ($s === false || $c['crypto'] !== true) {
        return ['crypto' => $c['crypto'], 'warnings' => $c['warnings']];
    }

    // Let the proxy deliver all but the last byte of the session ticket record.
    usleep(100000);

    $out = ['protocol' => stream_get_meta_data($s)['crypto']['protocol'] ?? null];
    $t = microtime(true);
    $out['idle_feof'] = feof($s);
    $out['idle_fast'] = microtime(true) - $t < 1.0;

    fwrite($s, "PING p\n");
    $out['ping'] = fgets($s);

    fwrite($s, "CLOSE\n");
    $out['eof_read'] = fread($s, 10);
    $out['closed_feof'] = feof($s);
    fclose($s);

    return $out;
}

FiberIo\enable(TestLoop::waiter(...));
var_export(observe($proxy->addr, $ssl));
echo "\n";
var_export(tls_in_fiber(fn () => observe($proxy->addr, $ssl)));
echo "\n";
FiberIo\disable();
$proxy->stop();
$server->stop();
?>
--EXPECT--
array (
  'protocol' => 'TLSv1.3',
  'idle_feof' => false,
  'idle_fast' => true,
  'ping' => 'pong:p
',
  'eof_read' => '',
  'closed_feof' => true,
)
array (
  'protocol' => 'TLSv1.3',
  'idle_feof' => false,
  'idle_fast' => true,
  'ping' => 'pong:p
',
  'eof_read' => '',
  'closed_feof' => true,
)
