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
 *   sockets      the listening socket of the postmaster
 *   connections  what accept() returns: a client connection. The client is
 *                the frontend, which queues a connection and exchanges
 *                bytes through two rings in the kernel area (kernel.ts).
 *
 * Their descriptors are numbers above PGL_FD_BASE kept in the process
 * table, so that a child can inherit the ones of its parent, as after
 * fork(). read(), write(), close(), poll()... send those numbers here and
 * everything else to libc.
 *
 * Outgoing connections (connect()) are refused for now.
 *
 *-------------------------------------------------------------------------
 */
#include <errno.h>
#include <fcntl.h>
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

static void
wake_client(PglConn *c)
{
	__atomic_fetch_add(&c->client_wake, 1, __ATOMIC_SEQ_CST);
	__builtin_wasm_memory_atomic_notify(&c->client_wake, 1);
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
					/* the client frees the connection when it sees this */
					__atomic_store_n(&c->server_closed, 1, __ATOMIC_SEQ_CST);
					wake_client(c);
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
				if (closed || load(&c->s2c_tail) - load(&c->s2c_head) < PGL_RING_SIZE)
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

/* ---------- client connections ---------- */

static ssize_t
conn_recv(int fd, PglFd *f, void *buf, size_t count)
{
	PglConn    *c = &PGL_K->conns[f->idx];
	uint8_t    *ring = ring_of(f->idx, 0);

	/* the client can tell which process serves it */
	if (load((uint32_t *) &c->server_pid) != (uint32_t) pgl_me->pid)
	{
		__atomic_store_n(&c->server_pid, pgl_me->pid, __ATOMIC_SEQ_CST);
		wake_client(c);
	}

	for (;;)
	{
		uint32_t	head = load(&c->c2s_head);
		uint32_t	avail = load(&c->c2s_tail) - head;

		if (avail > 0)
		{
			size_t		n = count < avail ? count : avail;
			uint32_t	pos = head & (PGL_RING_SIZE - 1);
			size_t		first = n < PGL_RING_SIZE - pos ? n : PGL_RING_SIZE - pos;

			/* not idle anymore: must be set before the bytes are taken */
			__atomic_store_n(&c->server_idle, 0, __ATOMIC_SEQ_CST);
			memcpy(buf, ring + pos, first);
			memcpy((uint8_t *) buf + first, ring, n - first);
			__atomic_store_n(&c->c2s_head, head + n, __ATOMIC_SEQ_CST);
			wake_client(c);		/* there is room in the ring again */
			return n;
		}
		if (__atomic_load_n(&c->client_closed, __ATOMIC_SEQ_CST))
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
	uint8_t    *ring = ring_of(f->idx, 1);

	for (;;)
	{
		uint32_t	tail = load(&c->s2c_tail);
		uint32_t	space = PGL_RING_SIZE - (tail - load(&c->s2c_head));

		if (__atomic_load_n(&c->client_closed, __ATOMIC_SEQ_CST))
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
			__atomic_store_n(&c->s2c_tail, tail + n, __ATOMIC_SEQ_CST);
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
	if (!f || f->kind != PGL_FD_CONN)
	{
		errno = ENOTSOCK;
		return -1;
	}
	return conn_recv(fd, f, buf, n);
}

ssize_t
pgl_send(int fd, const void *buf, size_t n, int flags)
{
	PglFd	   *f = kfd(fd);

	(void) flags;
	if (!f || f->kind != PGL_FD_CONN)
	{
		errno = ENOTSOCK;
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

int
pgl_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
	(void) addr;
	(void) len;
	if (!kfd(fd))
	{
		errno = EBADF;
		return -1;
	}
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
					__atomic_store_n(&c->server_refs, 0, __ATOMIC_SEQ_CST);
					__atomic_store_n(&c->server_closed, 1, __ATOMIC_SEQ_CST);
					wake_client(c);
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

int
pgl_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	(void) fd;
	(void) addr;
	(void) len;
	errno = ECONNREFUSED;
	return -1;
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
	(void) fd;
	(void) level;
	(void) optname;
	if (optval && optlen && *optlen >= sizeof(int))
	{
		*(int *) optval = 0;
		*optlen = sizeof(int);
	}
	return 0;
}
