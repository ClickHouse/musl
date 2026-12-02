#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include "clock_offset.h"
#include "syscall.h"

long long __clock_realtime_offset;
long long __clock_monotonic_offset;

/* About 31700 years: large enough for any test, small enough that adding
 * it to what a clock of the kernel reads cannot overflow. The times that
 * callers pass and that file systems store have no such bound: see
 * __clock_shift_sec. */
#define MAX_OFFSET 1000000000000LL

static int parse_int(const char *s, long long max, long long *out)
{
	int neg = 0;
	long long v = 0;
	if (*s == '+' || *s == '-') neg = *s++ == '-';
	if (!*s) return -1;
	for (; *s; s++) {
		if (*s < '0' || *s > '9') return -1;
		v = v * 10 + (*s - '0');
		if (v > max) return -1;
	}
	*out = neg ? -v : v;
	return 0;
}

static void read_offset(const char *name, long long *out)
{
	static const char msg[] = ": invalid value, expected a signed integer number of seconds\n";
	const char *s = getenv(name);
	if (!s) return;
	if (!parse_int(s, MAX_OFFSET, out)) return;
	__syscall(SYS_write, 2, name, strlen(name));
	__syscall(SYS_write, 2, msg, sizeof msg - 1);
	_Exit(127);
}

void __init_clock_offset(int secure)
{
	/* Like other environment variables that change the behavior of
	 * libc, ignore them in setuid programs. */
	if (secure) return;
	read_offset("MUSL_CLOCK_REALTIME_OFFSET", &__clock_realtime_offset);
	read_offset("MUSL_CLOCK_MONOTONIC_OFFSET", &__clock_monotonic_offset);
}

/* Calls cb for each line of the file until it returns nonzero. Returns
 * what cb returned, 0 at the end of the file, or a negative errno. */
static int for_each_line(const char *path, int (*cb)(const char *, void *), void *ctx)
{
	char buf[512];
	size_t len = 0;
	int r = 0;
	int fd = __sys_open(path, O_RDONLY|O_CLOEXEC);
	if (fd < 0) return fd;
	for (;;) {
		long n = __syscall(SYS_read, fd, buf + len, sizeof buf - 1 - len);
		if (n == -EINTR) continue;
		if (n < 0) { r = n; break; }
		if (n == 0) {
			if (len) {
				buf[len] = 0;
				r = cb(buf, ctx);
			}
			break;
		}
		len += n;
		char *start = buf, *nl;
		while ((nl = memchr(start, '\n', buf + len - start))) {
			*nl = 0;
			if ((r = cb(start, ctx))) goto done;
			start = nl + 1;
		}
		len = buf + len - start;
		if (len == sizeof buf - 1) {
			/* The lines of the files we read are short. */
			r = -EIO;
			break;
		}
		memmove(buf, start, len);
	}
done:
	__syscall(SYS_close, fd);
	return r;
}

/* Parses "<key>:<spaces><integer>" and returns 1 on success. */
static int parse_field(const char *line, const char *key, long long *out)
{
	size_t k = strlen(key);
	if (strncmp(line, key, k) || line[k] != ':') return 0;
	line += k + 1;
	while (*line == ' ' || *line == '\t') line++;
	return !parse_int(line, 0x7fffffffLL, out);
}

static char *format_uint(char *p, unsigned v)
{
	char tmp[16];
	int n = 0;
	do tmp[n++] = '0' + v % 10; while (v /= 10);
	while (n) *p++ = tmp[--n];
	*p = 0;
	return p;
}

struct timerfd_ctx { long long clk; };

static int timerfd_line(const char *line, void *p)
{
	struct timerfd_ctx *c = p;
	return parse_field(line, "clockid", &c->clk);
}

int __clock_offset_of_timerfd(int fd, long long *off)
{
	/* Not /proc/self: that is the thread group leader, whose file table
	 * is not the one of the calling thread after unshare(CLONE_FILES),
	 * and is gone once the main thread has called pthread_exit.
	 * /proc/thread-self requires Linux 3.17. */
	char path[48] = "/proc/thread-self/fdinfo/";
	struct timerfd_ctx c;
	/* The names in /proc/thread-self/fdinfo are kernel descriptors. */
	int kfd = __fdmap_kernel(fd);
	if (kfd < 0) return -EBADF;
	format_uint(path + strlen(path), kfd);
	int r = for_each_line(path, timerfd_line, &c);
	/* ENOENT for an open descriptor: no /proc, or a kernel without
	 * /proc/thread-self. The error propagates rather than arming the
	 * timer at a wrong time. */
	if (r == -ENOENT && __syscall(SYS_fcntl, fd, F_GETFD) < 0) return -EBADF;
	if (r < 0) return r;
	/* No clockid: not a timerfd. */
	if (r == 0) return -EINVAL;
	*off = __clock_offset(c.clk);
	return 0;
}

struct timer_ctx { long long target, clk; int in_target; };

static int timer_line(const char *line, void *p)
{
	struct timer_ctx *c = p;
	long long v;
	if (parse_field(line, "ID", &v)) {
		c->in_target = v == c->target;
		return 0;
	}
	if (c->in_target && parse_field(line, "ClockID", &v)) {
		c->clk = v;
		return 1;
	}
	return 0;
}

int __clock_offset_of_timer(int timer_id, long long *off)
{
	/* /proc/self/timers requires CONFIG_CHECKPOINT_RESTORE. Without it
	 * the error propagates rather than arming the timer at a wrong time. */
	struct timer_ctx c = { .target = timer_id };
	int r = for_each_line("/proc/self/timers", timer_line, &c);
	if (r < 0) return r;
	if (r == 0) return -EINVAL;
	*off = __clock_offset(c.clk);
	return 0;
}
