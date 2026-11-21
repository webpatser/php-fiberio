/*
  +----------------------------------------------------------------------+
  | php-fiberio: fiber-aware tcp:// and unix:// stream transports        |
  +----------------------------------------------------------------------+
  | Author: Christoph Kempen <christoph@downsized.nl>                    |
  +----------------------------------------------------------------------+
  | Name resolution off the PHP thread. Inside a fiber, with HOOK_DNS,    |
  | a lookup runs getaddrinfo() in a detached helper thread and the       |
  | fiber parks on a pipe the helper writes one byte to when it is done.  |
  | getaddrinfo() keeps the system resolver semantics (/etc/hosts,        |
  | nsswitch, the macOS resolver); gethostbyname(l) use gethostbyname_r() |
  | on Linux for the exact stock address list. The helper thread never    |
  | calls a PHP API: only the resolver, malloc/free, write and close.     |
  | Everything else (no fiber, no waiter, HOOK_DNS off, numeric hosts,    |
  | 64 lookups already in flight, any setup failure) takes the stock      |
  | blocking path, so results and error texts match.                      |
  +----------------------------------------------------------------------+
*/

#ifndef _GNU_SOURCE
# define _GNU_SOURCE 1 /* pipe2, dladdr */
#endif

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

#include "php.h"
#include "php_network.h"
#include "php_fiberio.h"

#ifndef MAXFQDNLEN
# define MAXFQDNLEN 255
#endif

/* Linux (glibc, musl) has a thread-safe gethostbyname_r() with the GNU
 * signature, the same name service the stock gethostbyname(3) uses. */
#ifdef __linux__
# define FIBERIO_DNS_HOSTENT 1
#endif

/* Lookups allowed in flight at once (process wide). Beyond this a lookup
 * blocks like stock PHP instead of piling up threads. */
#define FIBERIO_DNS_MAX_IN_FLIGHT 64

/* How long MSHUTDOWN waits for helper threads to finish. */
#define FIBERIO_DNS_DRAIN_MS 2000

/* {{{ Jobs
 *
 * A job is shared by the PHP side and the helper thread, each holding one
 * reference (php_ref, helper_ref). Both flags and the in-flight list are
 * guarded by fiberio_dns_lock; whoever drops the last reference unlinks the
 * job and frees it, its result and both pipe ends, so a fiber that gives up
 * (timeout, waiter threw, fiber destroyed) never waits for the thread, and a
 * thread that finishes late never touches freed memory. A job stays listed
 * until both references are gone, so a forked child (where the helper does
 * not exist) can still find and free one the PHP side already let go of.
 * rc, err and res are written by the helper before done is stored with
 * release semantics, and only read by the PHP side after done. */

typedef struct fiberio_dns_job {
	/* In-flight list, under fiberio_dns_lock. */
	struct fiberio_dns_job *prev, *next;
	/* References, under fiberio_dns_lock. */
	bool php_ref;
	bool helper_ref;
	/* Set once rc, err and res are written. */
	int done;
	/* Set in a forked child: the helper thread does not exist there. */
	int orphaned;
	int rfd, wfd;
	/* The dup of rfd the waiter is watching while the fiber is parked, -1
	 * otherwise (PHP thread only; fork runs on the PHP thread). */
	int watch_fd;
	int rc;
	int err;
	struct addrinfo hints;
	struct addrinfo *res;
#ifdef FIBERIO_DNS_HOSTENT
	/* gethostbyname(l) job: the helper runs gethostbyname_r() instead of
	 * getaddrinfo(), so the address list (duplicates included, as glibc
	 * returns them for /etc/hosts with "multi on") is exactly the stock one.
	 * naddr: -1 not found, -2 the helper could not allocate (go stock),
	 * otherwise the length of addrs. */
	bool hostent;
	int naddr;
	struct in_addr *addrs;
#endif
	char host[];
} fiberio_dns_job;

static int fiberio_dns_in_flight;
static pthread_mutex_t fiberio_dns_lock = PTHREAD_MUTEX_INITIALIZER;
static fiberio_dns_job *fiberio_dns_jobs;

/* pthread_atfork() is registered on the first lookup; from then on the
 * shared object must stay mapped (see fiberio_dns_mshutdown()). These
 * statics survive a module reload because the object is never unmapped
 * once they are set. */
static pthread_once_t fiberio_dns_once = PTHREAD_ONCE_INIT;
static bool fiberio_dns_atfork_ok;
static bool fiberio_dns_pinned;
static bool fiberio_dns_dlpinned;

