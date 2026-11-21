/*
  +----------------------------------------------------------------------+
  | php-fiberio: fiber-aware tcp:// and unix:// stream transports        |
  +----------------------------------------------------------------------+
  | Author: Christoph Kempen <christoph@downsized.nl>                    |
  +----------------------------------------------------------------------+
*/

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>

#include "php.h"
#include "php_ini.h"
#include "php_network.h"
#include "ext/standard/info.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_fibers.h"
#include "Zend/zend_closures.h"
#include "Zend/zend_interfaces.h"
#include "Zend/zend_observer.h"
#include "ext/standard/file.h"
#include "php_fiberio.h"
#include "fiberio_arginfo.h"

ZEND_DECLARE_MODULE_GLOBALS(fiberio)

/* {{{ Transport swap
 *
 * The transport registry is a plain HashTable of factory function pointers.
 * enable() overwrites the pointer stored under each fiberio_xports[] name in
 * place and remembers the previous one (openssl's factory for tcp and the
 * crypto transports when openssl is loaded); disable() and RSHUTDOWN put it
 * back. The hash keys are never touched, so nothing is allocated or freed
 * and, with the hook off, the registry is exactly what stock PHP registered.
 *
 * ext/openssl registers its transports in its MINIT (fiberio loads after it,
 * see fiberio_deps), while the hooks are only known at enable() time, so the
 * crypto names are swapped there: only when registered, when fiberio's TLS
 * layer is available, when the version is compiled into the OpenSSL library
 * (otherwise the stock factory keeps its own "not compiled into" warning)
 * and with FIBERIO_HOOK_SSL. The factory checks the hook again and hands
 * anything it does not take to the saved stock factory. */

const fiberio_xport fiberio_xports[FIBERIO_XPORT_COUNT] = {
	[FIBERIO_XPORT_TCP]   = {"tcp", sizeof("tcp") - 1, 0},
	[FIBERIO_XPORT_UNIX]  = {"unix", sizeof("unix") - 1, 0},
	/* xp_ssl.c php_openssl_ssl_socket_factory() */
	[FIBERIO_XPORT_SSL]   = {"ssl", sizeof("ssl") - 1, STREAM_CRYPTO_METHOD_TLS_ANY_CLIENT},
	[FIBERIO_XPORT_TLS]   = {"tls", sizeof("tls") - 1, STREAM_CRYPTO_METHOD_TLS_ANY_CLIENT},
	[FIBERIO_XPORT_TLS10] = {"tlsv1.0", sizeof("tlsv1.0") - 1, STREAM_CRYPTO_METHOD_TLSv1_0_CLIENT},
	[FIBERIO_XPORT_TLS11] = {"tlsv1.1", sizeof("tlsv1.1") - 1, STREAM_CRYPTO_METHOD_TLSv1_1_CLIENT},
	[FIBERIO_XPORT_TLS12] = {"tlsv1.2", sizeof("tlsv1.2") - 1, STREAM_CRYPTO_METHOD_TLSv1_2_CLIENT},
	[FIBERIO_XPORT_TLS13] = {"tlsv1.3", sizeof("tlsv1.3") - 1, STREAM_CRYPTO_METHOD_TLSv1_3_CLIENT},
};

static void fiberio_swap_in(int idx)
{
	zval *zv = zend_hash_str_find(php_stream_xport_get_hash(), fiberio_xports[idx].name, fiberio_xports[idx].len);

	if (zv == NULL || Z_PTR_P(zv) == (void *) fiberio_socket_factory) {
		/* not registered, or already ours (saved[] keeps the original) */
		return;
	}
	/* Only remember the factory when nothing is saved yet: if another
	 * extension replaced ours after an earlier enable(), saved[] still holds
	 * the true original and disable() must put that back. */
	if (FIBERIO_G(saved)[idx] == NULL) {
		FIBERIO_G(saved)[idx] = (php_stream_transport_factory) Z_PTR_P(zv);
	}
	Z_PTR_P(zv) = (void *) fiberio_socket_factory;
}

static void fiberio_swap_out(int idx)
{
	zval *zv = zend_hash_str_find(php_stream_xport_get_hash(), fiberio_xports[idx].name, fiberio_xports[idx].len);
	php_stream_transport_factory saved = FIBERIO_G(saved)[idx];

	/* Only restore when the slot still holds our factory: if something else
	 * replaced it after enable(), leave that alone. */
	if (zv != NULL && saved != NULL && Z_PTR_P(zv) == (void *) fiberio_socket_factory) {
		Z_PTR_P(zv) = (void *) saved;
	}
	FIBERIO_G(saved)[idx] = NULL;
}

/* Whether enable() with these hooks takes over fiberio_xports[idx]. */
static bool fiberio_xport_wanted(int idx, zend_long hooks)
{
	if (fiberio_xports[idx].crypto_method == 0) {
		return true;
	}
	return (hooks & FIBERIO_HOOK_SSL)
		&& fiberio_tls_available()
		&& fiberio_tls_method_supported(fiberio_xports[idx].crypto_method);
}

