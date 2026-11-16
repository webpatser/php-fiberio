<?php
/*
 * TCP proxy in front of the TLS test server that leaves a partial TLS record
 * pending on the client side right after a TLS 1.3 handshake. Runs in a child
 * process on stock PHP (no fiberio), parses TLS record headers in both
 * directions and never decrypts anything.
 *
 * argv[1]: upstream "host:port" (a TlsServer).
 * Prints "host:port\n" on stdout, serves until stdin closes (or 60 s).
 *
 * Once the client has sent its first application data record (type 23: the
 * TLS 1.3 client Finished), the first server record that follows (a session
 * ticket) is forwarded without its last byte. That byte is held back until
 * the client sends anything else; from then on the proxy is transparent.
 */

final class TlsSplitProxy
{
    public readonly string $addr;
    private $proc = null;
    private array $pipes = [];

    public function __construct(string $upstream)
    {
        $this->proc = proc_open(
            [PHP_BINARY, '-n', __FILE__, $upstream],
            [0 => ['pipe', 'r'], 1 => ['pipe', 'w'], 2 => ['pipe', 'w']],
            $this->pipes,
        );
        if (!is_resource($this->proc)) {
            throw new RuntimeException('could not start the TLS split proxy');
        }
        $addr = trim((string) fgets($this->pipes[1]));
        if ($addr === '') {
            throw new RuntimeException('TLS split proxy: ' . stream_get_contents($this->pipes[2]));
        }
        $this->addr = $addr;
    }

    public function stop(): void
    {
        if ($this->proc === null) {
            return;
        }
        fclose($this->pipes[0]);
        fclose($this->pipes[1]);
        fclose($this->pipes[2]);
        proc_close($this->proc);
        $this->proc = null;
    }

    public function __destruct()
    {
        $this->stop();
    }
}

if (realpath($_SERVER['SCRIPT_FILENAME'] ?? '') !== __FILE__) {
    return;
}

/** Splits complete TLS records off the front of $buf. Returns list<string>. */
function split_records(string &$buf): array
{
    $out = [];
    while (strlen($buf) >= 5) {
        $len = 5 + unpack('n', $buf, 3)[1];
        if (strlen($buf) < $len) {
            break;
        }
        $out[] = substr($buf, 0, $len);
        $buf = (string) substr($buf, $len);
    }
    return $out;
}

$srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
if ($srv === false) {
    fwrite(STDERR, "proxy: $errstr\n");
    exit(1);
}
stream_set_blocking($srv, false);
stream_set_blocking(STDIN, false);
fwrite(STDOUT, stream_socket_get_name($srv, false) . "\n");
fflush(STDOUT);

$pairs = [];
$end = microtime(true) + 60;

while (microtime(true) < $end) {
    $read = [$srv, STDIN];
    foreach ($pairs as $id => $p) {
        $read["c$id"] = $p['c'];
        $read["u$id"] = $p['u'];
    }
    $write = $except = null;
    @stream_select($read, $write, $except, 0, 10000);

    if (in_array(STDIN, $read, true) && fread(STDIN, 1) === '' && feof(STDIN)) {
        break;
    }

    while ($c = @stream_socket_accept($srv, 0)) {
        $u = stream_socket_client('tcp://' . $argv[1], $errno, $errstr, 5);
        if ($u === false) {
            fclose($c);
            continue;
        }
        stream_set_blocking($c, true);
        stream_set_blocking($u, true);
        // phase: 0 handshake, 1 split the next server record, 2 holding, 3 transparent
        $pairs[] = ['c' => $c, 'u' => $u, 'cbuf' => '', 'ubuf' => '', 'phase' => 0, 'held' => ''];
    }

    foreach ($pairs as $id => &$p) {
        $dead = false;

        if (in_array($p['c'], $read, true)) {
            $data = fread($p['c'], 65536);
            if ($data === '' || $data === false) {
                $dead = true;
            } else {
                if ($p['phase'] === 2) {
                    fwrite($p['c'], $p['held']);
                    $p['held'] = '';
                    $p['phase'] = 3;
                }
                if ($p['phase'] === 0) {
                    $p['cbuf'] .= $data;
                    foreach (split_records($p['cbuf']) as $rec) {
                        if (ord($rec[0]) === 23) {
                            $p['phase'] = 1;
                        }
                    }
                }
                fwrite($p['u'], $data);
            }
        }

        if (!$dead && in_array($p['u'], $read, true)) {
            $data = fread($p['u'], 65536);
            if ($data === '' || $data === false) {
                $dead = true;
            } elseif ($p['phase'] === 1) {
                $p['ubuf'] .= $data;
                $recs = split_records($p['ubuf']);
                if ($recs !== []) {
                    $first = array_shift($recs);
                    fwrite($p['c'], substr($first, 0, -1));
                    $p['held'] = substr($first, -1) . implode('', $recs) . $p['ubuf'];
                    $p['ubuf'] = '';
                    $p['phase'] = 2;
                }
            } elseif ($p['phase'] === 2) {
                $p['held'] .= $data;
            } else {
                fwrite($p['c'], $data);
            }
        }

        if ($dead) {
            if ($p['held'] !== '') {
                @fwrite($p['c'], $p['held']);
            }
            fclose($p['c']);
            fclose($p['u']);
            unset($pairs[$id]);
        }
    }
    unset($p);
}