static void fiberio_dns_job_free(fiberio_dns_job *job)
{
	if (job->res != NULL) {
		freeaddrinfo(job->res);
	}
#ifdef FIBERIO_DNS_HOSTENT
	free(job->addrs);
#endif
	close(job->rfd);
	close(job->wfd);
	free(job);
}

static void fiberio_dns_wake(fiberio_dns_job *job)
{
	ssize_t n;

	do {
		n = write(job->wfd, "", 1);
	} while (n == -1 && errno == EINTR);
}

/* Caller holds fiberio_dns_lock. */
static void fiberio_dns_list_unlink(fiberio_dns_job *job)
{
	if (job->prev != NULL) {
		job->prev->next = job->next;
	} else {
		fiberio_dns_jobs = job->next;
	}
	if (job->next != NULL) {
		job->next->prev = job->prev;
	}
	job->prev = job->next = NULL;
}

static void fiberio_dns_list_add(fiberio_dns_job *job)
{
	pthread_mutex_lock(&fiberio_dns_lock);
	job->prev = NULL;
	job->next = fiberio_dns_jobs;
	if (fiberio_dns_jobs != NULL) {
		fiberio_dns_jobs->prev = job;
	}
	fiberio_dns_jobs = job;
	pthread_mutex_unlock(&fiberio_dns_lock);
}

/* Drops one side's reference (helper true: the helper's); frees the job
 * when the other side has already let go. */
static void fiberio_dns_job_drop(fiberio_dns_job *job, bool helper)
{
	bool last;

	pthread_mutex_lock(&fiberio_dns_lock);
	if (helper) {
		job->helper_ref = false;
	} else {
		job->php_ref = false;
	}
	last = !job->php_ref && !job->helper_ref;
	if (last) {
		fiberio_dns_list_unlink(job);
	}
	pthread_mutex_unlock(&fiberio_dns_lock);

	if (last) {
		fiberio_dns_job_free(job);
	}
}

#ifdef FIBERIO_DNS_HOSTENT
/* gethostbyname_r() into job->addrs/naddr. Helper thread: libc only. */
static void fiberio_dns_hostent_lookup(fiberio_dns_job *job)
{
	struct hostent he, *hp;
	size_t buflen = 1024;
	char *buf;
	int herr, rc, i, n;

	for (;;) {
		buf = malloc(buflen);
		if (buf == NULL) {
			job->naddr = -2;
			return;
		}
		hp = NULL;
		rc = gethostbyname_r(job->host, &he, buf, buflen, &hp, &herr);
		if (rc != ERANGE || buflen >= 1024 * 1024) {
			break;
		}
		free(buf);
		buflen *= 2;
	}

	if (rc != 0 || hp == NULL || hp->h_addr_list == NULL) {
		job->naddr = -1;
		free(buf);
		return;
	}
	for (n = 0; hp->h_addr_list[n] != NULL; n++) {
	}
	if (n > 0) {
		job->addrs = malloc((size_t) n * sizeof(*job->addrs));
		if (job->addrs == NULL) {
			job->naddr = -2;
			free(buf);
			return;
		}
		for (i = 0; i < n; i++) {
			memcpy(&job->addrs[i].s_addr, hp->h_addr_list[i], sizeof(job->addrs[i].s_addr));
		}
	}
	job->naddr = n;
	free(buf);
}
#endif

/* The helper thread. Runs with every signal blocked (inherited from the
 * creating thread), so PHP's signal handlers never run here. */
static void *fiberio_dns_thread(void *arg)
{
	fiberio_dns_job *job = arg;
	struct addrinfo *res = NULL;
	int rc;

#ifdef FIBERIO_TEST_DNS_DELAY_MS
	{
		struct timespec ts;

		ts.tv_sec = (FIBERIO_TEST_DNS_DELAY_MS) / 1000;
		ts.tv_nsec = (long) ((FIBERIO_TEST_DNS_DELAY_MS) % 1000) * 1000000L;
		while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
		}
	}
#endif

#ifdef FIBERIO_DNS_HOSTENT
	if (job->hostent) {
		fiberio_dns_hostent_lookup(job);
	} else