static void fiberio_swap_all(zend_long hooks)
{
	for (int i = 0; i < FIBERIO_XPORT_COUNT; i++) {
		if (fiberio_xport_wanted(i, hooks)) {
			fiberio_swap_in(i);
		} else {
			fiberio_swap_out(i);
		}
	}
}

static void fiberio_restore(void)
{
	zval old;

	if (FIBERIO_G(enabled)) {
		for (int i = 0; i < FIBERIO_XPORT_COUNT; i++) {
			fiberio_swap_out(i);
		}
		FIBERIO_G(enabled) = false;
	}
	FIBERIO_G(hooks) = 0;

	/* Detach before releasing: dropping the last reference can run a
	 * destructor that calls back into FiberIo\*. */
	ZVAL_COPY_VALUE(&old, &FIBERIO_G(waiter));
	ZVAL_UNDEF(&FIBERIO_G(waiter));
	FIBERIO_G(waiter_fcc) = empty_fcall_info_cache;
	zval_ptr_dtor(&old);
}
/* }}} */

/* dup() with FD_CLOEXEC set atomically where the platform allows it, so a
 * proc_open()/exec() child never inherits the waiter's copy of a socket. */
php_socket_t fiberio_dup_cloexec(php_socket_t fd)
{
#ifdef F_DUPFD_CLOEXEC
	return fcntl(fd, F_DUPFD_CLOEXEC, 0);
#else
	php_socket_t dupfd = dup(fd);

	if (dupfd >= 0) {
		(void) fcntl(dupfd, F_SETFD, FD_CLOEXEC);
	}
	return dupfd;
#endif
}

/* {{{ Waiter resource
 *
 * The waiter gets its own stream resource wrapping dup(fd). mysqlnd strips
 * the resource from its own streams (mysqlnd_fixup_regular_list), and handing
 * userland the real stream would let it read from or close the connection.
 * Closing the dup never affects the original socket. */

static void fiberio_res_drop(zend_resource *res)
{
	if (res->type != -1) {
		zend_list_close(res);
	}
	/* We own one reference; dropping it to zero removes the list entry. */
	zend_list_delete(res);
}

void fiberio_waiter_res_release(fiberio_sock *sock)
{
	zend_resource *res = sock->waiter_res;

	sock->waiter_res = NULL;
	sock->waiter_fd = -1;
	if (res != NULL) {
		fiberio_res_drop(res);
	}
}

/* Returns a resource for fd, or NULL when dup() or the stream allocation
 * fails. *temporary is set when the caller must drop it after the call
 * (persistent streams: a request resource must not outlive the request). */
static zend_resource *fiberio_waiter_res_get(fiberio_sock *sock, php_socket_t fd, bool *temporary)
{
	php_socket_t dupfd;
	php_stream *ws;

	*temporary = false;

	if (sock->waiter_res != NULL) {
		if (sock->waiter_fd == fd && sock->waiter_res->type != -1) {
			return sock->waiter_res;
		}
		fiberio_waiter_res_release(sock);
	}

	dupfd = fiberio_dup_cloexec(fd);
	if (dupfd < 0) {
		return NULL;
	}

	ws = php_stream_sock_open_from_socket(dupfd, NULL);
	if (ws == NULL) {
		close(dupfd);
		return NULL;
	}

	if (sock->persistent) {
		*temporary = true;
	} else {
		sock->waiter_res = ws->res;
		sock->waiter_fd = fd;
	}

	return ws->res;
}
/* }}} */

/* {{{ Non-blocking send
 *
 * Linux honours MSG_DONTWAIT on send(). Darwin does not once the send buffer
 * is full: send() on a blocking socket then sleeps in the kernel, which would
 * freeze every fiber. There the descriptor is switched to O_NONBLOCK for the
 * duration of the call and put back afterwards. */
ssize_t fiberio_send_nowait(php_socket_t fd, const void *buf, size_t len, int flags)
{
#ifdef __APPLE__
	int fl = fcntl(fd, F_GETFL, 0);
	ssize_t n;
	int err;

	if (fl == -1 || (fl & O_NONBLOCK) || fcntl(fd, F_SETFL, fl | O_NONBLOCK) == -1) {
		return send(fd, buf, len, flags | MSG_DONTWAIT);
	}
	n = send(fd, buf, len, flags | MSG_DONTWAIT);
	err = errno;
	fcntl(fd, F_SETFL, fl);
	errno = err;
	return n;
#else
	return send(fd, buf, len, flags | MSG_DONTWAIT);
#endif
}
/* }}} */

/* {{{ Waiting */

/* The waiter (userland) may only run when switching fibers is legal and
 * meaningful: inside a running, not force-closed fiber, outside of GC and
 * shutdown, and with no exception in flight. */
