<?php
/*
 * TLS helpers for the phpt suite: a self-signed certificate generated at test
 * time, a stock-PHP TLS server in a child process (tls_server.inc), and a
 * client that records every warning.
 */

require_once __DIR__ . '/loop.inc';
require_once __DIR__ . '/tls_server.inc';

/** SKIPIF helper: returns a skip reason or null. */
function tls_skip_reason(): ?string
{
    if (PHP_ZTS) {
        return 'NTS only';
    }
    if (!extension_loaded('openssl')) {
        return 'ext/openssl not loaded';
    }
    if (!function_exists('proc_open')) {
        return 'proc_open() not available';
    }
    ob_start();
    phpinfo(INFO_MODULES);
    $info = ob_get_clean();
    if (!preg_match('/^TLS => enabled$/m', $info)) {
        return 'fiberio built without TLS';
    }
    $probe = shell_exec(escapeshellarg(PHP_BINARY) . ' -n -r ' . escapeshellarg('echo extension_loaded("openssl") ? 1 : 0;'));
    if (trim((string) $probe) !== '1') {
        return 'php -n has no ext/openssl for the test server';
    }

    return null;
}

/** Writes a self-signed certificate (CN=$cn). Returns [pem, ca]. */
function tls_make_cert(string $cn = 'fiberio.test'): array
{
    static $files = [];
    if (isset($files[$cn])) {
        return $files[$cn];
    }

    $key = openssl_pkey_new(['private_key_type' => OPENSSL_KEYTYPE_EC, 'curve_name' => 'prime256v1']);
    $csr = openssl_csr_new(['commonName' => $cn], $key, ['digest_alg' => 'sha256']);
    $x509 = openssl_csr_sign($csr, null, $key, 2, ['digest_alg' => 'sha256'], random_int(1, PHP_INT_MAX));
    openssl_x509_export($x509, $certPem);
    openssl_pkey_export($key, $keyPem);

    $base = sys_get_temp_dir() . '/fiberio-tls-' . getmypid() . '-' . bin2hex(random_bytes(4));
    file_put_contents("$base.pem", $certPem . $keyPem);
    file_put_contents("$base.crt", $certPem);
    register_shutdown_function(static function () use ($base): void {
        @unlink("$base.pem");
        @unlink("$base.crt");
    });

    return $files[$cn] = ["$base.pem", "$base.crt"];
}

final class TlsServer
{
    public readonly string $addr;
    private $proc = null;
    private array $pipes = [];

    /** @param bool $sni also serve CN=sni.test to clients sending SNI "sni.test" */
    public function __construct(bool $sni = false)
    {
        [$pem] = tls_make_cert();
        $cmd = [PHP_BINARY, '-n', __DIR__ . '/tls_server.inc', $pem];
        if ($sni) {
            $cmd[] = tls_make_cert('sni.test')[0];
        }
        $this->proc = proc_open(
            $cmd,
            [0 => ['pipe', 'r'], 1 => ['pipe', 'w'], 2 => ['pipe', 'w']],
            $this->pipes,
        );
        if (!is_resource($this->proc)) {
            throw new RuntimeException('could not start the TLS server');
        }
        $addr = trim((string) fgets($this->pipes[1]));
        if ($addr === '') {
            throw new RuntimeException('TLS server: ' . stream_get_contents($this->pipes[2]));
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

/**
 * Connects over tcp:// and enables TLS as a client. Returns
 * ['stream' => resource|false, 'crypto' => mixed, 'warnings' => list<string>].
 */
function tls_client(string $addr, array $ssl, bool $blocking = true): array
{
    $warnings = [];
    set_error_handler(static function (int $no, string $str) use (&$warnings): bool {
        $warnings[] = $str;
        return true;
    });

    try {
        $ctx = stream_context_create(['ssl' => $ssl]);
        $s = stream_socket_client("tcp://$addr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
        if ($s === false) {
            return ['stream' => false, 'crypto' => "connect: $errstr", 'warnings' => $warnings];
        }
        if (!$blocking) {
            stream_set_blocking($s, false);
            $end = microtime(true) + 5;
            do {
                $r = stream_socket_enable_crypto($s, true, STREAM_CRYPTO_METHOD_TLS_CLIENT);
                if ($r === 0) {
                    usleep(1000);
                }
            } while ($r === 0 && microtime(true) < $end);
            stream_set_blocking($s, true);
        } else {
            $r = stream_socket_enable_crypto($s, true, STREAM_CRYPTO_METHOD_TLS_CLIENT);
        }

        return ['stream' => $s, 'crypto' => $r, 'warnings' => $warnings];
    } finally {
        restore_error_handler();
    }
}

/**
 * Runs $fn with every warning recorded. Returns [result, list<string>].
 */
function tls_capture(Closure $fn): array
{
    $warnings = [];
    set_error_handler(static function (int $no, string $str) use (&$warnings): bool {
        $warnings[] = $str;
        return true;
    });
    try {
        return [$fn(), $warnings];
    } finally {
        restore_error_handler();
    }
}

/** Reads exactly $n bytes (or until EOF/timeout). */
function tls_read_exact($s, int $n): string
{
    $buf = '';
    while (strlen($buf) < $n) {
        $chunk = fread($s, min(1 << 16, $n - strlen($buf)));
        if ($chunk === false || $chunk === '') {
            if (feof($s) || stream_get_meta_data($s)['timed_out']) {
                break;
            }
            continue;
        }
        $buf .= $chunk;
    }

    return $buf;
}

/** Writes all of $data. */
function tls_write_all($s, string $data): int
{
    $total = 0;
    while ($total < strlen($data)) {
        $n = fwrite($s, substr($data, $total, 1 << 20));
        if ($n === false || $n === 0) {
            break;
        }
        $total += $n;
    }

    return $total;
}

/** Runs $fn inside a fiber driven by TestLoop and returns its result. */
function tls_in_fiber(Closure $fn, float $max = 10.0): mixed
{
    $result = null;
    $fiber = new Fiber(function () use ($fn, &$result): void {
        $result = $fn();
    });
    TestLoop::run([$fiber], $max);
    if (!$fiber->isTerminated()) {
        throw new RuntimeException('fiber did not finish');
    }

    return $result;
}
