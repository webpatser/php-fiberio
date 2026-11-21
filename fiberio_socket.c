/*
  +----------------------------------------------------------------------+
  | php-fiberio: fiber-aware tcp:// and unix:// stream transports        |
  +----------------------------------------------------------------------+
  | Author: Christoph Kempen <christoph@downsized.nl>                    |
  +----------------------------------------------------------------------+
  | The socket ops follow PHP 8.6 main/streams/xp_socket.c and the        |
  | connect loop follows main/network.c, so every observable result       |
  | (return values, eof, timed_out, notices, error texts) matches stock   |
  | PHP. The one difference: a wait for readiness goes through            |
  | fiberio_wait(), which parks the current fiber via the userland        |
  | waiter instead of blocking the process in poll().                     |
  +----------------------------------------------------------------------+
*/

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>

#include "php.h"
#include "ext/standard/file.h"
#include "php_network.h"
#include "php_fiberio.h"

#ifndef MSG_DONTWAIT
# error "php-fiberio needs MSG_DONTWAIT"
#endif

#ifndef MSG_PEEK
# define MSG_PEEK 0
#endif

#define FIBERIO_TIMEOUT_ERROR ETIMEDOUT

static const php_stream_ops fiberio_tcp_ops;
static const php_stream_ops fiberio_unix_ops;

/* {{{ I/O */

static ssize_t fiberio_sockop_write(php_stream *stream, const char *buf, size_t count)
{
	fiberio_sock *sock = (fiberio_sock *) stream->abstract;
	struct timeval *ptimeout;
	ssize_t didwrite;
	int err;

	if (!sock || sock->s.socket == -1) {
		return 0;
	}

	if (fiberio_stream_busy(sock, FIBERIO_PARK_WRITE)) {
		return -1;
	}

	if (fiberio_tls_active(sock)) {
		return fiberio_tls_io(false, stream, sock, (char *) buf, count);
	}

	ptimeout = sock->s.timeout.tv_sec == -1 ? NULL : &sock->s.timeout;

	for (;;) {
		didwrite = fiberio_send_nowait(sock->s.socket, buf, count, 0);

		if (didwrite > 0) {
			php_stream_notify_progress_increment(PHP_STREAM_CONTEXT(stream), didwrite, 0);
			return didwrite;
		}

		err = php_socket_errno();

		if (PHP_IS_TRANSIENT_ERROR(err)) {
			fiberio_wait_result r;

			if (!sock->s.is_blocked) {
				/* EWOULDBLOCK/EAGAIN is not an error for a non-blocking stream. */
				return 0;
			}

			sock->s.timeout_event = false;
			/* Like stock, every wait gets the full timeout. */
			r = fiberio_wait(stream, sock, FIBERIO_PARK_WRITE, sock->s.socket, FIBERIO_WRITABLE, POLLOUT, ptimeout);

			if (r == FIBERIO_WAIT_READY) {
				continue;
			}
			if (r == FIBERIO_WAIT_ABORTED) {
				/* The waiter threw; the exception reports the failure. */
				return -1;
			}
			if (r == FIBERIO_WAIT_TIMEOUT) {
				sock->s.timeout_event = true;
			} else {
				err = php_socket_errno();
			}
		}

		if (!(stream->flags & PHP_STREAM_FLAG_SUPPRESS_ERRORS)) {
			char *estr = php_socket_strerror(err, NULL, 0);
			fiberio_stream_warn(stream, NetworkSendFailed,
					"Send of %zu bytes failed with errno=%d %s", count, err, estr);
			efree(estr);
		}

		return didwrite;
	}
}

static ssize_t fiberio_sockop_read(php_stream *stream, char *buf, size_t count)
{
	fiberio_sock *sock = (fiberio_sock *) stream->abstract;
	ssize_t nr_bytes;
	int err;

	if (!sock || sock->s.socket == -1) {
		return -1;
	}

	if (fiberio_stream_busy(sock, FIBERIO_PARK_READ)) {
		return -1;
	}

	if (fiberio_tls_active(sock)) {
		return fiberio_tls_io(true, stream, sock, buf, count);
	}

	if (sock->s.is_blocked
			&& !stream->has_buffered_data
			&& !(sock->s.timeout.tv_sec == 0 && sock->s.timeout.tv_usec == 0)) {
		/* Blocking read that may wait: try first, wait on EAGAIN. */
		struct timeval *ptimeout = NULL, deadline, remaining;

		sock->s.timeout_event = false;

		if (sock->s.timeout.tv_sec != -1) {
			ptimeout = &remaining;
			fiberio_deadline(&deadline, &sock->s.timeout);
		}

		for (;;) {
			fiberio_wait_result r;

			nr_bytes = recv(sock->s.socket, buf, count, MSG_DONTWAIT);
			err = php_socket_errno();
			if (nr_bytes >= 0 || !PHP_IS_TRANSIENT_ERROR(err)) {
				break;
			}

			if (ptimeout != NULL && !fiberio_remaining(&deadline, &remaining)) {
				sock->s.timeout_event = true;
				return -1;
			}

			r = fiberio_wait(stream, sock, FIBERIO_PARK_READ, sock->s.socket, FIBERIO_READABLE, PHP_POLLREADABLE, ptimeout);

			if (r == FIBERIO_WAIT_READY) {
				continue;
			}
			if (r == FIBERIO_WAIT_TIMEOUT) {
				sock->s.timeout_event = true;
				return -1;
			}
			if (r == FIBERIO_WAIT_ABORTED) {
				return -1;
			}
			/* poll() failed: stock goes on to a recv() that finds nothing. */
			return 0;
		}
	} else {
		/* Non-blocking stream, zero timeout, or data already buffered:
		 * never wait (stock uses MSG_DONTWAIT here too). */
		nr_bytes = recv(sock->s.socket, buf, count, MSG_DONTWAIT);
		err = php_socket_errno();
	}

	if (nr_bytes < 0) {
		if (PHP_IS_TRANSIENT_ERROR(err)) {
			nr_bytes = 0;
		} else {
			stream->eof = 1;
		}
	} else if (nr_bytes == 0) {
		stream->eof = 1;
	}

	if (nr_bytes > 0) {
		php_stream_notify_progress_increment(PHP_STREAM_CONTEXT(stream), nr_bytes, 0);
	}

	return nr_bytes;
}

