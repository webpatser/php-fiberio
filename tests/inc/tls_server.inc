<?php
/*
 * TLS test server for the phpt suite. Runs in a child process on stock PHP
 * (no fiberio), so the server side is plain ext/openssl.
 *
 * argv[1]: PEM file with certificate and private key.
 * Prints "host:port\n" on stdout, serves until stdin closes (or 60 s).
 *
 * Commands, one per line:
 *   PING <x>   reply "pong:<x>\n" after 300 ms
 *   ECHO <n>   read n raw bytes, reply md5(bytes) . "\n"
 *   SEND <n>   reply n bytes of tls_payload(n)
 *   SILENT     never reply
 *   CLOSE      close the connection (sends close_notify)
 */

function tls_payload(int $n): string
{
    return substr(str_repeat(hash('sha256', 'fiberio') . "\n", intdiv($n, 65) + 1), 0, $n);
}

if (realpath($_SERVER['SCRIPT_FILENAME'] ?? '') !== __FILE__) {
    return;
}

$ctx = stream_context_create(['ssl' => [
    'local_cert' => $argv[1],
    'verify_peer' => false,
    'verify_peer_name' => false,
]]);

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr, STREAM_SERVER_BIND | STREAM_SERVER_LISTEN, $ctx);
if ($srv === false) {
    fwrite(STDERR, "server: $errstr\n");
    exit(1);
}
stream_set_blocking($srv, false);
stream_set_blocking(STDIN, false);
fwrite(STDOUT, stream_socket_get_name($srv, false) . "\n");
fflush(STDOUT);

$conns = [];
$end = microtime(true) + 60;

while (microtime(true) < $end) {
    $read = [$srv, STDIN];
    $write = [];
    foreach ($conns as $id => $c) {
        if ($c['state'] === 'hs' || $c['state'] === 'read' || $c['state'] === 'body') {
            $read[$id] = $c['s'];
        }
        if ($c['out'] !== '') {
            $write[$id] = $c['s'];
        }
    }
    $except = null;
    @stream_select($read, $write, $except, 0, 10000);

    if (in_array(STDIN, $read, true)) {
        if (fread(STDIN, 1) === '' && feof(STDIN)) {
            break;
        }
    }

    while ($s = @stream_socket_accept($srv, 0)) {
        stream_set_blocking($s, false);
        $conns[] = ['s' => $s, 'state' => 'hs', 'in' => '', 'out' => '', 'at' => null, 'need' => 0, 'reply' => ''];
    }

    $now = microtime(true);
    foreach ($conns as $id => &$c) {
        if ($c['state'] === 'hs') {
            $r = @stream_socket_enable_crypto($c['s'], true, STREAM_CRYPTO_METHOD_TLS_SERVER);
            if ($r === true) {
                $c['state'] = 'read';
            } elseif ($r === false) {
                $c['state'] = 'dead';
            }
            continue;
        }

        if ($c['state'] === 'read' || $c['state'] === 'body') {
            $chunk = @fread($c['s'], 1 << 16);
            if ($chunk === false || ($chunk === '' && feof($c['s']))) {
                $c['state'] = 'dead';
                continue;
            }
            $c['in'] .= $chunk;
        }

        while ($c['state'] === 'read' && ($p = strpos($c['in'], "\n")) !== false) {
            $line = substr($c['in'], 0, $p);
            $c['in'] = (string) substr($c['in'], $p + 1);
            [$cmd, $arg] = array_pad(explode(' ', $line, 2), 2, '');
            switch ($cmd) {
                case 'PING':
                    $c['reply'] = "pong:$arg\n";
                    $c['at'] = $now + 0.3;
                    break;
                case 'ECHO':
                    $c['need'] = (int) $arg;
                    $c['state'] = 'body';
                    break;
                case 'SEND':
                    $c['out'] .= tls_payload((int) $arg);
                    break;
                case 'SILENT':
                    break;
                case 'CLOSE':
                    $c['state'] = 'close';
                    break;
            }
        }

        if ($c['state'] === 'body' && strlen($c['in']) >= $c['need']) {
            $c['out'] .= md5(substr($c['in'], 0, $c['need'])) . "\n";
            $c['in'] = (string) substr($c['in'], $c['need']);
            $c['state'] = 'read';
        }

        if ($c['at'] !== null && $now >= $c['at']) {
            $c['out'] .= $c['reply'];
            $c['at'] = null;
        }

        if ($c['out'] !== '') {
            $n = @fwrite($c['s'], $c['out']);
            if ($n === false) {
                $c['state'] = 'dead';
                continue;
            }
            $c['out'] = (string) substr($c['out'], $n);
        }

        if ($c['state'] === 'close' && $c['out'] === '') {
            $c['state'] = 'dead';
        }
    }
    unset($c);

    foreach ($conns as $id => $c) {
        if ($c['state'] === 'dead') {
            @fclose($c['s']);
            unset($conns[$id]);
        }
    }
}
