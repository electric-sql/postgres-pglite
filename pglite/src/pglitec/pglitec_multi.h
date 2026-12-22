/*-------------------------------------------------------------------------
 *
 * pglitec_multi.h
 *	  The small "operating system" of multi-process PGlite
 *
 * In multi-process PGlite every Postgres process (postmaster, backends,
 * checkpointer...) is an instance of the same WebAssembly module running in
 * a worker of its own. All instances use ONE shared WebAssembly.Memory:
 *
 *   0 .. 64 kB                 unused (null pointers land here)
 *   PGL_KERNEL_BASE ..         the kernel: this header's PglKernel struct,
 *                              then the ring buffers of the client
 *                              connections
 *   shared_base .. proc_base   shared region: System V shared memory
 *                              segments (Postgres' main shared memory)
 *   proc_base .. end           process area, cut in units of unit_size.
 *                              A process owns 1..n contiguous units and
 *                              keeps its static data, stack and heap there.
 *
 * Because the memory is common, shared memory is simply memory, and what a
 * real kernel keeps for processes (process table, pending signals, pipes,
 * sockets) lives in the kernel area where every process can reach it.
 * What is private to a process (signal handlers, signal mask...) is kept in
 * ordinary static variables: each instance has its own static data.
 *
 * The number of processes is bounded by the process area: with the default
 * 4 GB memory, 64 MB units, 1 unit for auxiliary processes and 2 units for
 * backends, that is at most a few dozen processes. A launch that finds no
 * room fails like a fork() that returns EAGAIN.
 *
 * The frontend (TypeScript, main thread) touches only the first words of
 * the structs marked "JS" below. Keep them in sync with
 * packages/pglite/src/multiproc/kernel.ts.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PGLITEC_MULTI_H
#define PGLITEC_MULTI_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define PGL_KERNEL_BASE		0x10000u
#define PGL_KERNEL_MAGIC	0x70676c4bu	/* "pglK" */
#define PGL_KERNEL_ABI		1

#define PGL_MAX_PROCS		64	/* waiter masks are 64 bits wide */
#define PGL_MAX_UNITS		256
#define PGL_MAX_FDS			64
#define PGL_MAX_PIPES		160
#define PGL_MAX_SOCKS		16
#define PGL_MAX_CONNS		64
#define PGL_MAX_SHM			32
#define PGL_PIPE_BUF		256
#define PGL_RING_SIZE		0x10000u	/* per direction, power of two */
#define PGL_ARG_LEN			192

/* file descriptors of kernel objects start here, far above those of files */
#define PGL_FD_BASE			0x100000

/* process states */
#define PGL_PROC_FREE		0
#define PGL_PROC_STARTING	1
#define PGL_PROC_RUNNING	2
#define PGL_PROC_ZOMBIE		3	/* exited, status not collected yet */
#define PGL_PROC_REAPED		4	/* status collected by the parent */

/* bits of PglProc.done; the slot is free again once both are set */
#define PGL_DONE_REAPED		1	/* the parent collected the exit status */
#define PGL_DONE_WORKER		2	/* the worker thread is gone (set by JS) */

/* connection states */
#define PGL_CONN_FREE		0
#define PGL_CONN_SETUP		1	/* being prepared by the client (JS) */
#define PGL_CONN_PENDING	2	/* waiting for accept() */
#define PGL_CONN_OPEN		3

/* kinds of kernel file descriptors */
#define PGL_FD_NONE			0
#define PGL_FD_PIPE_R		1
#define PGL_FD_PIPE_W		2
#define PGL_FD_SOCK			3	/* socket(), maybe listening */
#define PGL_FD_CONN			4	/* accepted connection: the server's end */
#define PGL_FD_CONN_CLIENT	5	/* connect()ed socket: the client's end */

/* who is at the ends of a connection */
#define PGL_CONN_SESSION	0	/* client: the frontend (JS); server: a
								 * process, after accept() */
#define PGL_CONN_LOCAL		1	/* client: a process that did connect() to
								 * the socket of this server */
#define PGL_CONN_REMOTE		2	/* client: a process that did connect() to
								 * another host; the frontend (JS) is at the
								 * server's end and relays to a real socket */