static int fiberio_sockop_close(php_stream *stream, int close_handle)
{
	fiberio_sock *sock = (fiberio_sock *) stream->abstract;

	if (!sock) {
		return 0;
	}

	fiberio_waiter_res_release(sock);

	/* close_notify goes out before the descriptor is closed */
	fiberio_tls_close(stream, sock, close_handle);

	if (sock->url_name) {
		pefree(sock->url_name, php_stream_is_persistent(stream));
		sock->url_name = NULL;
	}

	if (close_handle && sock->s.socket != SOCK_ERR) {
		closesocket(sock->s.socket);
		sock->s.socket = SOCK_ERR;
	}

	pefree(sock, php_stream_is_persistent(stream));

	return 0;
}

static int fiberio_sockop_flush(php_stream *stream)
{
	return 0;
}

static int fiberio_sockop_stat(php_stream *stream, php_stream_statbuf *ssb)
{
	fiberio_sock *sock = (fiberio_sock *) stream->abstract;

	return zend_fstat(sock->s.socket, &ssb->sb);
}

static int fiberio_sockop_cast(php_stream *stream, int castas, void **ret)
{
	fiberio_sock *sock = (fiberio_sock *) stream->abstract;

	int result;

	if (!sock) {
		return FAILURE;
	}

	if (fiberio_tls_cast(stream, sock, castas, ret, &result)) {
		return result;
	}

	switch (castas) {
		case PHP_STREAM_AS_STDIO:
			if (ret) {
				*(FILE **) ret = fdopen(sock->s.socket, stream->mode);
				if (*ret) {
					return SUCCESS;
				}
				return FAILURE;
			}
			return SUCCESS;
		case PHP_STREAM_AS_FD_FOR_SELECT:
		case PHP_STREAM_AS_FD_FOR_POLL:
		case PHP_STREAM_AS_FD:
		case PHP_STREAM_AS_SOCKETD:
			if (ret) {
				*(php_socket_t *) ret = sock->s.socket;
			}
			return SUCCESS;
		/* Deliberately no PHP_STREAM_AS_FD_FOR_COPY: stock hands the socket to
		 * php_io_copy(), which waits in poll() and would block the process.
		 * Refusing it makes stream_copy_to_stream() fall back to the read and
		 * write ops, which park the fiber; the bytes copied are the same. */
		default:
			return FAILURE;
	}
}
/* }}} */

/* {{{ Generic options (xp_socket.c php_sockop_set_option) */

static inline int fiberio_sock_sendto(fiberio_sock *sock, const char *buf, size_t buflen, int flags,
		struct sockaddr *addr, socklen_t addrlen)
{
	ssize_t ret;

	if (addr) {
		ret = sendto(sock->s.socket, buf, buflen, flags, addr, addrlen);
	} else {
		ret = send(sock->s.socket, buf, buflen, flags);
	}

	return ret < 0 ? -1 : (int) ret;
}

static inline int fiberio_sock_recvfrom(fiberio_sock *sock, char *buf, size_t buflen, int flags,
		zend_string **textaddr, struct sockaddr **addr, socklen_t *addrlen)
{
	ssize_t ret;

	if (textaddr || addr) {
		php_sockaddr_storage sa;
		socklen_t sl = sizeof(sa);

		ret = recvfrom(sock->s.socket, buf, buflen, flags, (struct sockaddr *) &sa, &sl);
		ret = ret < 0 ? -1 : ret;
		if (sl) {
			php_network_populate_name_from_sockaddr((struct sockaddr *) &sa, sl, textaddr, addr, addrlen);
		} else {
			if (textaddr) {
				*textaddr = ZSTR_EMPTY_ALLOC();
			}
			if (addr) {
				*addr = NULL;
				*addrlen = 0;
			}
		}
	} else {
		ret = recv(sock->s.socket, buf, buflen, flags);
		ret = ret < 0 ? -1 : ret;
	}

	return (int) ret;
}

