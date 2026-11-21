/*
  +----------------------------------------------------------------------+
  | php-fiberio: fiber-aware tcp:// and unix:// stream transports        |
  +----------------------------------------------------------------------+
  | Author: Christoph Kempen <christoph@downsized.nl>                    |
  +----------------------------------------------------------------------+
  | TLS for fiberio tcp streams. The option handling, the verification   |
  | policy and every warning text follow PHP 8.6 ext/openssl/xp_ssl.c,    |
  | so a client sees the same defaults and the same errors as on stock    |
  | PHP. The difference is the I/O: the SSL object talks to the socket    |
  | through a BIO that never blocks (recv/send with MSG_DONTWAIT), and    |
  | every SSL_ERROR_WANT_READ / WANT_WRITE goes through fiberio_wait(),   |
  | which parks the current fiber instead of blocking the process.        |
  +----------------------------------------------------------------------+
*/

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "php.h"
#include "php_network.h"
#include "php_fiberio.h"

#ifdef HAVE_FIBERIO_OPENSSL

#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

#include "ext/standard/file.h"
#include "ext/standard/md5.h"
#include "ext/uri/php_uri.h"
#include "main/fopen_wrappers.h"
#include "zend_smart_str.h"

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
#include <openssl/evp.h>
#include <openssl/bio.h>

/* {{{ Constants copied from xp_ssl.c / php_openssl.h */

#define FIO_CRYPTO_IS_CLIENT            (1<<0)
#define FIO_CRYPTO_METHOD_SSLv2         (1<<1)
#define FIO_CRYPTO_METHOD_SSLv3         (1<<2)
#define FIO_CRYPTO_METHOD_TLSv1_0       (1<<3)
#define FIO_CRYPTO_METHOD_TLSv1_1       (1<<4)
#define FIO_CRYPTO_METHOD_TLSv1_2       (1<<5)
#define FIO_CRYPTO_METHOD_TLSv1_3       (1<<6)

#ifndef OPENSSL_NO_TLS1_METHOD
#define FIO_HAVE_TLS1 1
#endif
#ifndef OPENSSL_NO_TLS1_1_METHOD
#define FIO_HAVE_TLS11 1
#endif
#ifndef OPENSSL_NO_TLS1_2_METHOD
#define FIO_HAVE_TLS12 1
#endif
#ifndef OPENSSL_NO_TLS1_3
#define FIO_HAVE_TLS13 1
#endif
#ifndef OPENSSL_NO_TLSEXT
#define FIO_HAVE_TLS_SNI 1
#define FIO_HAVE_TLS_ALPN 1
#endif
#ifndef LIBRESSL_VERSION_NUMBER
#define FIO_HAVE_SEC_LEVEL 1
#endif

#ifndef OPENSSL_NO_SSL3
#define FIO_HAVE_SSL3 1
#define FIO_MIN_PROTO_VERSION FIO_CRYPTO_METHOD_SSLv3
#else
#define FIO_MIN_PROTO_VERSION FIO_CRYPTO_METHOD_TLSv1_0
#endif
#ifdef FIO_HAVE_TLS13
#define FIO_MAX_PROTO_VERSION FIO_CRYPTO_METHOD_TLSv1_3
#else
#define FIO_MAX_PROTO_VERSION FIO_CRYPTO_METHOD_TLSv1_2
#endif

#define FIO_DEFAULT_STREAM_VERIFY_DEPTH 9
#define FIO_DEFAULT_STREAM_CIPHERS "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES128-GCM-SHA256:" \
	"ECDHE-RSA-AES256-GCM-SHA384:ECDHE-ECDSA-AES256-GCM-SHA384:DHE-RSA-AES128-GCM-SHA256:" \
	"DHE-DSS-AES128-GCM-SHA256:kEDH+AESGCM:ECDHE-RSA-AES128-SHA256:ECDHE-ECDSA-AES128-SHA256:" \
	"ECDHE-RSA-AES128-SHA:ECDHE-ECDSA-AES128-SHA:ECDHE-RSA-AES256-SHA384:ECDHE-ECDSA-AES256-SHA384:" \
	"ECDHE-RSA-AES256-SHA:ECDHE-ECDSA-AES256-SHA:DHE-RSA-AES128-SHA256:DHE-RSA-AES128-SHA:" \
	"DHE-DSS-AES128-SHA256:DHE-RSA-AES256-SHA256:DHE-DSS-AES256-SHA:DHE-RSA-AES256-SHA:AES128-GCM-SHA256:" \
	"AES256-GCM-SHA384:AES128:AES256:HIGH:!SSLv2:!aNULL:!eNULL:!EXPORT:!DES:!MD5:!RC4:!ADH"

#ifdef HAVE_IPV6
/* Used for IPv6 Address peer verification */
#define EXPAND_IPV6_ADDRESS(_str, _bytes) \
	do { \
		snprintf(_str, 40, "%X:%X:%X:%X:%X:%X:%X:%X", \
			_bytes[0] << 8 | _bytes[1], \
			_bytes[2] << 8 | _bytes[3], \
			_bytes[4] << 8 | _bytes[5], \
			_bytes[6] << 8 | _bytes[7], \
			_bytes[8] << 8 | _bytes[9], \
			_bytes[10] << 8 | _bytes[11], \
			_bytes[12] << 8 | _bytes[13], \
			_bytes[14] << 8 | _bytes[15] \
		); \
	} while(0)
#define FIO_HAVE_IPV6_SAN 1
#endif

/* Simplify ssl context option retrieval (xp_ssl.c) */
#define GET_VER_OPT(_name) \
	(PHP_STREAM_CONTEXT(stream) && (val = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream), "ssl", _name)) != NULL)
#define GET_VER_OPT_STRING(_name, _str) \
	do { \
		if (GET_VER_OPT(_name)) { \
			if (try_convert_to_string(val)) _str = Z_STRVAL_P(val); \
		} \
	} while (0)
#define GET_VER_OPT_STRINGL(_name, _str, _len) \
	do { \
		if (GET_VER_OPT(_name)) { \
			if (try_convert_to_string(val)) { \
				_str = Z_STRVAL_P(val); \
				_len = Z_STRLEN_P(val); \
			} \
		} \
	} while (0)
#define GET_VER_OPT_LONG(_name, _num) \
	if (GET_VER_OPT(_name)) _num = zval_get_long(val)
/* }}} */

struct fiberio_tls {
	SSL *ssl;
	SSL_CTX *ctx;
	bool is_client;
	bool active;
	bool state_set;
	/* STREAM_CRYPTO_STATUS_* of the last handshake step or I/O operation that
	 * returned without waiting (xp_ssl.c sslsock->last_status) */
	int last_status;
};

static BIO_METHOD *fiberio_bio_method = NULL;
static int fiberio_ssl_stream_index = -1;

/* {{{ Non-blocking socket BIO
 *
 * Like BIO_s_socket, but every recv/send uses MSG_DONTWAIT, so the SSL
 * object never blocks no matter what O_NONBLOCK says. The descriptor is
 * borrowed: the BIO never closes it. */

static int fiberio_bio_write(BIO *b, const char *buf, int len)
{
	php_socket_t fd = (php_socket_t) (intptr_t) BIO_get_data(b);
	int flags = 0;
	ssize_t n;

#ifdef MSG_NOSIGNAL
	flags |= MSG_NOSIGNAL;
#endif

	BIO_clear_retry_flags(b);
	n = fiberio_send_nowait(fd, buf, (size_t) len, flags);
	if (n < 0) {
		int err = php_socket_errno();
		if (PHP_IS_TRANSIENT_ERROR(err) || err == EINTR) {
			BIO_set_retry_write(b);
		}
		return -1;
	}

	return (int) n;
}

static int fiberio_bio_read(BIO *b, char *buf, int len)
{
	php_socket_t fd = (php_socket_t) (intptr_t) BIO_get_data(b);
	ssize_t n;

	if (buf == NULL || len <= 0) {
		return 0;
	}

	BIO_clear_retry_flags(b);
	n = recv(fd, buf, (size_t) len, MSG_DONTWAIT);
	if (n < 0) {
		int err = php_socket_errno();
		if (PHP_IS_TRANSIENT_ERROR(err) || err == EINTR) {
			BIO_set_retry_read(b);
		}
		return -1;
	}

	return (int) n;
}

static int fiberio_bio_puts(BIO *b, const char *str)
{
	return fiberio_bio_write(b, str, (int) strlen(str));
}

static long fiberio_bio_ctrl(BIO *b, int cmd, long num, void *ptr)
{
	switch (cmd) {
		case BIO_CTRL_FLUSH:
			return 1;
		case BIO_CTRL_GET_CLOSE:
			return BIO_get_shutdown(b);
		case BIO_CTRL_SET_CLOSE:
			BIO_set_shutdown(b, (int) num);
			return 1;
		case BIO_C_GET_FD:
			if (BIO_get_init(b)) {
				int fd = (int) (intptr_t) BIO_get_data(b);
				if (ptr != NULL) {
					*(int *) ptr = fd;
				}
				return fd;
			}
			return -1;
		default:
			return 0;
	}
}

static int fiberio_bio_create(BIO *b)
{
	BIO_set_data(b, (void *) (intptr_t) -1);
	BIO_set_shutdown(b, BIO_NOCLOSE);
	BIO_set_init(b, 0);
	return 1;
}

