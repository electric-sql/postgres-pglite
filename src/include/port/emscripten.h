#ifndef I_WASM
#define I_WASM

// #include "port/wasm_common.h"

#define WAIT_USE_POLL 1

#define HAVE_LINUX_EIDRM_BUG

#define PLATFORM_DEFAULT_WAL_SYNC_METHOD	WAL_SYNC_METHOD_FDATASYNC

#define COPY_OFF
#define PGDLLIMPORT
#define PG_FORCE_DISABLE_INLINE

#ifdef __PGLITE_MULTI__
/*
 * wasm-opt removes atomic.fence, which is what __atomic_thread_fence()
 * compiles to: pg_memory_barrier() would do nothing. Processes really run
 * at the same time here, and without the barrier a latch can miss its
 * wake-up (SetLatch() against WaitEventSetWait()). A locked instruction is
 * a full barrier too, and it is kept.
 */
static inline void
pgl_memory_barrier(void)
{
	static int	word;

	(void) __atomic_exchange_n(&word, 1, __ATOMIC_SEQ_CST);
}
#define pg_memory_barrier_impl()	pgl_memory_barrier()
#endif

#endif // I_WASM
