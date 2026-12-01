#ifndef CLOCK_OFFSET_H
#define CLOCK_OFFSET_H

#include <time.h>
#include <limits.h>
#include <features.h>

/* Testing aid: the process can be made to observe shifted clocks.
 *
 * MUSL_CLOCK_REALTIME_OFFSET is a signed number of seconds added to the
 * realtime clocks (CLOCK_REALTIME, CLOCK_REALTIME_COARSE,
 * CLOCK_REALTIME_ALARM, CLOCK_TAI) and to the file timestamps reported
 * by stat and statx. MUSL_CLOCK_MONOTONIC_OFFSET is added to the
 * monotonic clocks (CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW,
 * CLOCK_MONOTONIC_COARSE, CLOCK_BOOTTIME, CLOCK_BOOTTIME_ALARM).
 *
 * Both are read once, at startup. Every interface that passes an
 * absolute time to the kernel subtracts the offset back, so deadlines
 * computed from shifted clocks keep working. Timed waits on futexes
 * already convert absolute deadlines to relative timeouts with
 * __clock_gettime, so they need no translation. */

hidden extern long long __clock_realtime_offset;
hidden extern long long __clock_monotonic_offset;

hidden void __init_clock_offset(int secure);

static inline long long __clock_offset(clockid_t clk)
{
	switch (clk) {
	case CLOCK_REALTIME:
	case CLOCK_REALTIME_COARSE:
	case CLOCK_REALTIME_ALARM:
	case CLOCK_TAI:
		return __clock_realtime_offset;
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_MONOTONIC_COARSE:
	case CLOCK_BOOTTIME:
	case CLOCK_BOOTTIME_ALARM:
		return __clock_monotonic_offset;
	default:
		return 0;
	}
}

/* Adds an offset to a time in seconds. The offsets are bounded, but the
 * times that callers pass and that file systems store are not, so the
 * result saturates: a time in the far future, which often stands for
 * "never", must not wrap around to one in the far past. */
static inline long long __clock_shift_sec(long long sec, long long off)
{
	if (off > 0 && sec > LLONG_MAX - off) return LLONG_MAX;
	if (off < 0 && sec < LLONG_MIN - off) return LLONG_MIN;
	return sec + off;
}

/* Converts an absolute deadline on a shifted clock to the kernel's clock.
 * A deadline that maps to the epoch or before it has already passed: it
 * becomes the earliest valid nonzero time, because the kernel rejects a
 * negative one, and zero disarms a timer instead of expiring it. A clock
 * without an offset keeps what the caller passed. */
static inline struct timespec __clock_unshift_deadline(struct timespec ts, long long off)
{
	if (!off) return ts;
	ts.tv_sec = __clock_shift_sec(ts.tv_sec, -off);
	if ((ts.tv_sec < 0 || (!ts.tv_sec && !ts.tv_nsec))
	    && (unsigned long)ts.tv_nsec < 1000000000UL) {
		ts.tv_sec = 0;
		ts.tv_nsec = 1;
	}
	return ts;
}

/* Offset of the clock of a timerfd or of a POSIX timer (kernel id),
 * found from /proc. Only needed to arm such timers with an absolute
 * expiration time while an offset is set. Returns 0 and sets *off on
 * success, or a negative errno value. */
hidden int __clock_offset_of_timerfd(int fd, long long *off);
hidden int __clock_offset_of_timer(int timer_id, long long *off);

#endif