static int fiberio_bio_destroy(BIO *b)
{
	/* The descriptor belongs to the stream. */
	BIO_set_data(b, NULL);
	BIO_set_init(b, 0);
	return 1;
}

static BIO *fiberio_bio_new(php_socket_t fd)
{
	BIO *b;

	if (fiberio_bio_method == NULL) {
		return NULL;
	}
	b = BIO_new(fiberio_bio_method);
	if (b == NULL) {
		return NULL;
	}
	BIO_set_data(b, (void *) (intptr_t) fd);
	BIO_set_init(b, 1);
	return b;
}
/* }}} */

/* {{{ Errors (xp_ssl.c php_openssl_handle_ssl_error) */

/* it doesn't matter that we do some hash traversal here, since it is done only
 * in an error condition arising from a network connection problem */
static int fiberio_tls_is_http_stream_talking_to_iis(php_stream *stream)
{
	if (Z_TYPE(stream->wrapperdata) == IS_ARRAY &&
		stream->wrapper &&
		strcasecmp(stream->wrapper->wops->label, "HTTP") == 0
	) {
		/* the wrapperdata is an array zval containing the headers */
		zval *tmp;

#define SERVER_MICROSOFT_IIS	"Server: Microsoft-IIS"
#define SERVER_GOOGLE "Server: GFE/"

		ZEND_HASH_FOREACH_VAL(Z_ARRVAL(stream->wrapperdata), tmp) {
			if (Z_TYPE_P(tmp) != IS_STRING) {
				continue;
			}
			if (zend_string_equals_literal_ci(Z_STR_P(tmp), SERVER_MICROSOFT_IIS)) {
				return 1;
			} else if (zend_string_equals_literal_ci(Z_STR_P(tmp), SERVER_GOOGLE)) {
				return 1;
			}
		} ZEND_HASH_FOREACH_END();
	}
	return 0;
}

/* Returns true for SSL_ERROR_WANT_READ / WANT_WRITE (the caller decides
 * whether to wait), false for everything else. Warnings are word for word
 * those of xp_ssl.c. */
static bool fiberio_tls_handle_error(php_stream *stream, SSL *ssl, int nr_bytes)
{
	int err = SSL_get_error(ssl, nr_bytes);
	char esbuf[512];
	smart_str ebuf = {0};
	unsigned long ecode;
	bool retry = true;

	switch (err) {
		case SSL_ERROR_ZERO_RETURN:
			/* SSL terminated (but socket may still be active) */
			retry = false;
			break;
		case SSL_ERROR_WANT_READ:
		case SSL_ERROR_WANT_WRITE:
			/* re-negotiation, or perhaps the SSL layer needs more
			 * packets: retry in next iteration */
			errno = EAGAIN;
			retry = true;
			break;
		case SSL_ERROR_SYSCALL:
			if (ERR_peek_error() == 0) {
				if (nr_bytes == 0) {
					if (!fiberio_tls_is_http_stream_talking_to_iis(stream) && ERR_get_error() != 0) {
						fiberio_stream_warn(stream, ProtocolError, "SSL: fatal protocol error");
					}
					SSL_set_shutdown(ssl, SSL_SENT_SHUTDOWN|SSL_RECEIVED_SHUTDOWN);
					stream->eof = 1;
					retry = false;
				} else {
					char *estr = php_socket_strerror(php_socket_errno(), NULL, 0);
					fiberio_stream_warn(stream, ProtocolError, "SSL: %s", estr);

					efree(estr);
					retry = false;
				}
				break;
			}

			ZEND_FALLTHROUGH;
		default:
			/* some other error */
			ecode = ERR_get_error();

			switch (ERR_GET_REASON(ecode)) {
				case SSL_R_NO_SHARED_CIPHER:
					fiberio_stream_warn(stream, ProtocolError,
							"SSL_R_NO_SHARED_CIPHER: no suitable shared cipher could be used.  "
							"This could be because the server is missing an SSL certificate "
							"(local_cert context option)");
					retry = false;
					break;

				default:
					do {
						/* NULL is automatically added */
						ERR_error_string_n(ecode, esbuf, sizeof(esbuf));
						if (ebuf.s) {
							smart_str_appendc(&ebuf, '\n');
						}
						smart_str_appends(&ebuf, esbuf);
					} while ((ecode = ERR_get_error()) != 0);

					smart_str_0(&ebuf);

					fiberio_stream_warn(stream, ProtocolError,
							"SSL operation failed with code %d. %s%s",
							err,
							ebuf.s ? "OpenSSL Error messages:\n" : "",
							ebuf.s ? ZSTR_VAL(ebuf.s) : "");
					if (ebuf.s) {
						smart_str_free(&ebuf);
					}
			}

			retry = false;
			errno = 0;
	}

	return retry;
}
/* }}} */

/* {{{ Peer verification (xp_ssl.c) */

static int fiberio_tls_verify_callback(int preverify_ok, X509_STORE_CTX *ctx)
{
	php_stream *stream;
	SSL *ssl;
	int err, depth, ret;
	zval *val;
	zend_ulong allowed_depth = FIO_DEFAULT_STREAM_VERIFY_DEPTH;

	ret = preverify_ok;

	/* determine the status for the current cert */
	err = X509_STORE_CTX_get_error(ctx);
	depth = X509_STORE_CTX_get_error_depth(ctx);

	/* conjure the stream & context to use */
	ssl = X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx());
	stream = (php_stream *) SSL_get_ex_data(ssl, fiberio_ssl_stream_index);
	if (stream == NULL) {
		return ret;
	}

	/* if allow_self_signed is set, make sure that verification succeeds */
	if (err == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT &&
		GET_VER_OPT("allow_self_signed") &&
		zend_is_true(val)
	) {
		ret = 1;
	}

	/* check the depth */
	GET_VER_OPT_LONG("verify_depth", allowed_depth);
	if ((zend_ulong) depth > allowed_depth) {
		ret = 0;
		X509_STORE_CTX_set_error(ctx, X509_V_ERR_CERT_CHAIN_TOO_LONG);
	}

	return ret;
}

/* openssl_backend_common.c php_openssl_x509_fingerprint (hex form) */
static zend_string *fiberio_tls_x509_fingerprint(php_stream *stream, X509 *peer, const char *method)
{
	unsigned char md[EVP_MAX_MD_SIZE];
	const EVP_MD *mdtype;
	unsigned int n;
	zend_string *ret;

	if (!(mdtype = EVP_get_digestbyname(method))) {
		fiberio_stream_warn(stream, Generic, "Unknown digest algorithm");
		return NULL;
	} else if (!X509_digest(peer, mdtype, md, &n)) {
		fiberio_stream_warn(stream, EncodingFailed, "Could not generate signature");
		return NULL;
	}

	ret = zend_string_alloc(n * 2, 0);
	make_digest_ex(ZSTR_VAL(ret), md, n);
	ZSTR_VAL(ret)[n * 2] = '\0';

	return ret;
}

static bool fiberio_tls_x509_fingerprint_is_equal(php_stream *stream, X509 *peer, const char *method,
		const zend_string *expected)
{
	bool is_equal = false;
	zend_string *fingerprint = fiberio_tls_x509_fingerprint(stream, peer, method);

	if (fingerprint) {
		is_equal = zend_string_equals_ci(fingerprint, expected);
		zend_string_release_ex(fingerprint, false);
	}

	return is_equal;
}

static bool fiberio_tls_x509_fingerprint_match(php_stream *stream, X509 *peer, const zval *val)
{
	if (Z_TYPE_P(val) == IS_STRING) {
		const char *method = NULL;

		switch (Z_STRLEN_P(val)) {
			case 32:
				method = "md5";
				break;

			case 40:
				method = "sha1";
				break;
		}

		if (UNEXPECTED(method == NULL)) {
			fiberio_stream_warn(stream, AuthFailed, "peer_fingerprint length doesn't match a md5 or sha1 hash");
			return false;
		}
		if (!fiberio_tls_x509_fingerprint_is_equal(stream, peer, method, Z_STR_P(val))) {
			fiberio_stream_warn(stream, AuthFailed, "peer_fingerprint match failure");
			return false;
		}
		return true;
	} else if (Z_TYPE_P(val) == IS_ARRAY) {
		zval *current;
		zend_string *key;

		if (!zend_hash_num_elements(Z_ARRVAL_P(val))) {
			fiberio_stream_warn(stream, Generic, "Invalid peer_fingerprint array; [algo => fingerprint] form required");
			return false;
		}

		ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(val), key, current) {
			if (key == NULL || Z_TYPE_P(current) != IS_STRING) {
				fiberio_stream_warn(stream, Generic, "Invalid peer_fingerprint array; [algo => fingerprint] form required");
				return false;
			}
			if (!fiberio_tls_x509_fingerprint_is_equal(stream, peer, ZSTR_VAL(key), Z_STR_P(current))) {
				fiberio_stream_warn(stream, AuthFailed, "peer_fingerprint match failure");
				return false;
			}
		} ZEND_HASH_FOREACH_END();

		return true;
	} else {
		fiberio_stream_warn(stream, Generic,
			"Invalid peer_fingerprint value; fingerprint string or array of the form [algo => fingerprint] required");
	}

	return false;
}