static int fiberio_sockop_set_option(php_stream *stream, int option, int value, void *ptrparam)
{
	fiberio_sock *sock = (fiberio_sock *) stream->abstract;
	php_stream_xport_param *xparam;
	int oldmode, flags;

	if (!sock) {
		return PHP_STREAM_OPTION_RETURN_NOTIMPL;
	}

	switch (option) {
		case PHP_STREAM_OPTION_CHECK_LIVENESS: {
			struct timeval tv;
			char buf;
			int alive = 1;

			if (value == -1) {
				if (sock->s.timeout.tv_sec == -1) {
					tv.tv_sec = FG(default_socket_timeout);
					tv.tv_usec = 0;
				} else if (fiberio_tls_available() && stream->ops == &fiberio_tcp_ops) {
					/* openssl's tcp transport (the stock one when ext/openssl
					 * is loaded) uses the connect timeout here */
					tv = sock->connect_timeout;
				} else {
					tv = sock->s.timeout;
				}
			} else {
				tv.tv_sec = value;
				tv.tv_usec = 0;
			}

			if (sock->s.socket == -1) {
				alive = 0;
			} else if (fiberio_tls_active(sock)) {
				alive = fiberio_tls_alive(stream, sock, &tv);
			} else if (
				(value == 0 && !(stream->flags & PHP_STREAM_FLAG_NO_IO))
				|| php_pollfd_for(sock->s.socket, PHP_POLLREADABLE|POLLPRI, &tv) > 0
			) {
				ssize_t ret = recv(sock->s.socket, &buf, sizeof(buf), MSG_PEEK|MSG_DONTWAIT);

				if (0 == ret) {
					/* the counterpart did properly shutdown */
					alive = 0;
				} else if (0 > ret) {
					int err = php_socket_errno();
					if (err != EWOULDBLOCK && err != EMSGSIZE && err != EAGAIN) {
						/* there was an unrecoverable error */
						alive = 0;
					}
				}
			}
			return alive ? PHP_STREAM_OPTION_RETURN_OK : PHP_STREAM_OPTION_RETURN_ERR;
		}

		case PHP_STREAM_OPTION_BLOCKING:
			oldmode = sock->s.is_blocked;
			if (SUCCESS == php_set_sock_blocking(sock->s.socket, value)) {
				sock->s.is_blocked = value;
				return oldmode;
			}
			return PHP_STREAM_OPTION_RETURN_ERR;

		case PHP_STREAM_OPTION_READ_TIMEOUT:
			sock->s.timeout = *(struct timeval *) ptrparam;
			sock->s.timeout_event = false;
			return PHP_STREAM_OPTION_RETURN_OK;

		case PHP_STREAM_OPTION_META_DATA_API:
			fiberio_tls_meta_data(sock, (zval *) ptrparam);
			add_assoc_bool((zval *) ptrparam, "timed_out", sock->s.timeout_event);
			add_assoc_bool((zval *) ptrparam, "blocked", sock->s.is_blocked);
			add_assoc_bool((zval *) ptrparam, "eof", stream->eof);
			return PHP_STREAM_OPTION_RETURN_OK;

		case PHP_STREAM_OPTION_CRYPTO_API:
			/* Only tcp: stock unix:// streams have no crypto either. */
			if (stream->ops == &fiberio_tcp_ops) {
				/* Reading the crypto status touches neither the socket nor the
				 * SSL object, so another fiber may ask while one is parked. */
				if (((php_stream_xport_crypto_param *) ptrparam)->op != STREAM_XPORT_CRYPTO_OP_GET_STATUS
					&& fiberio_stream_busy(sock, FIBERIO_PARK_BOTH)
				) {
					((php_stream_xport_crypto_param *) ptrparam)->outputs.returncode = -1;
					return PHP_STREAM_OPTION_RETURN_OK;
				}
				return fiberio_tls_crypto_option(stream, sock, ptrparam);
			}
			return PHP_STREAM_OPTION_RETURN_NOTIMPL;

		case PHP_STREAM_OPTION_XPORT_API:
			xparam = (php_stream_xport_param *) ptrparam;

			switch (xparam->op) {
				case STREAM_XPORT_OP_LISTEN:
					xparam->outputs.returncode = (listen(sock->s.socket, xparam->inputs.backlog) == 0) ? 0 : -1;
					return PHP_STREAM_OPTION_RETURN_OK;

				case STREAM_XPORT_OP_GET_NAME:
					xparam->outputs.returncode = php_network_get_sock_name(sock->s.socket,
							xparam->want_textaddr ? &xparam->outputs.textaddr : NULL,
							xparam->want_addr ? &xparam->outputs.addr : NULL,
							xparam->want_addr ? &xparam->outputs.addrlen : NULL);
					return PHP_STREAM_OPTION_RETURN_OK;

				case STREAM_XPORT_OP_GET_PEER_NAME:
					xparam->outputs.returncode = php_network_get_peer_name(sock->s.socket,
							xparam->want_textaddr ? &xparam->outputs.textaddr : NULL,
							xparam->want_addr ? &xparam->outputs.addr : NULL,
							xparam->want_addr ? &xparam->outputs.addrlen : NULL);
					return PHP_STREAM_OPTION_RETURN_OK;

				case STREAM_XPORT_OP_SEND:
					flags = 0;
					if ((xparam->inputs.flags & STREAM_OOB) == STREAM_OOB) {
						flags |= MSG_OOB;
					}
					xparam->outputs.returncode = fiberio_sock_sendto(sock,
							xparam->inputs.buf, xparam->inputs.buflen, flags,
							xparam->inputs.addr, xparam->inputs.addrlen);
					if (xparam->outputs.returncode == -1) {
						char *err = php_socket_strerror(php_socket_errno(), NULL, 0);
						fiberio_stream_warn(stream, NetworkSendFailed, "%s", err);
						efree(err);
					}
					return PHP_STREAM_OPTION_RETURN_OK;

				case STREAM_XPORT_OP_RECV:
					flags = 0;
					if ((xparam->inputs.flags & STREAM_OOB) == STREAM_OOB) {
						flags |= MSG_OOB;
					}
					if ((xparam->inputs.flags & STREAM_PEEK) == STREAM_PEEK) {
						flags |= MSG_PEEK;
					}
					xparam->outputs.returncode = fiberio_sock_recvfrom(sock,
							xparam->inputs.buf, xparam->inputs.buflen, flags,
							xparam->want_textaddr ? &xparam->outputs.textaddr : NULL,
							xparam->want_addr ? &xparam->outputs.addr : NULL,
							xparam->want_addr ? &xparam->outputs.addrlen : NULL);
					return PHP_STREAM_OPTION_RETURN_OK;

#ifdef HAVE_SHUTDOWN
				case STREAM_XPORT_OP_SHUTDOWN: {
					static const int shutdown_how[] = {SHUT_RD, SHUT_WR, SHUT_RDWR};

					xparam->outputs.returncode = shutdown(sock->s.socket, shutdown_how[xparam->how]);
					return PHP_STREAM_OPTION_RETURN_OK;
				}
#endif

				default:
					break;
			}
			break;

		default:
			break;
	}

	return PHP_STREAM_OPTION_RETURN_NOTIMPL;
}
/* }}} */

/* {{{ Address parsing (xp_socket.c) */

static inline void fiberio_parse_unix_address(php_stream *stream, php_stream_xport_param *xparam,
		struct sockaddr_un *unix_addr)
{
	bool is_abstract_ns;
	unsigned long max_length;

	memset(unix_addr, 0, sizeof(*unix_addr));
	unix_addr->sun_family = AF_UNIX;

	/* Abstract namespace does not need to be NUL-terminated, while path-based
	 * sockets should be. */
	is_abstract_ns = xparam->inputs.namelen > 0 && xparam->inputs.name[0] == '\0';
	max_length = is_abstract_ns ? sizeof(unix_addr->sun_path) : sizeof(unix_addr->sun_path) - 1;

	if (xparam->inputs.namelen > max_length) {
		xparam->inputs.namelen = max_length;
		fiberio_stream_notice(stream, InvalidPath,
				"socket path exceeded the maximum allowed length of %lu bytes and was truncated",
				max_length);
	}

	memcpy(unix_addr->sun_path, xparam->inputs.name, xparam->inputs.namelen);
}

static inline bool fiberio_parse_port(const char *str, int *portno)
{
	/* Like atoi(), but reject ports that do not fit in 16 bits */
	zend_long port = ZEND_STRTOL(str, NULL, 10);
	if (port < 0 || port > 65535) {
		return false;
	}
	*portno = (int) port;
	return true;
}

static inline char *fiberio_parse_ip_address_ex(const char *str, size_t str_len, int *portno, int get_err, zend_string **err)
{
	const char *colon;

	if (memchr(str, '\0', str_len)) {
		*err = ZSTR_INIT_LITERAL("The hostname must not contain null bytes", 0);
		return NULL;
	}

#ifdef HAVE_IPV6
	if (*(str) == '[' && str_len > 1) {
		/* IPV6 notation to specify raw address with port (i.e. [fe80::1]:80) */
		const char *p = memchr(str + 1, ']', str_len - 2);
		if (!p || *(p + 1) != ':') {
			if (get_err) {
				*err = strpprintf(0, "Failed to parse IPv6 address \"%s\"", str);
			}
			return NULL;
		}
		if (!fiberio_parse_port(p + 2, portno)) {
			if (get_err) {
				*err = strpprintf(0, "Failed to parse port of address \"%s\"", str);
			}
			return NULL;
		}
		return estrndup(str + 1, p - str - 1);
	}
#endif
	if (str_len) {
		colon = memchr(str, ':', str_len - 1);
	} else {
		colon = NULL;
	}
	if (colon) {
		if (!fiberio_parse_port(colon + 1, portno)) {
			if (get_err) {
				*err = strpprintf(0, "Failed to parse port of address \"%s\"", str);
			}
			return NULL;
		}
		return estrndup(str, colon - str);
	}
	if (get_err) {
		*err = strpprintf(0, "Failed to parse address \"%s\"", str);
	}
	return NULL;
}

