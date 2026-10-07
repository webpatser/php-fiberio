--TEST--
A KILLed pdo_mysql connection fails with the same error with the hook on and off (mariadb)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php require __DIR__ . '/_mysql.inc'; fiberio_mysql_skipif('mariadb'); if (!function_exists('pcntl_fork')) die('skip pcntl needed'); ?>
--FILE--
<?php
require __DIR__ . '/_mysql.inc';
const SERVER = 'mariadb';
$off = fiberio_kill_idle(SERVER, false);
$on = fiberio_kill_idle(SERVER, true);
var_dump($on === $off);
echo "idle: {$off[0]} {$off[2][1]} {$off[3]}\n";
print_r($off[5]);

[$roff, $tOff, $ticksOff] = fiberio_kill_running(SERVER, false);
[$ron, $tOn, $ticksOn] = fiberio_kill_running(SERVER, true);
var_dump($ron === $roff);
echo "running: {$roff[0]} {$roff[2][1]} {$roff[3]}\n";
print_r($roff[5]);
var_dump($tOff < 4.5, $tOn < 4.5, $ticksOff === 0, $ticksOn > 5);
?>
--EXPECT--
bool(true)
idle: PDOException 2006 SQLSTATE[HY000]: General error: 2006 MySQL server has gone away
Array
(
)
bool(true)
running: PDOException 2006 SQLSTATE[HY000]: General error: 2006 MySQL server has gone away
Array
(
)
bool(true)
bool(true)
bool(true)
bool(true)