static bool fiberio_tls_matches_wildcard_name(const char *subjectname, const char *certname)
{
	const char *wildcard = NULL;
	size_t prefix_len, suffix_len, subject_len;

	if (strcasecmp(subjectname, certname) == 0) {
		return 1;
	}

	/* wildcard, if present, must only be present in the left-most component */
	if (!(wildcard = strchr(certname, '*')) || memchr(certname, '.', wildcard - certname)) {
		return 0;
	}

	/* 1) prefix, if not empty, must match subject */
	prefix_len = wildcard - certname;
	if (prefix_len && strncasecmp(subjectname, certname, prefix_len) != 0) {
		return 0;
	}

	suffix_len = strlen(wildcard + 1);
	subject_len = strlen(subjectname);
	if (suffix_len + prefix_len <= subject_len) {
		/* 2) suffix must match
		 * 3) no . between prefix and suffix
		 **/
		return strcasecmp(wildcard + 1, subjectname + subject_len - suffix_len) == 0 &&
			memchr(subjectname + prefix_len, '.', subject_len - suffix_len - prefix_len) == NULL;
	}

	return 0;
}

static bool fiberio_tls_matches_san_list(X509 *peer, const char *subject_name, bool *has_service_id)
{
	int i, len;
	unsigned char *cert_name = NULL;
	char ipbuffer[64];

	GENERAL_NAMES *alt_names = X509_get_ext_d2i(peer, NID_subject_alt_name, 0, 0);
	int alt_name_count = sk_GENERAL_NAME_num(alt_names);

	*has_service_id = false;

#ifdef FIO_HAVE_IPV6_SAN
	/* detect if subject name is an IPv6 address and expand once if required */
	char subject_name_ipv6_expanded[40];
	unsigned char ipv6[16];
	bool subject_name_is_ipv6 = false;
	subject_name_ipv6_expanded[0] = 0;

	if (inet_pton(AF_INET6, subject_name, &ipv6)) {
		EXPAND_IPV6_ADDRESS(subject_name_ipv6_expanded, ipv6);
		subject_name_is_ipv6 = true;
	}
#endif

	for (i = 0; i < alt_name_count; i++) {
		GENERAL_NAME *san = sk_GENERAL_NAME_value(alt_names, i);

		if (san->type == GEN_DNS) {
			*has_service_id = true;

			if (ASN1_STRING_to_UTF8(&cert_name, san->d.dNSName) < 0) {
				continue;
			}
			if ((size_t) ASN1_STRING_length(san->d.dNSName) != strlen((const char *) cert_name)) {
				OPENSSL_free(cert_name);
				/* prevent null-byte poisoning*/
				continue;
			}

			/* accommodate valid FQDN entries ending in "." */
			len = strlen((const char *) cert_name);
			if (len && strcmp((const char *) &cert_name[len - 1], ".") == 0) {
				cert_name[len - 1] = '\0';
			}

			if (fiberio_tls_matches_wildcard_name(subject_name, (const char *) cert_name)) {
				OPENSSL_free(cert_name);
				sk_GENERAL_NAME_pop_free(alt_names, GENERAL_NAME_free);

				return 1;
			}
			OPENSSL_free(cert_name);
		} else if (san->type == GEN_IPADD) {
			if (ASN1_STRING_length(san->d.iPAddress) == 4) {
				snprintf(ipbuffer, sizeof(ipbuffer), "%d.%d.%d.%d",
					ASN1_STRING_get0_data(san->d.iPAddress)[0],
					ASN1_STRING_get0_data(san->d.iPAddress)[1],
					ASN1_STRING_get0_data(san->d.iPAddress)[2],
					ASN1_STRING_get0_data(san->d.iPAddress)[3]
				);
				if (strcasecmp(subject_name, (const char *) ipbuffer) == 0) {
					sk_GENERAL_NAME_pop_free(alt_names, GENERAL_NAME_free);

					return 1;
				}
			}
#ifdef FIO_HAVE_IPV6_SAN
			else if (ASN1_STRING_length(san->d.ip) == 16 && subject_name_is_ipv6) {
				ipbuffer[0] = 0;
				EXPAND_IPV6_ADDRESS(ipbuffer, ASN1_STRING_get0_data(san->d.iPAddress));
				if (strcasecmp((const char *) subject_name_ipv6_expanded, (const char *) ipbuffer) == 0) {
					sk_GENERAL_NAME_pop_free(alt_names, GENERAL_NAME_free);

					return 1;
				}
			}
#endif
		} else if (san->type == GEN_URI) {
			*has_service_id = true;
		} else if (san->type == GEN_OTHERNAME) {
			char oid[32];

			/* SRV-ID, matched by OID because NID_SRVName needs OpenSSL 3.0 */
			if (OBJ_obj2txt(oid, sizeof(oid), san->d.otherName->type_id, 1) > 0
					&& strcmp(oid, "1.3.6.1.5.5.7.8.7") == 0) {
				*has_service_id = true;
			}
		}
	}

	sk_GENERAL_NAME_pop_free(alt_names, GENERAL_NAME_free);

	return 0;
}

static bool fiberio_tls_matches_common_name(php_stream *stream, X509 *peer, const char *subject_name)
{
	unsigned char *cert_name = NULL;
#if OPENSSL_VERSION_NUMBER < 0x30000000L
	X509_NAME *name;
#else
	const X509_NAME *name;
#endif
	const X509_NAME_ENTRY *name_entry;
	const ASN1_STRING *name_asn1;
	bool is_match = false;
	int name_index;
	int cert_name_len;

	name = X509_get_subject_name(peer);
	name_index = X509_NAME_get_index_by_NID(name, NID_commonName, -1);
	if (name_index == -1) {
		fiberio_stream_warn(stream, NetworkRecvFailed, "Unable to locate peer certificate CN");
		return false;
	}

	name_entry = X509_NAME_get_entry(name, name_index);
	if (name_entry == NULL) {
		fiberio_stream_warn(stream, NetworkRecvFailed, "Unable to locate peer certificate CN");
		return false;
	}
	name_asn1 = X509_NAME_ENTRY_get_data(name_entry);
	cert_name_len = ASN1_STRING_length(name_asn1);
	cert_name = (unsigned char *) OPENSSL_strndup((const char *) ASN1_STRING_get0_data(name_asn1), cert_name_len);
	if (cert_name == NULL) {
		fiberio_stream_warn(stream, NetworkRecvFailed, "Unable to locate peer certificate CN");
		return false;
	}

	if ((size_t) cert_name_len != strlen((const char *) cert_name)) {
		fiberio_stream_warn(stream, AuthFailed, "Peer certificate CN=`%.*s' is malformed", cert_name_len, (const char *) cert_name);
	} else if (fiberio_tls_matches_wildcard_name(subject_name, (const char *) cert_name)) {
		is_match = true;
	} else {
		fiberio_stream_warn(stream, AuthFailed,
			"Peer certificate CN=`%.*s' did not match expected CN=`%s'",
			cert_name_len, (const char *) cert_name, subject_name);
	}

	OPENSSL_free(cert_name);

	return is_match;
}

static zend_result fiberio_tls_apply_peer_verification_policy(SSL *ssl, X509 *peer,
		php_stream *stream, fiberio_sock *sock)
{
	zval *val = NULL;
	zval *peer_fingerprint;
	char *peer_name = NULL;
	int err,
		must_verify_peer,
		must_verify_peer_name,
		must_verify_fingerprint;

	must_verify_peer = GET_VER_OPT("verify_peer")
		? zend_is_true(val)
		: sock->tls->is_client;

	must_verify_peer_name = GET_VER_OPT("verify_peer_name")
		? zend_is_true(val)
		: sock->tls->is_client;

	must_verify_fingerprint = GET_VER_OPT("peer_fingerprint");
	peer_fingerprint = val;

	if ((must_verify_peer || must_verify_peer_name || must_verify_fingerprint) && peer == NULL) {
		fiberio_stream_warn(stream, NetworkRecvFailed, "Could not get peer certificate");
		return FAILURE;
	}

	/* Verify the peer against using CA file/path settings */
	if (must_verify_peer) {
		err = SSL_get_verify_result(ssl);
		switch (err) {
			case X509_V_OK:
				/* fine */
				break;
			case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
				if (GET_VER_OPT("allow_self_signed") && zend_is_true(val)) {
					/* allowed */
					break;
				}
				/* not allowed, so fall through */
				ZEND_FALLTHROUGH;
			default:
				fiberio_stream_warn(stream, AuthFailed, "Could not verify peer: code:%d %s",
						err,
						X509_verify_cert_error_string(err)
				);
				return FAILURE;
		}
	}

	/* If a peer_fingerprint match is required this trumps peer and peer_name verification */
	if (must_verify_fingerprint) {
		if (Z_TYPE_P(peer_fingerprint) == IS_STRING || Z_TYPE_P(peer_fingerprint) == IS_ARRAY) {
			if (!fiberio_tls_x509_fingerprint_match(stream, peer, peer_fingerprint)) {
				return FAILURE;
			}
		} else {
			fiberio_stream_warn(stream, AuthFailed,
				"Expected peer fingerprint must be a string or an array"
			);
			return FAILURE;
		}
	}

	/* verify the host name presented in the peer certificate */
	if (must_verify_peer_name) {
		GET_VER_OPT_STRING("peer_name", peer_name);

		/* If no peer name was specified we use the autodetected url name in client environments */
		if (peer_name == NULL && sock->tls->is_client) {
			peer_name = sock->url_name;
		}

		if (peer_name) {
			bool has_service_id = false;

			if (fiberio_tls_matches_san_list(peer, peer_name, &has_service_id)) {
				return SUCCESS;
			} else if (has_service_id) {
				/* CN must be ignored if the certificate presents a service identity. */
				fiberio_stream_warn(stream, AuthFailed,
					"Peer certificate subjectAltName did not match expected name `%s'",
					peer_name);
				return FAILURE;
			} else if (fiberio_tls_matches_common_name(stream, peer, peer_name)) {
				return SUCCESS;
			} else {
				return FAILURE;
			}
		} else {
			return FAILURE;
		}
	}

	return SUCCESS;
}

