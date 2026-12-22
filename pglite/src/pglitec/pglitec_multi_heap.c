/*-------------------------------------------------------------------------
 *
 * pglitec_multi_heap.c
 *	  Multi-process PGlite: keep the heap of a process inside its memory
 *
 * Linked with -Wl,--wrap=sbrk: every call to sbrk(), including the ones
 * made by malloc, lands here first.
 *
 * Each process owns a part of the common memory (see pglitec_multi.h). The
 * stock sbrk() only checks against the size of the whole memory, so a
 * growing heap would silently run into the memory of the next process.
 * Here it fails with ENOMEM instead: malloc() returns NULL and Postgres
 * reports "out of memory".
 *
 *-------------------------------------------------------------------------
 */
#include <errno.h>
#include <stdint.h>
#include <unistd.h>

#include <emscripten/emscripten.h>

extern void *__real_sbrk(intptr_t increment);
extern void pgl_heap_grew(uintptr_t end);

/* first address the heap may not use; 0 = no limit */
static uintptr_t pgl_heap_limit = 0;

uintptr_t
pgl_set_heap_limit(uintptr_t limit)
{
	uintptr_t	prev = pgl_heap_limit;

	pgl_heap_limit = limit;
	return prev;
}

void *
__wrap_sbrk(intptr_t increment)
{
	void	   *result;

	if (pgl_heap_limit != 0 && increment > 0)
	{
		uintptr_t	cur = (uintptr_t) __real_sbrk(0);

		if (cur > pgl_heap_limit ||
			(uintptr_t) increment > pgl_heap_limit - cur)
		{
			errno = ENOMEM;
			return (void *) -1;
		}
	}
	result = __real_sbrk(increment);
	/* remember how much of our memory is not zero anymore */
	if (increment > 0 && result != (void *) -1)
		pgl_heap_grew((uintptr_t) result + increment);
	return result;
}
