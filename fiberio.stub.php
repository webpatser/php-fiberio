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
     * Replace the tcp:// and unix:// stream transports with fiber-aware ones.
     *
     * The waiter is called as `$waiter(resource $stream, int $events, ?float $timeout): bool`
     * whenever a socket operation would block inside a live fiber. It must suspend the
     * current fiber until the stream is ready (return true) or the timeout expires
     * (return false). Calling enable() again only swaps the waiter.
     */
    function enable(callable $waiter): void {}

    /**
     * Restore the transports that were active before enable(). Streams opened while
     * enabled keep working; they block in poll() from now on.
     */
    function disable(): void {}

    function enabled(): bool {}
}