static inline char *fiberio_parse_ip_address(php_stream_xport_param *xparam, int *portno)
{
	return fiberio_parse_ip_address_ex(xparam->inputs.name, xparam->inputs.namelen, portno,
			xparam->want_errortext, &xparam->outputs.error_text);
}
/* }}} */

/* {{{ Socket context options (xp_socket.c, PHP 8.6) */

/* php_sockop_parse_buffer_sizes(): so_rcvbuf / so_sndbuf. Returns -1 with
 * the stock error text for a value outside 1 .. INT_MAX. */
static int fiberio_parse_buffer_sizes(php_stream *stream, php_stream_xport_param *xparam,
		php_sockvals *sockvals)
{
	zval *tmpzval;

	if (!PHP_STREAM_CONTEXT(stream)) {
		return 0;
	}

#ifdef SO_RCVBUF
	if ((tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_rcvbuf")) != NULL) {
		zend_long bufsize = zval_get_long(tmpzval);

		if (bufsize < 1 || bufsize > INT_MAX) {
			if (xparam->want_errortext) {
				xparam->outputs.error_text = strpprintf(0, "so_rcvbuf context option must be between 1 and %d", INT_MAX);
			}
			return -1;
		}

		sockvals->mask |= PHP_SOCKVAL_SO_RCVBUF;
		sockvals->rcvbuf = (int) bufsize;
	}
#endif

#ifdef SO_SNDBUF
	if ((tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_sndbuf")) != NULL) {
		zend_long bufsize = zval_get_long(tmpzval);

		if (bufsize < 1 || bufsize > INT_MAX) {
			if (xparam->want_errortext) {
				xparam->outputs.error_text = strpprintf(0, "so_sndbuf context option must be between 1 and %d", INT_MAX);
			}
			return -1;
		}

		sockvals->mask |= PHP_SOCKVAL_SO_SNDBUF;
		sockvals->sndbuf = (int) bufsize;
	}
#endif

	return 0;
}

/* The TCP-only options php_tcp_sockop_bind() and _connect() read after the
 * address: so_linger, so_keepalive, tcp_keepidle, tcp_keepintvl and
 * tcp_keepcnt. Only called for tcp streams. */
static void fiberio_parse_tcp_sockvals(php_stream *stream, long *sockopts, php_sockvals *sockvals)
{
	zval *tmpzval;

	if (!PHP_STREAM_CONTEXT(stream)) {
		return;
	}

#ifdef SO_LINGER
	if ((tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_linger")) != NULL) {
		sockvals->mask |= PHP_SOCKVAL_SO_LINGER;
		sockvals->linger = (int) zval_get_long(tmpzval);
	}
#endif

#ifdef SO_KEEPALIVE
	if ((tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_keepalive")) != NULL
		&& zend_is_true(tmpzval)
	) {
		*sockopts |= STREAM_SOCKOP_SO_KEEPALIVE;
	}
#endif

#if defined(TCP_KEEPIDLE) || defined(TCP_KEEPALIVE)
	if ((tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "tcp_keepidle")) != NULL) {
		sockvals->mask |= PHP_SOCKVAL_TCP_KEEPIDLE;
		sockvals->keepalive.keepidle = (int) zval_get_long(tmpzval);
	}
#endif

#ifdef TCP_KEEPINTVL
	if ((tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "tcp_keepintvl")) != NULL) {
		sockvals->mask |= PHP_SOCKVAL_TCP_KEEPINTVL;
		sockvals->keepalive.keepintvl = (int) zval_get_long(tmpzval);
	}
#endif

#ifdef TCP_KEEPCNT
	if ((tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "tcp_keepcnt")) != NULL) {
		sockvals->mask |= PHP_SOCKVAL_TCP_KEEPCNT;
		sockvals->keepalive.keepcnt = (int) zval_get_long(tmpzval);
	}
#endif
}

/* network.c php_network_connect_socket_to_host_ex(): the options it sets on
 * each candidate socket before connecting. */
static void fiberio_apply_connect_sockopts(php_socket_t fd, long sockopts, const php_sockvals *sockvals)
{
#ifdef SO_KEEPALIVE
	if (sockopts & STREAM_SOCKOP_SO_KEEPALIVE) {
		int val = 1;
		setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, (char *) &val, sizeof(val));
	}
#endif

	if (sockvals == NULL) {
		return;
	}

#ifdef SO_LINGER
	if (sockvals->mask & PHP_SOCKVAL_SO_LINGER) {
		/* l_linger is an unsigned short on Windows, so clamp rather than
		 * truncate: a truncated value may still be in range and would then
		 * be applied silently (e.g. 65536 becoming 0, an abortive close). */
		unsigned short secs = sockvals->linger > USHRT_MAX
			? USHRT_MAX : (unsigned short) sockvals->linger;
		struct linger linger_val = {
			.l_onoff = (sockvals->linger > 0),
			.l_linger = sockvals->linger > 0 ? secs : 0
		};
#ifdef SO_LINGER_SEC
		setsockopt(fd, SOL_SOCKET, SO_LINGER_SEC, (char *) &linger_val, sizeof(linger_val));
#else
		setsockopt(fd, SOL_SOCKET, SO_LINGER, (char *) &linger_val, sizeof(linger_val));
#endif
	}
#endif
#if defined(TCP_KEEPIDLE)
	if (sockvals->mask & PHP_SOCKVAL_TCP_KEEPIDLE) {
		setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, (char *) &sockvals->keepalive.keepidle, sizeof(sockvals->keepalive.keepidle));
	}
#elif defined(TCP_KEEPALIVE)
	/* macOS uses TCP_KEEPALIVE instead of TCP_KEEPIDLE */
	if (sockvals->mask & PHP_SOCKVAL_TCP_KEEPIDLE) {
		setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, (char *) &sockvals->keepalive.keepidle, sizeof(sockvals->keepalive.keepidle));
	}
#endif
#ifdef TCP_KEEPINTVL
	if (sockvals->mask & PHP_SOCKVAL_TCP_KEEPINTVL) {
		setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, (char *) &sockvals->keepalive.keepintvl, sizeof(sockvals->keepalive.keepintvl));
	}
