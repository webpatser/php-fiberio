<?php

/**
 * Shared helpers for the pdo_mysql integration phpt (tests/1*.phpt).
 *
 * Servers come from the environment, with defaults for the fledge-fiber
 * docker-compose ports:
 *
 *   mysql:   FIBERIO_MYSQL_HOST (127.0.0.1), FIBERIO_MYSQL_PORT (13306),
 *            FIBERIO_MYSQL_USER (fledge), FIBERIO_MYSQL_PASSWORD (fledge),
 *            FIBERIO_MYSQL_DB (fledge_test)
 *   mariadb: FIBERIO_MARIADB_* with the same keys, port 13307, every other
 *            key falling back to its FIBERIO_MYSQL_* value
 *   socket:  FIBERIO_MYSQL_SOCKET (first existing of the usual paths),
 *            FIBERIO_MYSQL_SOCKET_USER ($USER), FIBERIO_MYSQL_SOCKET_PASSWORD
 *            (empty), FIBERIO_MYSQL_SOCKET_DB (none)
 *
 * A test skips when its server is not reachable, or always when
 * FIBERIO_SKIP_DB is set. The scheduler is the
 * stream_select() TestLoop from inc/loop.inc; no Revolt, no Composer.
 */

require_once __DIR__ . '/inc/loop.inc';

function fiberio_env(string $key, ?string $fallbackKey, string $default): string
{
    $v = getenv($key);
    if ($v !== false && $v !== '') {
        return $v;
    }
    if ($fallbackKey !== null) {
        $v = getenv($fallbackKey);
        if ($v !== false && $v !== '') {
            return $v;
        }
    }

    return $default;
}

/** @return array{dsn: string, user: string, password: string} */
function fiberio_mysql_config(string $server): array
{
    if ($server === 'socket') {
        $socket = getenv('FIBERIO_MYSQL_SOCKET') ?: '';
        if ($socket === '') {
            foreach (['/tmp/mysql.sock', '/var/run/mysqld/mysqld.sock', '/run/mysqld/mysqld.sock'] as $path) {
                if (file_exists($path)) {
                    $socket = $path;
                    break;
                }
            }
        }
        $db = getenv('FIBERIO_MYSQL_SOCKET_DB') ?: '';

        return [
            'dsn' => "mysql:unix_socket=$socket" . ($db !== '' ? ";dbname=$db" : ''),
            'user' => fiberio_env('FIBERIO_MYSQL_SOCKET_USER', 'USER', 'root'),
            'password' => (string) getenv('FIBERIO_MYSQL_SOCKET_PASSWORD'),
            'socket' => $socket,
        ];
    }

    $p = $server === 'mariadb' ? 'FIBERIO_MARIADB_' : 'FIBERIO_MYSQL_';
    $port = $server === 'mariadb' ? '13307' : '13306';
    $host = fiberio_env($p . 'HOST', 'FIBERIO_MYSQL_HOST', '127.0.0.1');

    return [
        'dsn' => sprintf(
            'mysql:host=%s;port=%s;dbname=%s',
            $host,
            fiberio_env($p . 'PORT', null, $port),
            fiberio_env($p . 'DB', 'FIBERIO_MYSQL_DB', 'fledge_test'),
        ),
        'user' => fiberio_env($p . 'USER', 'FIBERIO_MYSQL_USER', 'fledge'),
        'password' => fiberio_env($p . 'PASSWORD', 'FIBERIO_MYSQL_PASSWORD', 'fledge'),
    ];
}

function fiberio_pdo(string $server, array $options = []): PDO
{
    $c = fiberio_mysql_config($server);

    return new PDO($c['dsn'], $c['user'], $c['password'], $options + [
        PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
        PDO::ATTR_TIMEOUT => 5,
    ]);
}

