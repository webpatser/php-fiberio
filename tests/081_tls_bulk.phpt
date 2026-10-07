--TEST--
TLS: large writes and reads through the waiter (partial writes, WANT_READ/WANT_WRITE) stay byte exact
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
$size = 4 * 1024 * 1024;
$payload = random_bytes($size);

FiberIo\enable(TestLoop::waiter(...));

$results = [];
$bulk = function () use ($server, $ssl, $size, $payload, &$results): void {
    $c = tls_client($server->addr, $ssl)['stream'];
    stream_set_timeout($c, 10);

    // Upload: the socket buffer fills up, SSL_write wants to write.
    fwrite($c, "ECHO $size\n");
    $results['written'] = tls_write_all($c, $payload) === $size;
    $results['echo_md5'] = trim(fgets($c)) === md5($payload);

    // Download: many records, read in pieces.
    fwrite($c, "SEND $size\n");
    $got = tls_read_exact($c, $size);
    $results['download'] = strlen($got) === $size && $got === tls_payload($size);

    fclose($c);
};
$ping = function () use ($server, $ssl, &$results): void {
    $c = tls_client($server->addr, $ssl)['stream'];
    fwrite($c, "PING x\n");
    $results['ping'] = trim(fgets($c));
    fclose($c);
};

TestLoop::run([new Fiber($bulk), new Fiber($ping)], 30.0);

ksort($results);
var_dump($results);
var_dump(TestLoop::$calls > 2);

FiberIo\disable();
$server->stop();
?>
--EXPECT--
array(4) {
  ["download"]=>
  bool(true)
  ["echo_md5"]=>
  bool(true)
  ["ping"]=>
  string(6) "pong:x"
  ["written"]=>
  bool(true)
}
bool(true)
