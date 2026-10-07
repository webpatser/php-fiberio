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
#include <unistd.h>
#include <errno.h>

#include "php.h"
#include "php_ini.h"
#include "php_network.h"
#include "ext/standard/info.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_fibers.h"
#include "php_fiberio.h"
#include "fiberio_arginfo.h"

ZEND_DECLARE_MODULE_GLOBALS(fiberio)

/* {{{ Transport swap
 *
 * The transport registry is a plain HashTable of factory function pointers.
 * enable() overwrites the pointer stored under "tcp" and "unix" in place and
 * remembers the previous one (openssl's factory for tcp when openssl is
 * loaded); disable() and RSHUTDOWN put it back. The hash keys are never
 * touched, so nothing is allocated or freed and, with the hook off, the
 * registry is exactly what stock PHP registered. */

static void fiberio_swap_in(const char *proto, size_t len, php_stream_transport_factory *saved)
{
	zval *zv = zend_hash_str_find(php_stream_xport_get_hash(), proto, len);

	*saved = NULL;
	if (zv == NULL) {
		return;
	}
	if (Z_PTR_P(zv) != (void *) fiberio_socket_factory) {
		*saved = (php_stream_transport_factory) Z_PTR_P(zv);
		Z_PTR_P(zv) = (void *) fiberio_socket_factory;
	}
}

static void fiberio_swap_out(const char *proto, size_t len, php_stream_transport_factory *saved)
{
	zval *zv = zend_hash_str_find(php_stream_xport_get_hash(), proto, len);

	/* Only restore when the slot still holds our factory: if something else
	 * replaced it after enable(), leave that alone. */
	if (zv != NULL && *saved != NULL && Z_PTR_P(zv) == (void *) fiberio_socket_factory) {
		Z_PTR_P(zv) = (void *) *saved;
	}
	*saved = NULL;
}

static void fiberio_restore(void)
{
	zval old;

	if (FIBERIO_G(enabled)) {
		fiberio_swap_out("tcp", sizeof("tcp") - 1, &FIBERIO_G(saved_tcp));
		fiberio_swap_out("unix", sizeof("unix") - 1, &FIBERIO_G(saved_unix));
		FIBERIO_G(enabled) = false;
	}

	/* Detach before releasing: dropping the last reference can run a
	 * destructor that calls back into FiberIo\*. */
	ZVAL_COPY_VALUE(&old, &FIBERIO_G(waiter));
	ZVAL_UNDEF(&FIBERIO_G(waiter));
	zval_ptr_dtor(&old);
}
/* }}} */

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

	dupfd = dup(fd);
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

/* {{{ Waiting */

/* The waiter (userland) may only run when switching fibers is legal and
 * meaningful: inside a running, not force-closed fiber, outside of GC and
 * shutdown, and with no exception in flight. */
static bool fiberio_can_call_waiter(void)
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

/* Calls the waiter. Returns false when no waiter resource could be built, in
 * which case the caller falls back to poll(). */
static bool fiberio_call_waiter(fiberio_sock *sock, php_socket_t fd, int events,
		struct timeval *timeout, fiberio_wait_result *result)
{
	zend_fcall_info fci;
	zval args[3], retval, callable;
	zend_resource *res;
	bool temporary;
	zend_result rc;

	res = fiberio_waiter_res_get(sock, fd, &temporary);
	if (res == NULL) {
		return false;
	}

	ZVAL_RES(&args[0], res);
	ZVAL_LONG(&args[1], events);
	if (timeout != NULL) {
		ZVAL_DOUBLE(&args[2], (double) timeout->tv_sec + (double) timeout->tv_usec / 1000000.0);
	} else {
		ZVAL_NULL(&args[2]);
	}

	/* Hold our own reference: the waiter may call disable() or enable()
	 * while it is suspended, which releases the stored callable. */
	ZVAL_COPY(&callable, &FIBERIO_G(waiter));
	ZVAL_UNDEF(&retval);

	fci.size = sizeof(fci);
	ZVAL_COPY_VALUE(&fci.function_name, &callable);
	fci.object = NULL;
	fci.retval = &retval;
	fci.params = args;
	fci.param_count = 3;
	fci.named_params = NULL;