static int fiberio_tls_passwd_callback(char *buf, int num, int verify, void *data)
{
	php_stream *stream = (php_stream *) data;
	zval *val = NULL;
	char *passphrase = NULL;

	GET_VER_OPT_STRING("passphrase", passphrase);

	if (passphrase) {
		if (Z_STRLEN_P(val) < (size_t) num - 1) {
			memcpy(buf, Z_STRVAL_P(val), Z_STRLEN_P(val) + 1);
			return (int) Z_STRLEN_P(val);
		}
	}
	return 0;
}

static long fiberio_tls_load_stream_cafile(X509_STORE *cert_store, const char *cafile)
{
	php_stream *stream;
	X509 *cert;
	BIO *buffer = NULL;
	char *line = NULL;
	size_t line_len;
	long certs_added = 0;

	stream = php_stream_open_wrapper(cafile, "rb", 0, NULL);

	if (stream == NULL) {
		php_error(E_WARNING, "failed loading cafile stream: `%s'", cafile);
		return 0;
	} else if (stream->wrapper && stream->wrapper->is_url) {
		fiberio_stream_warn(stream, PermissionDenied, "remote cafile streams are disabled for security purposes");
		php_stream_close(stream);
		return 0;
	}

	while ((line = php_stream_get_line(stream, NULL, 0, &line_len)) != NULL) {
		if (buffer == NULL) {
			if (!strcmp(line, "-----BEGIN CERTIFICATE-----\n") ||
				!strcmp(line, "-----BEGIN CERTIFICATE-----\r\n")
			) {
				buffer = BIO_new(BIO_s_mem());
				if (buffer == NULL) {
					efree(line);
					break;
				}
				BIO_puts(buffer, line);
			}
			efree(line);
			continue;
		}

		BIO_puts(buffer, line);
		if (!strcmp(line, "-----END CERTIFICATE-----") ||
			!strcmp(line, "-----END CERTIFICATE-----\n") ||
			!strcmp(line, "-----END CERTIFICATE-----\r\n")
		) {
			cert = PEM_read_bio_X509(buffer, NULL, NULL, NULL);
			BIO_free(buffer);
			buffer = NULL;
			if (cert && X509_STORE_add_cert(cert_store, cert)) {
				++certs_added;
			}
			X509_free(cert);
		}
		efree(line);
	}

	if (certs_added == 0) {
		fiberio_stream_warn(stream, DecodingFailed, "no valid certs found cafile stream: '%s'", cafile);
	}

	php_stream_close(stream);
	if (buffer != NULL) {
		BIO_free(buffer);
	}

	return certs_added;
}

static zend_result fiberio_tls_enable_peer_verification(SSL_CTX *ctx, php_stream *stream)
{
	zval *val = NULL;
	const char *cafile = NULL;
	const char *capath = NULL;

	GET_VER_OPT_STRING("cafile", cafile);
	GET_VER_OPT_STRING("capath", capath);

	if (cafile == NULL) {
		cafile = zend_ini_string("openssl.cafile", sizeof("openssl.cafile") - 1, 0);
		cafile = (cafile && strlen(cafile)) ? cafile : NULL;
	}

	if (capath == NULL) {
		capath = zend_ini_string("openssl.capath", sizeof("openssl.capath") - 1, 0);
		capath = (capath && strlen(capath)) ? capath : NULL;
	}

	if (cafile || capath) {
		if (!SSL_CTX_load_verify_locations(ctx, cafile, capath)) {
			ERR_clear_error();
			if (cafile && !fiberio_tls_load_stream_cafile(SSL_CTX_get_cert_store(ctx), cafile)) {
				return FAILURE;
			}
		}
	} else {
		/* Client only: the system default CA paths, as xp_ssl.c */
		if (!SSL_CTX_set_default_verify_paths(ctx)) {
			fiberio_stream_warn(stream, ProtocolError,
				"Unable to set default verify locations and no CA settings specified");
			return FAILURE;
		}
	}

	SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, fiberio_tls_verify_callback);

	return SUCCESS;
}

/* openssl.c php_openssl_check_path_ex() for a stream context option */
static bool fiberio_tls_check_path(php_stream *stream, const char *file_path, size_t file_path_len,
		char *real_path, const char *option_name)
{
	const char *error_msg = NULL;

	if (file_path_len == 0) {
		real_path[0] = '\0';
		return true;
	}

	if (zend_char_has_nul_byte(file_path, file_path_len)) {
		error_msg = "must not contain any null bytes";
	} else if (expand_filepath(file_path, real_path) == NULL) {
		error_msg = "must be a valid file path";
	}

	if (error_msg != NULL) {
		fiberio_stream_warn(stream, InvalidPath, "Path for %s option %s", option_name, error_msg);
	} else if (!php_check_open_basedir(real_path)) {
		return true;
	}

	return false;
}

static zend_result fiberio_tls_set_local_cert(SSL_CTX *ctx, php_stream *stream)
{
	zval *val = NULL;
	char *certfile = NULL;
	size_t certfile_len;

	GET_VER_OPT_STRINGL("local_cert", certfile, certfile_len);

	if (certfile) {
		char resolved_path_buff[MAXPATHLEN];
		const char *private_key = NULL;
		size_t private_key_len;

		if (!fiberio_tls_check_path(stream, certfile, certfile_len, resolved_path_buff,
				"local_cert in ssl stream context")) {
			fiberio_stream_warn(stream, NotFound, "Unable to get real path of certificate file `%s'", certfile);
			return FAILURE;
		}
		/* a certificate to use for authentication */
		if (SSL_CTX_use_certificate_chain_file(ctx, resolved_path_buff) != 1) {
			fiberio_stream_warn(stream, WriteFailed,
				"Unable to set local cert chain file `%s'; Check that your cafile/capath "
				"settings include details of your certificate and its issuer",
				certfile);
			return FAILURE;
		}

		GET_VER_OPT_STRINGL("local_pk", private_key, private_key_len);
		if (private_key && !fiberio_tls_check_path(stream, private_key, private_key_len,
				resolved_path_buff, "local_pk in ssl stream context")) {
			fiberio_stream_warn(stream, NotFound, "Unable to get real path of private key file `%s'", private_key);
			return FAILURE;
		}
		if (SSL_CTX_use_PrivateKey_file(ctx, resolved_path_buff, SSL_FILETYPE_PEM) != 1) {
			fiberio_stream_warn(stream, WriteFailed, "Unable to set private key file `%s'", resolved_path_buff);
			return FAILURE;
		}
		if (!SSL_CTX_check_private_key(ctx)) {
			fiberio_stream_warn_nt(stream, PermissionDenied, "Private key does not match certificate!");
		}
	}

	return SUCCESS;
}
/* }}} */

/* {{{ Protocol versions (xp_ssl.c) */

static inline int fiberio_tls_get_min_proto_version_flag(int flags)
{
	int ver;
	for (ver = FIO_MIN_PROTO_VERSION; ver <= FIO_MAX_PROTO_VERSION; ver <<= 1) {
		if (flags & ver) {
			return ver;
		}
	}
	return FIO_MAX_PROTO_VERSION;
}

static inline int fiberio_tls_get_max_proto_version_flag(int flags)
{
	int ver;
	for (ver = FIO_MAX_PROTO_VERSION; ver >= FIO_MIN_PROTO_VERSION; ver >>= 1) {
		if (flags & ver) {
			return ver;
		}
	}
	return FIO_CRYPTO_METHOD_TLSv1_3;
}

static inline int fiberio_tls_map_proto_version(int flag)
{
	switch (flag) {
#ifdef FIO_HAVE_TLS13
		case FIO_CRYPTO_METHOD_TLSv1_3:
			return TLS1_3_VERSION;
#endif
		case FIO_CRYPTO_METHOD_TLSv1_2:
			return TLS1_2_VERSION;
		case FIO_CRYPTO_METHOD_TLSv1_1:
			return TLS1_1_VERSION;
		case FIO_CRYPTO_METHOD_TLSv1_0:
			return TLS1_VERSION;
#ifdef FIO_HAVE_SSL3
		case FIO_CRYPTO_METHOD_SSLv3:
			return SSL3_VERSION;
#endif
		default:
			return TLS1_2_VERSION;
	}
}