#endif
	{
		errno = 0;
		rc = getaddrinfo(job->host, NULL, &job->hints, &res);
		job->err = errno;
		job->rc = rc;
		job->res = res;
	}
	__atomic_store_n(&job->done, 1, __ATOMIC_RELEASE);

	fiberio_dns_wake(job);
	fiberio_dns_job_drop(job, true);

	/* Last touch of shared state: MSHUTDOWN drains on this counter. */
	__atomic_sub_fetch(&fiberio_dns_in_flight, 1, __ATOMIC_ACQ_REL);

	return NULL;
}
/* }}} */

/* {{{ fork()
 *
 * A forked child has only the forking thread: helper threads that were
 * running in the parent do not exist there, and a fiber parked on one of
 * their pipes would wait forever. Parent and child also share every job
 * pipe (FD_CLOEXEC does not apply to fork), so a byte either one writes or
 * drains could be stolen from the other, leaving a fiber parked forever.
 *
 * The child handler therefore detaches every job from the parent's pipe: a
 * fresh pipe, pre-loaded with one byte, is dup2()ed over rfd, wfd and the
 * waiter's watch fd, so the child's parked fiber wakes on its own pipe and
 * the child never touches the parent's. A job whose helper vanished is
 * marked orphaned (the woken fiber resolves with the stock blocking call),
 * unless its result was already in; one the PHP side already let go of is
 * freed. New lookups in the child start new threads as usual. The
 * prepare/parent/child handlers keep the list lock consistent across
 * fork(). */

static void fiberio_dns_atfork_prepare(void)
{
	pthread_mutex_lock(&fiberio_dns_lock);
}

static void fiberio_dns_atfork_parent(void)
{
	pthread_mutex_unlock(&fiberio_dns_lock);
}

static int fiberio_dns_cloexec(int fd)
{
	return fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/* Moves a job of the child onto a fresh pipe holding one wake byte. */
static void fiberio_dns_child_repipe(fiberio_dns_job *job)
{
	int fds[2], fl;
	ssize_t n;

	if (pipe(fds) != 0) {
		goto fallback;
	}
	fl = fcntl(fds[0], F_GETFL, 0);
	if (fl == -1 || fcntl(fds[0], F_SETFL, fl | O_NONBLOCK) == -1) {
		goto fallback_close;
	}
	do {
		n = write(fds[1], "", 1);
	} while (n == -1 && errno == EINTR);
	if (n != 1) {
		goto fallback_close;
	}

	if (dup2(fds[0], job->rfd) == -1 || dup2(fds[1], job->wfd) == -1) {
		goto fallback_close;
	}
	(void) fiberio_dns_cloexec(job->rfd);
	(void) fiberio_dns_cloexec(job->wfd);
	if (job->watch_fd >= 0) {
		(void) dup2(fds[0], job->watch_fd);
	}
	close(fds[0]);
	close(fds[1]);
	return;

fallback_close:
	close(fds[0]);
	close(fds[1]);
fallback:
	/* Out of descriptors: wake through the shared pipe as a last resort. */
	fiberio_dns_wake(job);
}

static void fiberio_dns_atfork_child(void)
{
	fiberio_dns_job *job, *next;

	for (job = fiberio_dns_jobs; job != NULL; job = next) {
		next = job->next;

		/* No helper thread exists in the child. */
		job->helper_ref = false;
		if (!job->php_ref) {
			fiberio_dns_list_unlink(job);
			fiberio_dns_job_free(job);
			continue;
		}
		if (!__atomic_load_n(&job->done, __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&job->orphaned, 1, __ATOMIC_RELEASE);
		}
		fiberio_dns_child_repipe(job);
	}
	__atomic_store_n(&fiberio_dns_in_flight, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&fiberio_dns_lock);
}

static void fiberio_dns_register_atfork(void)
{
	fiberio_dns_atfork_ok = pthread_atfork(fiberio_dns_atfork_prepare,
			fiberio_dns_atfork_parent, fiberio_dns_atfork_child) == 0;
}
/* }}} */

/* {{{ Starting and waiting */

static int fiberio_dns_pipe(int fds[2])
{
#ifdef __linux__
	if (pipe2(fds, O_CLOEXEC) != 0) {
		return -1;
	}
#else
	if (pipe(fds) != 0) {
		return -1;
	}
	if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) == -1 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) == -1) {
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
#endif
	/* The read end is drained without blocking after a wake. */
	{
		int fl = fcntl(fds[0], F_GETFL, 0);

		if (fl == -1 || fcntl(fds[0], F_SETFL, fl | O_NONBLOCK) == -1) {
			close(fds[0]);
			close(fds[1]);
			return -1;
		}
	}
	return 0;
}

