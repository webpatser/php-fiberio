--TEST--
Outside a fiber, or with the hook disabled, the hooked transport blocks like stock PHP
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

// A separate process answers after 200 ms, so a blocking read really waits.
function delayed_server(int $connections)
{
    $php = getenv('TEST_PHP_EXECUTABLE') ?: PHP_BINARY;
    $code = '$s = stream_socket_server("tcp://127.0.0.1:0");'
        . 'fwrite(STDOUT, stream_socket_get_name($s, false) . "\n");'
        . 'for ($i = 0; $i < ' . $connections . '; $i++) {'
        . '  $c = stream_socket_accept($s, 5); fgets($c); usleep(200000); fwrite($c, "pong\n"); fclose($c);'
        . '}';
    $proc = proc_open([$php, '-n', '-r', $code], [1 => ['pipe', 'w']], $pipes);
    $addr = trim(fgets($pipes[1]));

    return [$proc, $pipes, $addr];
}

function ask(string $addr): array
{
    $c = stream_socket_client("tcp://$addr", $errno, $errstr, 2);
    stream_set_timeout($c, 2);
    fwrite($c, "ping\n");
    $t = microtime(true);
    $line = fgets($c);
    $waited = microtime(true) - $t;
    fclose($c);

    return [$line, $waited >= 0.15];
}

[$proc, $pipes, $addr] = delayed_server(2);

FiberIo\enable(TestLoop::waiter(...));

// Main context: no fiber, so poll() blocks; the waiter is never called.
var_dump(ask($addr), TestLoop::$calls);

// Inside a fiber after disable(): the hooked stream falls back to poll().
$c = stream_socket_client("tcp://$addr", $errno, $errstr, 2);
FiberIo\disable();
$line = null;
$fiber = new Fiber(function () use ($c, &$line): void {
    stream_set_timeout($c, 2);
    fwrite($c, "ping\n");
    $line = fgets($c);
});
$fiber->start();
var_dump($fiber->isTerminated(), $line, TestLoop::$calls);
fclose($c);

fclose($pipes[1]);
proc_close($proc);
?>
--EXPECT--
array(2) {
  [0]=>
  string(5) "pong
"
  [1]=>
  bool(true)
}
int(0)
bool(true)
string(5) "pong
"
int(0)
