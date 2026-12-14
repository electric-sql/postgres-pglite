/*-------------------------------------------------------------------------
 *
 * pglitec_multi_sem.c
 *	  Multi-process PGlite: POSIX semaphores between processes
 *
 * Linked with -Wl,--wrap=sem_init (and sem_destroy, sem_wait, sem_trywait,
 * sem_post): the calls Postgres makes to these land here. (They cannot
 * simply take the place of libc's: libc has them in one object file with
 * other functions that are needed, which makes duplicate symbols. Nor can
 * -Dsem_init=... be used: configure has to find the real sem_init to
 * select POSIX semaphores.)
 *
 * Postgres keeps its semaphores (sem_t) in the main shared memory segment,
 * which every process sees at the same address. Each process runs in a
 * thread (worker) of its own, so waiting is a real wait on the semaphore's
 * memory word and posting wakes a waiter up: a futex. The semaphores of the
 * single-threaded libc we link with cannot wait for another thread.
 *
 * A waiting process still has to notice signals: a backend waiting for a
 * lock held by a process that crashed must be able to obey the postmaster's
 * SIGQUIT. The sender of a signal wakes the semaphore up (sem_wait in the
 * process table, see pgl_post_signal).
 *
 *-------------------------------------------------------------------------
 */
#include <errno.h>
#include <limits.h>
#include <semaphore.h>
#include <stdint.h>

#include "pglitec_multi.h"

/* We use the storage of libc's sem_t */
typedef struct
{
	int32_t		count;
	int32_t		waiters;
} pgl_sem_t;

_Static_assert(sizeof(pgl_sem_t) <= sizeof(sem_t), "pgl_sem_t must fit in sem_t");

/* decrement the count if it is positive */
static inline int
pgl_sem_try(pgl_sem_t *s)
{
	int32_t		c = __atomic_load_n(&s->count, __ATOMIC_SEQ_CST);

	while (c > 0)
	{
		/* on failure, c is reloaded with the current value */
		if (__atomic_compare_exchange_n(&s->count, &c, c - 1, 0,
										__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			return 1;
	}
	return 0;
}

int
__wrap_sem_init(sem_t *sem, int pshared, unsigned value)
{
	pgl_sem_t  *s = (pgl_sem_t *) sem;

	(void) pshared;
	if (value > INT_MAX)
	{
		errno = EINVAL;
		return -1;
	}
	__atomic_store_n(&s->waiters, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&s->count, (int32_t) value, __ATOMIC_SEQ_CST);
	return 0;
}

int
__wrap_sem_destroy(sem_t *sem)
{
	(void) sem;
	return 0;
}

int
__wrap_sem_trywait(sem_t *sem)
{
	if (pgl_sem_try((pgl_sem_t *) sem))
		return 0;
	errno = EAGAIN;
	return -1;
}

int
__wrap_sem_wait(sem_t *sem)
{
	pgl_sem_t  *s = (pgl_sem_t *) sem;

	for (;;)
	{
		if (pgl_sem_try(s))
			return 0;

		/* Postgres retries when interrupted, after its handlers ran */
		if (pgl_me && pgl_deliver_signals() > 0)
		{
			errno = EINTR;
			return -1;
		}

		__atomic_fetch_add(&s->waiters, 1, __ATOMIC_SEQ_CST);
		if (pgl_me)
			__atomic_store_n(&pgl_me->sem_wait, (uint32_t) (uintptr_t) &s->count, __ATOMIC_SEQ_CST);

		/*
		 * Sleeps only if the count is still 0 at the time of the check,
		 * which is atomic with respect to a notify. The timeout bounds the
		 * damage of a wake-up missed between the checks above and here.
		 */
		__builtin_wasm_memory_atomic_wait32(&s->count, 0, 100000000LL);

		if (pgl_me)
			__atomic_store_n(&pgl_me->sem_wait, 0, __ATOMIC_SEQ_CST);
		__atomic_fetch_sub(&s->waiters, 1, __ATOMIC_SEQ_CST);
	}
}

int
__wrap_sem_post(sem_t *sem)
{
	pgl_sem_t  *s = (pgl_sem_t *) sem;

	__atomic_fetch_add(&s->count, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&s->waiters, __ATOMIC_SEQ_CST) > 0)
		__builtin_wasm_memory_atomic_notify(&s->count, 1);
	return 0;
}
