/*
  +----------------------------------------------------------------------+
  | php-fiberio: fiber-aware sleep(), usleep(), time_nanosleep() and     |
  | time_sleep_until()                                                   |
  +----------------------------------------------------------------------+
  | Author: Christoph Kempen <christoph@downsized.nl>                    |
  +----------------------------------------------------------------------+
*/

#include "config.h"

#include <sys/time.h>
#include <time.h>
#include <errno.h>
#include <limits.h>
#include <math.h>

#include "php.h"
#include "Zend/zend_API.h"
#include "php_fiberio.h"

/* The handlers are replaced once, in MINIT, because opcache's JIT may call
 * an internal function's handler directly and would bypass any later swap of
 * the function table entry. */

static zif_handler saved_sleep;
static zif_handler saved_usleep;
static zif_handler saved_time_nanosleep;
static zif_handler saved_time_sleep_until;

static inline bool fiberio_sleep_enabled(void)
{
	return (FIBERIO_G(hooks) & FIBERIO_HOOK_SLEEP) != 0;
}

/* The argument i (1-based) when it is already of type IS_LONG, else NULL. */
static inline bool fiberio_sleep_long_arg(zend_execute_data *execute_data, uint32_t i, zend_long *out)
{
	zval *arg = ZEND_CALL_ARG(execute_data, i);

	if (Z_TYPE_P(arg) != IS_LONG) {
		return false;
	}
	*out = Z_LVAL_P(arg);
	return true;
}

/* Sleeps the rest of a (monotonic) deadline in the calling thread, retrying
 * on EINTR like stock time_sleep_until(). */
static void fiberio_sleep_blocking(const struct timeval *deadline)
{
	struct timeval remaining;

	while (fiberio_remaining(deadline, &remaining)) {
		struct timespec ts = {remaining.tv_sec, (long) remaining.tv_usec * 1000L};

		if (nanosleep(&ts, NULL) == 0 || errno != EINTR) {
			return;
		}
	}
}

/* Parks until the monotonic deadline. ELAPSED: the deadline passed. WOKEN:
 * woken early, *remaining holds what is left. ABORTED: the waiter threw.
 * UNAVAILABLE is only returned when nothing was waited for yet (the caller
 * then takes the stock path); if the waiter vanishes mid-loop the rest is
 * slept blocking. A waiter that reports the timer elapsed before the
 * deadline is retried once; the second time the rest is slept blocking
 * instead of spinning the CPU on it. A wake while loop_on_wake is not an
 * error: it parks again. Only when two wakes in a row gained less than 1 ms
 * each is every further wait preceded by a blocking pause of at most 1 ms,
 * so a waiter that always returns true cannot spin either. */
static fiberio_timer_result fiberio_sleep_until(const struct timeval *deadline, bool loop_on_wake,
		struct timeval *remaining)
{
	bool first = true;
	int early = 0;
	int stalls = 0;

	for (;;) {
		fiberio_timer_result r;
		struct timeval before, after, gained;

		if (!fiberio_remaining(deadline, remaining)) {
			return FIBERIO_TIMER_ELAPSED;
		}
		if (early >= 2) {
			fiberio_sleep_blocking(deadline);
			return FIBERIO_TIMER_ELAPSED;
		}
		if (stalls >= 2) {
			struct timespec pause = {0, 1000000L};

			if (remaining->tv_sec == 0 && remaining->tv_usec < 1000) {
				pause.tv_nsec = (long) remaining->tv_usec * 1000L;
			}
			nanosleep(&pause, NULL);
			if (!fiberio_remaining(deadline, remaining)) {
				return FIBERIO_TIMER_ELAPSED;
			}
		}
		before = *remaining;
		r = fiberio_wait_timer(remaining);
		if (r == FIBERIO_TIMER_UNAVAILABLE) {
			if (first) {
				return r;
			}
			fiberio_sleep_blocking(deadline);
			return FIBERIO_TIMER_ELAPSED;
		}
		first = false;
		if (r == FIBERIO_TIMER_ABORTED) {
			return r;
		}
		if (r == FIBERIO_TIMER_WOKEN) {
			if (!loop_on_wake) {
				if (!fiberio_remaining(deadline, remaining)) {
					return FIBERIO_TIMER_ELAPSED;
				}
				return r;
			}
			/* A wake that does not end the call: park again, counting only
			 * wakes that made no real progress towards the deadline. */
			(void) fiberio_remaining(deadline, &after);
			timersub(&before, &after, &gained);
			if (gained.tv_sec == 0 && gained.tv_usec < 1000) {
				stalls++;
			} else {
				stalls = 0;
			}
			continue;
		}
		/* ELAPSED: loop re-checks the deadline in case the waiter returned
		 * early. */
		early++;
	}
}

