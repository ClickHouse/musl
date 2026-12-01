#include "pthread_impl.h"
#include "clock_offset.h"

#define IS32BIT(x) !((x)+0x80000000ULL>>32)
#define CLAMP(x) (int)(IS32BIT(x) ? (x) : 0x7fffffffU+((0ULL+(x))>>63))

static int __futex4(volatile void *addr, int op, int val, const struct timespec *to)
{
#ifdef SYS_futex_time64
	time_t s = to ? to->tv_sec : 0;
	long ns = to ? to->tv_nsec : 0;
	int r = -ENOSYS;
	if (SYS_futex == SYS_futex_time64 || !IS32BIT(s))
		r = __syscall(SYS_futex_time64, addr, op, val,
			to ? ((long long[]){s, ns}) : 0);
	if (SYS_futex == SYS_futex_time64 || r!=-ENOSYS) return r;
	to = to ? (void *)(long[]){CLAMP(s), ns} : 0;
#endif
	return __syscall(SYS_futex, addr, op, val, to);
}

static int pthread_mutex_timedlock_pi(pthread_mutex_t *restrict m, const struct timespec *restrict at)
{
	int type = m->_m_type;
	int priv = (type & 128) ^ 128;
	pthread_t self = __pthread_self();
	int e;

	/* FUTEX_LOCK_PI takes the deadline on the kernel's clock. The wait
	 * below takes the caller's deadline: __timedwait reads the clock with
	 * the offset. */
	struct timespec unshifted;
	const struct timespec *kernel_at = at;
	if (at && __clock_realtime_offset) {
		unshifted = __clock_unshift_deadline(*at, __clock_realtime_offset);
		kernel_at = &unshifted;
	}

	if (!priv) self->robust_list.pending = &m->_m_next;

	do e = -__futex4(&m->_m_lock, FUTEX_LOCK_PI|priv, 0, kernel_at);
	while (e==EINTR);
	if (e) self->robust_list.pending = 0;

	switch (e) {
	case 0:
		/* Catch spurious success for non-robust mutexes. */
		if (!(type&4) && ((m->_m_lock & 0x40000000) || m->_m_waiters)) {
			a_store(&m->_m_waiters, -1);
			__syscall(SYS_futex, &m->_m_lock, FUTEX_UNLOCK_PI|priv);
			self->robust_list.pending = 0;
			break;
		}
		/* Signal to trylock that we already have the lock. */
		m->_m_count = -1;
		return __pthread_mutex_trylock(m);
	case ETIMEDOUT:
		return e;
	case EDEADLK:
		if ((type&3) == PTHREAD_MUTEX_ERRORCHECK) return e;
	}
	do e = __timedwait(&(int){0}, 0, CLOCK_REALTIME, at, 1);
	while (e != ETIMEDOUT);
	return e;
}

int __pthread_mutex_timedlock(pthread_mutex_t *restrict m, const struct timespec *restrict at)
{
	if ((m->_m_type&15) == PTHREAD_MUTEX_NORMAL
	    && !a_cas(&m->_m_lock, 0, EBUSY))
		return 0;

	int type = m->_m_type;
	int r, t, priv = (type & 128) ^ 128;

	r = __pthread_mutex_trylock(m);
	if (r != EBUSY) return r;

	if (type&8) return pthread_mutex_timedlock_pi(m, at);
	
	int spins = 100;
	while (spins-- && m->_m_lock && !m->_m_waiters) a_spin();

	/* A normal mutex is taken here in the contended state (with the high bit of the lock
	 * word set), as the threads that wait for it may sleep: its unlock wakes one of them
	 * only in that state and does not look at _m_waiters. Counting _m_waiters instead
	 * wakes a thread on every unlock while any thread is registered as a waiter, including
	 * the ones that were already woken and have not run yet, which under contention makes
	 * most of the wakes useless. */
	while ((r = (type&15) == PTHREAD_MUTEX_NORMAL
			? a_cas(&m->_m_lock, 0, EBUSY|0x80000000) & EBUSY
			: __pthread_mutex_trylock(m)) == EBUSY) {
		r = m->_m_lock;
		int own = r & 0x3fffffff;
		if (!own && (!r || (type&4)))
			continue;
		if ((type&3) == PTHREAD_MUTEX_ERRORCHECK
		    && own == __pthread_self()->tid)
			return EDEADLK;

		a_inc(&m->_m_waiters);
		t = r | 0x80000000;
		a_cas(&m->_m_lock, r, t);
		r = __timedwait(&m->_m_lock, t, CLOCK_REALTIME, at, priv);
		a_dec(&m->_m_waiters);
		if (r && r != EINTR) break;
	}
	return r;
}

/* Takes a normal mutex, and only in the contended state. The thread that calls this may have
 * consumed the wake of an unlock while other threads still sleep on the mutex: those are woken
 * only by an unlock in the contended state, so the uncontended fast path of pthread_mutex_lock
 * must not be used here, or the sleepers would never be woken. */
int __pthread_mutex_lock_contended(pthread_mutex_t *m)
{
	int r, t, priv = (m->_m_type & 128) ^ 128;

	while (a_cas(&m->_m_lock, 0, EBUSY|0x80000000)) {
		r = m->_m_lock;
		if (!r) continue;
		a_inc(&m->_m_waiters);
		t = r | 0x80000000;
		a_cas(&m->_m_lock, r, t);
		__timedwait(&m->_m_lock, t, CLOCK_REALTIME, 0, priv);
		a_dec(&m->_m_waiters);
	}
	return 0;
}

weak_alias(__pthread_mutex_timedlock, pthread_mutex_timedlock);
