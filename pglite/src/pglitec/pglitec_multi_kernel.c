/*-------------------------------------------------------------------------
 *
 * pglitec_multi_kernel.c
 *	  Multi-process PGlite: processes and shared memory
 *
 * See pglitec_multi.h for the big picture. This file has what a kernel does
 * for processes: starting them (the replacement of fork() + exec()), their
 * identity (getpid()...), their end (exit(), waitpid()) and System V shared
 * memory.
 *
 * Life of a process:
 *
 *   pgl_spawn()         in the parent: takes a slot of the process table
 *                       and room in the process area, then asks the
 *                       frontend to start a worker for it
 *   pgl_proc_start()    in the new worker, before main()
 *   pgl_exit()          in the process: gives kernel resources back,
 *                       records the exit status and tells the parent
 *                       (SIGCHLD). A process that crashes cannot do this:
 *                       the frontend sees its worker die and records the
 *                       status for it (kernel.ts).
 *   pgl_waitpid()       in the parent: collects the status
 *
 * The slot and the memory of a process are free again once the status was
 * collected AND the frontend confirmed that the worker thread is gone: until
 * then the dying thread may still touch its stack.
 *
 *-------------------------------------------------------------------------
 */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <emscripten/emscripten.h>

#include "pglitec_multi.h"

#define FIRST_PID			100
#define SHM_ALIGN			0x10000u
/* static data and stack of a fresh instance fit in this (checked) */
#define INITIAL_DIRTY		(24u * 1024 * 1024)

_Static_assert(offsetof(PglProc, done) == 11 * 4, "PglProc: JS part moved");
_Static_assert(offsetof(PglConn, connect_status) == 15 * 4, "PglConn: JS part moved");
_Static_assert(offsetof(PglKernel, reserved) == 22 * 4, "PglKernel: JS part moved");

PglProc    *pgl_me = NULL;
int			pgl_my_slot = -1;

static pid_t my_pid = 0;

/* ---------- small things everybody needs ---------- */

double
pgl_now(void)
{
	return emscripten_get_now();
}

/*
 * The kernel lock protects the tables of the kernel. It is held for a few
 * instructions at a time, never while sleeping or running a signal handler.
 */
