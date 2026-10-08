--TEST--
DNS: pcntl_fork() while lookups are in flight; parent and child both complete
--EXTENSIONS--
fiberio
--SKIPIF--
<?php
if (PHP_ZTS) die('skip NTS only');
if (!function_exists('pcntl_fork') || !function_exists('pcntl_waitpid')) die('skip pcntl not available');
if (!defined('FiberIo\TEST_DNS_DELAY_MS')) die('skip needs a build with -DFIBERIO_TEST_DNS_DELAY_MS');
?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

$delay = FiberIo\TEST_DNS_DELAY_MS / 1000;
// The stock list, before the hook: glibc repeats 127.0.0.1 for /etc/hosts
// with "multi on" (::1 localhost maps to it), macOS lists it once.
$stockList = gethostbynamel('localhost');
FiberIo\enable(TestLoop::waiter(...));

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
$port = parse_url('tcp://' . stream_socket_get_name($srv, false), PHP_URL_PORT);
$file = tempnam(sys_get_temp_dir(), 'fiberio-fork-');

$results = [];
$fibers = [
    new Fiber(function () use (&$results): void {
        $results['gethostbyname'] = gethostbyname('localhost');
    }),
    new Fiber(function () use (&$results): void {
        $results['gethostbynamel'] = gethostbynamel('localhost');
    }),
    new Fiber(function () use (&$results, $port): void {
        $c = stream_socket_client("tcp://localhost:$port", $errno, $errstr, 5);
        $results['connect'] = is_resource($c);
    }),
];

$pid = null;
$start = microtime(true);
// Fork on the first tick: all three fibers are parked on their lookups and
// the helper threads are still sleeping the test delay.
TestLoop::run($fibers, 10.0, function () use (&$pid): void {
    if ($pid === null && count(TestLoop::$waits) === 3) {
        $pid = pcntl_fork();
    }
});
$elapsed = microtime(true) - $start;
ksort($results);

if ($pid === 0) {
    file_put_contents($file, serialize($results));
    exit(0);
}

pcntl_waitpid($pid, $status);
var_dump(pcntl_wifexited($status) && pcntl_wexitstatus($status) === 0);
$child = unserialize((string) file_get_contents($file));
@unlink($file);

var_dump($results['gethostbynamel'] === $stockList);
var_dump($child === $results);
$results['gethostbynamel'] = array_values(array_unique($results['gethostbynamel']));
var_dump($results);
// The parent's lookups were not held up by the child.
var_dump($elapsed < $delay * 1.8 + 1.0);
var_dump(TestLoop::$waits);
FiberIo\disable();
?>
--EXPECT--
bool(true)
bool(true)
bool(true)
array(3) {
  ["connect"]=>
  bool(true)
  ["gethostbyname"]=>
  string(9) "127.0.0.1"
  ["gethostbynamel"]=>
  array(1) {
    [0]=>
    string(9) "127.0.0.1"
  }
}
bool(true)
array(0) {
}
