--TEST--
enable() accepts any callable from the caller's scope (private methods, static methods, invokables) and resolves it once
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

final class Driver
{
    public int $calls = 0;

    public function install(): void
    {
        FiberIo\enable([$this, 'wait']);
    }

    private function wait($stream, int $events, ?float $timeout): bool
    {
        $this->calls++;
        return TestLoop::waiter($stream, $events, $timeout);
    }

    public static function staticWait($stream, int $events, ?float $timeout): bool
    {
        return TestLoop::waiter($stream, $events, $timeout);
    }
}

function roundtrip(): string
{
    [$client, $server] = tcp_pair();
    $out = '';
    $fiber = new Fiber(function () use ($client, &$out): void {
        $out = fgets($client);
    });
    $fiber->start();
    fwrite($server, "ok\n");
    TestLoop::run([$fiber], 2.0);
    return trim($out);
}

$d = new Driver();
$d->install();
echo roundtrip(), " ", $d->calls > 0 ? 'private method called' : 'not called', "\n";

FiberIo\enable('Driver::staticWait');
echo roundtrip(), " static\n";

FiberIo\enable(new class {
    public function __invoke($s, int $e, ?float $t): bool { return TestLoop::waiter($s, $e, $t); }
});
echo roundtrip(), " invokable\n";

try {
    FiberIo\enable('no_such_function');
} catch (TypeError $e) {
    echo get_class($e), "\n";
}
var_dump(FiberIo\enabled());

// The stored waiter keeps its object alive until disable() releases it.
$d->install();
$ref = WeakReference::create($d);
unset($d);
var_dump($ref->get() !== null);
FiberIo\disable();
var_dump($ref->get() === null);
?>
--EXPECT--
ok private method called
ok static
ok invokable
TypeError
bool(true)
bool(true)
bool(true)
