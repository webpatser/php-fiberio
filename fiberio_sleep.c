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

/* Parks until the deadline. ELAPSED: the deadline passed. WOKEN: woken early,
 * *remaining holds what is left. ABORTED: the waiter threw. UNAVAILABLE is only
 * returned when nothing was waited for yet (the caller then takes the stock
 * path); if the waiter vanishes mid-loop the rest is slept blocking. */
static fiberio_timer_result fiberio_sleep_until(const struct timeval *deadline, bool loop_on_wake,
		struct timeval *remaining, bool first)
{
	for (;;) {
		fiberio_timer_result r;

		if (!fiberio_remaining(deadline, remaining)) {
			return FIBERIO_TIMER_ELAPSED;
		}
		r = fiberio_wait_timer(remaining);
		if (r == FIBERIO_TIMER_UNAVAILABLE) {
			if (first) {
				return r;
			}
			if (fiberio_remaining(deadline, remaining)) {
				struct timespec ts = {remaining->tv_sec, remaining->tv_usec * 1000L};
				nanosleep(&ts, NULL);
			}
			return FIBERIO_TIMER_ELAPSED;
		}
		first = false;
		if (r == FIBERIO_TIMER_ABORTED) {
			return r;
		}
		if (r == FIBERIO_TIMER_WOKEN && !loop_on_wake) {
			if (!fiberio_remaining(deadline, remaining)) {
				return FIBERIO_TIMER_ELAPSED;
			}
			return r;
		}
		/* ELAPSED: loop re-checks the deadline in case the waiter was early. */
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

	r = fiberio_sleep_until(&deadline, false, &remaining, true);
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
	r = fiberio_sleep_until(&deadline, false, &remaining, true);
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

	r = fiberio_sleep_until(&deadline, false, &remaining, true);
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
	double target;
	struct timeval now, deadline, remaining;
	fiberio_timer_result r;
	zval *arg;

	if (!fiberio_sleep_enabled() || ZEND_NUM_ARGS() != 1) {
		saved_time_sleep_until(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}
	arg = ZEND_CALL_ARG(execute_data, 1);
	if (Z_TYPE_P(arg) != IS_DOUBLE) {
		saved_time_sleep_until(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}
	target = Z_DVAL_P(arg);

	gettimeofday(&now, NULL);
	/* NaN, infinities, the past and absurd futures: stock errors/behaviour. */
	if (!isfinite(target) || target > (double) now.tv_sec + 31536000.0 * 100
			|| target <= (double) now.tv_sec + (double) now.tv_usec / 1000000.0) {
		saved_time_sleep_until(INTERNAL_FUNCTION_PARAM_PASSTHRU);
		return;
	}

	deadline.tv_sec = (time_t) target;
	deadline.tv_usec = (suseconds_t) ((target - (double) deadline.tv_sec) * 1000000.0);

	/* Stock retries nothing either, but a wake carries no value here: keep
	 * sleeping until the requested time. */
	r = fiberio_sleep_until(&deadline, true, &remaining, true);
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
