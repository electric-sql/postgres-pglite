/*-------------------------------------------------------------------------
 *
 * pglitec_multi_io.c
 *	  Multi-process PGlite: pipes, sockets and poll()
 *
 * Every worker has its own file system glue and its own descriptors for
 * files, which is fine: Postgres processes do not share open files. What
 * they do share are pipes and sockets, so those are objects of the kernel
 * (see pglitec_multi.h):
 *
 *   pipes        the self-pipe of a latch, and the pipe on which children
 *                watch the postmaster (they poll its reading end, which
 *                reports an end of file once the postmaster is gone)
 *   sockets      the listening socket of the postmaster, and a socket
 *                before it is connected
 *   connections  two byte rings in the kernel area between a client and a
 *                server. A process is at the server's end after accept(),
 *                and at the client's end after connect(). The other end is
 *                a process too (a backend that connects to this very
 *                server, as dblink or postgres_fdw do) or the frontend
 *                (kernel.ts): as the client for sessions, or as the server
 *                when a process connects to another host, in which case
 *                the frontend relays to a real socket.
 *
 * Their descriptors are numbers above PGL_FD_BASE kept in the process
 * table, so that a child can inherit the ones of its parent, as after
 * fork(). read(), write(), close(), poll()... send those numbers here and
 * everything else to libc.
 *
 *-------------------------------------------------------------------------
 */
#define _GNU_SOURCE				/* POLLRDHUP */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <emscripten/emscripten.h>

#include "pglitec_multi.h"

extern double pgl_alarm_timeout(void);

#define IS_KFD(fd)	((fd) >= PGL_FD_BASE && (fd) < PGL_FD_BASE + PGL_MAX_FDS)

/* ---------- descriptors ---------- */

static PglFd *
kfd(int fd)
{
	PglFd	   *f;

	if (!pgl_me || !IS_KFD(fd))
		return NULL;
	f = &pgl_me->fds[fd - PGL_FD_BASE];
	return f->kind == PGL_FD_NONE ? NULL : f;
}

/* kernel lock held. Returns the descriptor or -1 (EMFILE) */
static int
kfd_new(int kind, int idx)
{
	for (int i = 0; i < PGL_MAX_FDS; i++)
	{
		PglFd	   *f = &pgl_me->fds[i];

		if (f->kind == PGL_FD_NONE)
		{
			f->kind = kind;
			f->flags = 0;
			f->idx = idx;
			return PGL_FD_BASE + i;
		}
	}
	errno = EMFILE;
	return -1;
}

static uint8_t *
ring_of(int conn, int s2c)
{
	return (uint8_t *) (uintptr_t) (PGL_K->rings_base +
									(conn * 2 + s2c) * PGL_RING_SIZE);
}

#define IS_CONN(f)		((f)->kind == PGL_FD_CONN || (f)->kind == PGL_FD_CONN_CLIENT)

/* Something changed on a connection: whoever is at an end should look */
static void
wake_client(PglConn *c)
{
	/* an end that is JS */
	__atomic_fetch_add(&c->client_wake, 1, __ATOMIC_SEQ_CST);
	__builtin_wasm_memory_atomic_notify(&c->client_wake, 1);
	/* processes polling it */
	if (c->waiters[0] | c->waiters[1])
		pgl_wake_mask(c->waiters);
}

/* Both ends of a connection between two processes are closed: free it */
static void
conn_free_if_done(PglConn *c)
{
	if (c->kind == PGL_CONN_LOCAL &&
		__atomic_load_n(&c->client_closed, __ATOMIC_SEQ_CST) &&
		__atomic_load_n(&c->server_closed, __ATOMIC_SEQ_CST))
		__atomic_store_n(&c->state, PGL_CONN_FREE, __ATOMIC_SEQ_CST);
}

