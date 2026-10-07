/*
  +----------------------------------------------------------------------+
  | php-fiberio: fiber-aware tcp:// and unix:// stream transports        |
  +----------------------------------------------------------------------+
  | Author: Christoph Kempen <christoph@downsized.nl>                    |
  +----------------------------------------------------------------------+
*/

#ifndef PHP_FIBERIO_H
#define PHP_FIBERIO_H

extern zend_module_entry fiberio_module_entry;
#define phpext_fiberio_ptr &fiberio_module_entry

#include "php.h"
#include "php_network.h"

#define PHP_FIBERIO_VERSION "0.1.0"

/* Event bits handed to the userland waiter (FiberIo\READABLE / WRITABLE). */
#define FIBERIO_READABLE 1
#define FIBERIO_WRITABLE 2

typedef enum {
	FIBERIO_WAIT_READY = 0,   /* the fd is ready, retry the syscall */
	FIBERIO_WAIT_TIMEOUT,     /* the timeout expired */
	FIBERIO_WAIT_FAILED,      /* poll() failed, errno is set */
	FIBERIO_WAIT_ABORTED,     /* the waiter threw (exception left pending) */
} fiberio_wait_result;

/* Per-stream data. The stock php_netstream_data_t comes first so code that
 * peeks at a socket stream's abstract as php_netstream_data_t keeps working. */
typedef struct {
	php_netstream_data_t s;

	/* Resource wrapping dup(s.socket), handed to the waiter. Only cached for
	 * non-persistent streams (a request resource must not outlive the request).
	 * We own exactly one reference. NULL when not created yet. */
	zend_resource *waiter_res;
	php_socket_t waiter_fd;

	/* Allocated with pemalloc(persistent). */
	bool persistent;
} fiberio_sock;

ZEND_BEGIN_MODULE_GLOBALS(fiberio)
	/* The userland waiter, IS_UNDEF while disabled. */
	zval waiter;
	/* Factories that were registered for tcp and unix before enable(). */
	php_stream_transport_factory saved_tcp;
	php_stream_transport_factory saved_unix;
	bool enabled;
ZEND_END_MODULE_GLOBALS(fiberio)

ZEND_EXTERN_MODULE_GLOBALS(fiberio)
#define FIBERIO_G(v) ZEND_MODULE_GLOBALS_ACCESSOR(fiberio, v)

/* fiberio.c */
fiberio_wait_result fiberio_wait(fiberio_sock *sock, php_socket_t fd, int events,
		int poll_events, struct timeval *timeout);
void fiberio_waiter_res_release(fiberio_sock *sock);
void fiberio_deadline(struct timeval *deadline, const struct timeval *timeout);
bool fiberio_remaining(const struct timeval *deadline, struct timeval *remaining);

/* fiberio_socket.c */
php_stream *fiberio_socket_factory(const char *proto, size_t protolen,
		const char *resourcename, size_t resourcenamelen,
		const char *persistent_id, int options, int flags,
		struct timeval *timeout,
		php_stream_context *context STREAMS_DC);

#if defined(ZTS) && defined(COMPILE_DL_FIBERIO)
ZEND_TSRMLS_CACHE_EXTERN()
#endif

#endif /* PHP_FIBERIO_H */
