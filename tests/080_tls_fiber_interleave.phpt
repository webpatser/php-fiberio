--TEST--
TLS: two fibers doing handshakes and requests on fiberio tcp:// streams interleave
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
$ssl = ['cafile' => $ca, 'peer_name' => 'fiberio.test'];

FiberIo\enable(TestLoop::waiter(...));

$log = [];
$client = function (string $name) use ($server, $ssl, &$log): void {
    $c = tls_client($server->addr, $ssl);
    $meta = stream_get_meta_data($c['stream']);
    fwrite($c['stream'], "PING $name\n");
    $log[$name] = [
        'crypto' => $c['crypto'],
        'warnings' => $c['warnings'],
        'type' => $meta['stream_type'],
        'protocol' => isset($meta['crypto']['protocol']) && str_starts_with($meta['crypto']['protocol'], 'TLSv1'),
        'reply' => trim(fgets($c['stream'])),
    ];
    fclose($c['stream']);
};

// Interleaving shows as both fibers parked in the waiter at the same time,
// which holds however slow the machine is (Valgrind).
$maxParked = 0;
$start = microtime(true);
TestLoop::run([new Fiber(fn () => $client('a')), new Fiber(fn () => $client('b'))], 30.0,
    function () use (&$maxParked): void {
        $maxParked = max($maxParked, count(TestLoop::$waits));
    });
$elapsed = microtime(true) - $start;

ksort($log);
var_dump($log);
var_dump($maxParked);
// Each reply takes 300 ms on the server.
var_dump($elapsed >= 0.29);
var_dump(TestLoop::$calls >= 4);
var_dump(TestLoop::$waits);

FiberIo\disable();
$server->stop();
?>
--EXPECT--
array(2) {
  ["a"]=>
  array(5) {
    ["crypto"]=>
    bool(true)
    ["warnings"]=>
    array(0) {
    }
    ["type"]=>
    string(18) "tcp_socket/fiberio"
    ["protocol"]=>
    bool(true)
    ["reply"]=>
    string(6) "pong:a"
  }
  ["b"]=>
  array(5) {
    ["crypto"]=>
    bool(true)
    ["warnings"]=>
    array(0) {
    }
    ["type"]=>
    string(18) "tcp_socket/fiberio"
    ["protocol"]=>
    bool(true)
    ["reply"]=>
    string(6) "pong:b"
  }
}
int(2)
bool(true)
bool(true)
array(0) {
}