bool fiberio_can_call_waiter(void)
{
	zend_fiber *fiber = EG(active_fiber);

	return Z_TYPE(FIBERIO_G(waiter)) != IS_UNDEF
		&& fiber != NULL
		&& !(fiber->flags & ZEND_FIBER_FLAG_DESTROYED)
		&& fiber->context.status == ZEND_FIBER_STATUS_RUNNING
		&& !zend_fiber_switch_blocked()
		&& EG(exception) == NULL
		&& EG(active)
		&& !(EG(flags) & (EG_FLAGS_IN_SHUTDOWN | EG_FLAGS_IN_RESOURCE_SHUTDOWN));
}

/* Marks the stream as having a fiber parked on it. While parked, fclose()
 * from another fiber is refused (PHP_STREAM_FLAG_NO_FCLOSE) instead of
 * freeing the stream under the parked fiber's feet. */
static void fiberio_park(php_stream *stream, fiberio_sock *sock, int park)
{
	if (sock->park_depth++ == 0 && stream != NULL) {
		sock->park_saved_nofclose = (stream->flags & PHP_STREAM_FLAG_NO_FCLOSE) != 0;
		stream->flags |= PHP_STREAM_FLAG_NO_FCLOSE;
	}
	sock->parked |= park;
}

static void fiberio_unpark(php_stream *stream, fiberio_sock *sock, int park)
{
	sock->parked &= ~park;
	if (--sock->park_depth == 0 && stream != NULL && !sock->park_saved_nofclose) {
		stream->flags &= ~PHP_STREAM_FLAG_NO_FCLOSE;
	}
}

/* True (with an Error thrown) when op would collide with a fiber parked on
 * the same stream: a second reader or a second writer would share the read
 * buffer or the partial write, and a TLS stream allows one operation at a
 * time. */
/* {{{ Per-fiber stream error operations
 *
 * PHP 8.6 keeps stream errors on one process-wide stack of operations
 * (main/streams/stream_errors.c). Every userland stream function opens one
 * and closes it when it returns, so an operation stays open while fiberio
 * parks the fiber in it, and the stack assumes strict nesting: an error goes
 * to the operation on top, closing pops the top one. With fibers parked in
 * stream calls that no longer holds. Errors land in another fiber's call,
 * and with 1000 parked calls every later stream call hits the depth limit.
 *
 * So each fiber context gets a stack of its own: on every fiber switch the
 * operations of the context being left are moved off the process-wide stack
 * into a record keyed by its zend_fiber_context, and the stack of the
 * context being entered is put back. The process-wide stack then only ever
 * holds the running context's operations, which nest strictly again, and
 * errors are queued and reported exactly as stock does, at the end of the
 * call that raised them, in the fiber that made it.
 *
 * A fiber switch observer is used rather than fiberio's own park and resume
 * points: the operations a fiber opened before it first parks sit on the
 * stack above those of whoever started it, and only a switch hook knows
 * where they begin; it also covers fibers that suspend without fiberio.
 *
 * This relies on PHP 8.6 public headers only: php_stream_error_state and
 * php_stream_error_operation (main/streams/php_stream_errors.h), the
 * stream_error_state member of the exported file_globals
 * (ext/standard/file.h), php_stream_error_operation_begin() and _abort(),
 * and the zend_observer fiber hooks. It does depend on how stream_errors.c
 * uses those fields (pool then overflow array, current_operation being the
 * top above operation_floor), hence the version check. */

#if PHP_VERSION_ID < 80600 || PHP_VERSION_ID >= 80700
# error "fiberio's per-fiber stream error stacks are written against PHP 8.6's stream_errors.c; re-check them for this version"
#endif

typedef struct {
	php_stream_error_operation *ops;
	uint32_t depth;
	uint32_t floor;
	uint32_t refused;
} fiberio_err_stack;

static php_stream_error_operation *fiberio_err_op_at(php_stream_error_state *st, uint32_t depth)
{
	if (depth < PHP_STREAM_ERROR_OPERATION_POOL_SIZE) {
		return &st->operation_pool[depth];
	}
	return &st->overflow_operations[depth - PHP_STREAM_ERROR_OPERATION_POOL_SIZE];
}

/* stream_errors.c php_stream_get_parent_operation() for the top of the stack */
static void fiberio_err_set_current(php_stream_error_state *st)
{
	st->current_operation = st->operation_depth > st->operation_floor
		? fiberio_err_op_at(st, st->operation_depth - 1) : NULL;
}

static void fiberio_err_stack_free(void *ptr)
{
	fiberio_err_stack *rec = ptr;

	if (rec->ops) {
		efree(rec->ops);
	}
	efree(rec);
}

static void fiberio_err_stack_discard(fiberio_err_stack *rec);