/* Starts a lookup in a helper thread. NULL when the cap is reached or any
 * step fails; nothing is left behind then and the caller goes stock. */
static fiberio_dns_job *fiberio_dns_start(const char *host, const struct addrinfo *hints, bool hostent)
{
	fiberio_dns_job *job;
	pthread_attr_t attr;
	pthread_t tid;
	sigset_t all, old;
	size_t len;
	int fds[2];
	int n, rc;

	if (pthread_once(&fiberio_dns_once, fiberio_dns_register_atfork) != 0 || !fiberio_dns_atfork_ok) {
		return NULL;
	}
	fiberio_dns_pinned = true;

	n = __atomic_load_n(&fiberio_dns_in_flight, __ATOMIC_RELAXED);
	do {
		if (n >= FIBERIO_DNS_MAX_IN_FLIGHT) {
			return NULL;
		}
	} while (!__atomic_compare_exchange_n(&fiberio_dns_in_flight, &n, n + 1, false,
			__ATOMIC_ACQ_REL, __ATOMIC_RELAXED));

	len = strlen(host);
	job = calloc(1, sizeof(*job) + len + 1);
	if (job == NULL) {
		goto fail_count;
	}
	memcpy(job->host, host, len + 1);
	if (hints != NULL) {
		job->hints.ai_flags = hints->ai_flags;
		job->hints.ai_family = hints->ai_family;
		job->hints.ai_socktype = hints->ai_socktype;
		job->hints.ai_protocol = hints->ai_protocol;
	}
#ifdef FIBERIO_DNS_HOSTENT
	job->hostent = hostent;
#else
	(void) hostent;
#endif
	job->php_ref = true;
	job->helper_ref = true;
	job->watch_fd = -1;

	if (fiberio_dns_pipe(fds) != 0) {
		free(job);
		goto fail_count;
	}
	job->rfd = fds[0];
	job->wfd = fds[1];

	if (pthread_attr_init(&attr) != 0) {
		goto fail_job;
	}
	if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
		pthread_attr_destroy(&attr);
		goto fail_job;
	}

	fiberio_dns_list_add(job);

	/* The thread inherits this mask: no PHP signal handler (SIGPROF of
	 * max_execution_time, pcntl handlers) may ever run on it. */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	rc = pthread_create(&tid, &attr, fiberio_dns_thread, job);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	pthread_attr_destroy(&attr);

	if (rc != 0) {
		pthread_mutex_lock(&fiberio_dns_lock);
		fiberio_dns_list_unlink(job);
		pthread_mutex_unlock(&fiberio_dns_lock);
		goto fail_job;
	}

	return job;

fail_job:
	fiberio_dns_job_free(job);
fail_count:
	__atomic_sub_fetch(&fiberio_dns_in_flight, 1, __ATOMIC_ACQ_REL);
	return NULL;
}

/* The PHP side lets go of a job; the helper may still hold it. */
static void fiberio_dns_release(fiberio_dns_job *job)
{
	fiberio_dns_job_drop(job, false);
}

static void fiberio_dns_drain_pipe(int fd)
{
	char buf[16];

	while (read(fd, buf, sizeof(buf)) > 0) {
	}
}

/* Parks the fiber until the job's pipe is readable. Like fiberio_wait_fd(),
 * the waiter gets a temporary resource wrapping dup(rfd), but the dup is
 * recorded in the job so a fork can redirect it (see fiberio_dns_child_repipe).
 * FAILED when no resource can be built: the caller then goes stock. */
static fiberio_wait_result fiberio_dns_wait(fiberio_dns_job *job, struct timeval *timeout)
{
	fiberio_wait_result result = FIBERIO_WAIT_FAILED;
	zend_resource *res;
	php_stream *ws;
	zval stream_arg;
	int dupfd;

	if (!fiberio_can_call_waiter()) {
		return FIBERIO_WAIT_FAILED;
	}
	dupfd = dup(job->rfd);
	if (dupfd < 0) {
		return FIBERIO_WAIT_FAILED;
	}
	ws = php_stream_sock_open_from_socket(dupfd, NULL);
	if (ws == NULL) {
		close(dupfd);
		return FIBERIO_WAIT_FAILED;
	}
	res = ws->res;

	job->watch_fd = dupfd;
	ZVAL_RES(&stream_arg, res);
	fiberio_invoke_waiter(&stream_arg, FIBERIO_READABLE, timeout, &result);
	job->watch_fd = -1;

	/* The same drop as fiberio_res_drop(): close the stream (and dupfd),
	 * then release our reference. */
	if (res->type != -1) {
		zend_list_close(res);
	}
	zend_list_delete(res);

	return result;
}