/** SKIPIF body: dies with "skip ..." unless the server answers. */
function fiberio_mysql_skipif(string $server): void
{
    if (PHP_ZTS) {
        die('skip NTS only');
    }
    if (getenv('FIBERIO_SKIP_DB')) {
        die('skip FIBERIO_SKIP_DB is set');
    }
    if (!extension_loaded('pdo_mysql')) {
        die('skip pdo_mysql not loaded');
    }
    if ($server === 'socket' && fiberio_mysql_config('socket')['socket'] === '') {
        die('skip no mysql unix socket found');
    }
    try {
        $pdo = fiberio_pdo($server, [PDO::ATTR_TIMEOUT => 2]);
        $pdo->query('SELECT 1');
    } catch (Throwable $e) {
        die("skip $server not reachable: " . $e->getMessage());
    }
}

/** Server flavour as reported by VERSION(), for a log line that is stable per run. */
function fiberio_flavour(PDO $pdo): string
{
    return str_contains(strtolower((string) $pdo->query('SELECT VERSION()')->fetchColumn()), 'mariadb')
        ? 'mariadb' : 'mysql';
}

/**
 * Case 1: two fibers each run SELECT SLEEP(1) on their own connection.
 * Returns the wall time of the query phase. With $connectInFiber the PDO
 * connect also runs inside the fiber (and so through the waiter).
 */
function fiberio_sleep_pair(string $server, bool $hook, bool $connectInFiber = false): float
{
    if ($hook) {
        FiberIo\enable(TestLoop::waiter(...));
    }
    $pdos = $connectInFiber ? [null, null] : [fiberio_pdo($server), fiberio_pdo($server)];
    $results = [];

    $start = microtime(true);
    $fibers = [];
    foreach ([0, 1] as $i) {
        $fibers[] = new Fiber(function () use ($i, $server, &$pdos, &$results): void {
            $pdos[$i] ??= fiberio_pdo($server);
            $results[$i] = $pdos[$i]->query('SELECT SLEEP(1) AS s')->fetchColumn();
        });
    }
    TestLoop::run($fibers, 10.0);
    $elapsed = microtime(true) - $start;

    if ($hook) {
        FiberIo\disable();
    }
    ksort($results);
    if ($results !== [0 => 0, 1 => 0] && $results !== [0 => '0', 1 => '0']) {
        throw new RuntimeException('unexpected SLEEP results: ' . var_export($results, true));
    }

    return $elapsed;
}

/** Runs $fn, returns ['class', code, errorInfo, message, warnings] for what it threw. */
function fiberio_capture(callable $fn): array
{
    $warnings = [];
    set_error_handler(function (int $no, string $msg) use (&$warnings): bool {
        // mysqlnd puts the PID into some warnings.
        $warnings[] = preg_replace('/PID=\d+/', 'PID=%d', $msg);
        return true;
    });
    try {
        $fn();
        $out = ['no exception'];
    } catch (Throwable $e) {
        $out = [
            $e::class,
            $e->getCode(),
            $e instanceof PDOException ? $e->errorInfo : null,
            $e->getMessage(),
            $e->getPrevious() === null ? null : [$e->getPrevious()::class, $e->getPrevious()->getMessage()],
        ];
    } finally {
        restore_error_handler();
    }
    $out[] = $warnings;

    return $out;
}

/**
 * Case 3a: the connection is killed while idle, then queried.
 * Returns what the query threw. With the hook, the query runs in a fiber.
 */
function fiberio_kill_idle(string $server, bool $hook): array
{
    if ($hook) {
        FiberIo\enable(TestLoop::waiter(...));
    }
    $victim = fiberio_pdo($server);
    $killer = fiberio_pdo($server);
    $id = (int) $victim->query('SELECT CONNECTION_ID()')->fetchColumn();
    $killer->exec("KILL CONNECTION $id");
    usleep(200_000); // let the server close the socket

    $result = null;
    $fiber = new Fiber(function () use ($victim, &$result): void {
        $result = fiberio_capture(fn () => $victim->query('SELECT 1')->fetchColumn());
    });
    TestLoop::run([$fiber], 10.0);

    if ($hook) {
        FiberIo\disable();
    }

    return $result;
}

