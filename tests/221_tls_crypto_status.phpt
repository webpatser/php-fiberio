--TEST--
TLS: stream_socket_get_crypto_status() and the session_reused meta key work on fiberio streams as on stock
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

function probe(string $addr, string $ca): array
{
    return tls_capture(function () use ($addr, $ca): array {
        $out = [];
        $ctx = stream_context_create(['ssl' => ['cafile' => $ca, 'peer_name' => 'fiberio.test']]);
        $s = stream_socket_client("tcp://$addr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
        $out['type'] = stream_get_meta_data($s)['stream_type'];
        // A tcp stream without crypto reports NONE.
        $out['plain'] = stream_socket_get_crypto_status($s);

        // Non-blocking handshake: every 0 result says what to wait for.
        stream_set_blocking($s, false);
        $seen = [];
        $end = microtime(true) + 5;
        do {
            $r = stream_socket_enable_crypto($s, true, STREAM_CRYPTO_METHOD_TLS_CLIENT);
            if ($r === 0) {
                $status = stream_socket_get_crypto_status($s);
                $seen[$status] = true;
                $read = $write = [];
                if ($status === STREAM_CRYPTO_STATUS_WANT_WRITE) {
                    $write[] = $s;
                } else {
                    $read[] = $s;
                }
                $except = null;
                stream_select($read, $write, $except, 1);
            }
        } while ($r === 0 && microtime(true) < $end);
        ksort($seen);
        $out['handshake'] = $r;
        $out['handshake_statuses'] = array_keys($seen);
        $out['after_handshake'] = stream_socket_get_crypto_status($s);

        // A non-blocking read with nothing to read wants to read.
        $out['empty_read'] = fread($s, 10);
        $out['after_empty_read'] = stream_socket_get_crypto_status($s);

        stream_set_blocking($s, true);
        fwrite($s, "PING x\n");
        $out['reply'] = trim(fgets($s));
        $out['after_read'] = stream_socket_get_crypto_status($s);
        $crypto = stream_get_meta_data($s)['crypto'];
        $out['crypto_keys'] = array_keys($crypto);
        $out['session_reused'] = $crypto['session_reused'];
        fclose($s);

        return $out;
    });
}

$stock = probe($server->addr, $ca);

FiberIo\enable(TestLoop::waiter(...));
$hooked = tls_in_fiber(fn () => probe($server->addr, $ca));
FiberIo\disable();

var_dump($stock[0]['type'], $hooked[0]['type']);
unset($stock[0]['type'], $hooked[0]['type']);
var_dump($hooked === $stock);
var_dump($hooked);

$server->stop();
?>
--EXPECTF--
string(14) "tcp_socket/ssl"
string(18) "tcp_socket/fiberio"
bool(true)
array(2) {
  [0]=>
  array(10) {
    ["plain"]=>
    int(0)
    ["handshake"]=>
    bool(true)
    ["handshake_statuses"]=>
    array(1) {
      [0]=>
      int(1)
    }
    ["after_handshake"]=>
    int(0)
    ["empty_read"]=>
    string(0) ""
    ["after_empty_read"]=>
    int(1)
    ["reply"]=>
    string(6) "pong:x"
    ["after_read"]=>
    int(0)
    ["crypto_keys"]=>
    array(%d) {
      [0]=>
      string(8) "protocol"
      [1]=>
      string(11) "cipher_name"
      [2]=>
      string(11) "cipher_bits"
      [3]=>
      string(14) "cipher_version"
      [4]=>
      string(14) "session_reused"%A
    }
    ["session_reused"]=>
    bool(false)
  }
  [1]=>
  array(0) {
  }
}