/* True when a lookup for host may be taken over: hooked and inside a fiber
 * that can park. */
static bool fiberio_dns_hooked(void)
{
	return FIBERIO_G(enabled)
		&& (FIBERIO_G(hooks) & FIBERIO_HOOK_DNS)
		&& fiberio_can_call_waiter();
}

/* Hosts the stock code resolves without a lookup (IPv4 in any inet_aton
 * form, IPv6 literals, the empty name) stay on the stock path. Erring
 * towards "numeric" only costs a blocking call, never a different result. */
static bool fiberio_dns_numeric(const char *host)
{
	struct in_addr in;

	return *host == '\0' || strchr(host, ':') != NULL || inet_aton(host, &in) != 0;
}

/* Starts a lookup and parks the fiber until it is done. DONE leaves the
 * caller holding the finished job (it takes the result over, then calls
 * fiberio_dns_release()); every other status has released it already. */
static fiberio_dns_status fiberio_dns_run(const char *host, const struct addrinfo *hints,
		bool hostent, struct timeval *timeout, fiberio_dns_job **out)
{
	struct timeval deadline = {0, 0}, remaining = {0, 0};
	/* NULL, negative or zero: unbounded, as the stock lookup always is. */
	bool bounded = timeout != NULL && timeout->tv_sec >= 0
		&& (timeout->tv_sec > 0 || timeout->tv_usec > 0);
	fiberio_dns_job *job;

	*out = NULL;

	if (host == NULL || !fiberio_dns_hooked() || fiberio_dns_numeric(host)) {
		return FIBERIO_DNS_UNAVAILABLE;
	}

	job = fiberio_dns_start(host, hints, hostent);
	if (job == NULL) {
		return FIBERIO_DNS_UNAVAILABLE;
	}

	if (bounded) {
		fiberio_deadline(&deadline, timeout);
	}

	for (;;) {
		if (__atomic_load_n(&job->done, __ATOMIC_ACQUIRE)) {
			*out = job;
			return FIBERIO_DNS_DONE;
		}
		if (__atomic_load_n(&job->orphaned, __ATOMIC_ACQUIRE)) {
			fiberio_dns_release(job);
			return FIBERIO_DNS_UNAVAILABLE;
		}
		if (bounded && !fiberio_remaining(&deadline, &remaining)) {
			fiberio_dns_release(job);
			return FIBERIO_DNS_TIMEOUT;
		}

		switch (fiberio_dns_wait(job, bounded ? &remaining : NULL)) {
			case FIBERIO_WAIT_READY:
				fiberio_dns_drain_pipe(job->rfd);
				break;
			case FIBERIO_WAIT_TIMEOUT:
				/* The loop decides: done, time left, or the deadline. */
				break;
			case FIBERIO_WAIT_ABORTED:
				fiberio_dns_release(job);
				return FIBERIO_DNS_ABORTED;
			case FIBERIO_WAIT_FAILED:
			default:
				fiberio_dns_release(job);
				return FIBERIO_DNS_UNAVAILABLE;
		}
	}
}

fiberio_dns_status fiberio_dns_resolve(const char *host, const struct addrinfo *hints,
		struct timeval *timeout, int *rc, int *err, struct addrinfo **res)
{
	fiberio_dns_job *job;
	fiberio_dns_status status;

	*res = NULL;

	status = fiberio_dns_run(host, hints, false, timeout, &job);
	if (status == FIBERIO_DNS_DONE) {
		*rc = job->rc;
		*err = job->err;
		/* Take the result over; the helper no longer touches it. */
		*res = job->res;
		job->res = NULL;
		fiberio_dns_release(job);
	}
	return status;
}
/* }}} */

/* {{{ php_network_getaddresses() */

#ifdef HAVE_GETADDRINFO
static void fiberio_gai_failed(const char *host, int n, zend_string **error_string)
{
	const char *gai_error = gai_strerror(n);

	if (error_string) {
		/* free error string received during previous iteration (if any) */
		if (*error_string) {
			zend_string_release_ex(*error_string, 0);
		}
		*error_string = strpprintf(0, "php_network_getaddresses: getaddrinfo for %s failed: %s", host, gai_error);
		php_error_docref(NULL, E_WARNING, "%s", ZSTR_VAL(*error_string));
	} else {
		php_error_docref(NULL, E_WARNING, "php_network_getaddresses: getaddrinfo for %s failed: %s", host, gai_error);
	}
}
#endif