/* One reference to an object goes away. Kernel lock held. */
static void
kobj_unref(PglFd *f)
{
	PglKernel  *k = PGL_K;

	switch (f->kind)
	{
		case PGL_FD_PIPE_R:
		case PGL_FD_PIPE_W:
			{
				PglPipe    *p = &k->pipes[f->idx];

				if (f->kind == PGL_FD_PIPE_R)
					p->readers--;
				else
					p->writers--;
				if (p->readers <= 0 && p->writers <= 0)
					p->used = 0;
				else
					pgl_wake_mask(p->waiters);	/* end of file, broken pipe */
				break;
			}
		case PGL_FD_SOCK:
			if (--k->socks[f->idx].refs <= 0)
				k->socks[f->idx].used = 0;
			break;
		case PGL_FD_CONN:
			{
				PglConn    *c = &k->conns[f->idx];

				if (__atomic_sub_fetch(&c->server_refs, 1, __ATOMIC_SEQ_CST) <= 0)
				{
					__atomic_store_n(&c->server_closed, 1, __ATOMIC_SEQ_CST);
					wake_client(c);
					conn_free_if_done(c);
				}
				break;
			}
		case PGL_FD_CONN_CLIENT:
			{
				PglConn    *c = &k->conns[f->idx];

				if (__atomic_sub_fetch(&c->client_refs, 1, __ATOMIC_SEQ_CST) <= 0)
				{
					__atomic_store_n(&c->client_closed, 1, __ATOMIC_SEQ_CST);
					wake_client(c);
					conn_free_if_done(c);
				}
				break;
			}
	}
	f->kind = PGL_FD_NONE;
}

/* A new process gets the descriptors of its parent. Kernel lock held. */
void
pgl_io_inherit(PglProc *parent, PglProc *child)
{
	PglKernel  *k = PGL_K;

	for (int i = 0; i < PGL_MAX_FDS; i++)
	{
		PglFd	   *f = &parent->fds[i];

		if (f->kind == PGL_FD_NONE || (f->flags & PGL_FDF_CLOEXEC))
			continue;
		child->fds[i] = *f;
		switch (f->kind)
		{
			case PGL_FD_PIPE_R:
				k->pipes[f->idx].readers++;
				break;
			case PGL_FD_PIPE_W:
				k->pipes[f->idx].writers++;
				break;
			case PGL_FD_SOCK:
				k->socks[f->idx].refs++;
				break;
			case PGL_FD_CONN:
				__atomic_add_fetch(&k->conns[f->idx].server_refs, 1, __ATOMIC_SEQ_CST);
				break;
			case PGL_FD_CONN_CLIENT:
				__atomic_add_fetch(&k->conns[f->idx].client_refs, 1, __ATOMIC_SEQ_CST);
				break;
		}
	}
}

/* A process is gone: close its descriptors */
void
pgl_io_release(PglProc *p)
{
	pgl_klock();
	for (int i = 0; i < PGL_MAX_FDS; i++)
		if (p->fds[i].kind != PGL_FD_NONE)
			kobj_unref(&p->fds[i]);
	pgl_kunlock();
}

/* ---------- waiting ---------- */

static void
waiter_set(uint32_t *waiters)
{
	__atomic_fetch_or(&waiters[pgl_my_slot >> 5], 1u << (pgl_my_slot & 31), __ATOMIC_SEQ_CST);
}

static void
waiter_clear(uint32_t *waiters)
{
	__atomic_fetch_and(&waiters[pgl_my_slot >> 5], ~(1u << (pgl_my_slot & 31)), __ATOMIC_SEQ_CST);
}

static uint32_t *
waiters_of(PglFd *f)
{
	switch (f->kind)
	{
		case PGL_FD_PIPE_R:
		case PGL_FD_PIPE_W:
			return PGL_K->pipes[f->idx].waiters;
		case PGL_FD_SOCK:
			return PGL_K->accept_waiters;
		case PGL_FD_CONN:
		case PGL_FD_CONN_CLIENT:
			return PGL_K->conns[f->idx].waiters;
	}
	return NULL;
}