/* Moves the running context's operations off the stack into its record. */
static void fiberio_err_stack_save(zend_fiber_context *ctx)
{
	php_stream_error_state *st = &FG(stream_error_state);
	fiberio_err_stack *rec;

	if (st->operation_depth == 0 && st->operation_floor == 0 && st->refused_operations == 0) {
		return;
	}

	rec = emalloc(sizeof(*rec));
	rec->depth = st->operation_depth;
	rec->floor = st->operation_floor;
	rec->refused = st->refused_operations;
	rec->ops = rec->depth ? safe_emalloc(rec->depth, sizeof(php_stream_error_operation), 0) : NULL;

	for (uint32_t i = 0; i < rec->depth; i++) {
		php_stream_error_operation *op = fiberio_err_op_at(st, i);

		rec->ops[i] = *op;
		op->first_error = NULL;
		op->last_error = NULL;
		op->error_count = 0;
	}

	st->operation_depth = 0;
	st->operation_floor = 0;
	st->refused_operations = 0;
	st->current_operation = NULL;

	if (FIBERIO_G(err_stacks) == NULL) {
		ALLOC_HASHTABLE(FIBERIO_G(err_stacks));
		zend_hash_init(FIBERIO_G(err_stacks), 8, NULL, NULL, 0);
	}
	{
		/* A context is saved once per switch away from it and restored on
		 * the way back; should an older record still exist, free its
		 * errors rather than leak them. */
		fiberio_err_stack *old = zend_hash_index_find_ptr(FIBERIO_G(err_stacks), (zend_ulong) (uintptr_t) ctx);

		if (old != NULL) {
			zend_hash_index_del(FIBERIO_G(err_stacks), (zend_ulong) (uintptr_t) ctx);
			fiberio_err_stack_discard(old);
		}
		zend_hash_index_add_new_ptr(FIBERIO_G(err_stacks), (zend_ulong) (uintptr_t) ctx, rec);
	}
}

/* Pushes rec's operations onto the stack, which then holds them on top. */
static void fiberio_err_stack_push(fiberio_err_stack *rec)
{
	php_stream_error_state *st = &FG(stream_error_state);

	for (uint32_t i = 0; i < rec->depth; i++) {
		/* Cannot be refused: rec->depth never exceeds the depth limit and
		 * the stack is empty when a context is entered. */
		php_stream_error_operation *op = php_stream_error_operation_begin();

		if (op == NULL) {
			/* begin() counted a refusal, so the matching end() of the
			 * call that owns this operation consumes it; its queued errors
			 * stay with the request's memory manager. */
			continue;
		}
		*op = rec->ops[i];
	}
}

static void fiberio_err_stack_restore(zend_fiber_context *ctx)
{
	php_stream_error_state *st = &FG(stream_error_state);
	fiberio_err_stack *rec;

	if (FIBERIO_G(err_stacks) == NULL
		|| (rec = zend_hash_index_find_ptr(FIBERIO_G(err_stacks), (zend_ulong) (uintptr_t) ctx)) == NULL
	) {
		return;
	}
	zend_hash_index_del(FIBERIO_G(err_stacks), (zend_ulong) (uintptr_t) ctx);

	fiberio_err_stack_push(rec);
	st->operation_floor = rec->floor;
	st->refused_operations += rec->refused;
	fiberio_err_set_current(st);

	fiberio_err_stack_free(rec);
}

/* Frees a record's queued errors through stock code: push each operation on
 * top of the running stack and abort it. */
static void fiberio_err_stack_discard(fiberio_err_stack *rec)
{
	php_stream_error_state *st = &FG(stream_error_state);
	uint32_t refused = st->refused_operations;
	uint32_t floor = st->operation_floor;

	st->refused_operations = 0;
	st->operation_floor = 0;
	for (uint32_t i = rec->depth; i > 0; i--) {
		php_stream_error_operation *op = php_stream_error_operation_begin();

		if (op == NULL) {
			/* depth limit: leave these to the request's memory manager */
			st->refused_operations = 0;
			break;
		}
		*op = rec->ops[i - 1];
		php_stream_error_operation_abort();
	}
	st->refused_operations = refused;
	st->operation_floor = floor;
	fiberio_err_set_current(st);

	fiberio_err_stack_free(rec);
}

/* The swap depends on how stream_errors.c hands out operations (pool slots
 * in order, then the overflow array, current_operation being the top), which
 * a PHP patch release could change without an ABI break. So it only runs
 * after a self-check against the live implementation passed; the check runs
 * at the start of a request, while the stack is empty and no fiber exists,
 * so the swap is either on for a whole request or off for it, never half.
 * Off means stock PHP 8.6 behaviour, with its cross-fiber limitations. */
static int fiberio_err_check = 0;	/* 0 not run yet, 1 passed, -1 failed */
static bool fiberio_err_check_warned = false;

