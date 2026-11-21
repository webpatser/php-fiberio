--TEST--
TLS: PHP 8.6 session, PSK and early data options are never silently dropped; session_stream is honoured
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

FiberIo\enable(TestLoop::waiter(...));

$out = tls_in_fiber(function () use ($server, $base): array {
    $out = [];

    // ssl:// with session_new_cb: fiberio does not implement it, so the stream
    // goes to the stock transport and the callback runs as on stock.
    $sessions = [];
    $ctx = stream_context_create(['ssl' => $base + [
        'session_new_cb' => function ($stream, $session) use (&$sessions): void {
            $sessions[] = get_class($session);
        },
    ]]);
    [$s, $w] = tls_capture(fn () => stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    fwrite($s, "PING a\n");
    $out['new_cb'] = [stream_get_meta_data($s)['stream_type'], trim(fgets($s)), $w, array_unique($sessions)];
    fclose($s);

    // Without such an option ssl:// stays on fiberio.
    $ctx = stream_context_create(['ssl' => $base]);
    [$s, $w] = tls_capture(fn () => stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    $out['plain'] = [stream_get_meta_data($s)['stream_type'], $w];

    // session_stream (new in 8.6 for ssl://) is used: a fiberio TLS stream is
    // accepted silently, a tcp stream without TLS is reported as on stock
    // (where it is an openssl stream whose SSL_CTX was never set up).
    $ctx = stream_context_create(['ssl' => $base + ['session_stream' => $s]]);
    [$s2, $w] = tls_capture(fn () => stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    fwrite($s2, "PING b\n");
    $out['session_stream_tls'] = [stream_get_meta_data($s2)['stream_type'], trim(fgets($s2)), $w];
    fclose($s2);
    fclose($s);

    $tcp = stream_socket_client("tcp://{$server->addr}", $errno, $errstr, 5);
    $ctx = stream_context_create(['ssl' => $base + ['session_stream' => $tcp]]);
    [$s2, $w] = tls_capture(fn () => stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    $out['session_stream_tcp'] = [is_resource($s2), $w];
    fclose($s2);
    fclose($tcp);

    // Crypto enabled on a tcp:// stream fiberio already owns cannot be
    // handed over: refuse instead of ignoring the option.
    $ctx = stream_context_create(['ssl' => $base + ['psk_client_cb' => fn () => null]]);
    $s = stream_socket_client("tcp://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
    [$r, $w] = tls_capture(fn () => stream_socket_enable_crypto($s, true, STREAM_CRYPTO_METHOD_TLS_CLIENT));
    $out['starttls_psk'] = [$r, $w];
    fclose($s);

    return $out;
});

FiberIo\disable();
var_dump($out);
$server->stop();
?>
--EXPECT--
array(5) {
  ["new_cb"]=>
  array(4) {
    [0]=>
    string(14) "tcp_socket/ssl"
    [1]=>
    string(6) "pong:a"
    [2]=>
    array(0) {
    }
    [3]=>
    array(1) {
      [0]=>
      string(15) "Openssl\Session"
    }
  }
  ["plain"]=>
  array(2) {
    [0]=>
    string(18) "tcp_socket/fiberio"
    [1]=>
    array(0) {
    }
  }
  ["session_stream_tls"]=>
  array(3) {
    [0]=>
    string(18) "tcp_socket/fiberio"
    [1]=>
    string(6) "pong:b"
    [2]=>
    array(0) {
    }
  }
  ["session_stream_tcp"]=>
  array(2) {
    [0]=>
    bool(true)
    [1]=>
    array(1) {
      [0]=>
      string(65) "stream_socket_client(): Supplied SSL session stream is not set up"
    }
  }
  ["starttls_psk"]=>
  array(2) {
    [0]=>
    bool(false)
    [1]=>
    array(1) {
      [0]=>
      string(173) "stream_socket_enable_crypto(): The psk_client_cb ssl context option is not supported on a fiberio stream; use the ssl:// transport or open the stream before FiberIo\enable()"
    }
  }
}
