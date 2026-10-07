--TEST--
A 10k-row result is identical with the hook on and off, in text, binary and unbuffered mode (mariadb)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php require __DIR__ . '/_mysql.inc'; fiberio_mysql_skipif('mariadb'); ?>
--FILE--
<?php
require __DIR__ . '/_mysql.inc';
const SERVER = 'mariadb';
$off = fiberio_parity(SERVER, false);
$on = fiberio_parity(SERVER, true);
var_dump(array_keys($on));
var_dump($on === $off);
var_dump($off['text'] === $off['unbuffered']);
var_dump(TestLoop::$calls > 3);
?>
--EXPECTF--
array(3) {
  [0]=>
  string(6) "binary"
  [1]=>
  string(4) "text"
  [2]=>
  string(10) "unbuffered"
}
bool(true)
bool(true)
bool(true)