#endif
#ifdef TCP_KEEPCNT
	if (sockvals->mask & PHP_SOCKVAL_TCP_KEEPCNT) {
		setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, (char *) &sockvals->keepalive.keepcnt, sizeof(sockvals->keepalive.keepcnt));
	}
#endif
#ifdef SO_RCVBUF
	if (sockvals->mask & PHP_SOCKVAL_SO_RCVBUF) {
		setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (char *) &sockvals->rcvbuf, sizeof(sockvals->rcvbuf));
	}
#endif
#ifdef SO_SNDBUF
	if (sockvals->mask & PHP_SOCKVAL_SO_SNDBUF) {
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (char *) &sockvals->sndbuf, sizeof(sockvals->sndbuf));
	}
#endif
}
/* }}} */

/* {{{ Connect (network.c php_network_connect_socket / _to_host_ex) */

/* Non-blocking connect; a pending connect waits through fiberio_wait().
 * Returns 0 (connected, or pending when asynchronous) or -1. */
static int fiberio_connect_socket(php_stream *stream, fiberio_sock *sock, php_socket_t fd,
		const struct sockaddr *addr, socklen_t addrlen, bool asynchronous,
		struct timeval *timeout, zend_string **error_string, int *error_code)
{
	int orig_flags, error = 0, ret = 0;
	socklen_t len;

	orig_flags = fcntl(fd, F_GETFL, 0);
	if (orig_flags == -1 || fcntl(fd, F_SETFL, orig_flags | O_NONBLOCK) == -1) {
		error = php_socket_errno();
		if (error_code) {
			*error_code = error;
		}
		if (error_string) {
			*error_string = php_socket_error_str(error);
		}
		return -1;
	}

	if (connect(fd, addr, addrlen) != 0) {
		error = php_socket_errno();

		if (error_code) {
			*error_code = error;
		}

		if (error != EINPROGRESS) {
			if (error_string) {
				*error_string = php_socket_error_str(error);
			}
			return -1;
		}
		if (asynchronous) {
			/* this is fine by us */
			return 0;
		}

		error = 0;
		switch (fiberio_wait(stream, sock, FIBERIO_PARK_BOTH, fd, FIBERIO_WRITABLE, PHP_POLLREADABLE|POLLOUT, timeout)) {
			case FIBERIO_WAIT_READY:
				len = sizeof(error);
				if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *) &error, &len) != 0) {
					ret = -1;
				}
				break;
			case FIBERIO_WAIT_TIMEOUT:
				error = FIBERIO_TIMEOUT_ERROR;
				break;
			case FIBERIO_WAIT_ABORTED:
				error = ECANCELED;
				break;
			case FIBERIO_WAIT_FAILED:
			default:
				ret = -1;
				break;
		}
	}

	if (!asynchronous) {
		/* back to blocking mode, as stock leaves it */
		fcntl(fd, F_SETFL, orig_flags);
	}

	if (error_code) {
		*error_code = error;
	}

	if (error) {
		ret = -1;
		if (error_string) {
			*error_string = php_socket_error_str(error);
		}
	}

	return ret;
}

static php_socket_t fiberio_connect_socket_to_host(php_stream *stream, fiberio_sock *sock, const char *host, unsigned short port,
		bool asynchronous, struct timeval *timeout, zend_string **error_string,
		int *error_code, const char *bindto, unsigned short bindport, long sockopts,
		const php_sockvals *sockvals)
{
	struct sockaddr **sal, **psal, *sa;
	struct timeval working_timeout = {0, 0}, limit_time = {0, 0};
	socklen_t socklen;
	php_socket_t fd;
	bool fatal = false;
	int n;

	/* Inside a fiber the lookup runs in a helper thread, bounded by the
	 * connect timeout (expiry gives the stock EAI_AGAIN failure), and the
	 * time it took comes off that timeout, so lookup plus connect stay
	 * within it. An asynchronous connect never waits for the connect, so
	 * like stock its lookup is unbounded; so is one with a zero or negative
	 * timeout. Outside a fiber the stock lookup blocks and, as in stock,
	 * does not count against the connect timeout. */
	bool dns_timed = !asynchronous && timeout != NULL && timeout->tv_sec >= 0
		&& (timeout->tv_sec > 0 || timeout->tv_usec > 0)
		&& FIBERIO_G(enabled) && (FIBERIO_G(hooks) & FIBERIO_HOOK_DNS)
		&& fiberio_can_call_waiter();

	if (dns_timed) {
		fiberio_deadline(&limit_time, timeout);
	}

	if (fiberio_getaddresses(host, SOCK_STREAM, &psal, error_string, asynchronous ? NULL : timeout) == 0) {
		/* could not resolve address(es) */
		if (error_code && EG(exception)) {
			*error_code = ECANCELED;
		}
		return -1;
	}

	if (dns_timed) {
		/* An expired deadline leaves a zero timeout: the connect then
		 * times out unless it completes at once. */
		(void) fiberio_remaining(&limit_time, &working_timeout);
	} else if (timeout) {
		working_timeout = *timeout;
		fiberio_deadline(&limit_time, timeout);
	}

	for (sal = psal; !fatal && *sal != NULL; sal++) {
		sa = *sal;

		switch (sa->sa_family) {
#if defined(HAVE_GETADDRINFO) && defined(HAVE_IPV6)
			case AF_INET6:
				if (!bindto || strchr(bindto, ':')) {
					((struct sockaddr_in6 *) sa)->sin6_port = htons(port);
					socklen = sizeof(struct sockaddr_in6);
				} else {
					/* Expect IPV4 address, skip to the next */
					continue;
				}
				break;
#endif
			case AF_INET:
				((struct sockaddr_in *) sa)->sin_port = htons(port);
				socklen = sizeof(struct sockaddr_in);
				if (bindto && (strchr(bindto, ':') || !strcmp(bindto, "0"))) {
					/* IPV4 sock can not bind to IPV6 address */
					bindto = NULL;
				}
				break;
			default:
				/* Unsupported family, skip to the next */
				continue;
		}

		fd = socket(sa->sa_family, SOCK_STREAM, 0);
		if (fd == SOCK_ERR) {
			continue;
		}

		if (bindto) {
			union {
				struct sockaddr common;
				struct sockaddr_in in4;
#ifdef HAVE_IPV6
				struct sockaddr_in6 in6;
#endif
			} local_address;
			size_t local_address_len = 0;

			memset(&local_address, 0, sizeof(local_address));

			if (sa->sa_family == AF_INET) {
				if (inet_pton(AF_INET, bindto, &local_address.in4.sin_addr) == 1) {
					local_address_len = sizeof(struct sockaddr_in);
					local_address.in4.sin_family = sa->sa_family;
					local_address.in4.sin_port = htons(bindport);
				}
			}
#ifdef HAVE_IPV6
			else {
				if (inet_pton(AF_INET6, bindto, &local_address.in6.sin6_addr) == 1) {
					local_address_len = sizeof(struct sockaddr_in6);
					local_address.in6.sin6_family = sa->sa_family;
					local_address.in6.sin6_port = htons(bindport);
				}
			}
#endif
#ifdef IP_BIND_ADDRESS_NO_PORT
			{
				int val = 1;
				(void) setsockopt(fd, SOL_IP, IP_BIND_ADDRESS_NO_PORT, &val, sizeof(val));
			}
#endif
			if (local_address_len == 0) {
				php_error_docref(NULL, E_WARNING, "Invalid IP Address: %s", bindto);
			} else if (bind(fd, &local_address.common, local_address_len)) {
				php_error_docref(NULL, E_WARNING, "Failed to bind to '%s:%d', system said: %s", bindto, bindport, strerror(errno));
			}
		}

		/* free error string received during previous iteration (if any) */
		if (error_string && *error_string) {
			zend_string_release_ex(*error_string, 0);
			*error_string = NULL;
		}

#ifdef TCP_NODELAY
		if (sockopts & STREAM_SOCKOP_TCP_NODELAY) {
			int val = 1;
			setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (char *) &val, sizeof(val));
		}
#endif

		fiberio_apply_connect_sockopts(fd, sockopts, sockvals);

		n = fiberio_connect_socket(stream, sock, fd, sa, socklen, asynchronous,
				timeout ? &working_timeout : NULL, error_string, error_code);

		if (n != -1) {
			php_network_freeaddresses(psal);
			return fd;
		}

		/* The cached waiter resource wraps a dup of this fd: drop it before
		 * the fd number can be reused. */
		fiberio_waiter_res_release(sock);
		closesocket(fd);

		if (EG(exception)) {
			/* The waiter threw: do not try the next address. */
			fatal = true;
		} else if (timeout && !fiberio_remaining(&limit_time, &working_timeout)) {
			/* time limit expired; don't attempt any further connections */
			fatal = true;
		}
	}

	php_network_freeaddresses(psal);

	return -1;
}

