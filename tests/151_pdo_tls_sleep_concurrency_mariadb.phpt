--TEST--
pdo_mysql over TLS (verify_server_cert off): two SLEEP(1) fibers interleave with the hook, session is encrypted (mariadb)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php require __DIR__ . '/_mysql.inc'; fiberio_mysql_tls_skipif('mariadb'); ?>
--FILE--
<?php
require __DIR__ . '/_mysql.inc';
const SERVER = 'mariadb';
[$off, $offCiphers, $offCalls] = fiberio_tls_sleep_pair(SERVER, false);
[$on, $onCiphers, $onCalls] = fiberio_tls_sleep_pair(SERVER, true);
if (getenv('FIBERIO_TEST_VERBOSE')) {
    fprintf(STDERR, "%s tls: hook off %.3fs, hook on %.3fs, cipher %s\n", SERVER, $off, $on, $onCiphers[0]);
}
var_dump($offCalls === 0, $onCalls >= 2);
var_dump($off >= 1.9, $on < 1.5);
var_dump(count($onCiphers) === 2 && $onCiphers[0] !== '' && $onCiphers[0] === $onCiphers[1]);
var_dump($onCiphers === $offCiphers);
?>
--EXPECTF--
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