static void fiberio_err_stacks_selfcheck(void)
{
	php_stream_error_state *st = &FG(stream_error_state);
	php_stream_error_operation *op;
	uint32_t pushed = 0;
	bool ok = true;

	if (fiberio_err_check != 0) {
		return;
	}
	if (st->operation_depth != 0 || st->operation_floor != 0 || st->refused_operations != 0
		|| st->current_operation != NULL
	) {
		/* Not at rest: try again at the next request. */
		return;
	}

	for (uint32_t i = 0; i < PHP_STREAM_ERROR_OPERATION_POOL_SIZE + 1; i++) {
		php_stream_error_operation *expected;

		op = php_stream_error_operation_begin();
		if (op == NULL) {
			ok = false;
			break;
		}
		pushed++;
		expected = i < PHP_STREAM_ERROR_OPERATION_POOL_SIZE
			? &st->operation_pool[i]
			: (st->overflow_operations != NULL ? &st->overflow_operations[0] : NULL);
		if (op != expected || st->current_operation != op || st->operation_depth != i + 1) {
			ok = false;
		}
	}
	while (pushed-- > 0) {
		php_stream_error_operation_abort();
	}
	if (st->operation_depth != 0 || st->current_operation != NULL || st->refused_operations != 0) {
		ok = false;
	}

	fiberio_err_check = ok ? 1 : -1;
}

/* For enable(): a one-time warning when the self-check failed. */
static void fiberio_err_stacks_warn_if_off(void)
{
	if (fiberio_err_check == -1 && !fiberio_err_check_warned) {
		fiberio_err_check_warned = true;
		php_error_docref(NULL, E_WARNING,
			"Per-fiber stream error stacks are off: PHP %s handles its stream error operations "
			"differently than fiberio expects. Stream errors of fibers parked in stream calls "
			"can be reported in another fiber's call", PHP_VERSION);
	}
}

static void fiberio_fiber_switch(zend_fiber_context *from, zend_fiber_context *to)
{
	/* Always on once the self-check passed, also with the hook off: fibers
	 * may already be suspended inside stream calls when enable() runs (a
	 * userland stream wrapper that suspends, a disable()/enable() cycle),
	 * and their operations must already be their own then. */
	if (fiberio_err_check != 1) {
		return;
	}

	fiberio_err_stack_save(from);
	fiberio_err_stack_restore(to);
}

static void fiberio_fiber_destroy(zend_fiber_context *ctx)
{
	fiberio_err_stack *rec;

	if (FIBERIO_G(err_stacks) == NULL
		|| (rec = zend_hash_index_find_ptr(FIBERIO_G(err_stacks), (zend_ulong) (uintptr_t) ctx)) == NULL
	) {
		return;
	}
	zend_hash_index_del(FIBERIO_G(err_stacks), (zend_ulong) (uintptr_t) ctx);
	fiberio_err_stack_discard(rec);
}

static void fiberio_err_stacks_shutdown(void)
{
	fiberio_err_stack *rec;

	if (FIBERIO_G(err_stacks) == NULL) {
		return;
	}
	ZEND_HASH_FOREACH_PTR(FIBERIO_G(err_stacks), rec) {
		fiberio_err_stack_discard(rec);
	} ZEND_HASH_FOREACH_END();
	zend_hash_destroy(FIBERIO_G(err_stacks));
	FREE_HASHTABLE(FIBERIO_G(err_stacks));
	FIBERIO_G(err_stacks) = NULL;
}
/* }}} */

bool fiberio_stream_busy(fiberio_sock *sock, int op)
{
	int conflict = sock->tls != NULL ? FIBERIO_PARK_BOTH : op;

	if (sock->parked & conflict) {
		zend_throw_error(NULL, "stream is in use by another fiber");
		return true;
	}
	return false;
}

/* Calls the waiter as $waiter($stream_arg, $events, $timeout) and stores
 * what it said in *result: READY for true, TIMEOUT for false, ABORTED (errno
 * ECANCELED, exception left pending) when it threw. The caller must have
 * checked fiberio_can_call_waiter(). */
void fiberio_invoke_waiter(zval *stream_arg, int events, struct timeval *timeout,
		fiberio_wait_result *result)
{
	zend_fcall_info_cache fcc;
	zend_fcall_info fci;
	zend_error_handling error_handling;
	zval args[3], retval, callable;
	zend_result rc;

	ZVAL_COPY_VALUE(&args[0], stream_arg);
	ZVAL_LONG(&args[1], events);
	if (timeout != NULL) {
		ZVAL_DOUBLE(&args[2], (double) timeout->tv_sec + (double) timeout->tv_usec / 1000000.0);
	} else {
		ZVAL_NULL(&args[2]);
	}

	/* Hold our own reference: the waiter may call disable() or enable()
	 * while it is suspended, which releases the stored callable. */
	ZVAL_COPY(&callable, &FIBERIO_G(waiter));
	fcc = FIBERIO_G(waiter_fcc);
	ZVAL_UNDEF(&retval);

	fci.size = sizeof(fci);
	ZVAL_COPY_VALUE(&fci.function_name, &callable);
	fci.object = NULL;
	fci.retval = &retval;
	fci.params = args;
	fci.param_count = 3;
	fci.consumed_args = 0;
	fci.named_params = NULL;

	/* The error handling mode is process wide, not per fiber. A caller in
	 * an EH_THROW region (the PDO constructor, SplFileObject) would hand it
	 * to every fiber that runs while this one is parked: their warnings
	 * become exceptions and set_error_handler() is bypassed. Overlapping
	 * regions would each restore what they saw on entry, so the last one
	 * could leave EH_THROW on for good. The waiter and whatever runs while
	 * we are suspended get EH_NORMAL; our mode comes back on resume. */
	zend_replace_error_handling(EH_NORMAL, NULL, &error_handling);
	rc = zend_call_function(&fci, &fcc);
	zend_restore_error_handling(&error_handling);

	zval_ptr_dtor(&callable);

	if (rc != SUCCESS || EG(exception) != NULL) {
		zval_ptr_dtor(&retval);
		errno = ECANCELED;
		*result = FIBERIO_WAIT_ABORTED;
		return;
	}

	*result = zend_is_true(&retval) ? FIBERIO_WAIT_READY : FIBERIO_WAIT_TIMEOUT;
	zval_ptr_dtor(&retval);
}