static inline int fiberio_tcp_connect(php_stream *stream, fiberio_sock *sock, php_stream_xport_param *xparam)
{
	char *host = NULL, *bindto = NULL;
	int portno, bindport = 0;
	int err = 0;
	int ret;
	zval *tmpzval = NULL;
	long sockopts = STREAM_SOCKOP_NONE;
	php_sockvals sockvals = {0};
	bool asynchronous = xparam->op == STREAM_XPORT_OP_CONNECT_ASYNC;

	if (stream->ops == &fiberio_unix_ops) {
		struct sockaddr_un unix_addr;

		sock->s.socket = socket(PF_UNIX, SOCK_STREAM, 0);

		if (sock->s.socket == SOCK_ERR) {
			if (xparam->want_errortext) {
				xparam->outputs.error_text = strpprintf(0, "Failed to create unix socket");
			}
			return -1;
		}

		fiberio_parse_unix_address(stream, xparam, &unix_addr);

		ret = fiberio_connect_socket(stream, sock, sock->s.socket,
				(const struct sockaddr *) &unix_addr,
				(socklen_t) offsetof(struct sockaddr_un, sun_path) + xparam->inputs.namelen,
				asynchronous, xparam->inputs.timeout,
				xparam->want_errortext ? &xparam->outputs.error_text : NULL,
				&err);

		xparam->outputs.error_code = err;

		goto out;
	}

	host = fiberio_parse_ip_address(xparam, &portno);

	if (host == NULL) {
		return -1;
	}

	if (fiberio_parse_buffer_sizes(stream, xparam, &sockvals) == -1) {
		efree(host);
		return -1;
	}

	if (PHP_STREAM_CONTEXT(stream) && (tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "bindto")) != NULL) {
		if (Z_TYPE_P(tmpzval) != IS_STRING) {
			if (xparam->want_errortext) {
				xparam->outputs.error_text = strpprintf(0, "local_addr context option is not a string.");
			}
			efree(host);
			return -1;
		}
		bindto = fiberio_parse_ip_address_ex(Z_STRVAL_P(tmpzval), Z_STRLEN_P(tmpzval), &bindport, xparam->want_errortext, &xparam->outputs.error_text);
	}

	if (PHP_STREAM_CONTEXT(stream)
		&& (tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "tcp_nodelay")) != NULL
		&& zend_is_true(tmpzval)
	) {
		sockopts |= STREAM_SOCKOP_TCP_NODELAY;
	}

	fiberio_parse_tcp_sockvals(stream, &sockopts, &sockvals);

	sock->s.socket = fiberio_connect_socket_to_host(stream, sock, host, portno,
			asynchronous, xparam->inputs.timeout,
			xparam->want_errortext ? &xparam->outputs.error_text : NULL,
			&err, bindto, bindport, sockopts, sockvals.mask ? &sockvals : NULL);

	ret = sock->s.socket == -1 ? -1 : 0;
	xparam->outputs.error_code = err;

	efree(host);
	if (bindto) {
		efree(bindto);
	}

out:
	if (ret >= 0 && asynchronous && err == EINPROGRESS) {
		/* indicates pending connection */
		return 1;
	}

	return ret;
}
/* }}} */

/* {{{ Bind / accept (xp_socket.c) */

static inline int fiberio_tcp_bind(php_stream *stream, fiberio_sock *sock, php_stream_xport_param *xparam)
{
	char *host = NULL;
	int portno, err, result;
	long sockopts = STREAM_SOCKOP_NONE;
	php_sockvals sockvals = {0};
	zval *tmpzval = NULL;

	if (stream->ops == &fiberio_unix_ops) {
		struct sockaddr_un unix_addr;

		sock->s.socket = socket(PF_UNIX, SOCK_STREAM, 0);

		if (sock->s.socket == SOCK_ERR) {
			if (xparam->want_errortext) {
				char errstr[256];
				xparam->outputs.error_text = strpprintf(0, "Failed to create unix socket %s",
						php_socket_strerror(errno, errstr, sizeof(errstr)));
			}
			return -1;
		}

		fiberio_parse_unix_address(stream, xparam, &unix_addr);

		result = bind(sock->s.socket, (const struct sockaddr *) &unix_addr,
			(socklen_t) offsetof(struct sockaddr_un, sun_path) + xparam->inputs.namelen);
		if (result == -1 && xparam->want_errortext) {
			char errstr[256];
			xparam->outputs.error_text = strpprintf(0, "%s", php_socket_strerror_s(errno, errstr, sizeof(errstr)));
		}
		return result;
	}

	host = fiberio_parse_ip_address(xparam, &portno);

	if (host == NULL) {
		return -1;
	}

	if (fiberio_parse_buffer_sizes(stream, xparam, &sockvals) == -1) {
		efree(host);
		return -1;
	}

#ifdef IPV6_V6ONLY
	if (PHP_STREAM_CONTEXT(stream)
		&& (tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "ipv6_v6only")) != NULL
		&& Z_TYPE_P(tmpzval) != IS_NULL
	) {
		sockopts |= STREAM_SOCKOP_IPV6_V6ONLY;
		sockopts |= STREAM_SOCKOP_IPV6_V6ONLY_ENABLED * zend_is_true(tmpzval);
	}
