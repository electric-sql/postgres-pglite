/*-------------------------------------------------------------------------
 *
 * pglitec_multi_signal.c
 *	  Multi-process PGlite: signals, timers and sleeping
 *
 * Sending a signal marks it pending in the process table and wakes the
 * target up (pgl_kill). Nothing can interrupt running WebAssembly code, so
 * the target runs the handler itself, at the next place where it looks:
 *
 *   - where it waits: poll(), sleeping, waiting for a semaphore, waitpid()
 *   - when it reads or writes a file
 *   - when Postgres checks for interrupts (CHECK_FOR_INTERRUPTS): sending a
 *     signal also sets the InterruptPending variable of the target, and
 *     ProcessInterrupts() is wrapped to come here first. That is what makes
 *     a cancel request or a statement timeout reach a backend that is busy
 *     computing.
 *
 * Handlers and the signal mask are private to a process and live in plain
 * static variables.
 *
 *-------------------------------------------------------------------------
 */
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <emscripten/emscripten.h>

#include "pglitec_multi.h"

#define NSIGNALS	32
#define SIGBIT(s)	(1u << (s))
/* these cannot be blocked */
#define UNBLOCKABLE	(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP))

typedef struct
{
	void		(*handler) (int);
	uint32_t	mask;			/* blocked while the handler runs */
	int			flags;
} PglSigAction;

static PglSigAction actions[NSIGNALS];
static uint32_t blocked = 0;

/* when the running timer expires (pgl_now()), if pgl_me->alarm_armed */
static double alarm_deadline = 0;

extern void pgl_proc_exit(int wait_status);
extern uid_t pgl_getuid(void);

static uint32_t
mask_from_sigset(const sigset_t *set)
{
	uint32_t	mask = 0;

	for (int s = 1; s < NSIGNALS; s++)
		if (sigismember(set, s) == 1)
			mask |= SIGBIT(s);
	return mask;
}

static void
mask_to_sigset(uint32_t mask, sigset_t *set)
{
	sigemptyset(set);
	for (int s = 1; s < NSIGNALS; s++)
		if (mask & SIGBIT(s))
			sigaddset(set, s);
}

void
pgl_signals_init(int all_blocked)
{
	memset(actions, 0, sizeof(actions));
	blocked = all_blocked ? ~UNBLOCKABLE : 0;
}

/* Mark a signal pending for a process and make it look */
void
pgl_post_signal(PglProc *p, int slot, int sig)
{
	uint32_t	flag;
	uint32_t	sem;

	__atomic_store_n(&p->sender[sig], pgl_me ? pgl_me->pid : 0, __ATOMIC_SEQ_CST);
	__atomic_fetch_or(&p->pending, SIGBIT(sig), __ATOMIC_SEQ_CST);
	flag = __atomic_load_n(&p->intr_flag, __ATOMIC_SEQ_CST);
	if (flag)
		__atomic_store_n((int32_t *) (uintptr_t) flag, 1, __ATOMIC_SEQ_CST);
	pgl_wake_slot(slot);
	/* a process waiting for a semaphore sleeps on the semaphore */
	sem = __atomic_load_n(&p->sem_wait, __ATOMIC_SEQ_CST);
	if (sem)
		__builtin_wasm_memory_atomic_notify((int32_t *) (uintptr_t) sem, 64);
}

int
pgl_kill(pid_t pid, int sig)
{
	PglKernel  *k = PGL_K;
	int			found = 0;

	if (sig < 0 || sig >= NSIGNALS)
	{
		errno = EINVAL;
		return -1;
	}
	for (int i = 0; i < PGL_MAX_PROCS; i++)
	{
		PglProc    *p = &k->procs[i];
		int32_t		state = __atomic_load_n(&p->state, __ATOMIC_SEQ_CST);

		if (state != PGL_PROC_STARTING && state != PGL_PROC_RUNNING &&
			state != PGL_PROC_ZOMBIE)
			continue;
		if (pid > 0 ? p->pid != pid :
			pid == 0 ? p->pgid != pgl_me->pgid :
			pid == -1 ? p->pid == pgl_me->pid : p->pgid != -pid)
			continue;
		found = 1;
		if (sig == 0 || state == PGL_PROC_ZOMBIE)
			continue;
		if (sig == SIGKILL)
			pgl_host_kill(i);	/* not something the process handles */
		else if (sig != SIGSTOP && sig != SIGCONT)
			pgl_post_signal(p, i, sig);
	}
	if (!found)
	{
		errno = ESRCH;
		return -1;
	}
	/* a signal to ourselves is handled before kill() returns */
	if (sig != 0)
		pgl_deliver_signals();
	return 0;
}