	rc = zend_call_function(&fci, NULL);

	zval_ptr_dtor(&callable);

	/* sock may not be touched from here on: while the fiber was suspended
	 * the stream may have been closed. */
	if (temporary) {
		fiberio_res_drop(res);
	}

	if (rc != SUCCESS || EG(exception) != NULL) {
		zval_ptr_dtor(&retval);
		errno = ECANCELED;
		*result = FIBERIO_WAIT_ABORTED;
		return true;
	}

	*result = zend_is_true(&retval) ? FIBERIO_WAIT_READY : FIBERIO_WAIT_TIMEOUT;
	zval_ptr_dtor(&retval);

	return true;
}

void fiberio_deadline(struct timeval *deadline, const struct timeval *timeout)
{
	struct timeval now;

	gettimeofday(&now, NULL);
	timeradd(&now, timeout, deadline);
}

/* Remaining time until deadline into *remaining; false when it passed. */
bool fiberio_remaining(const struct timeval *deadline, struct timeval *remaining)
{
	struct timeval now;

	gettimeofday(&now, NULL);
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

fiberio_wait_result fiberio_wait(fiberio_sock *sock, php_socket_t fd, int events,
		int poll_events, struct timeval *timeout)
{
	fiberio_wait_result result;

	/* A negative timeout (default_socket_timeout = -1) means no timeout. */
	if (timeout != NULL && timeout->tv_sec < 0) {
		timeout = NULL;
	}

	if (fiberio_can_call_waiter() && fiberio_call_waiter(sock, fd, events, timeout, &result)) {
		return result;
	}

	return fiberio_poll(fd, poll_events, timeout);
}
/* }}} */

/* {{{ Userland API */

ZEND_FUNCTION(FiberIo_enable)
{
	zend_fcall_info fci;
	zend_fcall_info_cache fcc;
	zval old;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_FUNC(fci, fcc)
	ZEND_PARSE_PARAMETERS_END();

#ifdef ZTS
	/* The transport registry is process wide; swapping it from one thread
	 * would change every other thread's sockets. */
	zend_throw_error(NULL, "FiberIo\\enable() is not supported on thread-safe (ZTS) builds");
	RETURN_THROWS();
#endif

	if (!FIBERIO_G(enabled)) {
		if (zend_hash_str_find(php_stream_xport_get_hash(), "tcp", sizeof("tcp") - 1) == NULL) {
			zend_throw_error(NULL, "The tcp stream transport is not registered");
			RETURN_THROWS();
		}
		fiberio_swap_in("tcp", sizeof("tcp") - 1, &FIBERIO_G(saved_tcp));
		fiberio_swap_in("unix", sizeof("unix") - 1, &FIBERIO_G(saved_unix));
		FIBERIO_G(enabled) = true;
	}

	ZVAL_COPY_VALUE(&old, &FIBERIO_G(waiter));
	ZVAL_COPY(&FIBERIO_G(waiter), &fci.function_name);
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
	fiberio_globals->saved_tcp = NULL;
	fiberio_globals->saved_unix = NULL;
	fiberio_globals->enabled = false;
}

PHP_MINIT_FUNCTION(fiberio)
{
	register_fiberio_symbols(module_number);
	fiberio_tls_minit();

	return SUCCESS;
}

PHP_MSHUTDOWN_FUNCTION(fiberio)
{
	fiberio_tls_mshutdown();

	return SUCCESS;
}

PHP_RSHUTDOWN_FUNCTION(fiberio)
{
	fiberio_restore();

	return SUCCESS;
}

PHP_MINFO_FUNCTION(fiberio)
{
	php_info_print_table_start();
	php_info_print_table_header(2, "fiberio support", "enabled");
	php_info_print_table_row(2, "version", PHP_FIBERIO_VERSION);
	php_info_print_table_row(2, "transports", "tcp, unix");
	php_info_print_table_row(2, "hook active", FIBERIO_G(enabled) ? "yes" : "no");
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
	NULL,                  /* RINIT */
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