/* php_network_getaddresses() (main/network.c, PHP 8.6) with the lookup in a
 * helper thread: same addresses, same return value, same warnings and error
 * texts. timeout bounds the lookup (NULL, negative or zero: unbounded); when it
 * expires the result is the stock EAI_AGAIN failure. */
int fiberio_getaddresses(const char *host, int socktype, struct sockaddr ***sal,
		zend_string **error_string, struct timeval *timeout)
{
#ifdef HAVE_GETADDRINFO
# ifdef HAVE_IPV6
	static int ipv6_borked = -1; /* the way this is used *is* thread safe */
# endif
	struct addrinfo hints, *res = NULL, *sai;
	struct sockaddr **sap;
	int n = 0, err = 0;

	if (host == NULL || !fiberio_dns_hooked() || fiberio_dns_numeric(host)) {
		return php_network_getaddresses(host, socktype, sal, error_string);
	}

	memset(&hints, '\0', sizeof(hints));

	hints.ai_family = AF_INET; /* default to regular inet (see below) */
	hints.ai_socktype = socktype;

# ifdef HAVE_IPV6
	/* The same probe as stock: some stacks are slow to resolve or broken
	 * when IPv6 is compiled in but not configured. */
	if (ipv6_borked == -1) {
		int s;

		s = socket(PF_INET6, SOCK_DGRAM, 0);
		if (s == SOCK_ERR) {
			ipv6_borked = 1;
		} else {
			ipv6_borked = 0;
			closesocket(s);
		}
	}
	hints.ai_family = ipv6_borked ? AF_INET : AF_UNSPEC;
# endif

	switch (fiberio_dns_resolve(host, &hints, timeout, &n, &err, &res)) {
		case FIBERIO_DNS_UNAVAILABLE:
			return php_network_getaddresses(host, socktype, sal, error_string);
		case FIBERIO_DNS_ABORTED:
			/* The waiter threw; the exception is pending. */
			if (error_string) {
				if (*error_string) {
					zend_string_release_ex(*error_string, 0);
				}
				*error_string = php_socket_error_str(ECANCELED);
			}
			return 0;
		case FIBERIO_DNS_TIMEOUT:
			fiberio_gai_failed(host, EAI_AGAIN, error_string);
			return 0;
		case FIBERIO_DNS_DONE:
			break;
	}

	if (n != 0) {
		if (res != NULL) {
			freeaddrinfo(res);
		}
		fiberio_gai_failed(host, n, error_string);
		return 0;
	} else if (res == NULL) {
		if (error_string) {
			/* free error string received during previous iteration (if any) */
			if (*error_string) {
				zend_string_release_ex(*error_string, 0);
			}
			*error_string = strpprintf(0, "php_network_getaddresses: getaddrinfo for %s failed (null result pointer) errno=%d", host, err);
			php_error_docref(NULL, E_WARNING, "%s", ZSTR_VAL(*error_string));
		} else {
			php_error_docref(NULL, E_WARNING, "php_network_getaddresses: getaddrinfo for %s failed (null result pointer)", host);
		}
		return 0;
	}

	sai = res;
	for (n = 1; (sai = sai->ai_next) != NULL; n++)
		;

	*sal = safe_emalloc((n + 1), sizeof(**sal), 0);
	sai = res;
	sap = *sal;

	do {
		*sap = emalloc(sai->ai_addrlen);
		memcpy(*sap, sai->ai_addr, sai->ai_addrlen);
		sap++;
	} while ((sai = sai->ai_next) != NULL);

	freeaddrinfo(res);

	*sap = NULL;
	return n;
#else
	(void) timeout;
	return php_network_getaddresses(host, socktype, sal, error_string);
#endif
}
/* }}} */

/* {{{ gethostbyname() and gethostbynamel()
 *
 * The handlers are swapped in MINIT (opcache may cache handler pointers
 * after that). A wrapper takes over only for a single string argument the
 * stock function would accept and look up (no NUL byte, not too long, not
 * numeric) while hooked; everything else, including every warning and
 * TypeError, comes from the original handler. On Linux the lookup is
 * gethostbyname_r(), elsewhere getaddrinfo(AF_INET, SOCK_STREAM) (the same
 * name service, IPv4 only); on failure the stock return values come back
 * (the name, or false) without a warning, as stock. */

static zif_handler fiberio_orig_gethostbyname;
static zif_handler fiberio_orig_gethostbynamel;