int
pgl_sigaction(int sig, const struct sigaction *act, struct sigaction *oldact)
{
	if (sig <= 0 || sig >= NSIGNALS || sig == SIGKILL || sig == SIGSTOP)
	{
		errno = EINVAL;
		return -1;
	}
	if (oldact)
	{
		memset(oldact, 0, sizeof(*oldact));
		oldact->sa_handler = actions[sig].handler;
		mask_to_sigset(actions[sig].mask, &oldact->sa_mask);
		oldact->sa_flags = actions[sig].flags;
	}
	if (act)
	{
		actions[sig].handler = act->sa_handler;
		actions[sig].mask = mask_from_sigset(&act->sa_mask);
		actions[sig].flags = act->sa_flags;
	}
	return 0;
}

/* the signal mask of the process */
int
pgl_sigprocmask(int how, const sigset_t *set, sigset_t *oldset)
{
	uint32_t	old = blocked;

	if (set)
	{
		uint32_t	mask = mask_from_sigset(set) & ~UNBLOCKABLE;

		switch (how)
		{
			case SIG_BLOCK:
				blocked |= mask;
				break;
			case SIG_UNBLOCK:
				blocked &= ~mask;
				break;
			case SIG_SETMASK:
				blocked = mask;
				break;
			default:
				errno = EINVAL;
				return -1;
		}
	}
	if (oldset)
		mask_to_sigset(old, oldset);
	/* what was waiting for this */
	if (set && pgl_me)
		pgl_deliver_signals();
	return 0;
}

