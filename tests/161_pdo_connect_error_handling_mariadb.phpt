--TEST--
32 concurrent pdo_mysql connects parked in the waiter do not leak the PDO constructor's EH_THROW into other code (mariadb)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php require __DIR__ . '/_mysql.inc'; fiberio_mysql_skipif('mariadb'); ?>
--FILE--
<?php
require __DIR__ . '/_mysql.inc';
const SERVER = 'mariadb';
var_dump(eh_probe());
[$opened, $during, $probed, $after] = fiberio_connect_error_handling(SERVER, 32);
var_dump($opened, $probed, $during, $after);
?>
--EXPECT--
string(7) "handler"
int(32)
bool(true)
array(1) {
  [0]=>
  string(7) "handler"
}
string(7) "handler"