static zend_string *fiberio_dns_name_arg(zend_execute_data *execute_data)
{
	zval *arg;

	if (ZEND_NUM_ARGS() != 1) {
		return NULL;
	}
	arg = ZEND_CALL_ARG(execute_data, 1);
	if (Z_TYPE_P(arg) != IS_STRING
			|| ZSTR_LEN(Z_STR_P(arg)) > MAXFQDNLEN
			|| zend_str_has_nul_byte(Z_STR_P(arg))
			|| !fiberio_dns_hooked()
			|| fiberio_dns_numeric(Z_STRVAL_P(arg))) {
		return NULL;
	}
	return Z_STR_P(arg);
}

/* The IPv4 addresses of name, in the order (and, on Linux, with the
 * duplicates) the stock gethostbyname(3) lists them. On FIBERIO_DNS_DONE
 * *naddr is -1 when the name was not found, otherwise the length of *addrs,
 * a malloc()ed array the caller free()s. */
static fiberio_dns_status fiberio_dns_ipv4(zend_string *name, struct in_addr **addrs, int *naddr)
{
	fiberio_dns_job *job;
	fiberio_dns_status status;

	*addrs = NULL;
	*naddr = -1;

#ifdef FIBERIO_DNS_HOSTENT
	status = fiberio_dns_run(ZSTR_VAL(name), NULL, true, NULL, &job);
	if (status != FIBERIO_DNS_DONE) {
		return status;
	}
	if (job->naddr == -2) {
		/* The helper ran out of memory: let the stock call answer. */
		fiberio_dns_release(job);
		return FIBERIO_DNS_UNAVAILABLE;
	}
	*naddr = job->naddr;
	*addrs = job->addrs;
	job->addrs = NULL;
	fiberio_dns_release(job);
	return FIBERIO_DNS_DONE;
#else
	/* getaddrinfo(AF_INET, SOCK_STREAM): the same name service, each
	 * address once, as gethostbyname(3) lists them here. */
	struct addrinfo hints, *res = NULL, *ai, *seen;
	int n = 0;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;

	status = fiberio_dns_run(ZSTR_VAL(name), &hints, false, NULL, &job);
	if (status != FIBERIO_DNS_DONE) {
		return status;
	}
	if (job->rc == 0) {
		res = job->res;
		job->res = NULL;
	}
	fiberio_dns_release(job);
	if (res == NULL) {
		return FIBERIO_DNS_DONE;
	}

	for (ai = res; ai != NULL; ai = ai->ai_next) {
		n++;
	}
	*addrs = malloc((size_t) n * sizeof(**addrs));
	if (*addrs == NULL) {
		freeaddrinfo(res);
		return FIBERIO_DNS_UNAVAILABLE;
	}
	n = 0;
	for (ai = res; ai != NULL; ai = ai->ai_next) {
		struct in_addr in;
		bool dup = false;

		if (ai->ai_family != AF_INET) {
			continue;
		}
		in = ((struct sockaddr_in *) ai->ai_addr)->sin_addr;
		for (seen = res; seen != ai; seen = seen->ai_next) {
			if (seen->ai_family == AF_INET
					&& ((struct sockaddr_in *) seen->ai_addr)->sin_addr.s_addr == in.s_addr) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			(*addrs)[n++] = in;
		}
	}
	freeaddrinfo(res);
	*naddr = n;
	return FIBERIO_DNS_DONE;
#endif
}