/* Calls the waiter for a fiberio stream. Returns false when no waiter
 * resource could be built, in which case the caller falls back to poll(). */
static bool fiberio_call_waiter(php_stream *stream, fiberio_sock *sock, int park,
		php_socket_t fd, int events, struct timeval *timeout, fiberio_wait_result *result)
{
	zend_resource *res;
	zval stream_arg;
	bool temporary;

	res = fiberio_waiter_res_get(sock, fd, &temporary);
	if (res == NULL) {
		return false;
	}

	ZVAL_RES(&stream_arg, res);

	fiberio_park(stream, sock, park);
	fiberio_invoke_waiter(&stream_arg, events, timeout, result);
	/* fclose() was refused while parked, so stream and sock are alive. A
	 * C-level close from another fiber (a shared PDO connection) is not
	 * covered; see the README. */
	fiberio_unpark(stream, sock, park);

	if (temporary) {
		fiberio_res_drop(res);
	}

	return true;
}

/* Deadlines live on CLOCK_MONOTONIC: a wall clock step (NTP, an admin
 * changing the date) must neither cut a wait short nor stretch it. Only
 * fiberio_remaining() compares against them. */
void fiberio_monotonic_now(struct timeval *now)
{
#ifdef CLOCK_MONOTONIC
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		now->tv_sec = ts.tv_sec;
		now->tv_usec = (suseconds_t) (ts.tv_nsec / 1000);
		return;
	}
#endif
	gettimeofday(now, NULL);
}

void fiberio_deadline(struct timeval *deadline, const struct timeval *timeout)
{
	struct timeval now;

	fiberio_monotonic_now(&now);
	timeradd(&now, timeout, deadline);
}

/* Remaining time until deadline into *remaining; false when it passed. */
bool fiberio_remaining(const struct timeval *deadline, struct timeval *remaining)
{
	struct timeval now;

	fiberio_monotonic_now(&now);
	if (!timercmp(&now, deadline, <)) {
		remaining->tv_sec = 0;
		remaining->tv_usec = 0;
		return false;
	}
	timersub(deadline, &now, remaining);
	return true;
}

static fiberio_wait_result fiberio_poll(php_socket_t fd, int poll_events, struct timeval *timeout)
{
	struct timeval working = {0, 0}, deadline = {0, 0};
	int n;

	if (timeout != NULL) {
		working = *timeout;
		fiberio_deadline(&deadline, timeout);
	}

	for (;;) {
		n = php_pollfd_for(fd, poll_events, timeout != NULL ? &working : NULL);
		if (n > 0) {
			return FIBERIO_WAIT_READY;
		}
		if (n == 0) {
			return FIBERIO_WAIT_TIMEOUT;
		}
		if (php_socket_errno() != EINTR) {
			return FIBERIO_WAIT_FAILED;
		}
		if (timeout != NULL && !fiberio_remaining(&deadline, &working)) {
			return FIBERIO_WAIT_TIMEOUT;
		}
	}
}

fiberio_wait_result fiberio_wait(php_stream *stream, fiberio_sock *sock, int park,
		php_socket_t fd, int events, int poll_events, struct timeval *timeout)
{
	fiberio_wait_result result;

	/* A negative timeout (default_socket_timeout = -1) means no timeout. */
	if (timeout != NULL && timeout->tv_sec < 0) {
		timeout = NULL;
	}

	if (fiberio_can_call_waiter() && fiberio_call_waiter(stream, sock, park, fd, events, timeout, &result)) {
		return result;
	}

	return fiberio_poll(fd, poll_events, timeout);
}

/* Waits for a plain descriptor that has no fiberio stream (a resolver pipe,
 * for example). Inside a fiber the waiter gets a temporary resource wrapping
 * dup(fd), dropped right after; elsewhere, or when that resource cannot be
 * built, this blocks in poll() like the stock code would. */
