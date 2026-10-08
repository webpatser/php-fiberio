<?php
/*
 * TLS test server for the phpt suite. Runs in a child process on stock PHP
 * (no fiberio), so the server side is plain ext/openssl.
 *
 * argv[1]: PEM file with certificate and private key.
 * argv[2]: optional PEM served instead when the client sends SNI "sni.test".
 * Prints "host:port\n" on stdout, serves until stdin closes (or 60 s).
 *
 * Commands, one per line:
 *   PING <x>   reply "pong:<x>\n" after 300 ms
 *   ECHO <n>   read n raw bytes, reply md5(bytes) . "\n"
 *   SEND <n>   reply n bytes of tls_payload(n)
 *   SILENT     never reply
 *   CLOSE      close the connection (sends close_notify)
 *
 * HTTP mode: a first line "GET <path> HTTP/1.x" (or HEAD) reads the request
 * headers and, after 300 ms, answers "HTTP/1.1 200 OK" with Connection:
 * close and the body tls_http_body(<path>, <Host header>), then closes.
 */

function tls_payload(int $n): string
{
    return substr(str_repeat(hash('sha256', 'fiberio') . "\n", intdiv($n, 65) + 1), 0, $n);
}

function tls_http_body(string $path, string $host): string
{
    return "path=$path host=$host\n";
}

if (realpath($_SERVER['SCRIPT_FILENAME'] ?? '') !== __FILE__) {
    return;
}

$sslOpts = [
    'local_cert' => $argv[1],
    'verify_peer' => false,
    'verify_peer_name' => false,
];
if (isset($argv[2])) {
    $sslOpts['SNI_server_certs'] = ['sni.test' => $argv[2]];
}
$ctx = stream_context_create(['ssl' => $sslOpts]);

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
        if (in_array($c['state'], ['hs', 'read', 'body', 'http'], true)) {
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
        $conns[] = ['s' => $s, 'state' => 'hs', 'in' => '', 'out' => '', 'at' => null, 'need' => 0, 'reply' => '', 'http' => null];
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

        if ($c['state'] === 'read' || $c['state'] === 'body' || $c['state'] === 'http') {
            $chunk = @fread($c['s'], 1 << 16);
            if ($chunk === false || ($chunk === '' && feof($c['s']))) {
                $c['state'] = 'dead';
                continue;
            }
            $c['in'] .= $chunk;
        }

        while (($c['state'] === 'read' || $c['state'] === 'http') && ($p = strpos($c['in'], "\n")) !== false) {
            $line = substr($c['in'], 0, $p);
            $c['in'] = (string) substr($c['in'], $p + 1);
            if ($c['state'] === 'http') {
                $line = rtrim($line, "\r");
                if ($line === '') {
                    $body = tls_http_body($c['http']['path'], $c['http']['host']);
                    $c['reply'] = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " . strlen($body)
                        . "\r\nConnection: close\r\n\r\n" . ($c['http']['head'] ? '' : $body);
                    $c['at'] = $now + 0.3;
                    $c['state'] = 'http_reply';
                } elseif (stripos($line, 'host:') === 0) {
                    $c['http']['host'] = trim(substr($line, 5));
                }
                continue;
            }
            if (preg_match('~^(GET|HEAD) (\S+) HTTP/1\.[01]\r?$~', $line, $m)) {
                $c['http'] = ['path' => $m[2], 'host' => '', 'head' => $m[1] === 'HEAD'];
                $c['state'] = 'http';
                continue;
            }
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

        if (($c['state'] === 'close' || ($c['state'] === 'http_reply' && $c['at'] === null)) && $c['out'] === '') {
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