#endif

#ifdef SO_REUSEPORT
	if (PHP_STREAM_CONTEXT(stream)
		&& (tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_reuseport")) != NULL
		&& zend_is_true(tmpzval)
	) {
		sockopts |= STREAM_SOCKOP_SO_REUSEPORT;
	}
#endif

#ifdef SO_REUSEADDR
	/* SO_REUSEADDR is enabled by default so this option is just to disable it if set to false. */
	if (!PHP_STREAM_CONTEXT(stream)
		|| (tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "so_reuseaddr")) == NULL
		|| zend_is_true(tmpzval)
	) {
		sockopts |= STREAM_SOCKOP_SO_REUSEADDR;
	}
#endif

	fiberio_parse_tcp_sockvals(stream, &sockopts, &sockvals);

	sock->s.socket = php_network_bind_socket_to_local_addr_ex(host, portno, SOCK_STREAM, sockopts,
			sockvals.mask ? &sockvals : NULL,
			xparam->want_errortext ? &xparam->outputs.error_text : NULL,
			&err);

	efree(host);

	return sock->s.socket == -1 ? -1 : 0;
}

static inline int fiberio_tcp_accept(php_stream *stream, fiberio_sock *sock,
		php_stream_xport_param *xparam STREAMS_DC)
{
	php_sockvals sockvals = {0};
	zval *tmpzval = NULL;
	php_socket_t clisock;

	xparam->outputs.client = NULL;

	if (PHP_STREAM_CONTEXT(stream)) {
		tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "tcp_nodelay");
		if (tmpzval != NULL && zend_is_true(tmpzval)) {
			sockvals.mask |= PHP_SOCKVAL_TCP_NODELAY;
			sockvals.tcp_nodelay = 1;
		}
		tmpzval = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "socket", "tcp_keepidle");
		if (tmpzval != NULL) {
			sockvals.mask |= PHP_SOCKVAL_TCP_KEEPIDLE;
			sockvals.keepalive.keepidle = (int) zval_get_long(tmpzval);
		}
	}

	clisock = php_network_accept_incoming_ex(sock->s.socket,
		xparam->want_textaddr ? &xparam->outputs.textaddr : NULL,
		xparam->want_addr ? &xparam->outputs.addr : NULL,
		xparam->want_addr ? &xparam->outputs.addrlen : NULL,
		xparam->inputs.timeout,
		xparam->want_errortext ? &xparam->outputs.error_text : NULL,
		&xparam->outputs.error_code,
		&sockvals);

	if (clisock != SOCK_ERR) {
		fiberio_sock *clisockdata = (fiberio_sock *) emalloc(sizeof(*clisockdata));

		memcpy(clisockdata, sock, sizeof(*clisockdata));
		clisockdata->s.socket = clisock;
		clisockdata->waiter_res = NULL;
		clisockdata->waiter_fd = -1;
		clisockdata->persistent = false;
		clisockdata->tls = NULL;
		clisockdata->url_name = NULL;
		clisockdata->crypto_method = 0;
		clisockdata->enable_on_connect = false;
		clisockdata->parked = FIBERIO_PARK_NONE;
		clisockdata->park_depth = 0;
		clisockdata->park_saved_nofclose = false;
#ifdef __linux__
		/* O_NONBLOCK is not inherited on Linux */
		clisockdata->s.is_blocked = true;
#endif

		xparam->outputs.client = php_stream_alloc_rel(stream->ops, clisockdata, NULL, "r+");
		if (xparam->outputs.client) {
			xparam->outputs.client->ctx = stream->ctx;
			if (stream->ctx) {
				GC_ADDREF(stream->ctx);
			}
		} else {
			closesocket(clisock);
			efree(clisockdata);
		}
	}

	return xparam->outputs.client == NULL ? -1 : 0;
}

static int fiberio_tcp_set_option(php_stream *stream, int option, int value, void *ptrparam)
{
	fiberio_sock *sock = (fiberio_sock *) stream->abstract;
	php_stream_xport_param *xparam;

	if (sock && option == PHP_STREAM_OPTION_XPORT_API) {
		xparam = (php_stream_xport_param *) ptrparam;

		switch (xparam->op) {
			case STREAM_XPORT_OP_CONNECT:
			case STREAM_XPORT_OP_CONNECT_ASYNC:
				xparam->outputs.returncode = fiberio_tcp_connect(stream, sock, xparam);

				/* xp_ssl.c php_openssl_sockop_set_option(): ssl:// and friends
				 * run the handshake right after the connect. */
				if (sock->enable_on_connect
					&& (xparam->outputs.returncode == 0
						|| (xparam->op == STREAM_XPORT_OP_CONNECT_ASYNC
							&& xparam->outputs.returncode == 1
							&& xparam->outputs.error_code == EINPROGRESS))
				) {
					php_stream *session_stream = NULL;
					zval *val;

					if (PHP_STREAM_CONTEXT(stream)
						&& (val = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "ssl", "session_stream")) != NULL
					) {
						php_stream_from_zval_no_verify(session_stream, val);
					}

					if (php_stream_xport_crypto_setup(stream, sock->crypto_method, session_stream) < 0
						|| php_stream_xport_crypto_enable(stream, 1) < 0
					) {
						/* A throwing waiter already reports the failure. */
						if (!EG(exception)) {
							fiberio_stream_warn(stream, ProtocolError, "Failed to enable crypto");
						}
						xparam->outputs.returncode = -1;
					}
				}
				return PHP_STREAM_OPTION_RETURN_OK;

			case STREAM_XPORT_OP_BIND:
				xparam->outputs.returncode = fiberio_tcp_bind(stream, sock, xparam);
				return PHP_STREAM_OPTION_RETURN_OK;

			case STREAM_XPORT_OP_ACCEPT:
				xparam->outputs.returncode = fiberio_tcp_accept(stream, sock, xparam STREAMS_CC);
				return PHP_STREAM_OPTION_RETURN_OK;

			default:
				break;
		}
	}

	return fiberio_sockop_set_option(stream, option, value, ptrparam);
}
/* }}} */