/* PglConn.connect_status of a remote connection, set by the frontend */
#define PGL_CONNECT_PENDING		0
#define PGL_CONNECT_OK			1
#define PGL_CONNECT_REFUSED		(-1)
#define PGL_CONNECT_TIMEDOUT	(-2)
#define PGL_CONNECT_HOSTUNREACH	(-3)
#define PGL_CONNECT_NETUNREACH	(-4)
#define PGL_CONNECT_FAILED		(-5)

#define PGL_FDF_CLOEXEC		1
#define PGL_FDF_NONBLOCK	2

typedef struct
{
	uint8_t		kind;
	uint8_t		flags;
	uint16_t	idx;
} PglFd;

/* One process. JS: the first 13 words. */
typedef struct
{
	int32_t		pid;			/* 0 */
	int32_t		ppid;			/* 1 */
	int32_t		state;			/* 2 PGL_PROC_* */
	int32_t		exit_status;	/* 3 as waitpid() reports it */
	uint32_t	pending;		/* 4 bit n: signal n is pending */
	int32_t		wake;			/* 5 changes when there is a reason to look
								 * around; the process sleeps on this word */
	uint32_t	intr_flag;		/* 6 address of Postgres' InterruptPending */
	uint32_t	mem_base;		/* 7 where the process lives */
	uint32_t	mem_size;		/* 8 */
	int32_t		alarm_gen;		/* 9 changes with every setitimer() */
	int32_t		alarm_armed;	/* 10 1 while a timer is running */
	int32_t		done;			/* 11 PGL_DONE_* */

	/* C only */
	int32_t		pgid;
	int32_t		released;		/* kernel resources given back */
	uint32_t	sem_wait;		/* semaphore the process sleeps on, or 0 */
	uint32_t	shm_attached;	/* bit n: attached to segment n */
	int32_t		sender[32];		/* pid that sent signal n last (si_pid) */
	char		argv1[PGL_ARG_LEN];
	char		argv2[PGL_ARG_LEN];
	char		cwd[PGL_ARG_LEN];
	PglFd		fds[PGL_MAX_FDS];
} PglProc;

typedef struct
{
	int32_t		used;
	int32_t		readers;
	int32_t		writers;
	uint32_t	head;			/* next byte to read */
	uint32_t	tail;			/* next byte to write */
	uint32_t	waiters[2];		/* processes polling this pipe */
	uint8_t		buf[PGL_PIPE_BUF];
} PglPipe;

#define PGL_SOCK_ADDR_LEN	112

typedef struct
{
	int32_t		used;
	int32_t		refs;
	int32_t		listening;
	/* the address it was bound to: what connect() looks for */
	int32_t		addrlen;
	uint8_t		addr[PGL_SOCK_ADDR_LEN];
} PglSock;

/*
 * A connection: two byte rings between a client and a server, see
 * PGL_CONN_* for who they can be. JS: the first 16 words.
 * Each ring has one writer and one reader; head and tail are free running
 * byte counters, the position in the ring is (counter & (size - 1)).
 *
 * The connection is free again once both ends have closed it. An end that
 * is JS is the one to free it (it sees the other end close); with a
 * process at both ends, the last one to close does.
 */
typedef struct
{
	int32_t		state;			/* 0 PGL_CONN_* */
	int32_t		client_closed;	/* 1 */
	int32_t		server_closed;	/* 2 */
	uint32_t	c2s_head;		/* 3 read by the server */
	uint32_t	c2s_tail;		/* 4 written by the client */
	uint32_t	s2c_head;		/* 5 read by the client */
	uint32_t	s2c_tail;		/* 6 written by the server */
	int32_t		server_idle;	/* 7 1: the server read everything and
								 * sleeps waiting for more */
	int32_t		client_wake;	/* 8 changes when the end that is JS should
								 * look */
	uint32_t	waiters[2];		/* 9, 10 processes polling the connection */
	int32_t		server_refs;	/* 11 descriptors open on the server side */
	int32_t		server_pid;		/* 12 the process that reads the connection:
								 * the backend, once it has started */
	int32_t		kind;			/* 13 PGL_CONN_SESSION... */
	int32_t		client_refs;	/* 14 descriptors open on the client side,
								 * when the client is a process */
	int32_t		connect_status; /* 15 PGL_CONNECT_*, remote connections */
} PglConn;

typedef struct
{
	int32_t		used;
	int32_t		key;
	uint32_t	addr;
	uint32_t	size;
	int32_t		nattch;
	int32_t		cpid;
	int32_t		removed;		/* IPC_RMID: free once nobody is attached */
} PglShm;