/**
 * Case 3b: the connection is killed by a forked process while it waits for
 * SELECT SLEEP(5). The fork happens before any connection exists, so the
 * child shares no socket with the parent. Returns [what the query threw,
 * seconds the query ran, ticks another fiber completed meanwhile].
 */
function fiberio_kill_running(string $server, bool $hook): array
{
    $marker = 'fiberio_kill_' . bin2hex(random_bytes(6));
    $pid = pcntl_fork();
    if ($pid === -1) {
        throw new RuntimeException('fork failed');
    }
    if ($pid === 0) {
        $code = 1;
        try {
            $pdo = fiberio_pdo($server);
            $end = microtime(true) + 5;
            while (microtime(true) < $end) {
                $id = $pdo->query(
                    "SELECT ID FROM information_schema.PROCESSLIST WHERE INFO LIKE '%$marker%' AND INFO NOT LIKE '%PROCESSLIST%'"
                )->fetchColumn();
                if ($id) {
                    usleep(200_000);
                    $pdo->exec('KILL CONNECTION ' . (int) $id);
                    $code = 0;
                    break;
                }
                usleep(50_000);
            }
        } catch (Throwable) {
        }
        exit($code);
    }

    if ($hook) {
        FiberIo\enable(TestLoop::waiter(...));
    }
    $victim = fiberio_pdo($server);
    $result = null;
    $ran = 0.0;
    $ticks = 0;
    $fiber = new Fiber(function () use ($victim, $marker, &$result, &$ran): void {
        $t = microtime(true);
        $result = fiberio_capture(fn () => $victim->query("SELECT SLEEP(5) /* $marker */")->fetchColumn());
        $ran = microtime(true) - $t;
    });
    $ticker = new Fiber(function () use ($fiber, &$ticks): void {
        // Only advances while the query fiber is parked in the waiter.
        while (!$fiber->isTerminated()) {
            $ticks++;
            Fiber::suspend();
        }
    });
    $fiber->start();
    $ticker->start();
    $end = microtime(true) + 10;
    while (!$fiber->isTerminated() && microtime(true) < $end) {
        if ($ticker->isSuspended()) {
            $ticker->resume();
        }
        TestLoop::once(0.01);
    }
    if ($ticker->isSuspended()) {
        $ticker->resume();
    }

    if ($hook) {
        FiberIo\disable();
    }
    pcntl_waitpid($pid, $status);
    if (pcntl_wexitstatus($status) !== 0) {
        throw new RuntimeException('killer child did not find the query');
    }

    return [$result, $ran, $ticks];
}

/** The 10k-row parity query: mixed types, NULLs, row sizes from 0 to ~600 bytes. */
const FIBERIO_PARITY_SQL = <<<'SQL'
SELECT n,
       MD5(n) AS h,
       RPAD('', n % 600, CHAR(65 + n % 26)) AS pad,
       IF(n % 7 = 0, NULL, n * 1.25) AS f,
       CAST(n / 3 AS DECIMAL(12, 4)) AS d,
       DATE_ADD('2026-01-01', INTERVAL n MINUTE) AS ts
FROM (
    SELECT a.d + b.d * 10 + c.d * 100 + e.d * 1000 AS n
    FROM (SELECT 0 d UNION ALL SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3 UNION ALL SELECT 4
          UNION ALL SELECT 5 UNION ALL SELECT 6 UNION ALL SELECT 7 UNION ALL SELECT 8 UNION ALL SELECT 9) a,
         (SELECT 0 d UNION ALL SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3 UNION ALL SELECT 4
          UNION ALL SELECT 5 UNION ALL SELECT 6 UNION ALL SELECT 7 UNION ALL SELECT 8 UNION ALL SELECT 9) b,
         (SELECT 0 d UNION ALL SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3 UNION ALL SELECT 4
          UNION ALL SELECT 5 UNION ALL SELECT 6 UNION ALL SELECT 7 UNION ALL SELECT 8 UNION ALL SELECT 9) c,
         (SELECT 0 d UNION ALL SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3 UNION ALL SELECT 4
          UNION ALL SELECT 5 UNION ALL SELECT 6 UNION ALL SELECT 7 UNION ALL SELECT 8 UNION ALL SELECT 9) e
) t
WHERE n >= ?
ORDER BY n
SQL;