/* {{{ Ops tables and factory */

static const php_stream_ops fiberio_tcp_ops = {
	fiberio_sockop_write, fiberio_sockop_read,
	fiberio_sockop_close, fiberio_sockop_flush,
	"tcp_socket/fiberio",
	NULL, /* seek */
	fiberio_sockop_cast,
	fiberio_sockop_stat,
	fiberio_tcp_set_option,
};

static const php_stream_ops fiberio_unix_ops = {
	fiberio_sockop_write, fiberio_sockop_read,
	fiberio_sockop_close, fiberio_sockop_flush,
	"unix_socket/fiberio",
	NULL, /* seek */
	fiberio_sockop_cast,
	fiberio_sockop_stat,
	fiberio_tcp_set_option,
};

static int fiberio_xport_index(const char *proto, size_t protolen)
{
	for (int i = 0; i < FIBERIO_XPORT_COUNT; i++) {
		if (protolen == fiberio_xports[i].len && memcmp(proto, fiberio_xports[i].name, protolen) == 0) {
			return i;
		}
	}
	return -1;
}

/*
 * ssl://, tls:// and tlsv1.x:// streams use fiberio_tcp_ops too, so their
 * stream_type is "tcp_socket/fiberio" where stock reports "tcp_socket/ssl".
 * Checked against php-src PHP-8.6: nothing compares a stream against the
 * "tcp_socket/ssl" label. The only ops identity checks are
 *  - xp_ssl.c php_openssl_setup_crypto(): a session stream (the
 *    stream_socket_enable_crypto() argument or the "session_stream" ssl
 *    context option) must have php_openssl_socket_ops. fiberio_tls_setup()
 *    accepts fiberio tcp streams there instead; mixing a fiberio stream with
 *    a stock ssl stream as the session source gives "Supplied session stream
 *    must be an SSL enabled stream" (a persistent ssl:// stream is stock, see
 *    below, and so is one whose context asks for a PHP 8.6 TLS feature
 *    fiberio_tls.c does not implement).
 *  - ext/sockets socket_import_stream(): PHP_STREAM_IS_SOCKET, Windows only,
 *    and stock ssl streams fail it as well.
 *  - mysqlnd_auth.c compares the label with "unix_socket" (not ssl related;
 *    unix_socket/fiberio already differs there).
 * Everything else uses the label for messages only (cast.c, posix.c).
 */
php_stream *fiberio_socket_factory(const char *proto, size_t protolen,
		const char *resourcename, size_t resourcenamelen,
		const char *persistent_id, int options, int flags,
		struct timeval *timeout,
		php_stream_context *context STREAMS_DC)
{
	const php_stream_ops *ops;
	php_stream_transport_factory saved;
	fiberio_sock *sock;
	php_stream *stream;
	bool persistent = persistent_id != NULL;
	zend_long crypto_method = 0;
	bool stock = persistent;
	int idx = fiberio_xport_index(proto, protolen);

	if (idx < 0) {
		/* only registered for the fiberio_xports[] names */
		return NULL;
	}

	ops = idx == FIBERIO_XPORT_UNIX ? &fiberio_unix_ops : &fiberio_tcp_ops;
	saved = FIBERIO_G(saved)[idx];

	if (fiberio_xports[idx].crypto_method != 0) {
		/* Crypto transports only as a client and with the hook on; servers
		 * need server-side TLS, which fiberio_tls.c does not do. */
		stock = stock
			|| (flags & STREAM_XPORT_SERVER)
			|| !(FIBERIO_G(hooks) & FIBERIO_HOOK_SSL)
			|| !fiberio_tls_available()
			|| fiberio_tls_unsupported_option(context) != NULL;

		crypto_method = fiberio_xports[idx].crypto_method;
		if (idx == FIBERIO_XPORT_SSL || idx == FIBERIO_XPORT_TLS) {
			/* php_openssl_get_crypto_method() */
			zval *val;

			if (context && (val = php_stream_context_get_option(context, "ssl", "crypto_method")) != NULL) {
				crypto_method = zval_get_long(val);
				crypto_method |= (1 << 0); /* STREAM_CRYPTO_IS_CLIENT (xp_ssl.c) */
			}
		}
	}

	if (stock) {
		/* A persistent stream outlives the request, and with it the hook:
		 * a later request with the hook off would still run fiberio's ops.
		 * Hand it (and whatever else fiberio does not take) to the transport
		 * that was registered before enable(). */
		if (saved != NULL && saved != fiberio_socket_factory) {
			return saved(proto, protolen, resourcename, resourcenamelen, persistent_id,
					options, flags, timeout, context STREAMS_REL_CC);
		}
		if (crypto_method != 0) {
			/* never swapped without a saved factory; be safe */
			return NULL;
		}
	}

	sock = pemalloc(sizeof(fiberio_sock), persistent);
	memset(sock, 0, sizeof(fiberio_sock));

	sock->s.is_blocked = true;
	sock->s.timeout.tv_sec = FG(default_socket_timeout);
	sock->s.timeout.tv_usec = 0;
	/* we don't know the socket until we have determined if we are binding or
	 * connecting */
	sock->s.socket = -1;
	sock->waiter_res = NULL;
	sock->waiter_fd = -1;
	sock->persistent = persistent;
	sock->tls = NULL;
	sock->url_name = NULL;
	/* separate timeout for the TLS handshake, as openssl's tcp factory */
	if (timeout != NULL) {
		sock->connect_timeout = *timeout;
	} else {
		sock->connect_timeout.tv_sec = FG(default_socket_timeout);
		sock->connect_timeout.tv_usec = 0;
	}
	sock->crypto_method = crypto_method;
	sock->enable_on_connect = crypto_method != 0;

	stream = php_stream_alloc_rel(ops, sock, persistent_id, "r+");

	if (stream == NULL) {
		pefree(sock, persistent);
		return NULL;
	}

	if (ops == &fiberio_tcp_ops) {
		sock->url_name = fiberio_tls_url_name(resourcename, resourcenamelen, persistent, context);
	}

	return stream;
}

bool fiberio_is_tcp_stream(php_stream *stream)
{
	return stream != NULL && stream->ops == &fiberio_tcp_ops;
}
/* }}} */
