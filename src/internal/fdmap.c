#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include "syscall.h"
#include "pthread_impl.h"
#include "fdmap.h"

/* See fdmap.h for the overview.
 *
 * A program-visible descriptor u >= 3 is permute((generation << FD_BITS) | kernel_fd),
 * where permute is a bijection of the 31-bit integers, restricted to [3, 2^31) by cycle
 * walking. The generation of every kernel descriptor is stored in a table and is
 * incremented by close, so a stale u does not decode into the current generation.
 *
 * Kernel descriptors must be below 2^FD_BITS (a million); a syscall that would create a
 * larger one fails with EMFILE. The generation has 31 - FD_BITS = 11 bits, so a stale
 * descriptor is not detected if its kernel descriptor was closed a multiple of 2048 times
 * since then.
 *
 * The child of vfork and posix_spawn shares the memory with the parent, so it must not
 * change the table: the descriptors it closes remain open in the parent. vfork and
 * posix_spawn set fdmap_vfork_child in the thread descriptor, which they share with the
 * suspended parent thread, and reset it in the parent.
 *
 * The generations belong to a table of descriptors of the kernel. The threads of a
 * process normally share one table, but unshare(CLONE_FILES) and close_range with
 * CLOSE_RANGE_UNSHARE give the calling thread a copy of it: what the thread closes then
 * remains open in the other threads, and the other way round. Such a thread gets its
 * own copy of the generations as well (fdmap_generations in the thread descriptor),
 * which the threads it creates inherit, as they inherit its table of descriptors. */

#if FD_RANDOMIZATION

#define FD_BITS 20
#define NUM_KERNEL_FDS (1u << FD_BITS)
#define GEN_MASK ((1u << (31 - FD_BITS)) - 1)
/* Set in the entry of a kernel descriptor, next to its generation, while a close of it is
 * between the change of the generation and the return of the kernel (see do_close). */
#define GEN_CLOSING 0x8000u
#define MASK31 0x7fffffffu

/* Constants that the headers of this libc do not provide. */
#define FDMAP_F_DUPFD_QUERY 1027
#define FDMAP_FICLONE 0x40049409                     /* _IOW(0x94, 9, int) */
#define FDMAP_FICLONERANGE 0x4020940d                /* _IOW(0x94, 13, struct file_clone_range) */
#define FDMAP_PERF_EVENT_IOC_SET_OUTPUT 0x2405       /* _IO('$', 5) */
#define FDMAP_PERF_FLAG_PID_CGROUP (1ul << 2)
#define FDMAP_IORING_ENTER_REGISTERED_RING (1u << 4)
#define FDMAP_IORING_REGISTER_USE_REGISTERED_RING (1u << 31)
#define FDMAP_IORING_REGISTER_FILES 2
#define FDMAP_IORING_REGISTER_EVENTFD 4
#define FDMAP_IORING_REGISTER_FILES_UPDATE 6
#define FDMAP_IORING_REGISTER_EVENTFD_ASYNC 7
#define FDMAP_IORING_REGISTER_FILES2 13
#define FDMAP_IORING_REGISTER_FILES_UPDATE2 14
#define FDMAP_IORING_REGISTER_RING_FDS 20
#define FDMAP_IORING_RSRC_REGISTER_SPARSE (1u << 0)
#define FDMAP_P_PIDFD 3
#define FDMAP_RESOLVE_IN_ROOT 0x10
#define FDMAP_CLOSE_RANGE_UNSHARE (1u << 1)
#define FDMAP_CLOSE_RANGE_CLOEXEC (1u << 2)
#define FDMAP_CLONE_FILES 0x400
#define FDMAP_LANDLOCK_RULE_PATH_BENEATH 1
#define FDMAP_FSCONFIG_SET_PATH 3
#define FDMAP_FSCONFIG_SET_PATH_EMPTY 4
#define FDMAP_FSCONFIG_SET_FD 5
#define FDMAP_SECCOMP_SET_MODE_FILTER 1
#define FDMAP_SECCOMP_FILTER_FLAG_NEW_LISTENER (1ul << 3)

hidden long __syscall_cp_c(syscall_arg_t, syscall_arg_t, syscall_arg_t, syscall_arg_t,
                           syscall_arg_t, syscall_arg_t, syscall_arg_t);

static volatile unsigned short generations[NUM_KERNEL_FDS];

/* The largest kernel descriptor that was ever made visible to the program. A close of a
 * range of descriptors invalidates the program-visible descriptors up to this one. */
static volatile int max_visible_kfd;

