--TEST--
Two fibers running SELECT SLEEP(1) on their own pdo_mysql connections finish in about 1s with the hook, 2s without (mariadb)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php require __DIR__ . '/_mysql.inc'; fiberio_mysql_skipif('mariadb'); ?>
--FILE--
<?php
require __DIR__ . '/_mysql.inc';
const SERVER = 'mariadb';
$off = fiberio_sleep_pair(SERVER, false);
$calls = TestLoop::$calls;
$on = fiberio_sleep_pair(SERVER, true);
$onCalls = TestLoop::$calls - $calls;
$onConnect = fiberio_sleep_pair(SERVER, true, true);
if (getenv('FIBERIO_TEST_VERBOSE')) {
    fprintf(STDERR, "%s: hook off %.3fs, hook on %.3fs, hook on + connect in fiber %.3fs\n", SERVER, $off, $on, $onConnect);
}
var_dump($calls === 0);
var_dump($onCalls >= 2);
var_dump($off >= 1.9);
var_dump($on < 1.5);
var_dump($onConnect < 1.5);
var_dump(FiberIo\enabled());
?>
--EXPECTF--
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(false)
