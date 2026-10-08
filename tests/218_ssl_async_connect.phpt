--TEST--
ssl://: STREAM_CLIENT_ASYNC_CONNECT runs the handshake on the pending socket (fiber and outside)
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
$ctx = stream_context_create(['ssl' => ['cafile' => $ca, 'peer_name' => 'fiberio.test']]);

FiberIo\enable(TestLoop::waiter(...));

$client = function (string $name) use ($server, $ctx): array {
    [$s, $warnings] = tls_capture(fn () => stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5,
        STREAM_CLIENT_CONNECT | STREAM_CLIENT_ASYNC_CONNECT, $ctx));
    if (!is_resource($s)) {
        return ['stream' => false, 'warnings' => $warnings];
    }
    $meta = stream_get_meta_data($s);
    stream_set_blocking($s, true);
    fwrite($s, "PING $name\n");
    $reply = trim((string) fgets($s));
    fclose($s);

    return [
        'warnings' => $warnings,
        'type' => $meta['stream_type'],
        'protocol' => isset($meta['crypto']['protocol']) && str_starts_with($meta['crypto']['protocol'], 'TLSv1'),
        'reply' => $reply,
    ];
};

$log = [];
TestLoop::run([new Fiber(function () use ($client, &$log): void {
    $log['fiber'] = $client('fiber');
})], 15.0);
$log['outside'] = $client('outside');

var_dump($log);
var_dump(TestLoop::$waits);

FiberIo\disable();
$server->stop();
?>
--EXPECT--
array(2) {
  ["fiber"]=>
  array(4) {
    ["warnings"]=>
    array(0) {
    }
    ["type"]=>
    string(18) "tcp_socket/fiberio"
    ["protocol"]=>
    bool(true)
    ["reply"]=>
    string(10) "pong:fiber"
  }
  ["outside"]=>
  array(4) {
    ["warnings"]=>
    array(0) {
    }
    ["type"]=>
    string(18) "tcp_socket/fiberio"
    ["protocol"]=>
    bool(true)
    ["reply"]=>
    string(12) "pong:outside"
  }
}
array(0) {
}
