--TEST--
Stream errors API: more than 1000 fibers parked in stream calls do not exhaust PHP's error operation depth
--EXTENSIONS--
fiberio
posix
--SKIPIF--
<?php
if (PHP_ZTS) die('skip NTS only');
$l = posix_getrlimit();
$want = 2600;
if ($l['soft openfiles'] !== 'unlimited' && (int) $l['soft openfiles'] < $want
    && !@posix_setrlimit(POSIX_RLIMIT_NOFILE, $want, $l['hard openfiles'] === 'unlimited' ? -1 : (int) $l['hard openfiles'])) {
    die('skip cannot raise the open file limit to ' . $want);
}
?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

$l = posix_getrlimit();
if ($l['soft openfiles'] !== 'unlimited' && (int) $l['soft openfiles'] < 2600) {
    posix_setrlimit(POSIX_RLIMIT_NOFILE, 2600, $l['hard openfiles'] === 'unlimited' ? -1 : (int) $l['hard openfiles']);
}

$n = 1050;
$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr, STREAM_SERVER_BIND | STREAM_SERVER_LISTEN,
    stream_context_create(['socket' => ['backlog' => 4096]]));
$addr = stream_socket_get_name($srv, false);
stream_set_blocking($srv, false);

$warnings = [];
set_error_handler(function (int $no, string $str) use (&$warnings): bool {
    $who = Fiber::getCurrent() === null ? 'main' : 'fiber';
    $warnings[] = "$who: $str";
    return true;
});

FiberIo\enable(TestLoop::waiter(...));

$peers = [];
$accept = function () use ($srv, &$peers): void {
    while ($p = @stream_socket_accept($srv, 0)) {
        $peers[] = $p;
    }
};

// 1050 fibers, each parked in a stream call on its own fiberio stream.
$fibers = [];
$read = 0;
$connected = 0;
for ($i = 0; $i < $n; $i++) {
    $fibers[] = $f = new Fiber(function () use ($addr, &$read, &$connected): void {
        $c = stream_socket_client("tcp://$addr", $errno, $errstr, 10);
        if ($c !== false) {
            $connected++;
        }
        if ($c === false) {
            // The OS may cap the listen backlog; such a fiber parked in
            // connect() instead, which holds a stream call open as well.
            return;
        }
        if (fread($c, 1) === 'x') {
            $read++;
        }
    });
    $f->start();
    $accept();
}
$end = microtime(true) + 10;
while (count($peers) < $n && microtime(true) < $end) {
    TestLoop::once(0.005);
    $accept();
}
for ($k = 0; $k < 20; $k++) {
    TestLoop::once(0.005);
}
// Parked in fread(), or in connect() where the OS caps the listen backlog:
// either way each holds a stream call open.
echo 'parked in a stream call: ', count(TestLoop::$waits) >= $n ? 'all' : count(TestLoop::$waits), "\n";

// With all of them parked: stream calls in main and in another fiber work
// and report their own errors, with no depth warning.
$r = [$srv];
$w = $e = null;
var_dump(stream_select($r, $w, $e, 0));
$probe = new Fiber(function (): void {
    // No network involved: the port is rejected while parsing the address.
    $r = stream_socket_client('tcp://127.0.0.1:70000', $errno, $errstr, 1);
    echo 'probe: ', var_export($r, true), " ($errstr)\n";
});
$probe->start();
for ($k = 0; $k < 20 && !$probe->isTerminated(); $k++) {
    TestLoop::once(0.01);
}

// Release everyone, including connections the backlog let through late.
$written = 0;
TestLoop::run($fibers, 20, function () use (&$peers, &$written, $accept): void {
    $accept();
    for (; $written < count($peers); $written++) {
        fwrite($peers[$written], 'x');
    }
});
echo 'every connected fiber read its byte: ', var_export($read === $connected, true), "\n";
FiberIo\disable();

$depth = array_filter($warnings, fn ($m) => str_contains($m, 'depth exceeded'));
echo 'depth warnings: ', count($depth), "\n";
echo 'probe warning in its fiber: ', var_export((bool) preg_grep('/^fiber: stream_socket_client\(\): Unable to connect to tcp:\/\/127\.0\.0\.1:70000 \(Failed to parse port/', $warnings), true), "\n";
?>
--EXPECT--
parked in a stream call: all
int(0)
probe: false (Failed to parse port of address "127.0.0.1:70000")
every connected fiber read its byte: true
depth warnings: 0
probe warning in its fiber: true
