--TEST--
Extension loads, exposes its API and starts disabled
--EXTENSIONS--
fiberio
--FILE--
<?php
var_dump(extension_loaded('fiberio'));
var_dump(preg_match('/^\d+\.\d+\.\d+$/', phpversion('fiberio')) === 1);
var_dump(FiberIo\READABLE, FiberIo\WRITABLE);
var_dump(FiberIo\enabled());
var_dump(function_exists('FiberIo\enable'), function_exists('FiberIo\disable'));
FiberIo\disable();
var_dump(FiberIo\enabled());
?>
--EXPECT--
bool(true)
bool(true)
int(1)
int(2)
bool(false)
bool(true)
bool(true)
bool(false)