static int fiberio_tls_get_proto_version_flags(int flags, int min, int max)
{
	int ver;

	if (!min) {
		min = fiberio_tls_get_min_proto_version_flag(flags);
	}
	if (!max) {
		max = fiberio_tls_get_max_proto_version_flag(flags);
	}

	for (ver = FIO_MIN_PROTO_VERSION; ver <= FIO_MAX_PROTO_VERSION; ver <<= 1) {
		if (ver >= min && ver <= max) {
			if (!(flags & ver)) {
				flags |= ver;
			}
		} else if (flags & ver) {
			flags &= ~ver;
		}
	}

	return flags;
}
/* }}} */

#ifdef FIO_HAVE_TLS_ALPN
static unsigned char *fiberio_tls_alpn_protos_parse(unsigned short *outlen, const char *in)
{
	size_t len;
	unsigned char *out;
	size_t i, start = 0;

	len = strlen(in);
	if (len >= 65535) {
		return NULL;
	}

	out = emalloc(strlen(in) + 1);

	for (i = 0; i <= len; ++i) {
		if (i == len || in[i] == ',') {
			if (i - start > 255) {
				efree(out);
				return NULL;
			}
			out[start] = i - start;
			start = i + 1;
		} else {
			out[i + 1] = in[i];
		}
	}

	*outlen = len + 1;

	return out;
}
#endif

/* {{{ Setup (xp_ssl.c php_openssl_setup_crypto, client side) */

static void fiberio_tls_free_handles(fiberio_tls *tls)
{
	if (tls->ssl) {
		SSL_free(tls->ssl);
		tls->ssl = NULL;
	}
	if (tls->ctx) {
		SSL_CTX_free(tls->ctx);
		tls->ctx = NULL;
	}
}

static zend_result fiberio_tls_new_handle(php_stream *stream, fiberio_sock *sock, fiberio_tls *tls)
{
	BIO *bio;

	tls->ssl = SSL_new(tls->ctx);

	if (tls->ssl == NULL || !SSL_set_ex_data(tls->ssl, fiberio_ssl_stream_index, stream)) {
		fiberio_stream_warn(stream, CreateFailed, "SSL handle creation failure");
		fiberio_tls_free_handles(tls);
		return FAILURE;
	}

	bio = fiberio_bio_new(sock->s.socket);
	if (bio == NULL) {
		/* xp_ssl.c reports an SSL_set_fd() failure this way and carries on;
		 * without a BIO there is nothing to carry on with. */
		fiberio_tls_handle_error(stream, tls->ssl, 0);
		fiberio_tls_free_handles(tls);
		return FAILURE;
	}
	/* rbio == wbio: SSL_set_bio takes the one reference. */
	SSL_set_bio(tls->ssl, bio, bio);

	return SUCCESS;
}

/* The PHP 8.6 client options xp_ssl.c reads in php_openssl_setup_client_session(),
 * _setup_client_psk() and _setup_client_early_data(). fiberio_tls.c does not
 * implement them, so a stream whose context sets one is not taken over. */
const char *fiberio_tls_unsupported_option(php_stream_context *context)
{
	static const char *const options[] = {"session_data", "session_new_cb", "psk_client_cb", "early_data"};
	zval *val;

	if (context == NULL) {
		return NULL;
	}

	for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
		val = php_stream_context_get_option(context, "ssl", options[i]);
		/* A null session_data is a no-op in xp_ssl.c too. */
		if (val != NULL && !(i == 0 && Z_TYPE_P(val) == IS_NULL)) {
			return options[i];
		}
	}

	return NULL;
}

static zend_result fiberio_tls_setup(php_stream *stream, fiberio_sock *sock,
		php_stream_xport_crypto_param *cparam)
{
	fiberio_tls *tls = sock->tls;
	int ssl_ctx_options;
	int method_flags;
	zend_long min_version = 0;
	zend_long max_version = 0;
	char *cipherlist = NULL;
	char *alpn_protocols = NULL;
	const char *unsupported;
	zval *val;

	if (tls != NULL && tls->ssl != NULL) {
		if (sock->s.is_blocked) {
			fiberio_stream_warn(stream, Generic, "SSL/TLS already set-up for this stream");
			return FAILURE;
		} else {
			return SUCCESS;
		}
	}

	if (!(cparam->inputs.method & FIO_CRYPTO_IS_CLIENT)) {
		fiberio_stream_warn(stream, SslNotSupported,
			"Server-side TLS is not supported on a fiberio stream; "
			"open the listening socket before FiberIo\\enable() or use the ssl:// transport");
		return FAILURE;
	}

	if ((unsupported = fiberio_tls_unsupported_option(PHP_STREAM_CONTEXT(stream))) != NULL) {
		/* ssl:// and friends with such a context never get here (the factory
		 * hands them to the stock transport); this is crypto enabled on a
		 * plain tcp:// stream that fiberio already owns. */
		fiberio_stream_warn(stream, SslNotSupported,
			"The %s ssl context option is not supported on a fiberio stream; "
			"use the ssl:// transport or open the stream before FiberIo\\enable()", unsupported);
		return FAILURE;
	}

	if (tls == NULL) {
		tls = pecalloc(1, sizeof(fiberio_tls), sock->persistent);
		sock->tls = tls;
	}

	ERR_clear_error();

	tls->is_client = true;
	method_flags = cparam->inputs.method & ~FIO_CRYPTO_IS_CLIENT;

	/* Re-use the SSL_CTX of a session stream (xp_ssl.c, PHP 8.6) */
	if (cparam->inputs.session) {
		php_stream *session = cparam->inputs.session;
		fiberio_sock *other = fiberio_is_tcp_stream(session) ? (fiberio_sock *) session->abstract : NULL;

		if (other == NULL) {
			fiberio_stream_warn_nt(stream, SslNotSupported, "Supplied session stream must be an SSL enabled stream");
		} else if (other->tls == NULL || other->tls->ctx == NULL) {
			fiberio_stream_warn_nt(stream, SslNotSupported, "Supplied SSL session stream is not set up");
		} else if (other->tls->ssl == NULL) {
			fiberio_stream_warn_nt(stream, SslNotSupported, "Supplied SSL session stream is not initialized");
		} else {
			SSL_CTX_up_ref(other->tls->ctx);
			tls->ctx = other->tls->ctx;

			if (fiberio_tls_new_handle(stream, sock, tls) == FAILURE) {
				return FAILURE;
			}

			if (SSL_copy_session_id(tls->ssl, other->tls->ssl)) {
				SSL_CTX_set_session_cache_mode(tls->ctx, SSL_SESS_CACHE_CLIENT);
			} else {
				fiberio_stream_warn_nt(stream, CreateFailed, "SSL session copying failed creation failure");
			}

			return SUCCESS;
		}
	}

	tls->ctx = SSL_CTX_new(TLS_client_method());

	if (tls->ctx == NULL) {
		fiberio_stream_warn(stream, CreateFailed, "SSL context creation failure");
		return FAILURE;
	}

	GET_VER_OPT_LONG("min_proto_version", min_version);
	GET_VER_OPT_LONG("max_proto_version", max_version);
	method_flags = fiberio_tls_get_proto_version_flags(method_flags, (int) min_version, (int) max_version);
	ssl_ctx_options = SSL_OP_ALL;

	if (GET_VER_OPT("no_ticket") && zend_is_true(val)) {
		ssl_ctx_options |= SSL_OP_NO_TICKET;
	}

	ssl_ctx_options &= ~SSL_OP_DONT_INSERT_EMPTY_FRAGMENTS;

#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
	/* Only for OpenSSL 3+ to keep OpenSSL 1.1.1 behavior */
	ssl_ctx_options |= SSL_OP_IGNORE_UNEXPECTED_EOF;
#endif

	if (!GET_VER_OPT("disable_compression") || zend_is_true(val)) {
		ssl_ctx_options |= SSL_OP_NO_COMPRESSION;
	}

	if (GET_VER_OPT("verify_peer") && !zend_is_true(val)) {
		SSL_CTX_set_verify(tls->ctx, SSL_VERIFY_NONE, NULL);
	} else {
		if (FAILURE == fiberio_tls_enable_peer_verification(tls->ctx, stream)) {
			fiberio_tls_free_handles(tls);
			return FAILURE;
		}
	}

	/* callback for the passphrase (for localcert) */
	if (GET_VER_OPT("passphrase")) {
		SSL_CTX_set_default_passwd_cb_userdata(tls->ctx, stream);
		SSL_CTX_set_default_passwd_cb(tls->ctx, fiberio_tls_passwd_callback);
	}

	GET_VER_OPT_STRING("ciphers", cipherlist);
	if (!cipherlist) {
		cipherlist = FIO_DEFAULT_STREAM_CIPHERS;
	}
	if (SSL_CTX_set_cipher_list(tls->ctx, cipherlist) != 1) {
		fiberio_tls_free_handles(tls);
		return FAILURE;
	}

	if (GET_VER_OPT("security_level")) {
		zend_long lval = zval_get_long(val);
		if (lval < 0 || lval > 5) {
			fiberio_stream_warn_nt(stream, Generic, "Security level must be between 0 and 5");
		}
#ifdef FIO_HAVE_SEC_LEVEL
		SSL_CTX_set_security_level(tls->ctx, (int) lval);
#endif
	}

	GET_VER_OPT_STRING("alpn_protocols", alpn_protocols);
	if (alpn_protocols) {
#ifdef FIO_HAVE_TLS_ALPN
		unsigned short alpn_len;
		unsigned char *alpn = fiberio_tls_alpn_protos_parse(&alpn_len, alpn_protocols);

		if (alpn == NULL) {
			fiberio_stream_warn(stream, DecodingFailed, "Failed parsing comma-separated TLS ALPN protocol string");
			fiberio_tls_free_handles(tls);
			return FAILURE;
		}
		if (SSL_CTX_set_alpn_protos(tls->ctx, alpn, alpn_len)) {
			fiberio_stream_warn(stream, DecodingFailed, "Failed setting TLS ALPN protocols, protocol names must not be empty");
			efree(alpn);
			fiberio_tls_free_handles(tls);
			return FAILURE;
		}
		efree(alpn);
#else
		fiberio_stream_warn_nt(stream, ProtocolUnsupported,
			"alpn_protocols support is not compiled into the OpenSSL library against which PHP is linked");
#endif
	}

	if (FAILURE == fiberio_tls_set_local_cert(tls->ctx, stream)) {
		fiberio_tls_free_handles(tls);
		return FAILURE;
	}

	SSL_CTX_set_options(tls->ctx, ssl_ctx_options);

	SSL_CTX_set_min_proto_version(tls->ctx,
		fiberio_tls_map_proto_version(fiberio_tls_get_min_proto_version_flag(method_flags)));
	SSL_CTX_set_max_proto_version(tls->ctx,
		fiberio_tls_map_proto_version(fiberio_tls_get_max_proto_version_flag(method_flags)));

	return fiberio_tls_new_handle(stream, sock, tls);
}
/* }}} */