/* The timer of setitimer() expired? Then SIGALRM is pending. */
static void
check_alarm(void)
{
	int32_t		armed = 1;

	if (!__atomic_load_n(&pgl_me->alarm_armed, __ATOMIC_SEQ_CST) ||
		pgl_now() < alarm_deadline)
		return;
	/* the frontend's timer does the same: only one of us posts the signal */
	if (__atomic_compare_exchange_n(&pgl_me->alarm_armed, &armed, 0, 0,
									__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
		__atomic_fetch_or(&pgl_me->pending, SIGBIT(SIGALRM), __ATOMIC_SEQ_CST);
}

/*
 * Run the handlers of the pending signals that are not blocked.
 * Returns the number of handlers run. Must not be called with the kernel
 * lock held.
 */
int
pgl_deliver_signals(void)
{
	int			ran = 0;

	if (!pgl_me)
		return 0;
	check_alarm();
	for (;;)
	{
		uint32_t	ready = __atomic_load_n(&pgl_me->pending, __ATOMIC_SEQ_CST) & ~blocked;
		int			sig;
		void		(*handler) (int);

		if (!ready)
			break;
		sig = __builtin_ctz(ready);
		if (!(__atomic_fetch_and(&pgl_me->pending, ~SIGBIT(sig), __ATOMIC_SEQ_CST) & SIGBIT(sig)))
			continue;

		handler = actions[sig].handler;
		if (handler == SIG_IGN)
			continue;
		if (handler == SIG_DFL)
		{
			if (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT)
				continue;
			/* the default action of the others ends the process */
			pgl_proc_exit(sig);
			_Exit(128 + sig);
		}
		else
		{
			uint32_t	saved = blocked;

			blocked |= actions[sig].mask;
			if (!(actions[sig].flags & SA_NODEFER))
				blocked |= SIGBIT(sig);
			blocked &= ~UNBLOCKABLE;
			if (actions[sig].flags & SA_RESETHAND)
				actions[sig].handler = SIG_DFL;
			if (actions[sig].flags & SA_SIGINFO)
			{
				siginfo_t	info;

				memset(&info, 0, sizeof(info));
				info.si_signo = sig;
				info.si_pid = __atomic_load_n(&pgl_me->sender[sig], __ATOMIC_SEQ_CST);
				info.si_uid = pgl_getuid();
				/* not the same type of function: wasm checks that */
				((void (*) (int, siginfo_t *, void *)) (void *) handler) (sig, &info, NULL);
			}
			else
				handler(sig);
			blocked = saved;
			ran++;
		}
	}
	return ran;
}

/* ---------- interrupts while computing ---------- */

/*
 * Linked with -Wl,--wrap=ProcessInterrupts, see the top of this file.
 * The frontend also gives this function to the extensions under the name
 * ProcessInterrupts (worker.ts).
 */
extern volatile sig_atomic_t InterruptPending;
extern void __real_ProcessInterrupts(void);

void		EMSCRIPTEN_KEEPALIVE
__wrap_ProcessInterrupts(void)
{
	pgl_deliver_signals();
	__real_ProcessInterrupts();
}

/* Tell the kernel where InterruptPending is. Called before main(). */
void		EMSCRIPTEN_KEEPALIVE
pgl_register_interrupt_flag(void)
{
	__atomic_store_n(&pgl_me->intr_flag, (uint32_t) (uintptr_t) &InterruptPending,
					 __ATOMIC_SEQ_CST);
}

/* ---------- timers ---------- */

/*
 * Takes the place of libc's setitimer(): libpglitec.a comes before libc
 * when linking.
 *
 * Postgres uses one real-time timer for all its timeouts and expects
 * SIGALRM when it expires. A process notices the expiry itself where it
 * waits (check_alarm); for a process that computes, the frontend runs a
 * timer too and posts the signal (pgl_host_alarm).
 */
int
setitimer(int which, const struct itimerval *restrict new_value,
		  struct itimerval *restrict old_value)
{
	double		ms;
	int32_t		gen;

	if (old_value)
	{
		double		left = 0;

		memset(old_value, 0, sizeof(*old_value));
		if (pgl_me && __atomic_load_n(&pgl_me->alarm_armed, __ATOMIC_SEQ_CST))
			left = alarm_deadline - pgl_now();
		if (left > 0)
		{
			old_value->it_value.tv_sec = (time_t) (left / 1000.0);
			old_value->it_value.tv_usec = (suseconds_t) ((left - old_value->it_value.tv_sec * 1000.0) * 1000.0);
		}
	}
	if (!pgl_me || which != ITIMER_REAL || !new_value)
		return 0;

	ms = new_value->it_value.tv_sec * 1000.0 + new_value->it_value.tv_usec / 1000.0;
	__atomic_store_n(&pgl_me->alarm_armed, 0, __ATOMIC_SEQ_CST);
	gen = __atomic_add_fetch(&pgl_me->alarm_gen, 1, __ATOMIC_SEQ_CST);
	if (ms > 0)
	{
		alarm_deadline = pgl_now() + ms;
		__atomic_store_n(&pgl_me->alarm_armed, 1, __ATOMIC_SEQ_CST);
	}
	pgl_host_alarm(pgl_my_slot, gen, ms > 0 ? ms : 0);
	return 0;
}

/* how long a process may sleep before its timer expires; < 0: no timer */
double
pgl_alarm_timeout(void)
{
	double		left;

	if (!__atomic_load_n(&pgl_me->alarm_armed, __ATOMIC_SEQ_CST))
		return -1;
	left = alarm_deadline - pgl_now();
	return left > 0 ? left : 0;
}

/* ---------- sleeping ---------- */

/*
 * These take the place of libc's nanosleep() and usleep(), where sleeping
 * is a busy loop without threads. Sleep for real, and wake up for signals
 * as Postgres expects (pg_usleep).
 */
int
nanosleep(const struct timespec *req, struct timespec *rem)
{
	double		deadline = pgl_now() + req->tv_sec * 1000.0 + req->tv_nsec / 1000000.0;

	for (;;)
	{
		int32_t		seen;
		double		left;
		double		alarm;

		if (!pgl_me)
		{
			/* not a process of the kernel yet: nobody will wake us up */
			while (pgl_now() < deadline)
				;
			return 0;
		}
		seen = __atomic_load_n(&pgl_me->wake, __ATOMIC_SEQ_CST);
		if (pgl_deliver_signals() > 0)
		{
			if (rem)
			{
				left = deadline - pgl_now();
				if (left < 0)
					left = 0;
				rem->tv_sec = (time_t) (left / 1000.0);
				rem->tv_nsec = (long) ((left - rem->tv_sec * 1000.0) * 1000000.0);
			}
			errno = EINTR;
			return -1;
		}
		left = deadline - pgl_now();
		if (left <= 0)
			return 0;
		alarm = pgl_alarm_timeout();
		if (alarm >= 0 && alarm < left)
			left = alarm;
		pgl_sleep(seen, left);
	}
}

int
usleep(useconds_t usec)
{
	struct timespec ts = {.tv_sec = usec / 1000000,.tv_nsec = (usec % 1000000) * 1000};

	return nanosleep(&ts, NULL);
}