/**
 * Case 4: md5(serialize(rows)) of the 10k-row result for one fetch mode.
 * Modes: 'text' (query), 'binary' (native prepare), 'unbuffered'.
 */
function fiberio_parity_rows(PDO $pdo, string $mode): string
{
    if ($mode === 'binary') {
        $pdo->setAttribute(PDO::ATTR_EMULATE_PREPARES, false);
    }
    if ($mode === 'unbuffered') {
        $pdo->setAttribute(Pdo\Mysql::ATTR_USE_BUFFERED_QUERY, false);
    }
    $stmt = $pdo->prepare(FIBERIO_PARITY_SQL);
    $stmt->execute([0]);
    $rows = $stmt->fetchAll(PDO::FETCH_ASSOC);
    $stmt->closeCursor();
    if (count($rows) !== 10000) {
        throw new RuntimeException('expected 10000 rows, got ' . count($rows));
    }

    return md5(serialize($rows));
}

/**
 * Returns mode => md5 for each mode, every mode on its own connection.
 * With the hook, all modes run concurrently in their own fibers.
 */
function fiberio_parity(string $server, bool $hook): array
{
    $modes = ['text', 'binary', 'unbuffered'];
    if ($hook) {
        FiberIo\enable(TestLoop::waiter(...));
    }
    $out = [];
    $fibers = [];
    foreach ($modes as $mode) {
        $fibers[] = new Fiber(function () use ($server, $mode, &$out): void {
            $out[$mode] = fiberio_parity_rows(fiberio_pdo($server), $mode);
        });
    }
    TestLoop::run($fibers, 30.0);
    if ($hook) {
        FiberIo\disable();
    }
    ksort($out);

    return $out;
}

/**
 * Waiter-exception chaining: the waiter throws while a pdo_mysql query in
 * a fiber waits for its result. Returns what the query threw.
 */
function fiberio_waiter_throws(string $server): array
{
    $throw = false;
    FiberIo\enable(function ($stream, int $events, ?float $timeout) use (&$throw): bool {
        if ($throw) {
            throw new LogicException('waiter gave up');
        }
        return TestLoop::waiter($stream, $events, $timeout);
    });

    $result = null;
    $fiber = new Fiber(function () use ($server, &$throw, &$result): void {
        $pdo = fiberio_pdo($server);
        $throw = true;
        $result = fiberio_capture(fn () => $pdo->query('SELECT SLEEP(1)')->fetchColumn());
    });
    TestLoop::run([$fiber], 10.0);
    FiberIo\disable();

    return $result;
}

/*
 * Case 2: pdo_mysql over TLS. FIBERIO_MYSQL_SSL_CA points at the CA that
 * signed the server certificate (mysql:8 writes it to /var/lib/mysql/ca.pem);
 * the verify-against-the-server-CA test skips without it.
 */

