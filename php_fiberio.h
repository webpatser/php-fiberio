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

/* Hook bits for FiberIo\enable($waiter, $hooks) (FiberIo\HOOK_*). The
 * tcp:// and unix:// transports are always hooked while enabled. */
#define FIBERIO_HOOK_SLEEP 1
#define FIBERIO_HOOK_DNS   2
#define FIBERIO_HOOK_SSL   4
#define FIBERIO_HOOK_ALL   (FIBERIO_HOOK_SLEEP | FIBERIO_HOOK_DNS | FIBERIO_HOOK_SSL)

/* What a parked fiber is doing on a stream (fiberio_sock.parked). */
#define FIBERIO_PARK_NONE  0
#define FIBERIO_PARK_READ  1
#define FIBERIO_PARK_WRITE 2
#define FIBERIO_PARK_BOTH  (FIBERIO_PARK_READ | FIBERIO_PARK_WRITE)

typedef enum {
	FIBERIO_WAIT_READY = 0,   /* the fd is ready, retry the syscall */
	FIBERIO_WAIT_TIMEOUT,     /* the timeout expired */
	FIBERIO_WAIT_FAILED,      /* poll() failed, errno is set */
	FIBERIO_WAIT_ABORTED,     /* the waiter threw (exception left pending) */
} fiberio_wait_result;

/* Outcome of fiberio_wait_timer(). */
typedef enum {
	FIBERIO_TIMER_UNAVAILABLE = 0, /* no waiter may run here, use the stock path */
	FIBERIO_TIMER_ELAPSED,         /* the waiter returned false: the time is up */
	FIBERIO_TIMER_WOKEN,           /* the waiter returned true: woken early */
	FIBERIO_TIMER_ABORTED,         /* the waiter threw (exception left pending) */
} fiberio_timer_result;

/* Outcome of fiberio_dns_resolve(). */
typedef enum {
	FIBERIO_DNS_UNAVAILABLE = 0, /* not taken over (or gave up): use the stock call */
	FIBERIO_DNS_DONE,            /* getaddrinfo() returned, see rc/err/res */
	FIBERIO_DNS_TIMEOUT,         /* the timeout expired first */
	FIBERIO_DNS_ABORTED,         /* the waiter threw (exception left pending) */
} fiberio_dns_status;

struct addrinfo;

/* TLS state of a fiberio tcp stream (fiberio_tls.c). */
typedef struct fiberio_tls fiberio_tls;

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

	/* Fibers parked in the waiter on this stream: FIBERIO_PARK_* bits of
	 * the operations in flight, how many waits are in flight, and whether
	 * PHP_STREAM_FLAG_NO_FCLOSE was already set before the first one. */
	uint8_t parked;
	uint32_t park_depth;
	bool park_saved_nofclose;

	/* TLS: NULL until the crypto API sets it up. */
	fiberio_tls *tls;
	/* Host part of the tcp:// address, the default peer name and SNI
	 * (pemalloc(persistent), NULL for unix:// or without TLS support). */
	char *url_name;
	/* The connect timeout, which bounds the TLS handshake (xp_ssl.c). */
	struct timeval connect_timeout;
} fiberio_sock;

ZEND_BEGIN_MODULE_GLOBALS(fiberio)
	/* The userland waiter as a Closure, IS_UNDEF while disabled, and its
	 * call cache (resolved once in enable(); waiter_fcc.closure points at
	 * the Closure held by waiter). */
	zval waiter;
	zend_fcall_info_cache waiter_fcc;
	/* Factories that were registered for tcp and unix before enable(). */
	php_stream_transport_factory saved_tcp;
	php_stream_transport_factory saved_unix;
	bool enabled;
	/* FIBERIO_HOOK_* bits passed to enable(), 0 while disabled. */
	zend_long hooks;
ZEND_END_MODULE_GLOBALS(fiberio)

ZEND_EXTERN_MODULE_GLOBALS(fiberio)
#define FIBERIO_G(v) ZEND_MODULE_GLOBALS_ACCESSOR(fiberio, v)

/* fiberio.c */
fiberio_wait_result fiberio_wait(php_stream *stream, fiberio_sock *sock, int park,
		php_socket_t fd, int events, int poll_events, struct timeval *timeout);
void fiberio_invoke_waiter(zval *stream_arg, int events, struct timeval *timeout,
		fiberio_wait_result *result);
fiberio_timer_result fiberio_wait_timer(struct timeval *timeout);
fiberio_wait_result fiberio_wait_fd(php_socket_t fd, int events, struct timeval *timeout);
bool fiberio_can_call_waiter(void);
bool fiberio_stream_busy(fiberio_sock *sock, int op);
ssize_t fiberio_send_nowait(php_socket_t fd, const void *buf, size_t len, int flags);
void fiberio_waiter_res_release(fiberio_sock *sock);
void fiberio_deadline(struct timeval *deadline, const struct timeval *timeout);
bool fiberio_remaining(const struct timeval *deadline, struct timeval *remaining);

/* fiberio_socket.c */
php_stream *fiberio_socket_factory(const char *proto, size_t protolen,
		const char *resourcename, size_t resourcenamelen,
		const char *persistent_id, int options, int flags,
		struct timeval *timeout,
		php_stream_context *context STREAMS_DC);
bool fiberio_is_tcp_stream(php_stream *stream);

/* fiberio_dns.c */
void fiberio_dns_minit(void);
void fiberio_dns_mshutdown(void);
fiberio_dns_status fiberio_dns_resolve(const char *host, const struct addrinfo *hints,
		struct timeval *timeout, int *rc, int *err, struct addrinfo **res);
int fiberio_getaddresses(const char *host, int socktype, struct sockaddr ***sal,
		zend_string **error_string, struct timeval *timeout);

/* fiberio_tls.c */
void fiberio_tls_minit(void);
void fiberio_tls_mshutdown(void);
const char *fiberio_tls_version(void);
bool fiberio_tls_available(void);
bool fiberio_tls_active(const fiberio_sock *sock);
char *fiberio_tls_url_name(const char *resourcename, size_t resourcenamelen,
		bool persistent, php_stream_context *context);
int fiberio_tls_crypto_option(php_stream *stream, fiberio_sock *sock, void *ptrparam);
ssize_t fiberio_tls_io(bool read, php_stream *stream, fiberio_sock *sock, char *buf, size_t count);
void fiberio_tls_meta_data(fiberio_sock *sock, zval *meta);
bool fiberio_tls_alive(php_stream *stream, fiberio_sock *sock, struct timeval *tv);
bool fiberio_tls_cast(php_stream *stream, fiberio_sock *sock, int castas, void **ret, int *result);
void fiberio_tls_close(php_stream *stream, fiberio_sock *sock, int close_handle);

#if defined(ZTS) && defined(COMPILE_DL_FIBERIO)
ZEND_TSRMLS_CACHE_EXTERN()
#endif

#endif /* PHP_FIBERIO_H */