static void visible(int kfd)
{
	int max = __atomic_load_n(&max_visible_kfd, __ATOMIC_RELAXED);
	while (kfd > max && !__atomic_compare_exchange_n(&max_visible_kfd, &max, kfd,
	                                                 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

/* Every step is invertible modulo 2^31: multiplication by an odd constant and xorshift. */
static unsigned permute(unsigned x)
{
	x = (x * 0x2c1b3c6du) & MASK31;
	x ^= x >> 16;
	x = (x * 0x297a2d39u) & MASK31;
	x ^= x >> 13;
	x = (x * 0x1b873593u) & MASK31;
	x ^= x >> 16;
	return x;
}

static unsigned unpermute(unsigned x)
{
	x ^= x >> 16;
	x = (x * 0x56ed309bu) & MASK31;
	x ^= (x >> 13) ^ (x >> 26);
	x = (x * 0x0cf0b109u) & MASK31;
	x ^= x >> 16;
	x = (x * 0x64ea2d65u) & MASK31;
	return x;
}

static int encode(unsigned kfd, unsigned gen)
{
	unsigned x = (gen << FD_BITS) | kfd;
	do x = permute(x); while (x < 3);
	return x;
}

/* Returns the kernel descriptor (below 3 if u is not an encoding of any) and its generation. */
static int decode(int u, unsigned *gen)
{
	unsigned x = u;
	do x = unpermute(x); while (x < 3);
	*gen = x >> FD_BITS;
	return x & (NUM_KERNEL_FDS - 1);
}

/* The generations for the table of descriptors that the calling thread uses. */
static volatile unsigned short *table(void)
{
	volatile unsigned short *t = __pthread_self()->fdmap_generations;
	return t ? t : generations;
}

static unsigned generation(int kfd)
{
	return __atomic_load_n(&table()[kfd], __ATOMIC_RELAXED) & GEN_MASK;
}

static int in_vfork_child(void)
{
	return __pthread_self()->fdmap_vfork_child;
}

hidden int __fdmap_kernel(int fd)
{
	unsigned gen;
	int kfd;
	if (fd < 3) return fd;
	kfd = decode(fd, &gen);
	if (kfd < 3 || generation(kfd) != gen) return -1;
	return kfd;
}

static long raw(long n, long a, long b, long c, long d, long e, long f, int cp)
{
	if (cp) return __syscall_cp_c(n, a, b, c, d, e, f);
	return __syscall_raw(n, a, b, c, d, e, f);
}

/* Converts a descriptor just created by the kernel (or an error) to the program-visible one. */
hidden long __fdmap_new_fd(long r)
{
	if (r < 3) return r;
	if (r >= NUM_KERNEL_FDS) {
		__syscall_raw(SYS_close, r);
		return -EMFILE;
	}
	visible(r);
	/* The kernel has given the number again, so the close of its previous descriptor is
	 * complete, even if the thread that closed it has not removed the mark yet. */
	if (!in_vfork_child()) {
		volatile unsigned short *entry = &table()[r];
		if (__atomic_load_n(entry, __ATOMIC_RELAXED) & GEN_CLOSING)
			__atomic_fetch_and(entry, (unsigned short)~GEN_CLOSING, __ATOMIC_RELAXED);
	}
	return encode(r, generation(r));
}

/* Translates a descriptor argument in place. */
static int arg(long *fd)
{
	int u = *fd, kfd;
	if (u < 3) return 0;
	kfd = __fdmap_kernel(u);
	if (kfd < 0) return -EBADF;
	*fd = kfd;
	return 0;
}

/* Translates a directory descriptor argument for the path. */
static int at_arg(long *fd, long path)
{
	int u = *fd, kfd;
	if (u < 3) return 0;
	kfd = __fdmap_kernel(u);
	if (kfd >= 0) {
		*fd = kfd;
		return 0;
	}
	/* The kernel ignores the directory descriptor of an absolute path. */
	if (path && *(const char *)path == '/') {
		*fd = AT_FDCWD;
		return 0;
	}
	return -EBADF;
}

#define ARG(x) do { int _r = arg(&(x)); if (_r) return _r; } while (0)
#define AT_ARG(x, p) do { int _r = at_arg(&(x), (p)); if (_r) return _r; } while (0)

/* Scratch storage for n elements of the given size: translated copies of arrays of the
 * caller, or the original values of descriptors that are translated in place. Large arrays
 * go to an anonymous mapping: the translation must work in signal handlers and must not
 * depend on malloc. */
struct saved {
	void *p;
	size_t size;
	long local[64];
};

static int saved_init(struct saved *s, size_t n, size_t elem)
{
	long p;
	s->p = s->local;
	s->size = 0;
	if (n <= sizeof s->local / elem) return 0;
	if (n > PTRDIFF_MAX / elem) return -ENOMEM;
	p = __syscall_raw(SYS_mmap, 0, n * elem, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
	if ((unsigned long)p > -4096UL) return p;
	s->p = (void *)p;
	s->size = n * elem;
	return 0;
}

static void saved_free(struct saved *s)
{
	if (s->size) __syscall_raw(SYS_munmap, s->p, s->size);
}

static void saved_cancelled(void *s)
{
	saved_free(s);
}

/* A translated copy of n descriptors at fds in the storage s, which the caller frees.
 * Negative descriptors (sparse entries and skipped updates of io_uring tables) are kept. */
static long translated_copy(struct saved *s, const int *fds, size_t n, int **copy)
{
	size_t i;
	int *k;
	long r = saved_init(s, n, sizeof(int));
	if (r) return r;
	k = s->p;
	for (i = 0; i < n; i++) {
		k[i] = __fdmap_kernel(fds[i]);
		if (fds[i] >= 3 && k[i] < 0) {
			saved_free(s);
			return -EBADF;
		}
	}
	*copy = k;
	return 0;
}

/* Translates n descriptors at fds in place, saving the originals to save. Negative
 * descriptors are kept. On failure, restores. */
static int translate_array(int *fds, size_t n, int *save)
{
	size_t i;
	for (i = 0; i < n; i++) {
		int kfd = __fdmap_kernel(save[i] = fds[i]);
		if (fds[i] >= 3 && kfd < 0) {
			while (i--) fds[i] = save[i];
			return -EBADF;
		}
		fds[i] = kfd;
	}
	return 0;
}

static void restore_array(int *fds, size_t n, const int *save)
{
	size_t i;
	for (i = 0; i < n; i++) fds[i] = save[i];
}

static long do_close(long a, int cp)
{
	volatile unsigned short *entry;
	unsigned short cur, closing;
	int u = a, kfd;
	unsigned g;
	long r;
	if (u < 3) return raw(SYS_close, a, 0, 0, 0, 0, 0, cp);
	kfd = decode(u, &g);
	if (kfd < 3) return -EBADF;
	if (in_vfork_child()) {
		if (generation(kfd) != g) return -EBADF;
		return raw(SYS_close, kfd, 0, 0, 0, 0, 0, cp);
	}
	/* close is a cancellation point, and a thread that is cancelled in the syscall leaves
	 * the descriptor open: its generation must not have changed then, or nothing could
	 * close it anymore. So a pending cancellation is acted upon here, before anything is
	 * changed, and the syscall itself is not a cancellation point. */
	if (cp) __testcancel();
	/* Only one of concurrent closes of the same descriptor reaches the kernel: the others
	 * would close an unrelated descriptor that reused the number. The descriptor is invalid
	 * from here, but still open in the kernel until the syscall: the entry is marked for
	 * that time, for a thread that copies the table of descriptors (see unshare_end). */
	entry = &table()[kfd];
	closing = ((g + 1) & GEN_MASK) | GEN_CLOSING;
	cur = __atomic_load_n(entry, __ATOMIC_RELAXED);
	do if ((cur & GEN_MASK) != g) return -EBADF;
	while (!__atomic_compare_exchange_n(entry, &cur, closing, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
	r = __syscall_raw(SYS_close, kfd);
	/* Unless the entry has changed again: the number was reused, and the mark is not of this close. */
	__atomic_compare_exchange_n(entry, &closing, (g + 1) & GEN_MASK, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
	return r;
}

/* dup2 and dup3. The target is any number chosen by the program: it is the encoding of
 * some kernel descriptor and generation, and the kernel descriptor is made a copy of old
 * with that generation. A target that is an open descriptor is replaced, as usual. A target
 * that is not open (closed, or never given out) can be used only if its kernel descriptor
 * is free: otherwise the kernel descriptor holds an unrelated file, which dup2 would close.
 * A check that it is free followed by dup2 would race with another thread that opens a
 * file and gets that number in between: dup2 would close that file. So such a target is
 * taken by F_DUPFD from its kernel descriptor, which gives the lowest free number from it
 * atomically: the target is taken only if that number is its kernel descriptor.
 * In the child of vfork, the target is always placed by dup2 (see below).
 * The kernel descriptor of a target is a pseudorandom one, so a target that was not given
 * out by this libc can be out of the limit of descriptors (EBADF); __musl_fd_from_kernel
 * gives the number for a chosen kernel descriptor. */
static long do_dup2(long n, long a, long b, long c)
{
	volatile unsigned short *entry = 0;
	unsigned short before = 0;
	int target = b, kfd = b, reserved = 0;
	unsigned gen = 0;
	long r;
	ARG(a);
	if (target >= 3) {
		kfd = decode(target, &gen);
		if (kfd < 3) return -EBADF;
		entry = &table()[kfd];
		before = __atomic_load_n(entry, __ATOMIC_RELAXED);
		/* The child of vfork has its own table of descriptors, a copy of the one of the parent,
		 * and only one thread, so nothing can open a file at the kernel descriptor of the target
		 * concurrently, and the target is placed there by dup2 itself. The generations, which it
		 * shares with the parent, are of no use here: another thread of the parent can close its
		 * descriptor with this number after the copy, which changes the generation while the
		 * descriptor of the child is still open, and F_DUPFD below would fail for it. */
		if ((before & GEN_MASK) != gen && !in_vfork_child()) {
			/* old and target would be the same kernel descriptor with different generations. */
			if (kfd == a) return -EMFILE;
			if (n == SYS_dup3 && (c & ~O_CLOEXEC)) return -EINVAL;
			r = __syscall_raw(SYS_fcntl, a, n == SYS_dup3 && (c & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, kfd);
			/* The kernel descriptor is out of the limit of descriptors (EINVAL), or it and
			 * all the numbers after it are taken (EMFILE). */
			if (r == -EINVAL || r == -EMFILE) return -EBADF;
			if (r < 0) return r;
			if (r != kfd) {
				__syscall_raw(SYS_close, r);
				return -EBADF;
			}
			reserved = 1;
		}
	}
	if (!reserved) {
		r = __syscall_raw(n, a, kfd, c);
		if (r < 0) return r;
	}
	if (target >= 3 && !in_vfork_child()) {
		visible(kfd);
		if (reserved) {
			/* Only this thread has the new descriptor, and the previous one with this number
			 * is closed, even if the thread that closed it has not removed the mark yet. */
			__atomic_store_n(entry, gen, __ATOMIC_RELAXED);
		} else {
			/* Unless the entry has changed since it was read: the target was closed by another
			 * thread meanwhile (maybe after the dup2, and the kernel descriptor reused), and
			 * the generation must not go back to the one of target. */
			__atomic_compare_exchange_n(entry, &before, gen, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
		}
	}
	return target;
}

static long do_fcntl(long a, long b, long c, int cp)
{
	ARG(a);
	if (b == F_DUPFD || b == F_DUPFD_CLOEXEC) return __fdmap_new_fd(raw(SYS_fcntl, a, b, c, 0, 0, 0, cp));
	if (b == FDMAP_F_DUPFD_QUERY) ARG(c);
	return raw(SYS_fcntl, a, b, c, 0, 0, 0, cp);
}

static long new_fd_pair(long r, int *fds)
{
	long r0, r1;
	if (r) return r;
	r0 = __fdmap_new_fd(fds[0]);
	r1 = __fdmap_new_fd(fds[1]);
	if (r0 < 0 || r1 < 0) {
		if (r0 >= 0) __syscall_raw(SYS_close, fds[0]);
		if (r1 >= 0) __syscall_raw(SYS_close, fds[1]);
		return -EMFILE;
	}
	fds[0] = r0;
	fds[1] = r1;
	return 0;
}

/* poll gives the kernel a translated copy of the array, so that the array of the program
 * keeps its descriptors during the call, for other threads and signal handlers too, and
 * only revents is changed, as by the kernel. */
static long do_poll(long n, long a, long b, long c, long d, long e, int cp)
{
	struct pollfd *fds = (struct pollfd *)a, *k;
	size_t nfds = b, i, invalid = 0;
	struct timespec zero = {0};
	struct saved s;
	long r;
	/* Nothing to translate; the kernel reports the errors. */
	if (!fds || !nfds) return raw(n, a, b, c, d, e, 0, cp);
	r = saved_init(&s, nfds, sizeof *k);
	if (r) return r;
	k = s.p;
	for (i = 0; i < nfds; i++) {
		k[i] = fds[i];
		if (fds[i].fd >= 3) {
			/* The kernel ignores negative descriptors; the entry is reported as POLLNVAL below. */
			k[i].fd = __fdmap_kernel(fds[i].fd);
			if (k[i].fd < 0) invalid++;
		}
	}
	/* The kernel returns immediately when some descriptor is not open. */
	if (invalid) c = n == SYS_ppoll ? (long)&zero : 0;
	pthread_cleanup_push(saved_cancelled, &s);
	r = raw(n, (long)k, b, c, d, e, 0, cp);
	pthread_cleanup_pop(0);
	if (r >= 0) {
		for (i = 0; i < nfds; i++)
			fds[i].revents = fds[i].fd >= 3 && k[i].fd < 0 ? POLLNVAL : k[i].revents;
		r += invalid;
	}
	saved_free(&s);
	return r;
}

/* fd_set is a list of descriptors (see sys/select.h): the first word is the number of
 * descriptors, and the words after it are the descriptors plus one. */
#define SELECT_NEGATIVE 0xfffffffeu /* a list entry: FD_SET of a negative descriptor */
#define SELECT_TOO_MANY 0xffffffffu /* in place of the number: FD_SET of more than fit */

static unsigned select_word(const fd_set *set, size_t i)
{
	unsigned v;
	memcpy(&v, (const char *)set + i * sizeof v, sizeof v);
	return v;
}

static void select_set_word(fd_set *set, size_t i, unsigned v)
{
	memcpy((char *)set + i * sizeof v, &v, sizeof v);
}

static unsigned select_value(int fd)
{
	return fd < 0 ? SELECT_NEGATIVE : fd + 1u;
}

/* The number of descriptors in the list, or -1 if the set is not usable. */
static int select_count(const fd_set *set)
{
	unsigned n = select_word(set, 0);
	return n <= FD_SETSIZE ? (int)n : -1;
}

void __musl_fd_set_add(fd_set *set, int fd)
{
	unsigned v = select_value(fd);
	int n = select_count(set), i;
	if (n < 0) return;
	for (i = 1; i <= n; i++)
		if (select_word(set, i) == v) return;
	if (n == FD_SETSIZE) {
		/* The set is not usable until FD_ZERO: select fails with EINVAL. */
		select_set_word(set, 0, SELECT_TOO_MANY);
		return;
	}
	select_set_word(set, n + 1, v);
	select_set_word(set, 0, n + 1);
}

void __musl_fd_set_remove(fd_set *set, int fd)
{
	unsigned v = select_value(fd);
	int n = select_count(set), i;
	for (i = 1; i <= n; i++) {
		if (select_word(set, i) != v) continue;
		select_set_word(set, i, select_word(set, n));
		select_set_word(set, n, 0);
		select_set_word(set, 0, n - 1);
		return;
	}
}

int __musl_fd_set_contains(const fd_set *set, int fd)
{
	unsigned v = select_value(fd);
	int n = select_count(set), i;
	for (i = 1; i <= n; i++)
		if (select_word(set, i) == v) return 1;
	return 0;
}

/* The kernel descriptor of a list entry for select: -1 if the entry is not looked at,
 * -2 if it is not an open descriptor. The number of descriptors given by the program is
 * a bound for its descriptors, as usual: the ones that are not below it are not looked
 * at, and are not in the result. It says nothing about the kernel descriptors. */
static int select_kernel(unsigned v, long nfds)
{
	int kfd;
	if (!v || v - 1 > MASK31) return -2;
	/* No set could hold a descriptor >= FD_SETSIZE before, so such a bound means all of them. */
	if (nfds < FD_SETSIZE && v - 1 >= nfds) return -1;
	kfd = __fdmap_kernel(v - 1);
	return kfd < 0 ? -2 : kfd;
}

/* If the thread is cancelled in select, the bitmaps are released. */
struct select_cleanup {
	unsigned long *bits;
	size_t size;
};

static void select_cancelled(void *p)
{
	struct select_cleanup *sc = p;
	if (sc->size) __syscall_raw(SYS_munmap, sc->bits, sc->size);
}

/* select and pselect. The lists of descriptors are translated to bitmaps of kernel
 * descriptors for the kernel, and the descriptors that are not ready are removed from the
 * lists afterwards. The descriptors are checked here, at the time of the call, like the
 * kernel checks them: one that is not open fails the call with EBADF. */
static long do_select(long n, long a, long b, long c, long d, long e, long f, int cp)
{
	enum { WORD_BITS = 8 * sizeof(long), LOCAL_WORDS = FD_SETSIZE / WORD_BITS };
	fd_set *sets[3] = { (fd_set *)b, (fd_set *)c, (fd_set *)d };
	unsigned long local[3 * LOCAL_WORDS], *bits = local;
	size_t words, size = 0;
	int counts[3] = { 0, 0, 0 }, i, j, kfd, max = -1;
	long r;

	if (a < 0) return -EINVAL;
	for (j = 0; j < 3; j++) {
		if (!sets[j]) continue;
		counts[j] = select_count(sets[j]);
		if (counts[j] < 0) return -EINVAL;
		for (i = 1; i <= counts[j]; i++) {
			kfd = select_kernel(select_word(sets[j], i), a);
			if (kfd == -2) return -EBADF;
			if (kfd > max) max = kfd;
		}
	}

	/* The bitmaps are as large as the largest kernel descriptor needs. They go to an
	 * anonymous mapping if they are large, like the arrays of struct saved. */
	words = (max + 1 + WORD_BITS - 1) / WORD_BITS;
	if (words > LOCAL_WORDS) {
		size = 3 * words * sizeof(long);
		r = __syscall_raw(SYS_mmap, 0, size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
		if ((unsigned long)r > -4096UL) return r;
		bits = (unsigned long *)r;
	} else {
		memset(local, 0, sizeof local);
	}
	r = 0;
	for (j = 0; j < 3 && !r; j++) {
		for (i = 1; i <= counts[j]; i++) {
			kfd = select_kernel(select_word(sets[j], i), a);
			/* Closed by another thread since the check above. */
			if (kfd == -2 || kfd > max) r = -EBADF;
			else if (kfd >= 0) bits[j * words + kfd / WORD_BITS] |= 1UL << (kfd % WORD_BITS);
		}
	}

	if (!r) {
		struct select_cleanup sc = { bits, size };
		pthread_cleanup_push(select_cancelled, &sc);
		r = raw(n, max + 1, sets[0] ? (long)bits : 0, sets[1] ? (long)(bits + words) : 0,
		        sets[2] ? (long)(bits + 2 * words) : 0, e, f, cp);
		pthread_cleanup_pop(0);
	}

	/* On an error the sets are not changed. Otherwise the descriptors that are ready are
	 * kept in the lists. */
	if (r >= 0) {
		for (j = 0; j < 3; j++) {
			int kept = 0;
			for (i = 1; i <= counts[j]; i++) {
				unsigned v = select_word(sets[j], i);
				kfd = select_kernel(v, a);
				if (kfd >= 0 && kfd <= max
				    && (bits[j * words + kfd / WORD_BITS] & (1UL << (kfd % WORD_BITS))))
					select_set_word(sets[j], ++kept, v);
			}
			for (i = kept + 1; i <= counts[j]; i++) select_set_word(sets[j], i, 0);
			if (sets[j]) select_set_word(sets[j], 0, kept);
		}
	}

	if (size) __syscall_raw(SYS_munmap, bits, size);
	return r;
}

/* The number of descriptors in a SCM_RIGHTS message, 0 for other messages, or -1 if the
 * message does not fit in the control buffer: the kernel fails sendmsg with EINVAL then,
 * like for a length shorter than the header. CMSG_NXTHDR checks only that the next header
 * fits. */
static long cmsg_fds(const struct msghdr *m, const struct cmsghdr *cm)
{
	size_t room = (const char *)m->msg_control + m->msg_controllen - (const char *)cm;
	if (cm->cmsg_len < sizeof(struct cmsghdr) || cm->cmsg_len > room) return -1;
	if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) return 0;
	if (cm->cmsg_len < CMSG_LEN(0)) return -1;
	return (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
}

static long cmsg_count_fds(struct msghdr *m)
{
	struct cmsghdr *cm;
	long n = 0, k;
	if (!m || !m->msg_control) return 0;
	for (cm = CMSG_FIRSTHDR(m); cm; cm = CMSG_NXTHDR(m, cm)) {
		if ((k = cmsg_fds(m, cm)) < 0) return -EINVAL;
		n += k;
	}
	return n;
}

/* Calls fn on every array of descriptors in SCM_RIGHTS messages. The messages have been
 * checked by cmsg_count_fds (or written by the kernel); a message that does not fit ends
 * the walk. */
static long cmsg_for_each(struct msghdr *m, long (*fn)(int *, size_t, void *), void *arg)
{
	struct cmsghdr *cm;
	long r, k;
	if (!m || !m->msg_control) return 0;
	for (cm = CMSG_FIRSTHDR(m); cm; cm = CMSG_NXTHDR(m, cm)) {
		if ((k = cmsg_fds(m, cm)) < 0) return 0;
		if (k && (r = fn((int *)CMSG_DATA(cm), k, arg))) return r;
	}
	return 0;
}

struct cmsg_cursor {
	int *save;
	size_t pos, limit;
};

static long cmsg_translate(int *fds, size_t n, void *arg)
{
	struct cmsg_cursor *c = arg;
	long r = translate_array(fds, n, c->save + c->pos);
	if (r) return r;
	c->pos += n;
	return 0;
}

static long cmsg_restore(int *fds, size_t n, void *arg)
{
	struct cmsg_cursor *c = arg;
	if (c->pos >= c->limit) return 1;
	restore_array(fds, n, c->save + c->pos);
	c->pos += n;
	return 0;
}

static long cmsg_received(int *fds, size_t n, void *arg)
{
	size_t i;
	for (i = 0; i < n; i++) {
		long r = __fdmap_new_fd(fds[i]);
		fds[i] = r < 0 ? -1 : r;
	}
	return 0;
}

/* Calls fn on the descriptors of every message of sendmsg (one msghdr) or sendmmsg. */
static long msgs_for_each(long n, long b, size_t count, long (*fn)(int *, size_t, void *), void *arg)
{
	size_t i;
	long r;
	if (!b) return 0;
	if (n == SYS_sendmsg) return cmsg_for_each((struct msghdr *)b, fn, arg);
	for (i = 0; i < count; i++)
		if ((r = cmsg_for_each(&((struct mmsghdr *)b)[i].msg_hdr, fn, arg))) return r;
	return 0;
}

/* The number of descriptors to translate, or a negative error. A missing message is given
 * to the kernel, which reports EFAULT. */
static long msgs_count_fds(long n, long b, size_t count)
{
	size_t i;
	long total = 0, k;
	if (!b) return 0;
	if (n == SYS_sendmsg) return cmsg_count_fds((struct msghdr *)b);
	for (i = 0; i < count; i++) {
		if ((k = cmsg_count_fds(&((struct mmsghdr *)b)[i].msg_hdr)) < 0) return k;
		total += k;
	}
	return total;
}

/* The descriptors in SCM_RIGHTS are translated in place in the messages given to the
 * syscall, and are put back after it, also if the thread is cancelled in it. (sendmsg
 * gives a copy of the control messages of the program; a direct syscall gives them.) */
struct sendmsg_cleanup {
	long n, msgs;
	size_t count;
	struct cmsg_cursor *cur;
	struct saved *saved;
};

static void sendmsg_restore(void *p)
{
	struct sendmsg_cleanup *sc = p;
	sc->cur->limit = sc->cur->pos;
	sc->cur->pos = 0;
	msgs_for_each(sc->n, sc->msgs, sc->count, cmsg_restore, sc->cur);
	saved_free(sc->saved);
}

/* sendmsg and sendmmsg: the descriptors in SCM_RIGHTS are translated in place. */
static long do_sendmsg(long n, long a, long b, long c, long d, int cp)
{
	long total;
	struct saved s;
	struct cmsg_cursor cur;
	struct sendmsg_cleanup sc = { n, b, c, &cur, &s };
	long r;
	ARG(a);
	total = msgs_count_fds(n, b, c);
	if (total < 0) return total;
	if (!total) return raw(n, a, b, c, d, 0, 0, cp);
	if ((r = saved_init(&s, total, sizeof(int)))) return r;
	cur.save = s.p;
	cur.pos = 0;
	r = msgs_for_each(n, b, c, cmsg_translate, &cur);
	if (!r) {
		pthread_cleanup_push(sendmsg_restore, &sc);
		r = raw(n, a, b, c, d, 0, 0, cp);
		pthread_cleanup_pop(0);
	}
	/* On a failure, translate_array has restored the array it failed on. */
	sendmsg_restore(&sc);
	return r;
}

static long do_ioctl(long a, long b, long c)
{
	ARG(a);
	if (b == FDMAP_FICLONE || b == FDMAP_PERF_EVENT_IOC_SET_OUTPUT) ARG(c);
	if (b == FDMAP_FICLONERANGE) {
		struct { long long src_fd; unsigned long long src_offset, src_length, dest_offset; } range;
		long src;
		memcpy(&range, (void *)c, sizeof range);
		src = range.src_fd;
		ARG(src);
		range.src_fd = src;
		return __syscall_raw(SYS_ioctl, a, b, &range);
	}
	return __syscall_raw(SYS_ioctl, a, b, c);
}

/* The arrays of descriptors of io_uring_register are only read by the kernel, so they may be
 * in read-only memory, or shared with other threads: the kernel gets translated copies, and
 * copies of the structures that point to them. */
static long register_copy(long a, long b, const int *fds, size_t n, void *arg, unsigned long long *slot, long d)
{
	struct saved s;
	int *k;
	long r;
	/* Nothing to translate; the kernel reports the errors. */
	if (!fds || !n) return __syscall_raw(SYS_io_uring_register, a, b, arg, d);
	if ((r = translated_copy(&s, fds, n, &k))) return r;
	if (slot) *slot = (unsigned long)k;
	else arg = k;
	r = __syscall_raw(SYS_io_uring_register, a, b, arg, d);
	saved_free(&s);
	return r;
}

static long do_io_uring_register(long a, long b, long c, long d)
{
	unsigned op = b;
	if (!(op & FDMAP_IORING_REGISTER_USE_REGISTERED_RING)) ARG(a);
	switch (op & ~FDMAP_IORING_REGISTER_USE_REGISTERED_RING) {
	case FDMAP_IORING_REGISTER_FILES:
		return register_copy(a, b, (const int *)c, d, (void *)c, 0, d);
	case FDMAP_IORING_REGISTER_EVENTFD:
	case FDMAP_IORING_REGISTER_EVENTFD_ASYNC:
		return register_copy(a, b, (const int *)c, 1, (void *)c, 0, d);
	case FDMAP_IORING_REGISTER_FILES_UPDATE: {
		struct { unsigned offset, resv; unsigned long long fds; } u;
		if (!c) break;
		memcpy(&u, (void *)c, sizeof u);
		return register_copy(a, b, (const int *)(unsigned long)u.fds, d, &u, &u.fds, d);
	}
	case FDMAP_IORING_REGISTER_FILES2: {
		struct { unsigned nr, flags; unsigned long long resv2, data, tags; } rr;
		/* The kernel checks the size of the structure. */
		if (!c || d != sizeof rr) break;
		memcpy(&rr, (void *)c, sizeof rr);
		/* A sparse table has nr empty entries and no array of descriptors. */
		if (rr.flags & FDMAP_IORING_RSRC_REGISTER_SPARSE) break;
		return register_copy(a, b, (const int *)(unsigned long)rr.data, rr.nr, &rr, &rr.data, d);
	}
	case FDMAP_IORING_REGISTER_FILES_UPDATE2: {
		struct { unsigned offset, resv; unsigned long long data, tags; unsigned nr, resv2; } u;
		if (!c || d != sizeof u) break;
		memcpy(&u, (void *)c, sizeof u);
		return register_copy(a, b, (const int *)(unsigned long)u.data, u.nr, &u, &u.data, d);
	}
	case FDMAP_IORING_REGISTER_RING_FDS: {
		/* An array of struct io_uring_rsrc_update with the ring descriptor in data. */
		struct upd { unsigned offset, resv; unsigned long long data; } *u = (void *)c, copy[16];
		size_t i, n = d;
		long r;
		if (n > sizeof copy / sizeof copy[0]) return -EINVAL; /* IO_RINGFD_REG_MAX */
		if (!u) break;
		for (i = 0; i < n; i++) {
			long fd = (int)u[i].data;
			copy[i] = u[i];
			ARG(fd);
			copy[i].data = fd;
		}
		r = __syscall_raw(SYS_io_uring_register, a, b, copy, d);
		/* The kernel writes the registered indexes back. */
		for (i = 0; i < n; i++) u[i].offset = copy[i].offset;
		return r;
	}
	}
	return __syscall_raw(SYS_io_uring_register, a, b, c, d);
}

/* A syscall that gives the calling thread its own copy of the table of descriptors. The
 * generations for the copy are allocated and filled before the syscall, so that it does
 * not happen if they cannot be allocated, and are put to use after it. */
struct unshared {
	volatile unsigned short *gens;
	sigset_t sigs;
};

static long unshare_begin(struct unshared *u)
{
	volatile unsigned short *old;
	int kfd, max;
	long p;
	u->gens = 0;
	/* Without other threads, nothing else uses the generations of this one. The child of
	 * vfork has its own table of descriptors already, and must not change the memory of
	 * the parent. */
	if (!libc.threads_minus_1 || in_vfork_child()) return 0;
	p = __syscall_raw(SYS_mmap, 0, sizeof generations, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
	if ((unsigned long)p > -4096UL) return p;
	u->gens = (volatile unsigned short *)p;
	/* A signal handler must not use descriptors between the syscall and the switch. */
	__block_all_sigs(&u->sigs);
	old = table();
	max = __atomic_load_n(&max_visible_kfd, __ATOMIC_RELAXED);
	for (kfd = 3; kfd <= max; kfd++)
		u->gens[kfd] = __atomic_load_n(&old[kfd], __ATOMIC_RELAXED);
	return 0;
}

/* The other threads keep using their descriptors while the kernel copies the table. If a
 * close of a descriptor was in the kernel when its entry was read above, or its generation
 * has changed since, another thread has closed it at about the time of the copy, and the
 * copy may or may not have the file that was closed: it would be open in this thread, but
 * the program-visible descriptor that the program has for it would be invalid, and nothing
 * could close it. So it is closed in the copy as well, as if the other thread had closed it
 * just before the copy was made. The memory is not returned when the threads that use it
 * exit: such threads are few. */
static void unshare_end(struct unshared *u, int done)
{
	if (!u->gens) return;
	if (done) {
		volatile unsigned short *old = table();
		int kfd, max = __atomic_load_n(&max_visible_kfd, __ATOMIC_RELAXED);
		for (kfd = 3; kfd <= max; kfd++) {
			unsigned short before = u->gens[kfd];
			unsigned short gen = __atomic_load_n(&old[kfd], __ATOMIC_RELAXED) & GEN_MASK;
			if ((before & GEN_CLOSING) || (before & GEN_MASK) != gen)
				__syscall_raw(SYS_close, kfd);
			u->gens[kfd] = gen;
		}
		__pthread_self()->fdmap_generations = u->gens;
	} else {
		__syscall_raw(SYS_munmap, u->gens, sizeof generations);
	}
	__restore_sigs(&u->sigs);
}

static long do_unshare(long a)
{
	struct unshared u;
	long r;
	if (!(a & FDMAP_CLONE_FILES)) return __syscall_raw(SYS_unshare, a);
	r = unshare_begin(&u);
	if (r) return r;
	r = __syscall_raw(SYS_unshare, a);
	unshare_end(&u, !r);
	return r;
}

static void close_range_mark(volatile unsigned short *gens, unsigned first, unsigned last)
{
	unsigned kfd;
	for (kfd = first; kfd <= last; kfd++) {
		unsigned short cur = __atomic_load_n(&gens[kfd], __ATOMIC_RELAXED);
		while (!__atomic_compare_exchange_n(&gens[kfd], &cur, ((cur + 1) & GEN_MASK) | GEN_CLOSING,
		                                    0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
	}
}

/* Closes the kernel descriptors from first to last, or sets their close-on-exec flag, and
 * invalidates the program-visible descriptors of the closed ones. Like in do_close, they
 * are invalidated before the kernel closes them, and marked as being closed until it has:
 * a stale descriptor never reaches a file that reuses the kernel descriptor, and one that
 * another thread opens after the kernel has closed the old file stays valid. Only the
 * descriptors that were ever made visible to the program can have program-visible
 * descriptors; the ones made visible during the call are invalidated after it, as the kernel
 * may have closed them. The child of vfork must not change the generations. */
static long close_kernel_range(unsigned first, unsigned last, unsigned flags)
{
	volatile unsigned short *gens;
	unsigned kfd, max, top;
	long r;
	if ((flags & FDMAP_CLOSE_RANGE_CLOEXEC) || in_vfork_child())
		return __syscall_raw(SYS_close_range, first, last, flags);
	/* The call cannot fail after the descriptors are invalidated: the flags and the range
	 * are valid, and this checks that the kernel has close_range. */
	r = __syscall_raw(SYS_close_range, -1U, -1U, 0);
	if (r) return r;
	gens = table();
	max = __atomic_load_n(&max_visible_kfd, __ATOMIC_RELAXED);
	top = last < max ? last : max;
	if (first <= top) close_range_mark(gens, first, top);
	r = __syscall_raw(SYS_close_range, first, last, flags);
	if (first <= top)
		for (kfd = first; kfd <= top; kfd++)
			__atomic_fetch_and(&gens[kfd], (unsigned short)~GEN_CLOSING, __ATOMIC_RELAXED);
	max = __atomic_load_n(&max_visible_kfd, __ATOMIC_RELAXED);
	if (last > max) last = max;
	if (top < first) top = first - 1;
	for (kfd = top + 1; kfd <= last; kfd++) {
		unsigned short cur = __atomic_load_n(&gens[kfd], __ATOMIC_RELAXED);
		while (!__atomic_compare_exchange_n(&gens[kfd], &cur, ((cur + 1) & GEN_MASK) | (cur & GEN_CLOSING),
		                                    0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
	}
	return r;
}

/* close_range: closes the descriptors of the program with the numbers from first to last.
 * The program-visible descriptors >= 3 are in no order of the kernel ones, so such a range
 * is not a range of kernel descriptors, unless it has all descriptors. */
static long do_close_range(long a, long b, long c)
{
	unsigned first = a, last = b, flags = c, u, kfd, run = 0;
	int in_run = 0;
	long r;
	if (first > last) return -EINVAL;
	/* A flag that is not known here could change what is done to the descriptors. */
	if (flags & ~(FDMAP_CLOSE_RANGE_UNSHARE | FDMAP_CLOSE_RANGE_CLOEXEC)) return -EINVAL;

	/* With CLOSE_RANGE_UNSHARE, the kernel makes a copy of the table of descriptors for the
	 * calling thread first, and closes the descriptors in the copy: see unshare_begin. The
	 * copy is made here by a call that closes nothing, and the rest is done without the
	 * flag. It is not done with unshare, which sandboxes may forbid. */
	if (flags & FDMAP_CLOSE_RANGE_UNSHARE) {
		struct unshared un;
		r = unshare_begin(&un);
		if (r) return r;
		r = __syscall_raw(SYS_close_range, -1U, -1U, flags);
		unshare_end(&un, !r);
		if (r) return r;
		flags &= ~FDMAP_CLOSE_RANGE_UNSHARE;
	}

	/* The standard descriptors are not translated. */
	if (first < 3) {
		r = __syscall_raw(SYS_close_range, first, last < 2 ? last : 2, flags);
		if (r || last < 3) return r;
		first = 3;
	}

	/* All descriptors, also the kernel ones that have no program-visible descriptor. */
	if (first == 3 && last >= MASK31) return close_kernel_range(3, -1U, flags);

	/* A short range, usually of one descriptor: every number in it is tried. A number that
	 * is not an open descriptor is skipped, like in the kernel. */
	if (last - first < NUM_KERNEL_FDS) {
		if (last > MASK31) last = MASK31;
		for (u = first; u <= last; u++) {
			if (flags & FDMAP_CLOSE_RANGE_CLOEXEC) {
				int k = __fdmap_kernel(u);
				r = k < 0 ? 0 : __syscall_raw(SYS_close_range, k, k, flags);
			} else {
				r = do_close(u, 0);
				if (r == -EBADF) r = 0;
			}
			if (r) return r;
		}
		return 0;
	}

	/* A long range: the kernel descriptors whose program-visible descriptors are in it are
	 * found, and closed in runs. */
	for (kfd = 3; kfd < NUM_KERNEL_FDS; kfd++) {
		u = encode(kfd, generation(kfd));
		if (first <= u && u <= last) {
			if (!in_run) run = kfd;
			in_run = 1;
		} else if (in_run) {
			r = close_kernel_range(run, kfd - 1, flags);
			if (r) return r;
			in_run = 0;
		}
	}
	/* A range up to the largest number also has the kernel descriptors that have no
	 * program-visible descriptor, like the range of all descriptors. */
	if (last >= MASK31) {
		if (!in_run) run = NUM_KERNEL_FDS;
		return close_kernel_range(run, -1U, flags);
	}
	return in_run ? close_kernel_range(run, NUM_KERNEL_FDS - 1, flags) : 0;
}

hidden long __fdmap_syscall(long n, long a, long b, long c, long d, long e, long f, int cp)
{
	switch (__fdmap_kind(n)) {
	case FDMAP_FD0:
		ARG(a);
		break;
	case FDMAP_FD0_RET:
		ARG(a);
		return __fdmap_new_fd(raw(n, a, b, c, d, e, f, cp));
	case FDMAP_RET:
		return __fdmap_new_fd(raw(n, a, b, c, d, e, f, cp));
	case FDMAP_FD0_FD1:
		ARG(a);
		ARG(b);
		break;
	case FDMAP_FD0_FD2:
		ARG(a);
		ARG(c);
		break;
	case FDMAP_AT0:
		AT_ARG(a, b);
		break;
	case FDMAP_AT0_RET:
		AT_ARG(a, b);
		return __fdmap_new_fd(raw(n, a, b, c, d, e, f, cp));
	case FDMAP_AT0_AT2:
		AT_ARG(a, b);
		AT_ARG(c, d);
		break;
	case FDMAP_AT1:
		AT_ARG(b, c);
		break;
	case FDMAP_OPENAT2:
		/* The kernel ignores the directory descriptor of an absolute path, unless the path
		 * is resolved in the root given by it. The structure is read only for such a path
		 * with a descriptor that is not open. */
		if ((int)a >= 3 && __fdmap_kernel(a) < 0) {
			const unsigned long long *how = (const void *)c;
			if (!how || (unsigned long)d < 3 * sizeof *how || (how[2] & FDMAP_RESOLVE_IN_ROOT)) return -EBADF;
			AT_ARG(a, b);
		}
		ARG(a);
		return __fdmap_new_fd(raw(n, a, b, c, d, e, f, cp));
	case FDMAP_CLOSE:
		return do_close(a, cp);
	case FDMAP_DUP2:
		return do_dup2(n, a, b, c);
	case FDMAP_FCNTL:
		return do_fcntl(a, b, c, cp);
	case FDMAP_PIPE:
		return new_fd_pair(raw(n, a, b, c, d, e, f, cp), (int *)a);
	case FDMAP_SOCKETPAIR:
		return new_fd_pair(raw(n, a, b, c, d, e, f, cp), (int *)d);
	case FDMAP_MMAP:
		if (!(d & MAP_ANONYMOUS)) ARG(e);
		break;
	case FDMAP_POLL:
		return do_poll(n, a, b, c, d, e, cp);
	case FDMAP_SELECT:
		return do_select(n, a, b, c, d, e, f, cp);
	case FDMAP_SENDMSG:
	case FDMAP_SENDMMSG:
		return do_sendmsg(n, a, b, c, d, cp);
	case FDMAP_RECVMSG: {
		long r;
		ARG(a);
		r = raw(n, a, b, c, d, e, f, cp);
		if (r >= 0) cmsg_for_each((struct msghdr *)b, cmsg_received, 0);
		return r;
	}
	case FDMAP_RECVMMSG: {
		long r, i;
		ARG(a);
		r = raw(n, a, b, c, d, e, f, cp);
		for (i = 0; i < r; i++) cmsg_for_each(&((struct mmsghdr *)b)[i].msg_hdr, cmsg_received, 0);
		return r;
	}
	case FDMAP_IOCTL:
		return do_ioctl(a, b, c);
	case FDMAP_PERF_EVENT_OPEN:
		ARG(d);
		if (e & FDMAP_PERF_FLAG_PID_CGROUP) ARG(b);
		return __fdmap_new_fd(raw(n, a, b, c, d, e, f, cp));
#ifdef SYS_io_uring_enter
	case FDMAP_IO_URING_ENTER:
		if (!(d & FDMAP_IORING_ENTER_REGISTERED_RING)) ARG(a);
		break;
	case FDMAP_IO_URING_REGISTER:
		return do_io_uring_register(a, b, c, d);
#endif
	case FDMAP_WAITID:
		if (a == FDMAP_P_PIDFD) ARG(b);
		break;
#ifdef SYS_close_range
	case FDMAP_CLOSE_RANGE:
		return do_close_range(a, b, c);
#endif
	case FDMAP_LANDLOCK_CREATE: {
		/* With flags, returns the ABI version or errata instead of a descriptor. */
		long r = raw(n, a, b, c, d, e, f, cp);
		return c ? r : __fdmap_new_fd(r);
	}
#ifdef SYS_landlock_add_rule
	case FDMAP_LANDLOCK_ADD_RULE:
		ARG(a);
		if (b == FDMAP_LANDLOCK_RULE_PATH_BENEATH) {
			struct { unsigned long long allowed_access; int parent_fd; } __attribute__((packed)) attr;
			long parent;
			memcpy(&attr, (void *)c, sizeof attr);
			parent = attr.parent_fd;
			ARG(parent);
			attr.parent_fd = parent;
			return __syscall_raw(n, a, b, &attr, d);
		}
		break;
#endif
	case FDMAP_FSCONFIG:
		ARG(a);
		if (b == FDMAP_FSCONFIG_SET_FD) ARG(e);
		else if (b == FDMAP_FSCONFIG_SET_PATH || b == FDMAP_FSCONFIG_SET_PATH_EMPTY) AT_ARG(e, d);
		break;
	case FDMAP_SECCOMP: {
		long r = raw(n, a, b, c, d, e, f, cp);
		if (a == FDMAP_SECCOMP_SET_MODE_FILTER && (b & FDMAP_SECCOMP_FILTER_FLAG_NEW_LISTENER))
			return __fdmap_new_fd(r);
		return r;
	}
	case FDMAP_FANOTIFY_MARK:
		ARG(a);
		AT_ARG(d, e);
		break;
	case FDMAP_PIDFD_GETFD:
		/* The second argument is a descriptor of the other process. */
		ARG(a);
		return __fdmap_new_fd(raw(n, a, b, c, d, e, f, cp));
	case FDMAP_UNSHARE:
		return do_unshare(a);
	}
	return raw(n, a, b, c, d, e, f, cp);
}

int __musl_fd_to_kernel(int fd)
{
	return __fdmap_kernel(fd);
}

int __musl_fd_from_kernel(int kfd)
{
	if (kfd < 3) return kfd;
	if (kfd >= NUM_KERNEL_FDS) {
		errno = EBADF;
		return -1;
	}
	visible(kfd);
	return encode(kfd, generation(kfd));
}

int __musl_new_fd_from_kernel(int kfd)
{
	long r;
	if (kfd < 0) {
		errno = EBADF;
		return -1;
	}
	/* Closes the descriptor if it is too large to have a program-visible one. */
	r = __fdmap_new_fd(kfd);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}

int __musl_close_kernel_fd(int kfd)
{
	if (kfd < 0) {
		errno = EBADF;
		return -1;
	}
	/* Too large to have a program-visible descriptor: there is nothing to invalidate. */
	if (kfd >= NUM_KERNEL_FDS) return __syscall_ret(__syscall_raw(SYS_close, kfd));
	return __syscall_ret(do_close(kfd < 3 ? kfd : encode(kfd, generation(kfd)), 0));
}

hidden long __fdmap_vfork_ret(unsigned long r)
{
	__pthread_self()->fdmap_vfork_child = !r;
	return __syscall_ret(r);
}

#else

hidden long __syscall_cp_c(syscall_arg_t, syscall_arg_t, syscall_arg_t, syscall_arg_t,
                           syscall_arg_t, syscall_arg_t, syscall_arg_t);

hidden int __fdmap_kernel(int fd)
{
	return fd;
}

hidden long __fdmap_new_fd(long r)
{
	return r;
}

hidden long __fdmap_syscall(long n, long a, long b, long c, long d, long e, long f, int cp)
{
	if (cp) return __syscall_cp_c(n, a, b, c, d, e, f);
	return __syscall_raw(n, a, b, c, d, e, f);
}

int __musl_fd_to_kernel(int fd)
{
	return fd;
}

int __musl_fd_from_kernel(int kfd)
{
	return kfd;
}

int __musl_new_fd_from_kernel(int kfd)
{
	if (kfd < 0) {
		errno = EBADF;
		return -1;
	}
	return kfd;
}

int __musl_close_kernel_fd(int kfd)
{
	return __syscall_ret(__syscall_raw(SYS_close, kfd));
}

/* fd_set is the usual bitmap of descriptors, which the kernel reads as is. */
#define SELECT_WORD_BITS (8 * sizeof(long))

void __musl_fd_set_add(fd_set *set, int fd)
{
	if ((unsigned)fd < FD_SETSIZE) set->fds_bits[fd / SELECT_WORD_BITS] |= 1UL << (fd % SELECT_WORD_BITS);
}

void __musl_fd_set_remove(fd_set *set, int fd)
{
	if ((unsigned)fd < FD_SETSIZE) set->fds_bits[fd / SELECT_WORD_BITS] &= ~(1UL << (fd % SELECT_WORD_BITS));
}

int __musl_fd_set_contains(const fd_set *set, int fd)
{
	return (unsigned)fd < FD_SETSIZE && (set->fds_bits[fd / SELECT_WORD_BITS] & (1UL << (fd % SELECT_WORD_BITS)));
}

hidden long __fdmap_vfork_ret(unsigned long r)
{
	return __syscall_ret(r);
}

#endif
