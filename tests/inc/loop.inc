<?php

/**
 * Minimal fiber scheduler for the phpt suite: a FiberIo waiter backed by
 * stream_select(), plus a run loop with an optional per-tick callback.
 * Fibers are held through WeakReference so a test can destroy a suspended one.
 */
final class TestLoop
{
    /** @var array<int, array{0: resource|null, 1: int, 2: ?float, 3: WeakReference, 4: int}> */
    public static array $waits = [];
    public static int $calls = 0;
    /** @var list<?float> */
    public static array $timeouts = [];
    private static int $seq = 0;

    /**
     * @param resource|null $stream null (with $events 0) for a timer wait,
     *                              resumed with false once $timeout elapsed.
     */
    public static function waiter($stream, int $events, ?float $timeout): bool
    {
        self::$calls++;
        self::$timeouts[] = $timeout;
        // No local holding the fiber: its own suspended frame would keep it
        // alive and a test could not destroy it by dropping its reference.
        $id = spl_object_id(Fiber::getCurrent());
        self::$waits[$id] = [
            $stream,
            $events,
            $timeout === null ? null : microtime(true) + $timeout,
            WeakReference::create(Fiber::getCurrent()),
            ++self::$seq,
        ];

        try {
            return Fiber::suspend();
        } finally {
            unset(self::$waits[$id]);
        }
    }

    /** @param list<Fiber> $fibers */
    public static function run(array $fibers, float $max = 5.0, ?Closure $tick = null): void
    {
        $end = microtime(true) + $max;
        foreach ($fibers as $fiber) {
            if (!$fiber->isStarted()) {
                $fiber->start();
            }
        }

        while (microtime(true) < $end) {
            $alive = false;
            foreach ($fibers as $fiber) {
                $alive = $alive || !$fiber->isTerminated();
            }
            if (!$alive) {
                return;
            }
            if ($tick !== null) {
                $tick();
            }
            self::once(0.005);
        }
    }

    public static function once(float $wait): void
    {
        $read = $write = [];
        foreach (self::$waits as $id => [$stream, $events]) {
            if ($stream === null) {
                continue; // timer wait, resumed by its deadline below
            }
            if ($events & FiberIo\READABLE) {
                $read[$id] = $stream;
            }
            if ($events & FiberIo\WRITABLE) {
                $write[$id] = $stream;
            }
        }

        $ready = [];
        if ($read || $write) {
            $except = null;
            if (@stream_select($read, $write, $except, 0, (int) ($wait * 1e6)) > 0) {
                foreach ($read + $write as $id => $_) {
                    $ready[$id] = true;
                }
            }
        } else {
            usleep((int) ($wait * 1e6));
        }

        $now = microtime(true);
        $resume = [];
        foreach (self::$waits as $id => [, , $deadline, $ref, $seq]) {
            if (isset($ready[$id])) {
                $resume[] = [$id, $seq, true];
            } elseif ($deadline !== null && $now >= $deadline) {
                $resume[] = [$id, $seq, false];
            }
        }

        foreach ($resume as [$id, $seq, $value]) {
            // Skip a fiber that already moved on to a newer wait.
            if (!isset(self::$waits[$id]) || self::$waits[$id][4] !== $seq) {
                continue;
            }
            $fiber = self::$waits[$id][3]->get();
            if ($fiber !== null && $fiber->isSuspended()) {
                $fiber->resume($value);
            }
        }
    }
}

/** A connected client/server pair on 127.0.0.1, both ends as returned by PHP. */
function tcp_pair(): array
{
    $srv = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
    if ($srv === false) {
        throw new RuntimeException("server: $errstr");
    }
    $addr = stream_socket_get_name($srv, false);
    $client = stream_socket_client("tcp://$addr", $errno, $errstr, 2);
    if ($client === false) {
        throw new RuntimeException("client: $errstr");
    }
    $server = stream_socket_accept($srv, 2);
    fclose($srv);

    return [$client, $server];
}

/**
 * Raises E_USER_WARNING and a failed fopen() under a fresh error handler.
 * Returns "handler" when both reached it, or what was thrown instead (an
 * EH_THROW region leaking in from a parked fiber turns them into exceptions
 * and bypasses the handler).
 */
function eh_probe(): string
{
    $seen = 0;
    set_error_handler(function () use (&$seen): bool {
        $seen++;

        return true;
    });
    try {
        trigger_error('probe', E_USER_WARNING);
        fopen('/nonexistent/fiberio-probe', 'r');
        $out = $seen === 2 ? 'handler' : "handler saw $seen of 2";
    } catch (Throwable $e) {
        $out = 'thrown ' . $e::class;
    } finally {
        restore_error_handler();
    }

    return $out;
}