static uint32_t
load(uint32_t *p)
{
	return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

/* what poll() would report for a kernel descriptor right now */
static short
kfd_revents(PglFd *f, short events)
{
	PglKernel  *k = PGL_K;
	short		revents = 0;

	switch (f->kind)
	{
		case PGL_FD_PIPE_R:
			{
				PglPipe    *p = &k->pipes[f->idx];

				if (load(&p->head) != load(&p->tail))
					revents |= POLLIN;
				else if (__atomic_load_n(&p->writers, __ATOMIC_SEQ_CST) <= 0)
					revents |= POLLHUP;
				break;
			}
		case PGL_FD_PIPE_W:
			{
				PglPipe    *p = &k->pipes[f->idx];

				if (__atomic_load_n(&p->readers, __ATOMIC_SEQ_CST) <= 0)
					revents |= POLLERR;
				else if (load(&p->tail) - load(&p->head) < PGL_PIPE_BUF)
					revents |= POLLOUT;
				break;
			}
		case PGL_FD_SOCK:
			if (k->socks[f->idx].listening)
			{
				for (int i = 0; i < PGL_MAX_CONNS; i++)
				{
					if (__atomic_load_n(&k->conns[i].state, __ATOMIC_SEQ_CST) == PGL_CONN_PENDING)
					{
						revents |= POLLIN;
						break;
					}
				}
			}
			break;
		case PGL_FD_CONN:
			{
				PglConn    *c = &k->conns[f->idx];
				int			closed = __atomic_load_n(&c->client_closed, __ATOMIC_SEQ_CST);

				if (load(&c->c2s_head) != load(&c->c2s_tail))
					revents |= POLLIN;
				else if (closed)
					revents |= POLLIN | POLLHUP;	/* an end of file to read */
				if (closed)
					revents |= POLLRDHUP;	/* even with bytes left to read */
				if (closed || load(&c->s2c_tail) - load(&c->s2c_head) < PGL_RING_SIZE)
					revents |= POLLOUT;
				break;
			}
		case PGL_FD_CONN_CLIENT:
			{
				PglConn    *c = &k->conns[f->idx];
				int			closed = __atomic_load_n(&c->server_closed, __ATOMIC_SEQ_CST);
				int			status = __atomic_load_n(&c->connect_status, __ATOMIC_SEQ_CST);

				if (status == PGL_CONNECT_PENDING)
					break;			/* not connected yet: nothing to report */
				if (status < 0)
				{
					/* failed: the reason is in SO_ERROR */
					revents |= POLLOUT | POLLERR;
					break;
				}
				if (load(&c->s2c_head) != load(&c->s2c_tail))
					revents |= POLLIN;
				else if (closed)
					revents |= POLLIN | POLLHUP;
				if (closed)
					revents |= POLLRDHUP;
				if (closed || load(&c->c2s_tail) - load(&c->c2s_head) < PGL_RING_SIZE)
					revents |= POLLOUT;
				break;
			}
	}
	return revents & (events | POLLHUP | POLLERR);
}

/*
 * A server that polls its client connection for input, finds none and goes
 * to sleep has answered everything it was sent: tell the client, which
 * takes it as the end of the response (kernel.ts).
 */
static void
conn_set_idle(PglConn *c)
{
	if (load(&c->c2s_head) != load(&c->c2s_tail))
		return;
	if (!__atomic_exchange_n(&c->server_idle, 1, __ATOMIC_SEQ_CST))
		wake_client(c);
}

int
pgl_poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
	double		deadline = timeout < 0 ? -1 : pgl_now() + timeout;
	int			result;

	if (!pgl_me)
		return poll(fds, nfds, timeout);

	for (;;)
	{
		int32_t		seen = __atomic_load_n(&pgl_me->wake, __ATOMIC_SEQ_CST);
		int			ran = pgl_deliver_signals();
		int			ready = 0;
		double		left = -1;
		double		alarm;

		for (nfds_t i = 0; i < nfds; i++)
		{
			PglFd	   *f;

			fds[i].revents = 0;
			if (fds[i].fd < 0)
				continue;
			f = kfd(fds[i].fd);
			if (f)
			{
				/* first say that we wait, then look: no wake-up is lost */
				waiter_set(waiters_of(f));
				fds[i].revents = kfd_revents(f, fds[i].events);
			}
			else if (IS_KFD(fds[i].fd))
				fds[i].revents = POLLNVAL;
			else
				fds[i].revents = fds[i].events & (POLLIN | POLLOUT);	/* a file */
			if (fds[i].revents)
				ready++;
		}

		if (ready)
			result = ready;
		else if (ran)
		{
			errno = EINTR;
			result = -1;
		}
		else if (timeout == 0 ||
				 (deadline >= 0 && (left = deadline - pgl_now()) <= 0))
			result = 0;
		else
		{
			for (nfds_t i = 0; i < nfds; i++)
			{
				PglFd	   *f = fds[i].fd < 0 ? NULL : kfd(fds[i].fd);

				if (f && f->kind == PGL_FD_CONN && (fds[i].events & POLLIN))
					conn_set_idle(&PGL_K->conns[f->idx]);
			}
			alarm = pgl_alarm_timeout();
			if (alarm >= 0 && (left < 0 || alarm < left))
				left = alarm;
			pgl_sleep(seen, left);
			continue;
		}

		for (nfds_t i = 0; i < nfds; i++)
		{
			PglFd	   *f = fds[i].fd < 0 ? NULL : kfd(fds[i].fd);

			if (f)
				waiter_clear(waiters_of(f));
		}
		return result;
	}
}

