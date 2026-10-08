--TEST--
ssl://: two fibers using stream_socket_client('ssl://') interleave on fiberio streams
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

$log = [];
$client = function (string $name) use ($server, $ctx, &$log): void {
    [$s, $warnings] = tls_capture(fn () => stream_socket_client("ssl://{$server->addr}", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    $meta = stream_get_meta_data($s);
    fwrite($s, "PING $name\n");
    $reply = trim(fgets($s));
    fwrite($s, "SEND 100000\n");
    $log[$name] = [
        'warnings' => $warnings,
        'type' => $meta['stream_type'],
        'protocol' => isset($meta['crypto']['protocol']) && str_starts_with($meta['crypto']['protocol'], 'TLSv1'),
        'reply' => $reply,
        'send' => tls_read_exact($s, 100000) === tls_payload(100000),
    ];
    fclose($s);
};

$maxParked = 0;
TestLoop::run([new Fiber(fn () => $client('a')), new Fiber(fn () => $client('b'))], 30.0,
    function () use (&$maxParked): void {
        $maxParked = max($maxParked, count(TestLoop::$waits));
    });

ksort($log);
var_dump($log);
var_dump($maxParked);
var_dump(TestLoop::$waits);

FiberIo\disable();
$server->stop();
?>
--EXPECT--
array(2) {
  ["a"]=>
  array(5) {
    ["warnings"]=>
    array(0) {
    }
    ["type"]=>
    string(18) "tcp_socket/fiberio"
    ["protocol"]=>
    bool(true)
    ["reply"]=>
    string(6) "pong:a"
    ["send"]=>
    bool(true)
  }
  ["b"]=>
  array(5) {
    ["warnings"]=>
    array(0) {
    }
    ["type"]=>
    string(18) "tcp_socket/fiberio"
    ["protocol"]=>
    bool(true)
    ["reply"]=>
    string(6) "pong:b"
    ["send"]=>
    bool(true)
  }
}
int(2)
array(0) {
}