/* The kernel. JS: the first 24 words. */
typedef struct
{
	uint32_t	magic;			/* 0 set by pgl_kernel_boot() */
	uint32_t	abi;			/* 1 */
	/* configuration, written by JS before the postmaster starts */
	uint32_t	mem_pages;		/* 2 size of the whole memory, 64 kB pages */
	uint32_t	shared_base;	/* 3 */
	uint32_t	proc_base;		/* 4 end of the shared region */
	uint32_t	unit_size;		/* 5 */
	uint32_t	nunits;			/* 6 */
	uint32_t	aux_units;		/* 7 units of an auxiliary process */
	uint32_t	backend_units;	/* 8 units of a backend or worker */
	int32_t		lock;			/* 9 pid of the holder, 0 if free */
	int32_t		next_pid;		/* 10 */
	/* where things are, for JS (set by pgl_kernel_boot()) */
	uint32_t	procs_off;		/* 11 address of procs[] */
	uint32_t	proc_size;		/* 12 sizeof(PglProc) */
	uint32_t	units_off;		/* 13 address of unit_owner[] */
	uint32_t	conns_off;		/* 14 address of conns[] */
	uint32_t	conn_size;		/* 15 sizeof(PglConn) */
	uint32_t	rings_base;		/* 16 address of the first ring */
	uint32_t	ring_size;		/* 17 */
	uint32_t	max_procs;		/* 18 */
	uint32_t	max_conns;		/* 19 */
	uint32_t	accept_waiters[2];	/* 20, 21 processes polling a
									 * listening socket */
	uint32_t	reserved[2];	/* 22, 23 */

	/* C only */
	uint32_t	shared_dirty_end;	/* shared region used so far: above
									 * this the memory is still zero */
	uint8_t		unit_owner[PGL_MAX_UNITS];	/* slot + 1 of the owner, or 0 */
	uint32_t	unit_dirty[PGL_MAX_UNITS];	/* bytes of the unit that may
											 * not be zero */
	PglProc		procs[PGL_MAX_PROCS];
	PglPipe		pipes[PGL_MAX_PIPES];
	PglSock		socks[PGL_MAX_SOCKS];
	PglConn		conns[PGL_MAX_CONNS];
	PglShm		shm[PGL_MAX_SHM];
} PglKernel;

#define PGL_K	((PglKernel *) PGL_KERNEL_BASE)

/* ---------- shared by the pglitec_multi_*.c files ---------- */

/* this process */
extern PglProc *pgl_me;
extern int	pgl_my_slot;

extern void pgl_klock(void);
extern void pgl_kunlock(void);

/* wake a process up / all processes of a waiter mask */
extern void pgl_wake_slot(int slot);
extern void pgl_wake_mask(uint32_t *waiters);

/* time in milliseconds */
extern double pgl_now(void);

/*
 * Sleep until woken up or until timeout_ms passed (< 0: no timeout),
 * unless a wake-up happened since `seen` was read from pgl_me->wake.
 */
extern void pgl_sleep(int32_t seen, double timeout_ms);

/* signals (pglitec_multi_signal.c) */
extern int	pgl_deliver_signals(void);
extern void pgl_post_signal(PglProc *p, int slot, int sig);

/* kernel objects of a process (pglitec_multi_io.c) */
extern void pgl_io_inherit(PglProc *parent, PglProc *child);
extern void pgl_io_release(PglProc *p);

/* shared memory (pglitec_multi_kernel.c) */
extern void pgl_shm_release(PglProc *p);

/* ---------- provided by the frontend (imports) ---------- */

/* start a worker for the process in this slot */
extern void pgl_host_spawn(int slot);
/* terminate the worker of the process in this slot (SIGKILL) */
extern void pgl_host_kill(int slot);
/*
 * Connect to the address (a struct sockaddr) and relay between that socket
 * and the server's end of this connection. The outcome goes to
 * PglConn.connect_status.
 */
extern void pgl_host_connect(int conn, const void *addr, int addrlen);
/* post SIGALRM to the process in ms milliseconds (0: cancel) */
extern void pgl_host_alarm(int slot, int gen, double ms);
/* is there little room left on the call stack of this thread? */
extern int	pgl_host_call_stack_low(void);

#endif							/* PGLITEC_MULTI_H */