/*
 * Wait until a descriptor is ready for `events`, for the blocking forms of
 * read(), write(), accept()... Returns -1 (EINTR) if a signal handler ran.
 */
static int
kfd_wait(int fd, short events)
{
	struct pollfd pfd = {.fd = fd,.events = events};

	return pgl_poll(&pfd, 1, -1) < 0 ? -1 : 0;
}

/* ---------- pipes ---------- */

int
pgl_pipe(int pipefd[2])
{
	PglKernel  *k = PGL_K;
	int			idx = -1;

	pgl_klock();
	for (int i = 0; i < PGL_MAX_PIPES; i++)
	{
		if (!k->pipes[i].used)
		{
			idx = i;
			break;
		}
	}
	if (idx < 0)
	{
		pgl_kunlock();
		errno = ENFILE;
		return -1;
	}
	memset(&k->pipes[idx], 0, sizeof(PglPipe));
	k->pipes[idx].used = 1;
	k->pipes[idx].readers = 1;
	k->pipes[idx].writers = 1;
	pipefd[0] = kfd_new(PGL_FD_PIPE_R, idx);
	pipefd[1] = pipefd[0] < 0 ? -1 : kfd_new(PGL_FD_PIPE_W, idx);
	if (pipefd[1] < 0)
	{
		if (pipefd[0] >= 0)
			pgl_me->fds[pipefd[0] - PGL_FD_BASE].kind = PGL_FD_NONE;
		k->pipes[idx].used = 0;
		pgl_kunlock();
		return -1;
	}
	pgl_kunlock();
	return 0;
}

static ssize_t
pipe_read(int fd, PglFd *f, void *buf, size_t count)
{
	PglPipe    *p = &PGL_K->pipes[f->idx];

	for (;;)
	{
		uint32_t	avail;

		pgl_klock();
		avail = p->tail - p->head;
		if (avail > 0)
		{
			size_t		n = count < avail ? count : avail;

			for (size_t i = 0; i < n; i++)
				((uint8_t *) buf)[i] = p->buf[(p->head + i) % PGL_PIPE_BUF];
			__atomic_store_n(&p->head, p->head + n, __ATOMIC_SEQ_CST);
			pgl_wake_mask(p->waiters);
			pgl_kunlock();
			return n;
		}
		if (p->writers <= 0)
		{
			pgl_kunlock();
			return 0;			/* end of file */
		}
		pgl_kunlock();
		if (f->flags & PGL_FDF_NONBLOCK)
		{
			errno = EAGAIN;
			return -1;
		}
		if (kfd_wait(fd, POLLIN) < 0)
			return -1;
	}
}

static ssize_t
pipe_write(int fd, PglFd *f, const void *buf, size_t count)
{
	PglPipe    *p = &PGL_K->pipes[f->idx];

	for (;;)
	{
		uint32_t	space;

		pgl_klock();
		if (p->readers <= 0)
		{
			pgl_kunlock();
			errno = EPIPE;
			return -1;
		}
		space = PGL_PIPE_BUF - (p->tail - p->head);
		if (space > 0)
		{
			size_t		n = count < space ? count : space;

			for (size_t i = 0; i < n; i++)
				p->buf[(p->tail + i) % PGL_PIPE_BUF] = ((const uint8_t *) buf)[i];
			__atomic_store_n(&p->tail, p->tail + n, __ATOMIC_SEQ_CST);
			pgl_wake_mask(p->waiters);
			pgl_kunlock();
			return n;
		}
		pgl_kunlock();
		if (f->flags & PGL_FDF_NONBLOCK)
		{
			errno = EAGAIN;
			return -1;
		}
		if (kfd_wait(fd, POLLOUT) < 0)
			return -1;
	}
}

/* ---------- connections ---------- */