fiberio_wait_result fiberio_wait_fd(php_socket_t fd, int events, struct timeval *timeout)
{
	int poll_events = 0;
	fiberio_wait_result result;
	php_socket_t dupfd;
	php_stream *ws;
	zval stream_arg;

	if (timeout != NULL && timeout->tv_sec < 0) {
		timeout = NULL;
	}
	if (events & FIBERIO_READABLE) {
		poll_events |= PHP_POLLREADABLE;
	}
	if (events & FIBERIO_WRITABLE) {
		poll_events |= POLLOUT;
	}

	if (fiberio_can_call_waiter()) {
		dupfd = fiberio_dup_cloexec(fd);
		if (dupfd >= 0) {
			ws = php_stream_sock_open_from_socket(dupfd, NULL);
			if (ws == NULL) {
				close(dupfd);
			} else {
				zend_resource *res = ws->res;

				ZVAL_RES(&stream_arg, res);
				fiberio_invoke_waiter(&stream_arg, events, timeout, &result);
				fiberio_res_drop(res);
				return result;
			}
		}
	}

	return fiberio_poll(fd, poll_events, timeout);
}

/* Parks the current fiber for timeout (NULL: until woken) by calling the
 * waiter as $waiter(null, 0, $timeout). UNAVAILABLE means no waiter may run
 * here and the caller must take its stock blocking path. */
fiberio_timer_result fiberio_wait_timer(struct timeval *timeout)
{
	fiberio_wait_result result;
	zval stream_arg;

	if (!fiberio_can_call_waiter()) {
		return FIBERIO_TIMER_UNAVAILABLE;
	}

	ZVAL_NULL(&stream_arg);
	fiberio_invoke_waiter(&stream_arg, 0, timeout, &result);

	switch (result) {
		case FIBERIO_WAIT_READY:
			return FIBERIO_TIMER_WOKEN;
		case FIBERIO_WAIT_ABORTED:
			return FIBERIO_TIMER_ABORTED;
		default:
			return FIBERIO_TIMER_ELAPSED;
	}
}
/* }}} */

/* {{{ Userland API */

ZEND_FUNCTION(FiberIo_enable)
{
	zend_fcall_info fci;
	zend_fcall_info_cache fcc;
	zval closure, old;
	char *error = NULL;
	zend_long hooks = FIBERIO_HOOK_DEFAULT;

	ZEND_PARSE_PARAMETERS_START(1, 2)
		Z_PARAM_FUNC(fci, fcc)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG(hooks)
	ZEND_PARSE_PARAMETERS_END();

	if (hooks & ~(zend_long) FIBERIO_HOOK_ALL) {
		zend_argument_value_error(2, "must be a bitmask of FiberIo\\HOOK_* constants");
		RETURN_THROWS();
	}

#ifdef ZTS
	/* The transport registry is process wide; swapping it from one thread
	 * would change every other thread's sockets. */
	zend_throw_error(NULL, "FiberIo\\enable() is not supported on thread-safe (ZTS) builds");
	RETURN_THROWS();
#endif

	/* Turn the callable into a Closure once, here, where the caller's scope
	 * is known (so [$this, 'privateMethod'] works), and resolve its call
	 * cache once instead of on every wait. */
	if (Z_TYPE(fci.function_name) == IS_OBJECT && Z_OBJCE(fci.function_name) == zend_ce_closure) {
		ZVAL_COPY(&closure, &fci.function_name);
	} else {
		ZVAL_UNDEF(&closure);
		zend_call_method_with_1_params(NULL, zend_ce_closure, NULL, "fromcallable", &closure, &fci.function_name);
		if (EG(exception)) {
			zval_ptr_dtor(&closure);
			RETURN_THROWS();
		}
		if (Z_TYPE(closure) != IS_OBJECT) {
			zval_ptr_dtor(&closure);
			zend_throw_error(NULL, "FiberIo\\enable(): the waiter could not be converted to a Closure");
			RETURN_THROWS();
		}
	}

	if (!zend_is_callable_ex(&closure, NULL, 0, NULL, &fcc, &error)) {
		zval_ptr_dtor(&closure);
		zend_throw_error(NULL, "FiberIo\\enable(): invalid waiter: %s", error ? error : "not callable");
		if (error) {
			efree(error);
		}
		RETURN_THROWS();
	}
	if (error) {
		efree(error);
	}

	if (!FIBERIO_G(enabled)) {
		if (zend_hash_str_find(php_stream_xport_get_hash(), "tcp", sizeof("tcp") - 1) == NULL) {
			zval_ptr_dtor(&closure);
			zend_throw_error(NULL, "The tcp stream transport is not registered");
			RETURN_THROWS();
		}
		FIBERIO_G(enabled) = true;
	}
	fiberio_err_stacks_warn_if_off();
	/* Also on a repeated enable(): the crypto names follow the new hooks. */
	fiberio_swap_all(hooks);

	ZVAL_COPY_VALUE(&old, &FIBERIO_G(waiter));
	ZVAL_COPY_VALUE(&FIBERIO_G(waiter), &closure);
	FIBERIO_G(waiter_fcc) = fcc;
	FIBERIO_G(hooks) = hooks;
	zval_ptr_dtor(&old);
}

ZEND_FUNCTION(FiberIo_disable)
{
	ZEND_PARSE_PARAMETERS_NONE();

	fiberio_restore();
}

ZEND_FUNCTION(FiberIo_enabled)
{
	ZEND_PARSE_PARAMETERS_NONE();

	RETURN_BOOL(FIBERIO_G(enabled));
}
/* }}} */

