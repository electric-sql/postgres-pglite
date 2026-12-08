/*-------------------------------------------------------------------------
 *
 * pglitec_read.c
 *	  read() on the pipe on which a child watches the postmaster
 *
 * NOTES
 *    This read() takes the place of the one of libc: libpglitec.a comes
 *    before libc when linking, and it is also the read() exported to
 *    extensions. (-Wl,--wrap=read cannot be used: read is an exported
 *    symbol and the linker then finds nothing to export under that name.)
 *    Everything but the case below goes to readv(), which does what libc's
 *    read() does.
 *
 *    A child asks whether the postmaster is alive with a read() that does
 *    not block on the postmaster death pipe (PostmasterIsAlive()):
 *      - nothing to read (EAGAIN): the postmaster is alive
 *      - end of file: the postmaster is gone
 *    The child has no such pipe when every process has its own descriptor
 *    table (see pgl_close() in pglitec.c), so the answer is given here,
 *    by asking the frontend whether the postmaster process still exists.
 *
 *-------------------------------------------------------------------------
 */

#include <errno.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

/* the descriptor a child watches the postmaster with, -1 if none */
extern int	pgl_death_watch_fd;

/* answers whether the postmaster process exists; not set: it does */
typedef int (*pglite_postmaster_alive_t) (void);
static pglite_postmaster_alive_t pglite_postmaster_alive = NULL;

pglite_postmaster_alive_t EMSCRIPTEN_KEEPALIVE
pgl_set_postmaster_alive_fn(pglite_postmaster_alive_t alive_fn)
{
	pglite_postmaster_alive_t prev = pglite_postmaster_alive;

	pglite_postmaster_alive = alive_fn;
	return prev;
}

ssize_t EMSCRIPTEN_KEEPALIVE
read(int fd, void *buf, size_t count)
{
	struct iovec iov;

	if (fd >= 0 && fd == pgl_death_watch_fd)
	{
		if (pglite_postmaster_alive && !pglite_postmaster_alive())
			return 0;			/* end of file: the postmaster is gone */
		errno = EAGAIN;
		return -1;
	}
	iov.iov_base = buf;
	iov.iov_len = count;
	return readv(fd, &iov, 1);
}
