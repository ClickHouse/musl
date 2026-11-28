#define _BSD_SOURCE
#include <unistd.h>
#include <time.h>
#include "syscall.h"
#include "futex.h"
#include "clock_offset.h"
#include <stdarg.h>

#undef syscall

#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_LOCK_PI2 13

/* Programs that call futex directly with an absolute timeout (for example
 * abseil, with FUTEX_WAIT_BITSET|FUTEX_CLOCK_REALTIME) compute the deadline
 * from clock_gettime, so it has to be converted back to the kernel's clock. */
static syscall_arg_t futex_timeout(syscall_arg_t op, syscall_arg_t timeout, struct timespec *buf)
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
	*buf = __clock_unshift_deadline(*(const struct timespec *)timeout, off);
	return (syscall_arg_t)buf;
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
	struct timespec buf;
	/* Only the variant whose timeout has the layout of struct timespec. */
#ifdef SYS_futex_time64
	if (n == SYS_futex_time64)
#else
	if (n == SYS_futex)
#endif
		d = futex_timeout(b, d, &buf);
	return __syscall_ret(__syscall(n,a,b,c,d,e,f));
}