static int
connect_errno(int status)
{
	switch (status)
	{
		case PGL_CONNECT_PENDING:
			return ENOTCONN;
		case PGL_CONNECT_REFUSED:
			return ECONNREFUSED;
		case PGL_CONNECT_TIMEDOUT:
			return ETIMEDOUT;
		case PGL_CONNECT_HOSTUNREACH:
			return EHOSTUNREACH;
		case PGL_CONNECT_NETUNREACH:
			return ENETUNREACH;
	}
	return status < 0 ? ECONNREFUSED : 0;
}

/*
 * The server reads the ring of the client (0) and writes its own (1); the
 * client does the opposite.
 */
static ssize_t
conn_recv(int fd, PglFd *f, void *buf, size_t count)
{
	PglConn    *c = &PGL_K->conns[f->idx];
	int			client = f->kind == PGL_FD_CONN_CLIENT;
	uint8_t    *ring = ring_of(f->idx, client);
	uint32_t   *headp = client ? &c->s2c_head : &c->c2s_head;
	uint32_t   *tailp = client ? &c->s2c_tail : &c->c2s_tail;
	int32_t    *peer_closed = client ? &c->server_closed : &c->client_closed;

	if (client)
	{
		int			status = __atomic_load_n(&c->connect_status, __ATOMIC_SEQ_CST);

		if (status != PGL_CONNECT_OK)
		{
			errno = connect_errno(status);
			return -1;
		}
	}
	/* the client can tell which process serves it */
	else if (load((uint32_t *) &c->server_pid) != (uint32_t) pgl_me->pid)
	{
		__atomic_store_n(&c->server_pid, pgl_me->pid, __ATOMIC_SEQ_CST);
		wake_client(c);
	}

	for (;;)
	{
		uint32_t	head = load(headp);
		uint32_t	avail = load(tailp) - head;

		if (avail > 0)
		{
			size_t		n = count < avail ? count : avail;
			uint32_t	pos = head & (PGL_RING_SIZE - 1);
			size_t		first = n < PGL_RING_SIZE - pos ? n : PGL_RING_SIZE - pos;

			/* not idle anymore: must be set before the bytes are taken */
			if (!client)
				__atomic_store_n(&c->server_idle, 0, __ATOMIC_SEQ_CST);
			memcpy(buf, ring + pos, first);
			memcpy((uint8_t *) buf + first, ring, n - first);
			__atomic_store_n(headp, head + n, __ATOMIC_SEQ_CST);
			wake_client(c);		/* there is room in the ring again */
			return n;
		}
		if (__atomic_load_n(peer_closed, __ATOMIC_SEQ_CST))
			return 0;			/* end of file */
		if (f->flags & PGL_FDF_NONBLOCK)
		{
			errno = EAGAIN;
			return -1;
		}
		if (kfd_wait(fd, POLLIN) < 0)
			return -1;
	}
}

static ssize_t
conn_send(int fd, PglFd *f, const void *buf, size_t count)
{
	PglConn    *c = &PGL_K->conns[f->idx];
	int			client = f->kind == PGL_FD_CONN_CLIENT;
	uint8_t    *ring = ring_of(f->idx, !client);
	uint32_t   *headp = client ? &c->c2s_head : &c->s2c_head;
	uint32_t   *tailp = client ? &c->c2s_tail : &c->s2c_tail;
	int32_t    *peer_closed = client ? &c->server_closed : &c->client_closed;

	if (client)
	{
		int			status = __atomic_load_n(&c->connect_status, __ATOMIC_SEQ_CST);

		if (status != PGL_CONNECT_OK)
		{
			errno = connect_errno(status);
			return -1;
		}
	}

	for (;;)
	{
		uint32_t	tail = load(tailp);
		uint32_t	space = PGL_RING_SIZE - (tail - load(headp));

		if (__atomic_load_n(peer_closed, __ATOMIC_SEQ_CST))
		{
			errno = EPIPE;
			return -1;
		}
		if (space > 0)
		{
			size_t		n = count < space ? count : space;
			uint32_t	pos = tail & (PGL_RING_SIZE - 1);
			size_t		first = n < PGL_RING_SIZE - pos ? n : PGL_RING_SIZE - pos;

			memcpy(ring + pos, buf, first);
			memcpy(ring, (const uint8_t *) buf + first, n - first);
			__atomic_store_n(tailp, tail + n, __ATOMIC_SEQ_CST);
			wake_client(c);
			return n;
		}
		if (f->flags & PGL_FDF_NONBLOCK)
		{
			errno = EAGAIN;
			return -1;
		}
		if (kfd_wait(fd, POLLOUT) < 0)
			return -1;
	}
}

