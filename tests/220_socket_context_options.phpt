--TEST--
PHP 8.6 socket context options reach fiberio's connect, bind and accept sockets as on stock
--EXTENSIONS--
fiberio
openssl
sockets
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
require __DIR__ . '/inc/loop.inc';

function opts($stream): array
{
    $sock = socket_import_stream($stream);
    $idle = defined('TCP_KEEPIDLE') ? TCP_KEEPIDLE : TCP_KEEPALIVE;
    $linger = socket_get_option($sock, SOL_SOCKET, SO_LINGER);

    return [
        'reuseaddr' => socket_get_option($sock, SOL_SOCKET, SO_REUSEADDR) !== 0,
        'keepalive' => socket_get_option($sock, SOL_SOCKET, SO_KEEPALIVE) !== 0,
        'keepidle' => socket_get_option($sock, SOL_TCP, $idle),
        'keepintvl' => socket_get_option($sock, SOL_TCP, TCP_KEEPINTVL),
        'keepcnt' => socket_get_option($sock, SOL_TCP, TCP_KEEPCNT),
        'linger' => [$linger['l_onoff'] !== 0, $linger['l_linger']],
        'rcvbuf' => socket_get_option($sock, SOL_SOCKET, SO_RCVBUF),
        'sndbuf' => socket_get_option($sock, SOL_SOCKET, SO_SNDBUF),
        'nodelay' => socket_get_option($sock, SOL_TCP, TCP_NODELAY) !== 0,
    ];
}

function probe(): array
{
    $out = [];
    $ctx = stream_context_create(['socket' => [
        'so_keepalive' => true,
        'tcp_keepidle' => 31,
        'tcp_keepintvl' => 7,
        'tcp_keepcnt' => 4,
        'so_linger' => 3,
        'so_rcvbuf' => 98304,
        'so_sndbuf' => 81920,
        'tcp_nodelay' => true,
    ]]);

    $srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr, STREAM_SERVER_BIND | STREAM_SERVER_LISTEN, $ctx);
    $addr = stream_socket_get_name($srv, false);
    $c = stream_socket_client("tcp://$addr", $errno, $errstr, 1, STREAM_CLIENT_CONNECT, $ctx);
    $a = stream_socket_accept($srv, 1);
    $out['type'] = stream_get_meta_data($c)['stream_type'];
    $out['listener'] = opts($srv);
    $out['client'] = opts($c);
    $out['accepted'] = opts($a);
    fclose($a);
    fclose($c);
    fclose($srv);

    $noreuse = stream_context_create(['socket' => ['so_reuseaddr' => false]]);
    $srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr, STREAM_SERVER_BIND | STREAM_SERVER_LISTEN, $noreuse);
    $out['no_reuseaddr'] = opts($srv)['reuseaddr'];
    fclose($srv);

    $bad = stream_context_create(['socket' => ['so_rcvbuf' => 0]]);
    $r = @stream_socket_client('tcp://127.0.0.1:1', $errno, $errstr, 1, STREAM_CLIENT_CONNECT, $bad);
    $out['bad_rcvbuf_client'] = [$r, $errno, $errstr];
    $bad = stream_context_create(['socket' => ['so_rcvbuf' => 2147483648]]);
    $r = @stream_socket_client('tcp://127.0.0.1:1', $errno, $errstr, 1, STREAM_CLIENT_CONNECT, $bad);
    $out['huge_rcvbuf_client'] = [$r, $errno, $errstr];
    $bad = stream_context_create(['socket' => ['so_sndbuf' => -1]]);
    $r = @stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr, STREAM_SERVER_BIND | STREAM_SERVER_LISTEN, $bad);
    $out['bad_sndbuf_server'] = [$r, $errno, $errstr];

    $r = @stream_socket_client('tcp://127.0.0.1:70000', $errno, $errstr, 1);
    $out['port_out_of_range'] = [$r, $errno, $errstr];

    return $out;
}

$stock = probe();

FiberIo\enable(TestLoop::waiter(...));
$hooked = null;
TestLoop::run([new Fiber(function () use (&$hooked): void { $hooked = probe(); })]);
FiberIo\disable();

var_dump($stock['type'], $hooked['type']);
unset($stock['type'], $hooked['type']);
var_dump($hooked === $stock);
if ($hooked !== $stock) {
    var_dump($stock, $hooked);
}

echo "listener: keepalive=", var_export($hooked['listener']['keepalive'], true),
    " reuseaddr=", var_export($hooked['listener']['reuseaddr'], true), "\n";
echo "client: keepalive=", var_export($hooked['client']['keepalive'], true),
    " keepidle={$hooked['client']['keepidle']} keepintvl={$hooked['client']['keepintvl']}",
    " keepcnt={$hooked['client']['keepcnt']} linger=", var_export($hooked['client']['linger'][0], true), "\n";
var_dump($hooked['no_reuseaddr']);
var_dump($hooked['bad_rcvbuf_client'][2], $hooked['huge_rcvbuf_client'][2], $hooked['bad_sndbuf_server'][2], $hooked['port_out_of_range'][2]);
?>
--EXPECT--
string(14) "tcp_socket/ssl"
string(18) "tcp_socket/fiberio"
bool(true)
listener: keepalive=true reuseaddr=true
client: keepalive=true keepidle=31 keepintvl=7 keepcnt=4 linger=true
bool(false)
string(57) "so_rcvbuf context option must be between 1 and 2147483647"
string(57) "so_rcvbuf context option must be between 1 and 2147483647"
string(57) "so_sndbuf context option must be between 1 and 2147483647"
string(49) "Failed to parse port of address "127.0.0.1:70000""