/** SKIPIF body for the TLS cases. */
function fiberio_mysql_tls_skipif(string $server, bool $needServerCa = false): void
{
    if (!extension_loaded('openssl')) {
        die('skip ext/openssl not loaded');
    }
    ob_start();
    phpinfo(INFO_MODULES);
    if (!preg_match('/^TLS => enabled$/m', (string) ob_get_clean())) {
        die('skip fiberio built without TLS');
    }
    if ($needServerCa && !is_file((string) getenv('FIBERIO_MYSQL_SSL_CA'))) {
        die('skip FIBERIO_MYSQL_SSL_CA does not name the server CA file');
    }
    fiberio_mysql_skipif($server);
    try {
        $pdo = fiberio_pdo($server, fiberio_tls_options(false));
        if (fiberio_ssl_cipher($pdo) === '') {
            die("skip $server does not negotiate TLS");
        }
    } catch (Throwable $e) {
        die("skip $server has no TLS: " . $e->getMessage());
    }
}

/** An unrelated self-signed CA, as a valid PEM for PDO's SSL_CA. */
function fiberio_unrelated_ca(): string
{
    require_once __DIR__ . '/inc/tls.inc';

    return tls_make_cert()[1];
}

function fiberio_tls_options(bool $verify, ?string $ca = null): array
{
    return [
        Pdo\Mysql::ATTR_SSL_CA => $ca ?? fiberio_unrelated_ca(),
        Pdo\Mysql::ATTR_SSL_VERIFY_SERVER_CERT => $verify,
    ];
}

function fiberio_ssl_cipher(PDO $pdo): string
{
    return (string) $pdo->query("SHOW SESSION STATUS LIKE 'Ssl_cipher'")->fetch(PDO::FETCH_NUM)[1];
}

/**
 * Two fibers, each on its own TLS connection (connect included), run
 * SELECT SLEEP(1). Returns [wall time, ciphers, waiter calls].
 */
function fiberio_tls_sleep_pair(string $server, bool $hook): array
{
    if ($hook) {
        FiberIo\enable(TestLoop::waiter(...));
    }
    $calls = TestLoop::$calls;
    $ciphers = [];
    $start = microtime(true);
    $fibers = [];
    foreach ([0, 1] as $i) {
        $fibers[] = new Fiber(function () use ($i, $server, &$ciphers): void {
            $pdo = fiberio_pdo($server, fiberio_tls_options(false));
            $ciphers[$i] = fiberio_ssl_cipher($pdo);
            $pdo->query('SELECT SLEEP(1)')->fetchColumn();
        });
    }
    TestLoop::run($fibers, 15.0);
    $elapsed = microtime(true) - $start;
    if ($hook) {
        FiberIo\disable();
    }
    ksort($ciphers);

    return [$elapsed, $ciphers, TestLoop::$calls - $calls];
}

/** Connects with verify_server_cert=true and $ca; returns what happened. */
function fiberio_tls_verify(string $server, bool $hook, string $ca): array
{
    if ($hook) {
        FiberIo\enable(TestLoop::waiter(...));
    }
    $result = null;
    $fiber = new Fiber(function () use ($server, $ca, &$result): void {
        $result = fiberio_capture(function () use ($server, $ca): void {
            fiberio_ssl_cipher(fiberio_pdo($server, fiberio_tls_options(true, $ca)));
        });
    });
    TestLoop::run([$fiber], 15.0);
    if ($hook) {
        FiberIo\disable();
    }

    return $result;
}

/**
 * Error handling isolation: $n fibers connect at once. The PDO constructor
 * runs in an EH_THROW region and parks in the waiter mid-connect. Returns
 * [connections opened, probes while connects were parked, probe after].
 */
function fiberio_connect_error_handling(string $server, int $n): array
{
    FiberIo\enable(TestLoop::waiter(...));
    $pdos = [];
    $fibers = [];
    for ($i = 0; $i < $n; $i++) {
        $fibers[] = new Fiber(function () use ($server, &$pdos): void {
            $pdos[] = fiberio_pdo($server);
        });
    }
    $during = [];
    TestLoop::run($fibers, 15.0, function () use (&$during): void {
        if (TestLoop::$waits !== []) {
            $during[] = eh_probe();
        }
    });
    FiberIo\disable();

    return [count($pdos), array_values(array_unique($during)), count($during) > 0, eh_probe()];
}