/* ---------- read, write, close ---------- */

/*
 * These two take the place of libc's read() and write(): libpglitec.a comes
 * before libc when linking. (-Wl,--wrap cannot be used for them: they are
 * exported symbols.) Everything that is not a kernel descriptor goes to
 * readv() and writev(), which do what libc's read() and write() do.
 */
ssize_t		EMSCRIPTEN_KEEPALIVE
read(int fd, void *buf, size_t count)
{
	PglFd	   *f = kfd(fd);
	struct iovec iov = {.iov_base = buf,.iov_len = count};

	if (pgl_me)
		pgl_deliver_signals();
	if (!f)
		return readv(fd, &iov, 1);
	switch (f->kind)
	{
		case PGL_FD_PIPE_R:
			return pipe_read(fd, f, buf, count);
		case PGL_FD_CONN:
		case PGL_FD_CONN_CLIENT:
			return conn_recv(fd, f, buf, count);
	}
	errno = EBADF;
	return -1;
}

ssize_t		EMSCRIPTEN_KEEPALIVE
write(int fd, const void *buf, size_t count)
{
	PglFd	   *f = kfd(fd);
	struct iovec iov = {.iov_base = (void *) buf,.iov_len = count};

	if (pgl_me)
		pgl_deliver_signals();
	if (!f)
		return writev(fd, &iov, 1);
	switch (f->kind)
	{
		case PGL_FD_PIPE_W:
			return pipe_write(fd, f, buf, count);
		case PGL_FD_CONN:
		case PGL_FD_CONN_CLIENT:
			return conn_send(fd, f, buf, count);
	}
	errno = EBADF;
	return -1;
}

ssize_t
pgl_recv(int fd, void *buf, size_t n, int flags)
{
	PglFd	   *f = kfd(fd);

	(void) flags;
	if (!f || !IS_CONN(f))
	{
		errno = f ? ENOTCONN : ENOTSOCK;
		return -1;
	}
	return conn_recv(fd, f, buf, n);
}

ssize_t
pgl_send(int fd, const void *buf, size_t n, int flags)
{
	PglFd	   *f = kfd(fd);

	(void) flags;
	if (!f || !IS_CONN(f))
	{
		errno = f ? ENOTCONN : ENOTSOCK;
		return -1;
	}
	return conn_send(fd, f, buf, n);
}

int
pgl_close(int fd)
{
	PglFd	   *f;

	if (!IS_KFD(fd) || !pgl_me)
		return close(fd);
	pgl_klock();
	f = kfd(fd);
	if (!f)
	{
		pgl_kunlock();
		errno = EBADF;
		return -1;
	}
	kobj_unref(f);
	pgl_kunlock();
	return 0;
}

int
pgl_fcntl(int fd, int cmd,...)
{
	PglFd	   *f = kfd(fd);
	va_list		ap;
	int			arg;

	va_start(ap, cmd);
	arg = va_arg(ap, int);
	va_end(ap);

	if (!f)
	{
		if (IS_KFD(fd))
		{
			errno = EBADF;
			return -1;
		}
		return fcntl(fd, cmd, arg);
	}
	switch (cmd)
	{
		case F_GETFD:
			return (f->flags & PGL_FDF_CLOEXEC) ? FD_CLOEXEC : 0;
		case F_SETFD:
			f->flags = (f->flags & ~PGL_FDF_CLOEXEC) | ((arg & FD_CLOEXEC) ? PGL_FDF_CLOEXEC : 0);
			return 0;
		case F_GETFL:
			return O_RDWR | ((f->flags & PGL_FDF_NONBLOCK) ? O_NONBLOCK : 0);
		case F_SETFL:
			f->flags = (f->flags & ~PGL_FDF_NONBLOCK) | ((arg & O_NONBLOCK) ? PGL_FDF_NONBLOCK : 0);
			return 0;
	}
	errno = EINVAL;
	return -1;
}

/* ---------- sockets ---------- */

