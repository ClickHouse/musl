#define _BSD_SOURCE
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <stdint.h>
#include "syscall.h"
#include "futex.h"
#include "clock_offset.h"
#include <stdarg.h>

#undef syscall

#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_LOCK_PI2 13

#ifdef SYS_futex_time64
#define IS_FUTEX(n) ((n) == SYS_futex || (n) == SYS_futex_time64)
#define IS32BIT(x) !((x)+0x80000000ULL>>32)
#define CLAMP(x) (int)(IS32BIT(x) ? (x) : 0x7fffffffU+((0ULL+(x))>>63))
#else
#define IS_FUTEX(n) ((n) == SYS_futex)
#endif

/* The timeout of futex as the kernel reads it: a pair of 64-bit numbers,
 * or a pair of longs for the legacy call of the 32-bit architectures. */
union futex_timeout {
	long long time64[2];
	long time32[2];
};

/* Programs that call futex directly with an absolute timeout (for example
 * abseil, with FUTEX_WAIT_BITSET|FUTEX_CLOCK_REALTIME) compute the deadline
 * from clock_gettime, so it has to be converted back to the kernel's clock. */
static syscall_arg_t futex_timeout(long n, syscall_arg_t op, syscall_arg_t timeout, union futex_timeout *buf)
{
	clockid_t clk;
	switch (op & ~(FUTEX_PRIVATE|FUTEX_CLOCK_REALTIME)) {
	case FUTEX_WAIT_BITSET:
	case FUTEX_WAIT_REQUEUE_PI:
	case FUTEX_LOCK_PI2:
		clk = (op & FUTEX_CLOCK_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
		break;
	case FUTEX_LOCK_PI:
		clk = CLOCK_REALTIME;
		break;
	default:
		return timeout;
	}
	long long off = __clock_offset(clk);
	if (!timeout || !off) return timeout;

	/* syscall passes its arguments on as they are, and the kernel
	 * answers a timeout that cannot be read with EFAULT, so reading it
	 * must not fault here. The kernel checks it first: this wait reads a
	 * timeout of the same layout and returns at once, because the value
	 * does not match. If it reports EFAULT, the timeout is left alone
	 * and the call itself gets the same answer. */
	if (__syscall(n, &(int){0}, FUTEX_WAIT|FUTEX_PRIVATE, 1, timeout) == -EFAULT)
		return timeout;

	struct timespec ts;
#ifdef SYS_futex_time64
	if (n != SYS_futex_time64) {
		const long *legacy = (const void *)(uintptr_t)timeout;
		ts.tv_sec = legacy[0];
		ts.tv_nsec = legacy[1];
		ts = __clock_unshift_deadline(ts, off);
		buf->time32[0] = CLAMP(ts.tv_sec);
		buf->time32[1] = ts.tv_nsec;
		return (syscall_arg_t)(uintptr_t)buf;
	}
#endif
	ts = __clock_unshift_deadline(*(const struct timespec *)(uintptr_t)timeout, off);
	buf->time64[0] = ts.tv_sec;
	buf->time64[1] = ts.tv_nsec;
	return (syscall_arg_t)(uintptr_t)buf;
}

long syscall(long n, ...)
{
	va_list ap;
	syscall_arg_t a,b,c,d,e,f;
	va_start(ap, n);
	a=va_arg(ap, syscall_arg_t);
	b=va_arg(ap, syscall_arg_t);
	c=va_arg(ap, syscall_arg_t);
	d=va_arg(ap, syscall_arg_t);
	e=va_arg(ap, syscall_arg_t);
	f=va_arg(ap, syscall_arg_t);
	va_end(ap);
	union futex_timeout buf;
	if (IS_FUTEX(n)) d = futex_timeout(n, b, d, &buf);
	return __syscall_ret(__syscall(n,a,b,c,d,e,f));
}
