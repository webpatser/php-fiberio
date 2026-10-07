--TEST--
With the hook disabled, fsockopen and stream_socket_client behave exactly like stock PHP
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
function probe(): array
{
    $out = [];

    $srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
    $addr = stream_socket_get_name($srv, false);
    [, $port] = explode(':', $addr);
    $out['server_type'] = stream_get_meta_data($srv)['stream_type'];

    $c = stream_socket_client("tcp://$addr", $errno, $errstr, 1);
    $s = stream_socket_accept($srv, 1);
    $out['client_type'] = stream_get_meta_data($c)['stream_type'];
    $out['accepted_type'] = stream_get_meta_data($s)['stream_type'];
    fwrite($c, "ping\n");
    $out['roundtrip'] = fgets($s);
    $meta = stream_get_meta_data($c);
    unset($meta['uri']);
    $out['meta'] = $meta;

    stream_set_timeout($c, 0, 50000);
    $out['timeout_read'] = [fread($c, 10), stream_get_meta_data($c)['timed_out']];
    stream_set_blocking($c, false);
    $out['nonblocking_read'] = [fread($c, 10), stream_get_meta_data($c)['blocked']];
    fclose($s);
    stream_set_blocking($c, true);
    $out['eof_read'] = [fread($c, 10), feof($c)];
    fclose($c);

    $f = fsockopen('127.0.0.1', (int) $port, $errno, $errstr, 1);
    $out['fsockopen_type'] = stream_get_meta_data($f)['stream_type'];
    fclose($f);
    fclose($srv);

    // A port that was just released refuses the connection.
    $tmp = stream_socket_server('tcp://127.0.0.1:0');
    $dead = stream_socket_get_name($tmp, false);
    fclose($tmp);
    $r = @stream_socket_client("tcp://$dead", $errno, $errstr, 1);
    $out['refused_client'] = [$r, $errno, $errstr];
    [, $deadPort] = explode(':', $dead);
    $r = @fsockopen('127.0.0.1', (int) $deadPort, $errno, $errstr, 1);
    $out['refused_fsockopen'] = [$r, $errno, $errstr];

    $path = '/tmp/fiberio-010-' . getmypid() . '.sock';
    @unlink($path);
    $us = stream_socket_server("unix://$path", $errno, $errstr);
    $uc = stream_socket_client("unix://$path", $errno, $errstr, 1);
    $ua = stream_socket_accept($us, 1);
    $out['unix_type'] = stream_get_meta_data($uc)['stream_type'];
    fwrite($ua, "hi\n");
    $out['unix_roundtrip'] = fgets($uc);
    fclose($uc);
    fclose($ua);
    fclose($us);
    @unlink($path);
    $r = @stream_socket_client("unix://$path", $errno, $errstr, 1);
    $out['unix_missing'] = [$r, $errno, $errstr];

    return $out;
}

$called = 0;
$stock = probe();

FiberIo\enable(function () use (&$called): bool { $called++; return true; });
$hooked = probe();
FiberIo\disable();

$after = probe();

var_dump($after === $stock);
var_dump($hooked['client_type'], $hooked['accepted_type'], $hooked['fsockopen_type'], $hooked['unix_type']);
// Apart from the stream_type label the hooked transport behaves the same.
$normalize = function (array $p): array {
    foreach (['server_type', 'client_type', 'accepted_type', 'fsockopen_type', 'unix_type'] as $k) {
        unset($p[$k]);
    }
    unset($p['meta']['stream_type']);
    return $p;
};
var_dump($normalize($hooked) === $normalize($stock));
// Outside a fiber the waiter is never called.
var_dump($called);
var_dump(in_array($stock['client_type'], ['tcp_socket', 'tcp_socket/ssl'], true));
var_dump($stock['refused_client'][0], $stock['refused_client'][2] !== '');
?>
--EXPECT--
bool(true)
string(18) "tcp_socket/fiberio"
string(18) "tcp_socket/fiberio"
string(18) "tcp_socket/fiberio"
string(19) "unix_socket/fiberio"
bool(true)
int(0)
bool(true)
bool(false)
bool(true)