int
pgl_socket(int domain, int type, int protocol)
{
	PglKernel  *k = PGL_K;
	int			fd = -1;

	(void) domain;
	(void) protocol;
	pgl_klock();
	for (int i = 0; i < PGL_MAX_SOCKS; i++)
	{
		if (!k->socks[i].used)
		{
			k->socks[i].used = 1;
			k->socks[i].refs = 1;
			k->socks[i].listening = 0;
			k->socks[i].addrlen = 0;
			fd = kfd_new(PGL_FD_SOCK, i);
			if (fd < 0)
				k->socks[i].used = 0;
			else
			{
#ifdef SOCK_CLOEXEC
				if (type & SOCK_CLOEXEC)
					pgl_me->fds[fd - PGL_FD_BASE].flags |= PGL_FDF_CLOEXEC;
#endif
#ifdef SOCK_NONBLOCK
				if (type & SOCK_NONBLOCK)
					pgl_me->fds[fd - PGL_FD_BASE].flags |= PGL_FDF_NONBLOCK;
#endif
			}
			pgl_kunlock();
			return fd;
		}
	}
	pgl_kunlock();
	errno = ENFILE;
	return -1;
}

/* The address is kept: it is what connect() looks for */
int
pgl_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
	PglFd	   *f = kfd(fd);
	PglSock    *sock;

	if (!f || f->kind != PGL_FD_SOCK)
	{
		errno = EBADF;
		return -1;
	}
	if (!addr || len > PGL_SOCK_ADDR_LEN)
	{
		errno = EINVAL;
		return -1;
	}
	sock = &PGL_K->socks[f->idx];
	pgl_klock();
	memcpy(sock->addr, addr, len);
	sock->addrlen = len;
	pgl_kunlock();
	return 0;
}

int
pgl_listen(int fd, int backlog)
{
	PglFd	   *f = kfd(fd);

	(void) backlog;
	if (!f || f->kind != PGL_FD_SOCK)
	{
		errno = EBADF;
		return -1;
	}
	PGL_K->socks[f->idx].listening = 1;
	return 0;
}

/* connections look like local (Unix-domain) ones */
static void
fill_local_addr(struct sockaddr *addr, socklen_t *len)
{
	struct sockaddr_un un;

	if (!addr || !len)
		return;
	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	if (*len > sizeof(un))
		*len = sizeof(un);
	memcpy(addr, &un, *len);
	*len = sizeof(sa_family_t);
}