static ZEND_NAMED_FUNCTION(fiberio_gethostbyname)
{
	zend_string *name = fiberio_dns_name_arg(execute_data);
	struct in_addr *addrs = NULL;
	char addr4[INET_ADDRSTRLEN];
	const char *address;
	int naddr;

	if (name == NULL) {
		fiberio_orig_gethostbyname(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}

	switch (fiberio_dns_ipv4(name, &addrs, &naddr)) {
		case FIBERIO_DNS_UNAVAILABLE:
		case FIBERIO_DNS_TIMEOUT:
			fiberio_orig_gethostbyname(INTERNAL_FUNCTION_PARAM_PASSTHRU);
			return;
		case FIBERIO_DNS_ABORTED:
			RETURN_THROWS();
		case FIBERIO_DNS_DONE:
			break;
	}

	if (naddr <= 0) {
		free(addrs);
		RETURN_STR_COPY(name);
	}
	address = inet_ntop(AF_INET, &addrs[0], addr4, INET_ADDRSTRLEN);
	free(addrs);
	if (address == NULL) {
		php_error_docref(NULL, E_WARNING, "Host name to ip failed %s", ZSTR_VAL(name));
		RETURN_STR_COPY(name);
	}
	RETURN_STRING(address);
}

static ZEND_NAMED_FUNCTION(fiberio_gethostbynamel)
{
	zend_string *name = fiberio_dns_name_arg(execute_data);
	struct in_addr *addrs = NULL;
	char addr4[INET_ADDRSTRLEN];
	int naddr, i;

	if (name == NULL) {
		fiberio_orig_gethostbynamel(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}

	switch (fiberio_dns_ipv4(name, &addrs, &naddr)) {
		case FIBERIO_DNS_UNAVAILABLE:
		case FIBERIO_DNS_TIMEOUT:
			fiberio_orig_gethostbynamel(INTERNAL_FUNCTION_PARAM_PASSTHRU);
			return;
		case FIBERIO_DNS_ABORTED:
			RETURN_THROWS();
		case FIBERIO_DNS_DONE:
			break;
	}

	if (naddr < 0) {
		free(addrs);
		RETURN_FALSE;
	}

	array_init(return_value);
	for (i = 0; i < naddr; i++) {
		if (inet_ntop(AF_INET, &addrs[i], addr4, INET_ADDRSTRLEN) == NULL) {
			php_error_docref(NULL, E_WARNING, "Host name to ip failed %s", ZSTR_VAL(name));
			continue;
		}
		add_next_index_string(return_value, addr4);
	}
	free(addrs);
}

static void fiberio_dns_wrap(const char *fname, size_t len, zif_handler *saved, zif_handler wrapper)
{
	zend_function *fn = zend_hash_str_find_ptr(CG(function_table), fname, len);

	*saved = NULL;
	/* Absent when disabled with disable_functions. */
	if (fn == NULL || fn->type != ZEND_INTERNAL_FUNCTION || fn->internal_function.handler == wrapper) {
		return;
	}
	*saved = fn->internal_function.handler;
	fn->internal_function.handler = wrapper;
}

static void fiberio_dns_unwrap(const char *fname, size_t len, zif_handler *saved, zif_handler wrapper)
{
	zend_function *fn = zend_hash_str_find_ptr(CG(function_table), fname, len);

	if (fn != NULL && *saved != NULL && fn->type == ZEND_INTERNAL_FUNCTION
			&& fn->internal_function.handler == wrapper) {
		fn->internal_function.handler = *saved;
	}
	*saved = NULL;
}
/* }}} */

/* {{{ Module */

void fiberio_dns_minit(void)
{
	fiberio_dns_wrap("gethostbyname", sizeof("gethostbyname") - 1,
			&fiberio_orig_gethostbyname, fiberio_gethostbyname);
	fiberio_dns_wrap("gethostbynamel", sizeof("gethostbynamel") - 1,
			&fiberio_orig_gethostbynamel, fiberio_gethostbynamel);
}

/* Waits up to FIBERIO_DNS_DRAIN_MS for helper threads still running, then
 * pins the shared object: a helper that outlived the drain, the last
 * instructions of one that just finished, and the registered fork handlers
 * all still point into this object after MSHUTDOWN. */
void fiberio_dns_mshutdown(void)
{
	int waited = 0;

	fiberio_dns_unwrap("gethostbyname", sizeof("gethostbyname") - 1,
			&fiberio_orig_gethostbyname, fiberio_gethostbyname);
	fiberio_dns_unwrap("gethostbynamel", sizeof("gethostbynamel") - 1,
			&fiberio_orig_gethostbynamel, fiberio_gethostbynamel);

	while (__atomic_load_n(&fiberio_dns_in_flight, __ATOMIC_ACQUIRE) > 0 && waited < FIBERIO_DNS_DRAIN_MS) {
		struct timespec ts = {0, 10 * 1000000L};

		nanosleep(&ts, NULL);
		waited += 10;
	}

	if (fiberio_dns_pinned && !fiberio_dns_dlpinned) {
		Dl_info info;

		fiberio_dns_dlpinned = true;

		/* One extra reference, never dropped: PHP's dlclose() then leaves
		 * the object mapped until the process exits. */
		if (dladdr((void *) fiberio_dns_thread, &info) != 0 && info.dli_fname != NULL) {
			(void) dlopen(info.dli_fname, RTLD_LAZY | RTLD_NOLOAD);
		}
	}
}
/* }}} */
