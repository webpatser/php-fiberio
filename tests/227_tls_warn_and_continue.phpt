--TEST--
TLS: setup warnings stock carries on after (security_level, session stream, key mismatch) give the stock outcome in default and exception mode
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';

/*
 * Stock 8.6 warns about each of these and carries on with the setup. In the
 * default mode the connection is made; in exception mode the warning makes
 * the call throw a StreamException at its end, so the caller gets no stream.
 * (The fourth such warning, alpn_protocols without ALPN support in OpenSSL,
 * cannot be produced on a build that has ALPN. OpenSSL 3 already refuses a
 * key that does not match the certificate when it is loaded, so key_mismatch
 * fails earlier, with "Unable to set private key file", on both sides.)
 */
function attempt(string $addr, array $ssl, bool $exception, $tcpForSession): array
{
    if ($ssl === ['session_stream' => true]) {
        $ssl = ['session_stream' => $tcpForSession];
    }
    $opts = ['ssl' => $ssl + ['verify_peer' => false, 'verify_peer_name' => false]];
    if ($exception) {
        $opts['stream'] = ['error_mode' => StreamErrorMode::Exception];
    }
    [$r, $w] = tls_capture(function () use ($addr, $opts) {
        try {
            $s = stream_socket_client("ssl://$addr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT,
                stream_context_create($opts));
            if (!is_resource($s)) {
                return ['stream' => false];
            }
            $GLOBALS['types'][stream_get_meta_data($s)['stream_type']] = true;
            fwrite($s, "PING x\n");
            $out = ['stream' => true, 'reply' => trim(fgets($s))];
            fclose($s);

            return $out;
        } catch (StreamException $e) {
            return ['threw' => get_class($e), 'errors' => array_map(fn ($x) => $x->message, $e->getErrors())];
        }
    });

    return [$r, $w];
}

function probe(string $addr, array $certs): array
{
    $tcp = stream_socket_client("tcp://$addr", $errno, $errstr, 5);
    $conditions = [
        'security_level' => ['security_level' => -1],
        'session_stream' => ['session_stream' => true],
        'key_mismatch' => ['local_cert' => $certs[0], 'local_pk' => $certs[1]],
    ];
    $out = [];
    foreach ($conditions as $name => $ssl) {
        foreach (['default' => false, 'exception' => true] as $mode => $exception) {
            $out["$name/$mode"] = attempt($addr, $ssl, $exception, $tcp);
        }
    }
    fclose($tcp);

    return $out;
}

$server = new TlsServer();
$certs = [tls_make_cert('client-a.test')[0], tls_make_cert('client-b.test')[0]];

$types = [];
$stock = probe($server->addr, $certs);
$stockTypes = array_keys($types);
$types = [];
FiberIo\enable(TestLoop::waiter(...));
$hooked = tls_in_fiber(fn () => probe($server->addr, $certs), 20.0);
FiberIo\disable();
var_dump($stockTypes, array_keys($types));

var_dump($hooked === $stock);
if ($hooked !== $stock) {
    var_dump($stock);
}
foreach ($hooked as $k => [$r, $w]) {
    $line = "$k: " . json_encode($r, JSON_UNESCAPED_SLASHES) . ' ' . json_encode($w, JSON_UNESCAPED_SLASHES);
    echo str_replace([realpath($certs[1]), $certs[1], $server->addr], ['KEY', 'KEY', 'ADDR'], $line), "\n";
}
$server->stop();
?>
--EXPECT--
array(1) {
  [0]=>
  string(14) "tcp_socket/ssl"
}
array(1) {
  [0]=>
  string(18) "tcp_socket/fiberio"
}
bool(true)
security_level/default: {"stream":true,"reply":"pong:x"} ["stream_socket_client(): Security level must be between 0 and 5"]
security_level/exception: {"threw":"StreamException","errors":["Security level must be between 0 and 5"]} []
session_stream/default: {"stream":true,"reply":"pong:x"} ["stream_socket_client(): Supplied SSL session stream is not set up"]
session_stream/exception: {"threw":"StreamException","errors":["Supplied SSL session stream is not set up"]} []
key_mismatch/default: {"stream":false} ["stream_socket_client(): Unable to set private key file `KEY'","stream_socket_client(): Failed to enable crypto","stream_socket_client(): Unable to connect to ssl://ADDR (Unknown error)"]
key_mismatch/exception: {"threw":"StreamException","errors":["Unable to set private key file `KEY'","Failed to enable crypto"]} []
