--TEST--
Hook constants and enable() with an explicit hooks argument
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
var_dump(FiberIo\HOOK_SLEEP, FiberIo\HOOK_DNS, FiberIo\HOOK_SSL, FiberIo\HOOK_ALL, FiberIo\HOOK_DEFAULT);
var_dump(FiberIo\HOOK_ALL === (FiberIo\HOOK_SLEEP | FiberIo\HOOK_DNS | FiberIo\HOOK_SSL));
var_dump(FiberIo\HOOK_DEFAULT === (FiberIo\HOOK_DNS | FiberIo\HOOK_SSL));

$waiter = fn ($stream, int $events, ?float $timeout): bool => true;

FiberIo\enable($waiter, FiberIo\HOOK_SLEEP | FiberIo\HOOK_DNS);
var_dump(FiberIo\enabled());
FiberIo\enable($waiter, 0);
var_dump(FiberIo\enabled());

try {
    FiberIo\enable($waiter, 64);
} catch (ValueError $e) {
    echo $e->getMessage(), "\n";
}

$param = (new ReflectionFunction('FiberIo\enable'))->getParameters()[1];
var_dump($param->getName(), $param->getDefaultValue() === FiberIo\HOOK_DEFAULT);

FiberIo\disable();
var_dump(FiberIo\enabled());
?>
--EXPECT--
int(1)
int(2)
int(4)
int(7)
int(6)
bool(true)
bool(true)
bool(true)
bool(true)
FiberIo\enable(): Argument #2 ($hooks) must be a bitmask of FiberIo\HOOK_* constants
string(5) "hooks"
bool(true)
bool(false)
