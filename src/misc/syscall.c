#define _BSD_SOURCE
#include <unistd.h>
#include <time.h>
#include <errno.h>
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
static syscall_arg_t futex_timeout(long n, syscall_arg_t op, syscall_arg_t timeout, struct timespec *buf)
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
		d = futex_timeout(n, b, d, &buf);
	return __syscall_ret(__syscall(n,a,b,c,d,e,f));
}