void
pgl_klock(void)
{
	int32_t		expected = 0;

	while (!__atomic_compare_exchange_n(&PGL_K->lock, &expected, my_pid ? my_pid : -1,
										0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
	{
		/* the timeout bounds the damage of a missed wake-up */
		__builtin_wasm_memory_atomic_wait32(&PGL_K->lock, expected, 1000000LL);
		expected = 0;
	}
}

void
pgl_kunlock(void)
{
	__atomic_store_n(&PGL_K->lock, 0, __ATOMIC_SEQ_CST);
	__builtin_wasm_memory_atomic_notify(&PGL_K->lock, 1);
}

void
pgl_wake_slot(int slot)
{
	PglProc    *p = &PGL_K->procs[slot];

	__atomic_fetch_add(&p->wake, 1, __ATOMIC_SEQ_CST);
	__builtin_wasm_memory_atomic_notify(&p->wake, 1);
}

void
pgl_wake_mask(uint32_t *waiters)
{
	for (int w = 0; w < 2; w++)
	{
		uint32_t	mask = __atomic_load_n(&waiters[w], __ATOMIC_SEQ_CST);

		while (mask)
		{
			int			bit = __builtin_ctz(mask);

			mask &= mask - 1;
			pgl_wake_slot(w * 32 + bit);
		}
	}
}

void
pgl_sleep(int32_t seen, double timeout_ms)
{
	int64_t		ns;

	if (timeout_ms < 0 || timeout_ms > 60000.0)
		timeout_ms = 60000.0;	/* look around once in a while anyway */
	ns = (int64_t) (timeout_ms * 1000000.0);
	if (ns <= 0)
		return;
	__builtin_wasm_memory_atomic_wait32(&pgl_me->wake, seen, ns);
}

/* ---------- boot ---------- */

static uint32_t
align_up(uint32_t v, uint32_t a)
{
	return (v + a - 1) & ~(a - 1);
}

/*
 * Set the kernel up. Called once, in the postmaster's worker, before
 * anything else; the frontend wrote the configuration words. The postmaster
 * gets slot 0 and the first units of the process area: the frontend placed
 * its instance there.
 */
void		EMSCRIPTEN_KEEPALIVE
pgl_kernel_boot(void)
{
	PglKernel  *k = PGL_K;
	PglProc    *p = &k->procs[0];
	uint32_t	rings_end;

	if (k->magic == PGL_KERNEL_MAGIC)
		return;

	k->abi = PGL_KERNEL_ABI;
	k->next_pid = FIRST_PID;
	k->procs_off = (uint32_t) (uintptr_t) k->procs;
	k->proc_size = sizeof(PglProc);
	k->units_off = (uint32_t) (uintptr_t) k->unit_owner;
	k->conns_off = (uint32_t) (uintptr_t) k->conns;
	k->conn_size = sizeof(PglConn);
	k->rings_base = align_up(PGL_KERNEL_BASE + sizeof(PglKernel), 0x10000u);
	k->ring_size = PGL_RING_SIZE;
	k->max_procs = PGL_MAX_PROCS;
	k->max_conns = PGL_MAX_CONNS;
	k->shared_dirty_end = k->shared_base;

	rings_end = k->rings_base + PGL_MAX_CONNS * 2 * PGL_RING_SIZE;
	if (rings_end > k->shared_base || k->nunits > PGL_MAX_UNITS ||
		k->aux_units == 0 || k->backend_units == 0)
	{
		fprintf(stderr, "pglite: invalid memory layout\n");
		abort();
	}

	p->pid = k->next_pid++;
	p->ppid = 0;
	p->pgid = p->pid;
	p->mem_base = k->proc_base;
	p->mem_size = k->aux_units * k->unit_size;
	for (uint32_t u = 0; u < k->aux_units; u++)
	{
		k->unit_owner[u] = 1;
		k->unit_dirty[u] = k->unit_size;
	}
	p->state = PGL_PROC_STARTING;

	k->magic = PGL_KERNEL_MAGIC;
}

extern void __wasm_init_tls(void *block);
extern uintptr_t pgl_set_heap_limit(uintptr_t limit);
extern void pgl_signals_init(int blocked);
void		pgl_heap_grew(uintptr_t end);

/*
 * Thread-local storage of this process.
 *
 * The linker points the thread-local storage of the first thread at a fixed
 * address, and without pthreads nothing changes that. Every process is an
 * instance of the module placed elsewhere in the common memory: their
 * thread-local variables (the longjmp state __THREW__ among them) would all
 * be the same few bytes at the bottom of that memory. Give the process a
 * block of its own.
 */
static void
init_tls(void)
{
	size_t		size = __builtin_wasm_tls_size();
	void	   *block;

	if (size == 0)
		return;
	if (posix_memalign(&block, __builtin_wasm_tls_align(), size) != 0)
		abort();
	__wasm_init_tls(block);
}

/* where the longjmp state is, for the extensions (see worker.ts) */
extern _Thread_local uintptr_t __THREW__;
extern _Thread_local int __threwValue;

void	   *EMSCRIPTEN_KEEPALIVE
pgl_threw_addr(void)
{
	return &__THREW__;
}

void	   *EMSCRIPTEN_KEEPALIVE
pgl_threw_value_addr(void)
{
	return &__threwValue;
}

/*
 * Become the process of this slot. Called in a new worker once the module
 * is instantiated, before main().
 */
void		EMSCRIPTEN_KEEPALIVE
pgl_proc_start(int slot)
{
	PglKernel  *k = PGL_K;
	uintptr_t	heap_base;

	pgl_my_slot = slot;
	pgl_me = &k->procs[slot];
	my_pid = pgl_me->pid;

	pgl_set_heap_limit(pgl_me->mem_base + pgl_me->mem_size);
	heap_base = (uintptr_t) sbrk(0);
	if (heap_base - pgl_me->mem_base > INITIAL_DIRTY ||
		heap_base - pgl_me->mem_base > k->unit_size)
	{
		fprintf(stderr, "pglite: static data and stack do not fit\n");
		abort();
	}
	init_tls();
	pgl_heap_grew((uintptr_t) sbrk(0));

	/*
	 * A child starts with all signals blocked, as after fork_process(): it
	 * unblocks them once its handlers are installed.
	 */
	pgl_signals_init(pgl_me->ppid != 0);

	if (pgl_me->cwd[0])
		(void) chdir(pgl_me->cwd);

	__atomic_store_n(&pgl_me->state, PGL_PROC_RUNNING, __ATOMIC_SEQ_CST);
}

/* the arguments of main(), for the worker */
const char *EMSCRIPTEN_KEEPALIVE
pgl_proc_arg(int n)
{
	return n == 1 ? pgl_me->argv1 : pgl_me->argv2;
}

/* Called by the sbrk() wrapper: remember how far the heap went */
void
pgl_heap_grew(uintptr_t end)
{
	PglKernel  *k = PGL_K;
	uint32_t	first;

	if (!pgl_me || end <= pgl_me->mem_base)
		return;
	first = (pgl_me->mem_base - k->proc_base) / k->unit_size;
	for (uint32_t u = first; u < k->nunits; u++)
	{
		uint32_t	start = k->proc_base + u * k->unit_size;
		uint32_t	used;

		if (end <= start)
			break;
		used = end - start > k->unit_size ? k->unit_size : (uint32_t) (end - start);
		if (used > k->unit_dirty[u])
			k->unit_dirty[u] = used;
	}
}

/* ---------- starting a process ---------- */

/* processes that get along with little memory */
static int
is_small_kind(const char *forkav)
{
	static const char *const small[] = {
		"dead-end backend", "autovacuum launcher", "syslogger", "startup",
		"bgwriter", "archiver", "checkpointer", "io_worker", "wal_writer",
		"wal_summarizer", NULL
	};
	const char *kind = strchr(forkav, '=');

	if (!kind)
		return 0;
	kind++;
	for (int i = 0; small[i]; i++)
		if (strcmp(kind, small[i]) == 0)
			return 1;
	return 0;
}

/* give the slot and the memory of a process back; kernel lock held */
static void
free_slot(int slot)
{
	PglKernel  *k = PGL_K;
	PglProc    *p = &k->procs[slot];

	for (uint32_t u = 0; u < k->nunits; u++)
		if (k->unit_owner[u] == slot + 1)
			__atomic_store_n(&k->unit_owner[u], 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&p->pid, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&p->state, PGL_PROC_FREE, __ATOMIC_SEQ_CST);
}

/*
 * Replacement of fork() + execv() in internal_forkexec() (launch_backend.c):
 * start a new instance of the module, that will run main() with argv.
 * Returns the pid of the new process, or -1 (EAGAIN: no slot or no room in
 * the process area).
 */
pid_t
pgl_spawn(const char *path, char *const argv[])
{
	PglKernel  *k = PGL_K;
	PglProc    *p = NULL;
	int			slot = -1;
	uint32_t	need;
	int			first = -1;
	pid_t		pid;

	(void) path;
	if (!argv[1] || !argv[2] ||
		strlen(argv[1]) >= PGL_ARG_LEN || strlen(argv[2]) >= PGL_ARG_LEN)
	{
		errno = E2BIG;
		return -1;
	}
	need = is_small_kind(argv[1]) ? k->aux_units : k->backend_units;

	pgl_klock();
	for (int i = 0; i < PGL_MAX_PROCS; i++)
	{
		if (k->procs[i].state == PGL_PROC_FREE)
		{
			slot = i;
			break;
		}
	}
	if (slot >= 0)
	{
		uint32_t	run = 0;

		for (uint32_t u = 0; u < k->nunits; u++)
		{
			run = __atomic_load_n(&k->unit_owner[u], __ATOMIC_SEQ_CST) == 0 ? run + 1 : 0;
			if (run == need)
			{
				first = u + 1 - need;
				break;
			}
		}
	}
	if (slot < 0 || first < 0)
	{
		pgl_kunlock();
		errno = EAGAIN;
		return -1;
	}

	p = &k->procs[slot];
	for (uint32_t u = first; u < first + need; u++)
		k->unit_owner[u] = slot + 1;
	memset((char *) p + sizeof(int32_t), 0, sizeof(PglProc) - sizeof(int32_t));
	pid = k->next_pid++;
	p->ppid = my_pid;
	p->pgid = pid;
	p->mem_base = k->proc_base + first * k->unit_size;
	p->mem_size = need * k->unit_size;
	strcpy(p->argv1, argv[1]);
	strcpy(p->argv2, argv[2]);
	if (!getcwd(p->cwd, sizeof(p->cwd)))
		p->cwd[0] = '\0';
	pgl_io_inherit(pgl_me, p);
	p->state = PGL_PROC_STARTING;
	__atomic_store_n(&p->pid, pid, __ATOMIC_SEQ_CST);
	pgl_kunlock();

	/*
	 * A new process expects its memory to be zero. Clear what a previous
	 * owner of these units used. Nobody else looks at them: they are ours
	 * until the worker starts.
	 */
	for (uint32_t u = first; u < first + need; u++)
	{
		if (k->unit_dirty[u])
			memset((void *) (uintptr_t) (k->proc_base + u * k->unit_size), 0,
				   k->unit_dirty[u]);
		k->unit_dirty[u] = 0;
	}
	k->unit_dirty[first] = INITIAL_DIRTY < k->unit_size ? INITIAL_DIRTY : k->unit_size;

	pgl_host_spawn(slot);
	return pid;
}

/* ---------- identity ---------- */

pid_t		EMSCRIPTEN_KEEPALIVE
pgl_getpid(void)
{
	return my_pid;
}

pid_t
pgl_getppid(void)
{
	return pgl_me ? pgl_me->ppid : 0;
}

/* every process is its own session and group; there are no subprocesses */
pid_t
pgl_setsid(void)
{
	pgl_me->pgid = my_pid;
	return my_pid;
}

/* ---------- the end of a process ---------- */

/* give back what the process holds in the kernel; idempotent */
static void
release_resources(PglProc *p)
{
	if (__atomic_exchange_n(&p->released, 1, __ATOMIC_SEQ_CST))
		return;
	pgl_io_release(p);
	pgl_shm_release(p);
}

/*
 * The process ends with this wait status. Its memory stays reserved until
 * the worker is gone, see the top of this file.
 */
void
pgl_proc_exit(int wait_status)
{
	PglKernel  *k = PGL_K;
	PglProc    *p = pgl_me;

	if (!p || __atomic_load_n(&p->state, __ATOMIC_SEQ_CST) >= PGL_PROC_ZOMBIE)
		return;

	release_resources(p);
	__atomic_store_n(&p->alarm_armed, 0, __ATOMIC_SEQ_CST);
	p->exit_status = wait_status;
	__atomic_store_n(&p->state, PGL_PROC_ZOMBIE, __ATOMIC_SEQ_CST);

	for (int i = 0; i < PGL_MAX_PROCS; i++)
	{
		PglProc    *parent = &k->procs[i];

		if (parent->pid == p->ppid && parent->state == PGL_PROC_RUNNING)
		{
			pgl_post_signal(parent, i, SIGCHLD);
			break;
		}
	}
}

extern void pgl_run_atexit_funcs(void);

/* _exit(): no atexit functions, no flushing */
void
pgl__exit(int status)
{
	pgl_proc_exit((status & 0xff) << 8);
	_Exit(status);
}

/* Called by pgl_exit() (pglitec.c) before the real exit() */
void
pgl_multi_exit(int status)
{
	pgl_run_atexit_funcs();
	fflush(NULL);
	pgl_proc_exit((status & 0xff) << 8);
}

pid_t
pgl_waitpid(pid_t pid, int *status, int options)
{
	PglKernel  *k = PGL_K;

	for (;;)
	{
		int32_t		seen = __atomic_load_n(&pgl_me->wake, __ATOMIC_SEQ_CST);
		int			children = 0;

		for (int i = 0; i < PGL_MAX_PROCS; i++)
		{
			PglProc    *p = &k->procs[i];
			int32_t		state = __atomic_load_n(&p->state, __ATOMIC_SEQ_CST);
			pid_t		child;

			if (state == PGL_PROC_FREE || state == PGL_PROC_REAPED ||
				p->ppid != my_pid)
				continue;
			if (pid > 0 && p->pid != pid)
				continue;
			children++;
			if (state != PGL_PROC_ZOMBIE)
				continue;

			/* a process that crashed could not clean up itself */
			release_resources(p);
			child = p->pid;
			if (status)
				*status = p->exit_status;
			pgl_klock();
			p->state = PGL_PROC_REAPED;
			if (__atomic_fetch_or(&p->done, PGL_DONE_REAPED, __ATOMIC_SEQ_CST) & PGL_DONE_WORKER)
				free_slot(i);
			pgl_kunlock();
			return child;
		}

		if (children == 0)
		{
			errno = ECHILD;
			return -1;
		}
		if (options & WNOHANG)
			return 0;
		if (pgl_deliver_signals() > 0)
		{
			errno = EINTR;
			return -1;
		}
		pgl_sleep(seen, 1000.0);
	}
}

/* ---------- System V shared memory ---------- */

/*
 * Segments are carved out of the shared region, which every process sees
 * at the same addresses: attaching is free. Postgres creates one big
 * segment at startup (and again after a crash); dynamic shared memory
 * mostly comes out of that one (min_dynamic_shared_memory) and falls back
 * to more segments here.
 */

static void
shm_free(PglShm *s)
{
	s->used = 0;
}

/* first fit in the shared region; kernel lock held. 0: no room */
static uint32_t
shm_alloc(uint32_t size)
{
	PglKernel  *k = PGL_K;
	uint32_t	addr = k->shared_base;

	for (;;)
	{
		PglShm	   *next = NULL;

		/* the lowest segment that ends above addr */
		for (int i = 0; i < PGL_MAX_SHM; i++)
		{
			PglShm	   *s = &k->shm[i];

			if (s->used && s->addr + s->size > addr &&
				(!next || s->addr < next->addr))
				next = s;
		}
		if (!next || next->addr >= addr + size)
			break;
		addr = next->addr + next->size;
	}
	if (addr + size > k->proc_base || addr + size < addr)
		return 0;

	/* memory that was used before must be cleared */
	if (addr < k->shared_dirty_end)
	{
		uint32_t	end = addr + size < k->shared_dirty_end ? addr + size : k->shared_dirty_end;

		memset((void *) (uintptr_t) addr, 0, end - addr);
	}
	if (addr + size > k->shared_dirty_end)
		k->shared_dirty_end = addr + size;
	return addr;
}

int
pgl_shmget(key_t key, size_t size, int shmflg)
{
	PglKernel  *k = PGL_K;
	int			id = -1;

	pgl_klock();
	if (key != IPC_PRIVATE)
	{
		for (int i = 0; i < PGL_MAX_SHM; i++)
		{
			if (k->shm[i].used && !k->shm[i].removed && k->shm[i].key == key)
			{
				pgl_kunlock();
				if ((shmflg & IPC_CREAT) && (shmflg & IPC_EXCL))
				{
					errno = EEXIST;
					return -1;
				}
				if (size > k->shm[i].size)
				{
					errno = EINVAL;
					return -1;
				}
				return i + 1;
			}
		}
	}
	if (!(shmflg & IPC_CREAT) && key != IPC_PRIVATE)
	{
		pgl_kunlock();
		errno = ENOENT;
		return -1;
	}
	for (int i = 0; i < PGL_MAX_SHM; i++)
	{
		if (!k->shm[i].used)
		{
			id = i;
			break;
		}
	}
	if (id < 0)
	{
		pgl_kunlock();
		errno = ENOSPC;
		return -1;
	}
	if (size == 0 || size > 0xffff0000u)
	{
		pgl_kunlock();
		errno = EINVAL;
		return -1;
	}
	{
		PglShm	   *s = &k->shm[id];
		uint32_t	len = align_up((uint32_t) size, SHM_ALIGN);
		uint32_t	addr = shm_alloc(len);

		if (!addr)
		{
			pgl_kunlock();
			errno = ENOMEM;
			return -1;
		}
		s->key = key;
		s->addr = addr;
		s->size = len;
		s->nattch = 0;
		s->cpid = my_pid;
		s->removed = 0;
		s->used = 1;
	}
	pgl_kunlock();
	return id + 1;
}

void *
pgl_shmat(int shmid, const void *shmaddr, int shmflg)
{
	PglKernel  *k = PGL_K;
	PglShm	   *s;

	(void) shmflg;
	if (shmid < 1 || shmid > PGL_MAX_SHM)
	{
		errno = EINVAL;
		return (void *) -1;
	}
	pgl_klock();
	s = &k->shm[shmid - 1];
	if (!s->used || (shmaddr && (uint32_t) (uintptr_t) shmaddr != s->addr))
	{
		pgl_kunlock();
		errno = EINVAL;
		return (void *) -1;
	}
	if (!(pgl_me->shm_attached & (1u << (shmid - 1))))
	{
		pgl_me->shm_attached |= 1u << (shmid - 1);
		s->nattch++;
	}
	pgl_kunlock();
	return (void *) (uintptr_t) s->addr;
}

/* kernel lock held */
static void
shm_detach(PglProc *p, int i)
{
	PglShm	   *s = &PGL_K->shm[i];

	if (!(p->shm_attached & (1u << i)))
		return;
	p->shm_attached &= ~(1u << i);
	if (s->used && --s->nattch <= 0 && s->removed)
		shm_free(s);
}

int
pgl_shmdt(const void *shmaddr)
{
	PglKernel  *k = PGL_K;

	pgl_klock();
	for (int i = 0; i < PGL_MAX_SHM; i++)
	{
		if (k->shm[i].used && k->shm[i].addr == (uint32_t) (uintptr_t) shmaddr &&
			(pgl_me->shm_attached & (1u << i)))
		{
			shm_detach(pgl_me, i);
			pgl_kunlock();
			return 0;
		}
	}
	pgl_kunlock();
	errno = EINVAL;
	return -1;
}

int
pgl_shmctl(int shmid, int cmd, struct shmid_ds *buf)
{
	PglKernel  *k = PGL_K;
	PglShm	   *s;

	if (shmid < 1 || shmid > PGL_MAX_SHM)
	{
		errno = EINVAL;
		return -1;
	}
	pgl_klock();
	s = &k->shm[shmid - 1];
	if (!s->used)
	{
		pgl_kunlock();
		errno = EINVAL;
		return -1;
	}
	switch (cmd)
	{
		case IPC_RMID:
			s->removed = 1;
			if (s->nattch <= 0)
				shm_free(s);
			break;
		case IPC_STAT:
			if (buf)
			{
				memset(buf, 0, sizeof(*buf));
				buf->shm_segsz = s->size;
				buf->shm_perm.__key = s->key;
				buf->shm_nattch = s->nattch;
				buf->shm_cpid = s->cpid;
				buf->shm_atime = buf->shm_dtime = buf->shm_ctime = time(NULL);
			}
			break;
		case IPC_SET:
			break;
		default:
			pgl_kunlock();
			errno = EINVAL;
			return -1;
	}
	pgl_kunlock();
	return 0;
}

void
pgl_shm_release(PglProc *p)
{
	pgl_klock();
	for (int i = 0; i < PGL_MAX_SHM; i++)
		shm_detach(p, i);
	pgl_kunlock();
}

/* ---------- things of libc that need help ---------- */

/*
 * The getrusage() of Emscripten's libc (3.1.74) writes 16 bytes past the end
 * of the struct rusage it is given: musl hands the system call a pointer
 * 16 bytes into the struct, and Emscripten's stand-in for the system call
 * clears a whole struct rusage from there. Whatever comes after the struct
 * on the stack is zeroed; in PerformWalRecovery() that is the timeline of
 * the WAL being replayed. The stand-in is a weak symbol: this one takes its
 * place and only touches what the kernel would. No usage is reported.
 */
int
__syscall_getrusage(int who, intptr_t usage)
{
	(void) who;
	memset((void *) usage, 0, 18 * sizeof(long));
	return 0;
}

/*
 * Linked with -Wl,--wrap=find_other_exec.
 *
 * With EXEC_BACKEND the postmaster looks for the postgres executable it will
 * start its children from, and checks its version by running "postgres -V".
 * Children are new instances of the very module that is running: answer
 * with our own path.
 */
extern char my_exec_path[];

int
__wrap_find_other_exec(const char *argv0, const char *target,
					   const char *versionstr, char *retpath)
{
	(void) argv0;
	(void) target;
	(void) versionstr;
	snprintf(retpath, 1024 /* MAXPGPATH */ , "%s", my_exec_path);
	return 0;
}

/* ---------- call stack ---------- */

/*
 * WebAssembly has two stacks. The one in the memory of the process, which
 * check_stack_depth() measures, only has the variables that need an address.
 * Calls and all other variables are on the stack of the thread. Browsers
 * give it about 1 MB, and a recursion that overflows it crashes the process.
 *
 * Only the frontend can tell how much is left, and that takes much longer than
 * check_stack_depth() should: ask now and then. It has to leave room for the
 * recursion to go on until the next time.
 */
#define CALL_STACK_CHECK_INTERVAL 32

bool
pgl_call_stack_low(void)
{
	static unsigned int calls = 0;

	if (++calls % CALL_STACK_CHECK_INTERVAL != 0)
		return false;
	return pgl_host_call_stack_low() != 0;
}