/* {{{ Peer certificate capture
 *
 * xp_ssl.c wraps the X509 in an OpenSSLCertificate object directly. That
 * class lives in ext/openssl, so fiberio goes through openssl_x509_read()
 * with the PEM form instead: same object, no link-time dependency. */

static bool fiberio_tls_x509_to_zval(X509 *cert, zval *out)
{
	BIO *bio;
	char *data = NULL;
	long len;
	bool ok = false;

	ZVAL_UNDEF(out);

	if (EG(exception)) {
		return false;
	}

	bio = BIO_new(BIO_s_mem());
	if (bio == NULL) {
		return false;
	}

	if (PEM_write_bio_X509(bio, cert) == 1 && (len = BIO_get_mem_data(bio, &data)) > 0) {
		zval fn, arg;

		ZVAL_STRINGL(&arg, data, (size_t) len);
		ZVAL_STRING(&fn, "openssl_x509_read");
		if (call_user_function(NULL, NULL, &fn, out, 1, &arg) == SUCCESS
				&& Z_TYPE_P(out) == IS_OBJECT) {
			ok = true;
		} else {
			zval_ptr_dtor(out);
			ZVAL_UNDEF(out);
		}
		zval_ptr_dtor(&fn);
		zval_ptr_dtor(&arg);
	}

	BIO_free(bio);
	ERR_clear_error();

	return ok;
}

static void fiberio_tls_capture_peer_certs(php_stream *stream, SSL *ssl, X509 *peer_cert)
{
	zval *val, zcert;

	if (NULL != (val = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream),
			"ssl", "capture_peer_cert")) &&
		zend_is_true(val)
	) {
		if (fiberio_tls_x509_to_zval(peer_cert, &zcert)) {
			php_stream_context_set_option(PHP_STREAM_CONTEXT(stream), "ssl", "peer_certificate", &zcert);
			zval_ptr_dtor(&zcert);
		}
	}

	if (NULL != (val = php_stream_context_get_option(PHP_STREAM_CONTEXT(stream),
			"ssl", "capture_peer_cert_chain")) &&
		zend_is_true(val)
	) {
		zval arr;
		STACK_OF(X509) *chain;

		chain = SSL_get_peer_cert_chain(ssl);

		if (chain && sk_X509_num(chain) > 0) {
			int i;
			array_init(&arr);

			for (i = 0; i < sk_X509_num(chain); i++) {
				if (fiberio_tls_x509_to_zval(sk_X509_value(chain, i), &zcert)) {
					add_next_index_zval(&arr, &zcert);
				}
			}
		} else {
			ZVAL_NULL(&arr);
		}

		php_stream_context_set_option(PHP_STREAM_CONTEXT(stream), "ssl", "peer_certificate_chain", &arr);
		zval_ptr_dtor(&arr);
	}
}
/* }}} */

/* {{{ Handshake (xp_ssl.c php_openssl_enable_crypto, client side) */

#ifdef FIO_HAVE_TLS_SNI
static void fiberio_tls_enable_client_sni(php_stream *stream, fiberio_sock *sock)
{
	zval *val;
	char *sni_server_name;

	/* If SNI is explicitly disabled we're finished here */
	if (GET_VER_OPT("SNI_enabled") && !zend_is_true(val)) {
		return;
	}

	sni_server_name = sock->url_name;

	GET_VER_OPT_STRING("peer_name", sni_server_name);

	if (sni_server_name) {
		SSL_set_tlsext_host_name(sock->tls->ssl, sni_server_name);
	}
}
#endif

static X509 *fiberio_tls_peer_certificate(SSL *ssl)
{
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
	return SSL_get1_peer_certificate(ssl);
#else
	return SSL_get_peer_certificate(ssl);
#endif
}

static bool fiberio_timeout_set(const struct timeval *tv)
{
	return tv->tv_sec > 0 || (tv->tv_sec == 0 && tv->tv_usec > 0);
}