int
pgl_accept(int fd, struct sockaddr *addr, socklen_t *len)
{
	PglKernel  *k = PGL_K;
	PglFd	   *f = kfd(fd);

	if (!f || f->kind != PGL_FD_SOCK || !k->socks[f->idx].listening)
	{
		errno = EINVAL;
		return -1;
	}
	for (;;)
	{
		for (int i = 0; i < PGL_MAX_CONNS; i++)
		{
			PglConn    *c = &k->conns[i];
			int32_t		expected = PGL_CONN_PENDING;

			if (__atomic_compare_exchange_n(&c->state, &expected, PGL_CONN_OPEN, 0,
											__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			{
				int			cfd;

				pgl_klock();
				__atomic_store_n(&c->server_refs, 1, __ATOMIC_SEQ_CST);
				cfd = kfd_new(PGL_FD_CONN, i);
				pgl_kunlock();
				if (cfd < 0)
				{
					pgl_klock();
					__atomic_store_n(&c->server_refs, 0, __ATOMIC_SEQ_CST);
					__atomic_store_n(&c->server_closed, 1, __ATOMIC_SEQ_CST);
					wake_client(c);
					conn_free_if_done(c);
					pgl_kunlock();
					errno = EMFILE;
					return -1;
				}
				fill_local_addr(addr, len);
				return cfd;
			}
		}
		if (f->flags & PGL_FDF_NONBLOCK)
		{
			errno = EAGAIN;
			return -1;
		}
		if (kfd_wait(fd, POLLIN) < 0)
			return -1;
	}
}

/*
 * connect(): the socket becomes the client's end of a new connection.
 *
 * - To a Unix-domain address: the server is this server, if it listens on
 *   that address. The connection is queued for its accept(), as the ones
 *   of the frontend are.
 * - To an Internet address: the frontend opens a real socket and relays
 *   (pgl_host_connect()). As with a real non-blocking socket, the outcome
 *   comes later: poll() reports the socket writable, SO_ERROR tells.
 */
int
pgl_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	PglKernel  *k = PGL_K;
	PglFd	   *f = kfd(fd);
	PglConn    *c = NULL;
	int			idx = -1;
	int			local;

	if (!f)
	{
		errno = EBADF;
		return -1;
	}
	if (f->kind == PGL_FD_CONN_CLIENT)
	{
		int			status = __atomic_load_n(&k->conns[f->idx].connect_status, __ATOMIC_SEQ_CST);

		errno = status == PGL_CONNECT_OK ? EISCONN :
			status == PGL_CONNECT_PENDING ? EALREADY : connect_errno(status);
		return -1;
	}
	if (f->kind != PGL_FD_SOCK || !addr || len < sizeof(sa_family_t))
	{
		errno = EINVAL;
		return -1;
	}
	local = addr->sa_family == AF_UNIX;
	if (!local && addr->sa_family != AF_INET && addr->sa_family != AF_INET6)
	{
		errno = EAFNOSUPPORT;
		return -1;
	}

	pgl_klock();
	if (local)
	{
		int			found = 0;

		for (int i = 0; i < PGL_MAX_SOCKS && !found; i++)
			found = k->socks[i].used && k->socks[i].listening &&
				k->socks[i].addrlen == (int32_t) len &&
				memcmp(k->socks[i].addr, addr, len) == 0;
		if (!found)
		{
			pgl_kunlock();
			errno = ECONNREFUSED;
			return -1;
		}
	}
	for (int i = 0; i < PGL_MAX_CONNS; i++)
	{
		int32_t		expected = PGL_CONN_FREE;

		/* (the frontend takes connections the same way, without the lock) */
		if (__atomic_compare_exchange_n(&k->conns[i].state, &expected, PGL_CONN_SETUP, 0,
										__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
		{
			idx = i;
			break;
		}
	}
	if (idx < 0)
	{
		pgl_kunlock();
		errno = local ? EAGAIN : ENOBUFS;
		return -1;
	}
	c = &k->conns[idx];
	memset((char *) c + sizeof(c->state), 0, sizeof(*c) - sizeof(c->state));
	c->kind = local ? PGL_CONN_LOCAL : PGL_CONN_REMOTE;
	c->client_refs = 1;
	c->connect_status = local ? PGL_CONNECT_OK : PGL_CONNECT_PENDING;

	/* the socket is now that connection */
	if (--k->socks[f->idx].refs <= 0)
		k->socks[f->idx].used = 0;
	f->kind = PGL_FD_CONN_CLIENT;
	f->idx = idx;
	pgl_kunlock();

	if (local)
	{
		__atomic_store_n(&c->state, PGL_CONN_PENDING, __ATOMIC_SEQ_CST);
		pgl_wake_mask(k->accept_waiters);
		return 0;
	}

	__atomic_store_n(&c->state, PGL_CONN_OPEN, __ATOMIC_SEQ_CST);
	pgl_host_connect(idx, addr, len);
	if (f->flags & PGL_FDF_NONBLOCK)
	{
		errno = EINPROGRESS;
		return -1;
	}
	for (;;)
	{
		int			status = __atomic_load_n(&c->connect_status, __ATOMIC_SEQ_CST);

		if (status == PGL_CONNECT_OK)
			return 0;
		if (status != PGL_CONNECT_PENDING)
		{
			errno = connect_errno(status);
			return -1;
		}
		if (kfd_wait(fd, POLLOUT) < 0)
			return -1;			/* EINTR; the attempt goes on */
	}
}

int
pgl_getsockname(int fd, struct sockaddr *addr, socklen_t *len)
{
	(void) fd;
	fill_local_addr(addr, len);
	return 0;
}

int
pgl_getpeername(int fd, struct sockaddr *addr, socklen_t *len)
{
	(void) fd;
	fill_local_addr(addr, len);
	return 0;
}

int
pgl_setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen)
{
	(void) fd;
	(void) level;
	(void) optname;
	(void) optval;
	(void) optlen;
	return 0;
}

int
pgl_getsockopt(int fd, int level, int optname, void *restrict optval,
			   socklen_t *restrict optlen)
{
	PglFd	   *f = kfd(fd);
	int			value = 0;

	/* how a non-blocking connect() ended */
	if (f && f->kind == PGL_FD_CONN_CLIENT && level == SOL_SOCKET && optname == SO_ERROR)
	{
		int			status = __atomic_load_n(&PGL_K->conns[f->idx].connect_status, __ATOMIC_SEQ_CST);

		if (status < 0)
			value = connect_errno(status);
	}
	if (optval && optlen && *optlen >= sizeof(int))
	{
		*(int *) optval = value;
		*optlen = sizeof(int);
	}
	return 0;
}
