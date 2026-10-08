<?php

/**
 * @generate-class-entries
 * @generate-function-entries
 */

namespace FiberIo {
    /**
     * Event bit passed to the waiter: wait until the stream is readable.
     *
     * @var int
     * @cvalue FIBERIO_READABLE
     */
    const READABLE = UNKNOWN;

    /**
     * Event bit passed to the waiter: wait until the stream is writable.
     *
     * @var int
     * @cvalue FIBERIO_WRITABLE
     */
    const WRITABLE = UNKNOWN;

    /**
     * Hook bit for enable(): park the fiber instead of blocking in sleep(),
     * usleep(), time_nanosleep() and time_sleep_until().
     *
     * @var int
     * @cvalue FIBERIO_HOOK_SLEEP
     */
    const HOOK_SLEEP = UNKNOWN;

    /**
     * Hook bit for enable(): resolve host names off the main thread.
     *
     * @var int
     * @cvalue FIBERIO_HOOK_DNS
     */
    const HOOK_DNS = UNKNOWN;

    /**
     * Hook bit for enable(): also hook the ssl:// and tls:// transports.
     *
     * @var int
     * @cvalue FIBERIO_HOOK_SSL
     */
    const HOOK_SSL = UNKNOWN;

    /**
     * All hook bits.
     *
     * @var int
     * @cvalue FIBERIO_HOOK_ALL
     */
    const HOOK_ALL = UNKNOWN;

    /**
     * The hooks enable() uses when $hooks is omitted: HOOK_DNS | HOOK_SSL.
     * HOOK_SLEEP is opt-in, since the timer calls it adds pass a null stream.
     *
     * @var int
     * @cvalue FIBERIO_HOOK_DEFAULT
     */
    const HOOK_DEFAULT = UNKNOWN;

    /**
     * Replace the tcp:// and unix:// stream transports with fiber-aware ones.
     *
     * The waiter is called as `$waiter(?resource $stream, int $events, ?float $timeout): bool`
     * whenever a socket operation would block inside a live fiber. It must suspend the
     * current fiber until the stream is ready (return true) or the timeout expires
     * (return false). A timer wait passes a null stream and events 0: return false
     * once the timeout elapsed, true when woken early. $hooks is a bitmask of the
     * HOOK_* constants selecting the optional hooks; it defaults to
     * HOOK_DEFAULT (DNS and SSL), pass HOOK_ALL to also hook sleeps. Calling enable() again swaps
     * the waiter and the hooks.
     */
    function enable(callable $waiter, int $hooks = \FiberIo\HOOK_DEFAULT): void {}

    /**
     * Restore the transports that were active before enable(). Streams opened while
     * enabled keep working; they block in poll() from now on.
     */
    function disable(): void {}

    function enabled(): bool {}
}