static int fiberio_tls_enable(php_stream *stream, fiberio_sock *sock,
		php_stream_xport_crypto_param *cparam)
{
	fiberio_tls *tls = sock->tls;
	int n = -1;
	X509 *peer_cert = NULL;

	if (tls == NULL || tls->ssl == NULL) {
		/* stock would dereference a NULL handle here */
		return -1;
	}

	tls->last_status = STREAM_CRYPTO_STATUS_NONE;

	if (cparam->inputs.activate && !tls->active) {
		struct timeval *timeout = &sock->connect_timeout;
		struct timeval deadline = {0, 0}, remaining = {0, 0};
		bool blocked = sock->s.is_blocked;
		bool has_timeout = fiberio_timeout_set(timeout);
		bool retry, want = false;

#ifdef FIO_HAVE_TLS_SNI
		fiberio_tls_enable_client_sni(stream, sock);
#endif

		if (!tls->state_set) {
			SSL_set_connect_state(tls->ssl);
			tls->state_set = true;
		}

		SSL_set_mode(tls->ssl, SSL_MODE_RELEASE_BUFFERS);

		SSL_set_mode(tls->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

		if (has_timeout) {
			fiberio_deadline(&deadline, timeout);
		}

		do {
			ERR_clear_error();
			n = SSL_connect(tls->ssl);

			if (n > 0) {
				break;
			}

			want = fiberio_tls_handle_error(stream, tls->ssl, n);
			/* A non-blocking stream returns 0 and lets the caller retry. */
			retry = want && blocked;

			if (want && !blocked) {
				/* stream_socket_get_crypto_status() tells the caller what
				 * to wait for before the next attempt. */
				tls->last_status = SSL_get_error(tls->ssl, n) == SSL_ERROR_WANT_READ
					? STREAM_CRYPTO_STATUS_WANT_READ : STREAM_CRYPTO_STATUS_WANT_WRITE;
			}

			if (retry) {
				int err = SSL_get_error(tls->ssl, n);
				int events = err == SSL_ERROR_WANT_READ ? FIBERIO_READABLE : FIBERIO_WRITABLE;
				fiberio_wait_result r;

				if (has_timeout && !fiberio_remaining(&deadline, &remaining)) {
					fiberio_stream_warn(stream, TimeOut, "SSL: Handshake timed out");
					return -1;
				}

				r = fiberio_wait(stream, sock, FIBERIO_PARK_BOTH, sock->s.socket, events,
						events == FIBERIO_READABLE ? (POLLIN|POLLPRI) : POLLOUT,
						has_timeout ? &remaining : NULL);

				if (r == FIBERIO_WAIT_TIMEOUT) {
					fiberio_stream_warn(stream, TimeOut, "SSL: Handshake timed out");
					return -1;
				}
				if (r == FIBERIO_WAIT_ABORTED) {
					/* The waiter threw; the exception reports the failure. */
					return -1;
				}
				if (r == FIBERIO_WAIT_FAILED) {
					char *estr = php_socket_strerror(php_socket_errno(), NULL, 0);
					fiberio_stream_warn(stream, ProtocolError, "SSL: %s", estr);
					efree(estr);
					return -1;
				}
			}
		} while (retry);

		if (n == 1) {
			peer_cert = fiberio_tls_peer_certificate(tls->ssl);
			if (peer_cert && PHP_STREAM_CONTEXT(stream)) {
				fiberio_tls_capture_peer_certs(stream, tls->ssl, peer_cert);
			}

			if (FAILURE == fiberio_tls_apply_peer_verification_policy(tls->ssl, peer_cert, stream, sock)) {
				ERR_clear_error();
				SSL_shutdown(tls->ssl);
				ERR_clear_error();
				n = -1;
			} else {
				tls->active = true;
			}
		} else if (want) {
			n = 0;
		} else {
			n = -1;
			/* We want to capture the peer cert even if verification fails*/
			peer_cert = fiberio_tls_peer_certificate(tls->ssl);
			if (peer_cert && PHP_STREAM_CONTEXT(stream)) {
				fiberio_tls_capture_peer_certs(stream, tls->ssl, peer_cert);
			}
		}

		if (peer_cert) {
			X509_free(peer_cert);
		}

		return n;

	} else if (!cparam->inputs.activate && tls->active) {
		/* deactivate */
		ERR_clear_error();
		SSL_shutdown(tls->ssl);
		ERR_clear_error();
		tls->active = false;
	}

	return -1;
}
/* }}} */

/* {{{ I/O (xp_ssl.c php_openssl_sockop_io) */

ssize_t fiberio_tls_io(bool read, php_stream *stream, fiberio_sock *sock, char *buf, size_t count)
{
	SSL *ssl = sock->tls->ssl;
	/* We have already returned some buffered data. Don't retry and don't
	 * block. We're just trying to fill the buffer more, but the stream might
	 * be empty, so we don't want to wait in vain. */
	bool supplemental = stream->has_buffered_data;
	bool may_wait = sock->s.is_blocked && !supplemental;
	struct timeval *timeout = may_wait ? &sock->s.timeout : NULL;
	bool has_timeout = timeout != NULL && fiberio_timeout_set(timeout);
	struct timeval deadline = {0, 0}, remaining = {0, 0};
	int nr_bytes = 0;

	/* prevent overflow in openssl */
	if (count > INT_MAX) {
		count = INT_MAX;
	}

	if (has_timeout) {
		fiberio_deadline(&deadline, timeout);
	}

	for (;;) {
		bool want;
		int err, events;
		fiberio_wait_result r;

		if (has_timeout && !fiberio_remaining(&deadline, &remaining)) {
			sock->s.timeout_event = true;
			return -1;
		}

		ERR_clear_error();
		sock->tls->last_status = STREAM_CRYPTO_STATUS_NONE;
		if (read) {
			nr_bytes = SSL_read(ssl, buf, (int) count);
		} else {
			nr_bytes = SSL_write(ssl, buf, (int) count);
		}

		if (nr_bytes > 0) {
			break;
		}

		err = SSL_get_error(ssl, nr_bytes);
		want = fiberio_tls_handle_error(stream, ssl, nr_bytes);
		if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
			/* xp_ssl.c records this on every attempt that did not complete;
			 * a later attempt resets it. */
			sock->tls->last_status = err == SSL_ERROR_WANT_READ
				? STREAM_CRYPTO_STATUS_WANT_READ : STREAM_CRYPTO_STATUS_WANT_WRITE;
		}

		if (read) {
			stream->eof = (!want && !SSL_pending(ssl));
		}

		/* Don't loop in non-blocking mode, and never wait for a
		 * supplemental read. */
		if (!want || !may_wait) {
			break;
		}

		/* Records already decrypted need no wait. */
		if (read && SSL_pending(ssl) > 0) {
			continue;
		}

		/* A read can need a write (renegotiation, key update) and a write can
		 * need a read (post-handshake messages): wait for what SSL asked. */
		events = err == SSL_ERROR_WANT_WRITE ? FIBERIO_WRITABLE : FIBERIO_READABLE;
		r = fiberio_wait(stream, sock, FIBERIO_PARK_BOTH, sock->s.socket, events,
				events == FIBERIO_WRITABLE ? (POLLOUT|POLLPRI) : (POLLIN|POLLPRI),
				has_timeout ? &remaining : NULL);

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
		/* poll() failed */
		nr_bytes = 0;
		break;
	}

	/* Tell PHP if we read / wrote bytes. */
	if (nr_bytes > 0) {
		php_stream_notify_progress_increment(PHP_STREAM_CONTEXT(stream), nr_bytes, 0);
	}

	/* This might be a supplemental read after consuming buffered data. If
	 * the read returned nothing, ignore status WANT_READ. */
	if (read && supplemental && nr_bytes <= 0
		&& sock->tls->last_status == STREAM_CRYPTO_STATUS_WANT_READ
	) {
		sock->tls->last_status = STREAM_CRYPTO_STATUS_NONE;
	}

	return nr_bytes < 0 ? 0 : nr_bytes;
}
/* }}} */

/* {{{ Stream hooks used by fiberio_socket.c */

bool fiberio_tls_available(void)
{
	/* With ext/openssl absent, stock tcp streams cannot do crypto either. */
	return fiberio_bio_method != NULL
		&& zend_hash_str_exists(&module_registry, "openssl", sizeof("openssl") - 1);
}

/* Whether the tlsv1.x transport for method exists in this OpenSSL build,
 * as xp_ssl.c's HAVE_TLS11/12/13 checks (tlsv1.0 and ssl/tls always do). */
bool fiberio_tls_method_supported(zend_long method)
{
	switch (method & ~FIO_CRYPTO_IS_CLIENT) {
		case FIO_CRYPTO_METHOD_TLSv1_1:
#ifdef FIO_HAVE_TLS11
			return true;
#else
			return false;
#endif
		case FIO_CRYPTO_METHOD_TLSv1_2:
#ifdef FIO_HAVE_TLS12
			return true;
#else
			return false;
#endif
		case FIO_CRYPTO_METHOD_TLSv1_3:
#ifdef FIO_HAVE_TLS13
			return true;
#else
			return false;
#endif
		default:
			return true;
	}
}

bool fiberio_tls_active(const fiberio_sock *sock)
{
	return sock->tls != NULL && sock->tls->active;
}

char *fiberio_tls_url_name(const char *resourcename, size_t resourcenamelen,
		bool persistent, php_stream_context *context)
{
	const php_uri_parser *uri_parser;
	php_uri_internal *internal_uri;
	char *url_name = NULL;
	zval host_zv;

	if (!resourcename || !fiberio_tls_available()) {
		return NULL;
	}

	uri_parser = php_stream_context_get_uri_parser("ssl", context);
	if (uri_parser == NULL) {
		zend_value_error("%s(): Provided stream context has invalid value for the \"uri_parser_class\" option", get_active_function_name());
		return NULL;
	}

	internal_uri = php_uri_parse(uri_parser, resourcename, resourcenamelen, true);
	if (internal_uri == NULL) {
		return NULL;
	}

	ZVAL_UNDEF(&host_zv);
	if (php_uri_get_host(internal_uri, PHP_URI_COMPONENT_READ_MODE_RAW, &host_zv) == SUCCESS
			&& Z_TYPE(host_zv) == IS_STRING) {
		const char *host = Z_STRVAL(host_zv);
		size_t len = Z_STRLEN(host_zv);

		/* skip trailing dots */
		while (len && host[len - 1] == '.') {
			--len;
		}

		if (len) {
			url_name = pestrndup(host, len, persistent);
		}
	}

	php_uri_free(internal_uri);
	zval_ptr_dtor(&host_zv);

	return url_name;
}

int fiberio_tls_crypto_option(php_stream *stream, fiberio_sock *sock, void *ptrparam)
{
	php_stream_xport_crypto_param *cparam = (php_stream_xport_crypto_param *) ptrparam;

	if (!fiberio_tls_available()) {
		return PHP_STREAM_OPTION_RETURN_NOTIMPL;
	}

	switch (cparam->op) {
		case STREAM_XPORT_CRYPTO_OP_SETUP:
			cparam->outputs.returncode = fiberio_tls_setup(stream, sock, cparam);
			return PHP_STREAM_OPTION_RETURN_OK;
		case STREAM_XPORT_CRYPTO_OP_ENABLE:
			cparam->outputs.returncode = fiberio_tls_enable(stream, sock, cparam);
			return PHP_STREAM_OPTION_RETURN_OK;
		case STREAM_XPORT_CRYPTO_OP_GET_STATUS:
			/* A tcp stream without crypto reports NONE, as openssl's tcp
			 * transport does. */
			cparam->outputs.returncode = sock->tls != NULL ? sock->tls->last_status : STREAM_CRYPTO_STATUS_NONE;
			return PHP_STREAM_OPTION_RETURN_OK;
		default:
			return PHP_STREAM_OPTION_RETURN_NOTIMPL;
	}
}

void fiberio_tls_meta_data(fiberio_sock *sock, zval *meta)
{
	SSL *ssl;
	zval tmp;
	char *proto_str;
	const SSL_CIPHER *cipher;

	if (!fiberio_tls_active(sock)) {
		return;
	}
	ssl = sock->tls->ssl;

	array_init(&tmp);

	switch (SSL_version(ssl)) {
#ifdef FIO_HAVE_TLS13
		case TLS1_3_VERSION: proto_str = "TLSv1.3"; break;
#endif
#ifdef FIO_HAVE_TLS12
		case TLS1_2_VERSION: proto_str = "TLSv1.2"; break;
#endif
#ifdef FIO_HAVE_TLS11
		case TLS1_1_VERSION: proto_str = "TLSv1.1"; break;
#endif
		case TLS1_VERSION: proto_str = "TLSv1"; break;
#ifdef FIO_HAVE_SSL3
		case SSL3_VERSION: proto_str = "SSLv3"; break;
#endif
		default: proto_str = "UNKNOWN";
	}

	cipher = SSL_get_current_cipher(ssl);

	add_assoc_string(&tmp, "protocol", proto_str);
	add_assoc_string(&tmp, "cipher_name", (char *) SSL_CIPHER_get_name(cipher));
	add_assoc_long(&tmp, "cipher_bits", SSL_CIPHER_get_bits(cipher, NULL));
	add_assoc_string(&tmp, "cipher_version", SSL_CIPHER_get_version(cipher));
	add_assoc_bool(&tmp, "session_reused", SSL_session_reused(ssl));

#ifdef FIO_HAVE_TLS_ALPN
	{
		const unsigned char *alpn_proto = NULL;
		unsigned int alpn_proto_len = 0;

		SSL_get0_alpn_selected(ssl, &alpn_proto, &alpn_proto_len);
		if (alpn_proto) {
			add_assoc_stringl(&tmp, "alpn_protocol", (char *) alpn_proto, alpn_proto_len);
		}
	}
#endif
	add_assoc_zval(meta, "crypto", &tmp);
}

