--TEST--
pdo_mysql TLS with verify_server_cert against the server CA fails the peer-name check (auto-generated CN, not 127.0.0.1) identically with the hook on and off (mysql)
--EXTENSIONS--
fiberio
--SKIPIF--
<?php require __DIR__ . '/_mysql.inc'; fiberio_mysql_tls_skipif('mysql', true); ?>
--FILE--
<?php
require __DIR__ . '/_mysql.inc';
const SERVER = 'mysql';
$ca = getenv('FIBERIO_MYSQL_SSL_CA');
$off = fiberio_tls_verify(SERVER, false, $ca);
$on = fiberio_tls_verify(SERVER, true, $ca);
var_dump($on === $off);
echo $off[0], " ", $off[2][1] ?? "-", "\n", $off[3] ?? "", "\n";
print_r($off[5] ?? []);
?>
--EXPECT--
bool(true)
PDOException 2002
SQLSTATE[HY000] [2002] Cannot connect to MySQL using SSL
Array
(
)
