#ifndef _SYS_SELECT_H
#define _SYS_SELECT_H
#ifdef __cplusplus
extern "C" {
#endif

#include <features.h>

#define __NEED_size_t
#define __NEED_time_t
#define __NEED_suseconds_t
#define __NEED_struct_timeval
#define __NEED_struct_timespec
#define __NEED_sigset_t

#include <bits/alltypes.h>

#define FD_SETSIZE 1024

typedef unsigned long fd_mask;

/* A list of descriptors, see below: the number of descriptors and FD_SETSIZE descriptors,
 * each in an int. Without the randomization only the first FD_SETSIZE bits are used. */
typedef struct {
	unsigned long fds_bits[(FD_SETSIZE + 2) * sizeof(int) / sizeof(long)];
} fd_set;

/* The file descriptors visible to the program are a pseudorandom encoding of the
 * kernel descriptors (see src/internal/fdmap.h): they are large numbers, so fd_set
 * cannot be a bitmap indexed by the descriptor. It is a list of descriptors instead:
 * it holds up to FD_SETSIZE descriptors with any numbers, and a set of zero bytes is
 * empty, so FD_ZERO, memset and assignment of sets work as usual. It is larger than
 * the bitmap of FD_SETSIZE bits.
 *
 * FD_SET, FD_CLR and FD_ISSET only edit the list and do not look at whether the
 * descriptor is open, so they also work for a descriptor that is already closed
 * (close and then FD_CLR). select and pselect translate the sets for the kernel at
 * the time of the call:
 * - a descriptor that is not open at that time (e.g. used after close) makes them
 *   fail with EBADF, like the kernel does, even if the kernel descriptor was reused
 *   by another file;
 * - the kernel descriptor can be any, also above FD_SETSIZE: there is no bitmap of
 *   FD_SETSIZE bits to overflow;
 * - FD_SET of more than FD_SETSIZE descriptors makes them fail with EINVAL until
 *   FD_ZERO, and FD_SET of a negative descriptor makes them fail with EBADF until
 *   FD_CLR of it or FD_ZERO.
 * The number of descriptors given to select is a bound for the descriptors of the
 * program, as usual: it must be larger than the largest of them, or at least
 * FD_SETSIZE, which means all of them (no descriptor in a bitmap could reach it).
 * The sets must be changed only with these macros. Without the randomization
 * (FD_RANDOMIZATION=0), fd_set is the usual bitmap, and the descriptors that do
 * not fit in it are not added. */
void __musl_fd_set_add(fd_set *, int);
void __musl_fd_set_remove(fd_set *, int);
int __musl_fd_set_contains(const fd_set *, int);

#define FD_ZERO(s) do { int __i; unsigned long *__b=(s)->fds_bits; for(__i=sizeof (fd_set)/sizeof (long); __i; __i--) *__b++=0; } while(0)
#define FD_SET(d, s)   __musl_fd_set_add((s), (d))
#define FD_CLR(d, s)   __musl_fd_set_remove((s), (d))
#define FD_ISSET(d, s) __musl_fd_set_contains((s), (d))

int select (int, fd_set *__restrict, fd_set *__restrict, fd_set *__restrict, struct timeval *__restrict);
int pselect (int, fd_set *__restrict, fd_set *__restrict, fd_set *__restrict, const struct timespec *__restrict, const sigset_t *__restrict);

#if defined(_GNU_SOURCE) || defined(_BSD_SOURCE)
#define NFDBITS (8*(int)sizeof(long))
#endif

#if _REDIR_TIME64
__REDIR(select, __select_time64);
__REDIR(pselect, __pselect_time64);
#endif

#ifdef __cplusplus
}
#endif
#endif
