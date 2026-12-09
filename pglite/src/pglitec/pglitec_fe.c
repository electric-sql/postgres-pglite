/*
* Frontend helpers for libpq inside the server
*
* The libraries that carry libpq (libpqwalreceiver, dblink, postgres_fdw)
* are linked with libpq's own copies of the src/common and src/port
* functions, see build-pglite.sh. The frontend memory functions are left out
* there, because that file also defines palloc() and the code of these
* libraries must use the backend's. A few of the copies call the pg_*
* allocation functions and the frontend logging: they are here.
*
* Weak: this library is also linked into the frontend programs, which have
* the real ones.
*/
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

static void *pgl_fe_check(void *p) {
    if (!p) {
        fprintf(stderr, "out of memory\n");
        abort();
    }
    return p;
}

__attribute__((weak)) void *EMSCRIPTEN_KEEPALIVE pg_malloc(size_t size) {
    return pgl_fe_check(malloc(size ? size : 1));
}

__attribute__((weak)) void *EMSCRIPTEN_KEEPALIVE pg_malloc0(size_t size) {
    return pgl_fe_check(calloc(1, size ? size : 1));
}

__attribute__((weak)) void *EMSCRIPTEN_KEEPALIVE pg_malloc_extended(size_t size, int flags) {
    /* MCXT_ALLOC_NO_OOM 0x02, MCXT_ALLOC_ZERO 0x04 */
    void *p = (flags & 0x04) ? calloc(1, size ? size : 1) : malloc(size ? size : 1);
    return (flags & 0x02) ? p : pgl_fe_check(p);
}

__attribute__((weak)) void *EMSCRIPTEN_KEEPALIVE pg_realloc(void *ptr, size_t size) {
    return pgl_fe_check(realloc(ptr, size ? size : 1));
}

__attribute__((weak)) char *EMSCRIPTEN_KEEPALIVE pg_strdup(const char *in) {
    return pgl_fe_check(strdup(in));
}

__attribute__((weak)) void EMSCRIPTEN_KEEPALIVE pg_free(void *ptr) {
    free(ptr);
}

__attribute__((weak)) void EMSCRIPTEN_KEEPALIVE pg_log_generic_v(int level, int part, const char *fmt, va_list ap) {
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
}

__attribute__((weak)) void EMSCRIPTEN_KEEPALIVE pg_log_generic(int level, int part, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pg_log_generic_v(level, part, fmt, ap);
    va_end(ap);
}