/* {{{ Module */

static PHP_GINIT_FUNCTION(fiberio)
{
#if defined(COMPILE_DL_FIBERIO) && defined(ZTS)
	ZEND_TSRMLS_CACHE_UPDATE();
#endif
	ZVAL_UNDEF(&fiberio_globals->waiter);
	fiberio_globals->waiter_fcc = empty_fcall_info_cache;
	memset(fiberio_globals->saved, 0, sizeof(fiberio_globals->saved));
	fiberio_globals->enabled = false;
	fiberio_globals->hooks = 0;
	fiberio_globals->err_stacks = NULL;
}

PHP_MINIT_FUNCTION(fiberio)
{
	register_fiberio_symbols(module_number);
#ifdef FIBERIO_TEST_DNS_DELAY_MS
	/* Test builds only: the helper thread sleeps this long per lookup. */
	REGISTER_NS_LONG_CONSTANT("FiberIo", "TEST_DNS_DELAY_MS", FIBERIO_TEST_DNS_DELAY_MS, CONST_PERSISTENT);
#endif
	fiberio_tls_minit();
	fiberio_sleep_minit();
	fiberio_dns_minit();
	zend_observer_fiber_switch_register(fiberio_fiber_switch);
	zend_observer_fiber_destroy_register(fiberio_fiber_destroy);

	return SUCCESS;
}

PHP_MSHUTDOWN_FUNCTION(fiberio)
{
	fiberio_sleep_mshutdown();
	fiberio_dns_mshutdown();
	fiberio_tls_mshutdown();

	return SUCCESS;
}

PHP_RINIT_FUNCTION(fiberio)
{
	/* Once per process, at a request start, while no fiber exists yet. */
	fiberio_err_stacks_selfcheck();

	return SUCCESS;
}

PHP_RSHUTDOWN_FUNCTION(fiberio)
{
	fiberio_restore();
	fiberio_err_stacks_shutdown();

	return SUCCESS;
}

PHP_MINFO_FUNCTION(fiberio)
{
	php_info_print_table_start();
	php_info_print_table_header(2, "fiberio support", "enabled");
	php_info_print_table_row(2, "version", PHP_FIBERIO_VERSION);
	php_info_print_table_row(2, "transports", fiberio_tls_available()
		? "tcp, unix, ssl, tls, tlsv1.0, tlsv1.1, tlsv1.2, tlsv1.3" : "tcp, unix");
	php_info_print_table_row(2, "hook active", FIBERIO_G(enabled) ? "yes" : "no");
	php_info_print_table_row(2, "per-fiber stream error stacks",
		fiberio_err_check == 1 ? "on (self-check passed)"
		: fiberio_err_check == -1 ? "off (self-check failed, stock PHP behaviour)"
		: "pending (self-check not run yet)");
	php_info_print_table_row(2, "sleep", "sleep, usleep, time_nanosleep, time_sleep_until (opt-in via HOOK_SLEEP)");
	php_info_print_table_row(2, "DNS", "getaddrinfo in helper threads (gethostbyname, gethostbynamel, tcp:// connect)");
#ifdef FIBERIO_TEST_DNS_DELAY_MS
	{
		char delay[32];

		snprintf(delay, sizeof(delay), "%d", (int) (FIBERIO_TEST_DNS_DELAY_MS));
		php_info_print_table_row(2, "DNS test delay (ms)", delay);
	}
#endif
	if (fiberio_tls_version() != NULL) {
		php_info_print_table_row(2, "TLS", fiberio_tls_available() ? "enabled" : "disabled (ext/openssl not loaded)");
		php_info_print_table_row(2, "OpenSSL library", fiberio_tls_version());
	} else {
		php_info_print_table_row(2, "TLS", "not compiled in");
	}
	php_info_print_table_end();
}

static const zend_module_dep fiberio_deps[] = {
	/* Load after openssl so its tcp factory is the one enable() saves. */
	ZEND_MOD_OPTIONAL("openssl")
	ZEND_MOD_END
};

zend_module_entry fiberio_module_entry = {
	STANDARD_MODULE_HEADER_EX,
	NULL,
	fiberio_deps,
	"fiberio",
	ext_functions,
	PHP_MINIT(fiberio),
	PHP_MSHUTDOWN(fiberio),
	PHP_RINIT(fiberio),
	PHP_RSHUTDOWN(fiberio),
	PHP_MINFO(fiberio),
	PHP_FIBERIO_VERSION,
	PHP_MODULE_GLOBALS(fiberio),
	PHP_GINIT(fiberio),
	NULL,                  /* GSHUTDOWN */
	NULL,                  /* post deactivate */
	STANDARD_MODULE_PROPERTIES_EX
};

#ifdef COMPILE_DL_FIBERIO
# ifdef ZTS
ZEND_TSRMLS_CACHE_DEFINE()
# endif
ZEND_GET_MODULE(fiberio)
#endif
/* }}} */
