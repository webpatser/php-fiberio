--TEST--
ssl://: two fibers fetching https:// with file_get_contents() interleave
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
$fetch = function (string $name) use ($server, $ctx, &$log): void {
    [$body, $warnings] = tls_capture(fn () => file_get_contents("https://{$server->addr}/$name", false, $ctx));
    $log[$name] = [
        'body' => $body === "path=/$name host={$server->addr}\n",
        'status' => http_get_last_response_headers()[0] ?? null,
        'warnings' => $warnings,
    ];
};

// Interleaving shows as both fibers parked in the waiter at the same time,
// which holds however slow the machine is (Valgrind).
$maxParked = 0;
$start = microtime(true);
TestLoop::run([new Fiber(fn () => $fetch('a')), new Fiber(fn () => $fetch('b'))], 30.0,
    function () use (&$maxParked): void {
        $maxParked = max($maxParked, count(TestLoop::$waits));
    });
$elapsed = microtime(true) - $start;

ksort($log);
var_dump($log);
var_dump($maxParked);
// Each response takes 300 ms on the server.
var_dump($elapsed >= 0.29);
var_dump(TestLoop::$calls >= 4);
var_dump(TestLoop::$waits);

FiberIo\disable();
$server->stop();
?>
--EXPECT--
array(2) {
  ["a"]=>
  array(3) {
    ["body"]=>
    bool(true)
    ["status"]=>
    string(15) "HTTP/1.1 200 OK"
    ["warnings"]=>
    array(0) {
    }
  }
  ["b"]=>
  array(3) {
    ["body"]=>
    bool(true)
    ["status"]=>
    string(15) "HTTP/1.1 200 OK"
    ["warnings"]=>
    array(0) {
    }
  }
}
int(2)
bool(true)
bool(true)
array(0) {
}
