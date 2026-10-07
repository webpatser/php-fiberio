--TEST--
A waiter that throws during a pdo_mysql query surfaces as that exception itself, not as a PDOException (mariadb)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php require __DIR__ . '/_mysql.inc'; fiberio_mysql_skipif('mariadb'); ?>
--FILE--
<?php
require __DIR__ . '/_mysql.inc';
const SERVER = 'mariadb';
$r = fiberio_waiter_throws(SERVER);
var_dump($r[0], $r[2][1] ?? null, $r[3], $r[4]);
print_r($r[5]);
?>
--EXPECT--
string(14) "LogicException"
NULL
string(14) "waiter gave up"
NULL
Array
(
)