static ZEND_NAMED_FUNCTION(fiberio_sleep_handler)
{
	zend_long num;
	struct timeval timeout, deadline, remaining;
	fiberio_timer_result r;

	if (!fiberio_sleep_enabled() || ZEND_NUM_ARGS() != 1
			|| !fiberio_sleep_long_arg(execute_data, 1, &num)
			|| num <= 0 || num > (zend_long) UINT_MAX) {
		saved_sleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}

	timeout.tv_sec = (time_t) num;
	timeout.tv_usec = 0;
	fiberio_deadline(&deadline, &timeout);

	r = fiberio_sleep_until(&deadline, false, &remaining);
	switch (r) {
		case FIBERIO_TIMER_UNAVAILABLE:
			saved_sleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
			return;
		case FIBERIO_TIMER_WOKEN:
			/* Like sleep() interrupted by a signal: the unslept seconds, rounded up. */
			RETURN_LONG((zend_long) remaining.tv_sec + (remaining.tv_usec > 0 ? 1 : 0));
		case FIBERIO_TIMER_ABORTED:
			return;
		default:
			RETURN_LONG(0);
	}
}

static ZEND_NAMED_FUNCTION(fiberio_usleep_handler)
{
	zend_long num;
	struct timeval timeout, deadline, remaining;
	fiberio_timer_result r;

	if (!fiberio_sleep_enabled() || ZEND_NUM_ARGS() != 1
			|| !fiberio_sleep_long_arg(execute_data, 1, &num)
			|| num <= 0 || num > (zend_long) UINT_MAX) {
		saved_usleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}

	timeout.tv_sec = (time_t) (num / 1000000);
	timeout.tv_usec = (suseconds_t) (num % 1000000);
	fiberio_deadline(&deadline, &timeout);

	/* An early wake ends usleep() too (stock returns on EINTR, no value). */
	r = fiberio_sleep_until(&deadline, false, &remaining);
	if (r == FIBERIO_TIMER_UNAVAILABLE) {
		saved_usleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
	}
}

static ZEND_NAMED_FUNCTION(fiberio_time_nanosleep_handler)
{
	zend_long sec, nsec;
	struct timeval timeout, deadline, remaining;
	fiberio_timer_result r;

	if (!fiberio_sleep_enabled() || ZEND_NUM_ARGS() != 2
			|| !fiberio_sleep_long_arg(execute_data, 1, &sec)
			|| !fiberio_sleep_long_arg(execute_data, 2, &nsec)
			|| sec < 0 || nsec < 0 || nsec > 999999999
			|| (sec == 0 && nsec == 0)
			|| sec > (zend_long) INT_MAX * 8) {
		saved_time_nanosleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}

	timeout.tv_sec = (time_t) sec;
	/* Round up so a sub-microsecond request still sleeps. */
	timeout.tv_usec = (suseconds_t) ((nsec + 999) / 1000);
	if (timeout.tv_usec >= 1000000) {
		timeout.tv_sec++;
		timeout.tv_usec -= 1000000;
	}
	fiberio_deadline(&deadline, &timeout);

	r = fiberio_sleep_until(&deadline, false, &remaining);
	switch (r) {
		case FIBERIO_TIMER_UNAVAILABLE:
			saved_time_nanosleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
			return;
		case FIBERIO_TIMER_WOKEN:
			/* Like nanosleep() hitting EINTR: the unslept time. */
			array_init(return_value);
			add_assoc_long(return_value, "seconds", (zend_long) remaining.tv_sec);
			add_assoc_long(return_value, "nanoseconds", (zend_long) remaining.tv_usec * 1000);
			return;
		case FIBERIO_TIMER_ABORTED:
			return;
		default:
			RETURN_TRUE;
	}
}