/* xp_ssl.c CHECK_LIVENESS with SSL active. Never calls the waiter.
 * Deliberate divergence: on SSL_ERROR_WANT_WRITE it polls POLLOUT for the
 * remaining time; on SSL_ERROR_WANT_READ it does not wait, it probes
 * readability with a zero timeout and treats nothing readable as alive. An
 * expired deadline in a retryable state also counts as alive and does not set
 * the timeout flag. */
bool fiberio_tls_alive(php_stream *stream, fiberio_sock *sock, struct timeval *tv)
{
	SSL *ssl = sock->tls->ssl;
	bool began_blocked = sock->s.is_blocked;
	bool has_timeout = began_blocked && fiberio_timeout_set(tv);
	struct timeval deadline = {0, 0}, remaining = {0, 0};
	char buf;
	bool alive = true;

	if (php_pollfd_for(sock->s.socket, PHP_POLLREADABLE|POLLPRI, tv) <= 0) {
		return true;
	}

	if (has_timeout) {
		fiberio_deadline(&deadline, tv);
	}

	for (;;) {
		bool retry;
		int n, err, rv;

		/* An expired deadline in a retryable state is an idle peer, not EOF */
		if (has_timeout && !fiberio_remaining(&deadline, &remaining)) {
			alive = true;
			break;
		}

		ERR_clear_error();
		n = SSL_peek(ssl, &buf, sizeof(buf));
		if (n > 0) {
			alive = true;
			break;
		}

		err = SSL_get_error(ssl, n);
		switch (err) {
			case SSL_ERROR_SYSCALL:
				retry = php_socket_errno() == EAGAIN;
				break;
			case SSL_ERROR_WANT_READ:
			case SSL_ERROR_WANT_WRITE:
				retry = true;
				break;
			default:
				/* any other problem is a fatal error */
				retry = false;
		}

		/* Don't loop indefinitely in non-blocking mode if no data is available */
		if (!began_blocked || !has_timeout) {
			alive = retry;
			break;
		}

		/* xp_ssl.c leaves alive untouched when a waiting peek fails fatally */
		if (!retry) {
			break;
		}
		/* Wait only for the event OpenSSL asked for: the socket is nearly
		 * always writable, so polling for POLLOUT on WANT_READ spins. A
		 * WANT_READ after records were consumed (a TLS 1.3 session ticket,
		 * for example) only probes for more records, without waiting: an
		 * idle peer is alive. */
		if (err == SSL_ERROR_WANT_WRITE) {
			rv = php_pollfd_for(sock->s.socket, POLLOUT, &remaining);
		} else {
			struct timeval zero = {0, 0};
			rv = php_pollfd_for(sock->s.socket, PHP_POLLREADABLE|POLLPRI, &zero);
		}
		if (rv == 0) {
			alive = true;
			break;
		}
		if (rv < 0) {
			alive = false;
			break;
		}
	}

	ERR_clear_error();

	return alive;
}

/* xp_ssl.c sockop_cast: fill the read buffer from SSL_pending() for
 * select(), and refuse raw descriptor casts while TLS is active.
 * Returns true when the cast was handled here with *result. */
bool fiberio_tls_cast(php_stream *stream, fiberio_sock *sock, int castas, void **ret, int *result)
{
	if (!fiberio_tls_active(sock)) {
		return false;
	}

	switch (castas) {
		case PHP_STREAM_AS_STDIO:
		case PHP_STREAM_AS_FD:
		case PHP_STREAM_AS_SOCKETD:
			*result = FAILURE;
			return true;

		case PHP_STREAM_AS_FD_FOR_SELECT:
			if (ret) {
				size_t pending;
				if (stream->writepos == stream->readpos
					&& (pending = (size_t) SSL_pending(sock->tls->ssl)) > 0) {
						php_stream_fill_read_buffer(stream, pending < stream->chunk_size
							? pending
							: stream->chunk_size);
				}

				*(php_socket_t *) ret = sock->s.socket;
			}
			*result = SUCCESS;
			return true;

		case PHP_STREAM_AS_FD_FOR_POLL:
			/* Descriptor only, OpenSSL pending bytes stay put */
			if (ret) {
				*(php_socket_t *) ret = sock->s.socket;
			}
			*result = SUCCESS;
			return true;

		default:
			return false;
	}
}

void fiberio_tls_close(php_stream *stream, fiberio_sock *sock, int close_handle)
{
	fiberio_tls *tls = sock->tls;

	if (tls == NULL) {
		return;
	}

	if (close_handle && tls->active && tls->ssl != NULL && sock->s.socket != SOCK_ERR) {
		/* One non-blocking attempt: sends close_notify, never waits for the
		 * peer's (as xp_ssl.c). */
		ERR_clear_error();
		SSL_shutdown(tls->ssl);
		ERR_clear_error();
	}
	tls->active = false;

	fiberio_tls_free_handles(tls);
	sock->tls = NULL;
	pefree(tls, sock->persistent);
}

void fiberio_tls_minit(void)
{
	int index;

	index = BIO_get_new_index();
	if (index == -1) {
		return;
	}

	fiberio_bio_method = BIO_meth_new(index | BIO_TYPE_SOURCE_SINK | BIO_TYPE_DESCRIPTOR, "fiberio socket");
	if (fiberio_bio_method == NULL) {
		return;
	}

	if (!BIO_meth_set_write(fiberio_bio_method, fiberio_bio_write)
		|| !BIO_meth_set_read(fiberio_bio_method, fiberio_bio_read)
		|| !BIO_meth_set_puts(fiberio_bio_method, fiberio_bio_puts)
		|| !BIO_meth_set_ctrl(fiberio_bio_method, fiberio_bio_ctrl)
		|| !BIO_meth_set_create(fiberio_bio_method, fiberio_bio_create)
		|| !BIO_meth_set_destroy(fiberio_bio_method, fiberio_bio_destroy)
	) {
		BIO_meth_free(fiberio_bio_method);
		fiberio_bio_method = NULL;
		return;
	}

	fiberio_ssl_stream_index = SSL_get_ex_new_index(0, "fiberio stream", NULL, NULL, NULL);
	if (fiberio_ssl_stream_index < 0) {
		BIO_meth_free(fiberio_bio_method);
		fiberio_bio_method = NULL;
	}
}

void fiberio_tls_mshutdown(void)
{
	if (fiberio_bio_method != NULL) {
		BIO_meth_free(fiberio_bio_method);
		fiberio_bio_method = NULL;
	}
}

const char *fiberio_tls_version(void)
{
	return OpenSSL_version(OPENSSL_VERSION);
}
/* }}} */

#else /* !HAVE_FIBERIO_OPENSSL */

/* Built without OpenSSL: crypto on fiberio streams reports "not implemented",
 * like a stock PHP build without ext/openssl. */

bool fiberio_tls_available(void)
{
	return false;
}

bool fiberio_tls_method_supported(zend_long method)
{
	return false;
}

const char *fiberio_tls_unsupported_option(php_stream_context *context)
{
	return NULL;
}

bool fiberio_tls_active(const fiberio_sock *sock)
{
	return false;
}

char *fiberio_tls_url_name(const char *resourcename, size_t resourcenamelen,
		bool persistent, php_stream_context *context)
{
	return NULL;
}

int fiberio_tls_crypto_option(php_stream *stream, fiberio_sock *sock, void *ptrparam)
{
	return PHP_STREAM_OPTION_RETURN_NOTIMPL;
}

ssize_t fiberio_tls_io(bool read, php_stream *stream, fiberio_sock *sock, char *buf, size_t count)
{
	return -1;
}

void fiberio_tls_meta_data(fiberio_sock *sock, zval *meta)
{
}

bool fiberio_tls_alive(php_stream *stream, fiberio_sock *sock, struct timeval *tv)
{
	return true;
}

bool fiberio_tls_cast(php_stream *stream, fiberio_sock *sock, int castas, void **ret, int *result)
{
	return false;
}

void fiberio_tls_close(php_stream *stream, fiberio_sock *sock, int close_handle)
{
}

void fiberio_tls_minit(void)
{
}

void fiberio_tls_mshutdown(void)
{
}

const char *fiberio_tls_version(void)
{
	return NULL;
}

#endif /* HAVE_FIBERIO_OPENSSL */