static ZEND_NAMED_FUNCTION(fiberio_time_sleep_until_handler)
{
	double target, now_secs, diff;
	struct timeval now, timeout, deadline, remaining;
	fiberio_timer_result r;
	zval *arg;

	if (!fiberio_sleep_enabled() || ZEND_NUM_ARGS() != 1) {
		saved_time_sleep_until(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}
	arg = ZEND_CALL_ARG(execute_data, 1);
	/* float, or int (time() + 5): stock's Z_PARAM_DOUBLE takes both. */
	if (Z_TYPE_P(arg) == IS_DOUBLE) {
		target = Z_DVAL_P(arg);
	} else if (Z_TYPE_P(arg) == IS_LONG) {
		target = (double) Z_LVAL_P(arg);
	} else {
		saved_time_sleep_until(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}

	if (gettimeofday(&now, NULL) != 0) {
		saved_time_sleep_until(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}
	now_secs = (double) now.tv_sec + (double) now.tv_usec / 1000000.0;
	/* NaN, infinities, the past and absurd futures: stock errors/behaviour. */
	if (!isfinite(target) || target > now_secs + 31536000.0 * 100 || target <= now_secs) {
		saved_time_sleep_until(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}

	/* The target is wall clock time, but like stock (which computes the
	 * delta once and nanosleep()s it) the wait itself runs on the monotonic
	 * clock: a clock step during the sleep neither ends it nor spins. */
	diff = target - now_secs;
	timeout.tv_sec = (time_t) diff;
	timeout.tv_usec = (suseconds_t) ((diff - (double) timeout.tv_sec) * 1000000.0);
	if (timeout.tv_usec >= 1000000) {
		timeout.tv_sec++;
		timeout.tv_usec -= 1000000;
	}
	fiberio_deadline(&deadline, &timeout);

	/* Stock retries nothing either, but a wake carries no value here: keep
	 * sleeping until the requested time. */
	r = fiberio_sleep_until(&deadline, true, &remaining);
	switch (r) {
		case FIBERIO_TIMER_UNAVAILABLE:
			saved_time_sleep_until(INTERNAL_FUNCTION_PARAM_PASSTHRU);
			return;
		case FIBERIO_TIMER_ABORTED:
			return;
		default:
			RETURN_TRUE;
	}
}

static void fiberio_sleep_restore(const char *name, size_t len, zif_handler *saved, zif_handler handler)
{
	zend_internal_function *func = zend_hash_str_find_ptr(CG(function_table), name, len);

	/* Only when the handler is still ours: whatever replaced it after MINIT
	 * keeps its own. */
	if (func != NULL && *saved != NULL && func->type == ZEND_INTERNAL_FUNCTION && func->handler == handler) {
		func->handler = *saved;
	}
	*saved = NULL;
}

static void fiberio_sleep_replace(const char *name, size_t len, zif_handler *saved, zif_handler handler)
{
	zend_internal_function *func = zend_hash_str_find_ptr(CG(function_table), name, len);

	if (func == NULL || func->type != ZEND_INTERNAL_FUNCTION || func->handler == handler) {
		return;
	}
	*saved = func->handler;
	func->handler = handler;
}

void fiberio_sleep_minit(void)
{
	fiberio_sleep_replace(ZEND_STRL("sleep"), &saved_sleep, fiberio_sleep_handler);
	fiberio_sleep_replace(ZEND_STRL("usleep"), &saved_usleep, fiberio_usleep_handler);
	fiberio_sleep_replace(ZEND_STRL("time_nanosleep"), &saved_time_nanosleep, fiberio_time_nanosleep_handler);
	fiberio_sleep_replace(ZEND_STRL("time_sleep_until"), &saved_time_sleep_until, fiberio_time_sleep_until_handler);
}

void fiberio_sleep_mshutdown(void)
{
	fiberio_sleep_restore(ZEND_STRL("sleep"), &saved_sleep, fiberio_sleep_handler);
	fiberio_sleep_restore(ZEND_STRL("usleep"), &saved_usleep, fiberio_usleep_handler);
	fiberio_sleep_restore(ZEND_STRL("time_nanosleep"), &saved_time_nanosleep, fiberio_time_nanosleep_handler);
	fiberio_sleep_restore(ZEND_STRL("time_sleep_until"), &saved_time_sleep_until, fiberio_time_sleep_until_handler);
}
