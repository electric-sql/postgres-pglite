#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "pglite.h"

/* data waiting to be read by the backend (frontend -> backend) */
static const unsigned char *fe_data = NULL;
static size_t fe_length = 0;
static size_t fe_offset = 0;

/* the backend reads the pending frontend data through this callback */
ssize_t pglite_read(void *buffer, size_t max_length) {
    size_t length = fe_length - fe_offset;
    if (length > max_length)
        length = max_length;
    memcpy(buffer, fe_data + fe_offset, length);
    fe_offset += length;
    return length;
}

/*
 * Send a wire protocol message to the backend and let it process it.
 * Same idea as execProtocolRawSync() in packages/pglite/src/pglite.ts
 */
static void exec_protocol(const unsigned char *message, size_t length) {
    fe_data = message;
    fe_length = length;
    fe_offset = 0;

    while (fe_offset < fe_length || pq_buffer_remaining_data() > 0) {
        if (PostgresMainLoopOnce() == PGLITE_EXIT_DONE)
            break; /* the backend has exited */
    }
}

/*
 * Close the database in an orderly manner, see close() in packages/pglite/src/pglite.ts
 */
static void close_db(void) {
    /* Terminate message, same as serialize.end(): 'X' + int32 length (4) */
    static const unsigned char end_message[] = { 'X', 0, 0, 0, 4 };

    /*
     * PGlite is not active anymore: Terminate makes the backend shut down via proc_exit(0).
     * proc_exit() runs the shutdown callbacks (shutdown checkpoint etc.), then calls exit(),
     * which libpglite turns into a return to us instead of terminating the process.
     */
    pgl_setPGliteActive(0);
    exec_protocol(end_message, sizeof(end_message));

    if (pgl_has_exited())
        printf("\nbackend exited with status %d\n", pgl_get_exit_status());
    else
        printf("\nbackend did not exit!\n");
}

ssize_t pglite_write(void *buffer, size_t length) {
    return length;
}

int doPGlite(void) {
    int ret = pgl_setPGliteActive(1);
    printf("%d\n", ret);
}


int printcwd(void) {
    char cwd[4096];

    if (getcwd(cwd, sizeof cwd) != NULL)
        printf("Current working directory: %s\n", cwd);
    else
        perror("getcwd");

    return 0;
}

char *args[] = {
    "./postgres",
    "--single", // selects single-user mode (must be first argument)
    "-F", // turn fsync off
    "-O", // allow system table structure changes
    "-j", // do not use newline as interactive query delimiter
    "-c",
    "search_path=public",
    "-c",
    "exit_on_error=false",
    "-c",
    "log_checkpoints=false",
    "-c",
    "max_worker_processes=0",
    "-c",
    "max_parallel_workers=0",
    "-c",
    "max_parallel_workers_per_gather=0",
    "-c",
    "io_method=sync",
    "-c",
    "max_parallel_maintenance_workers=0",
    "-D",
    "./pgdata",
    "postgres",
    NULL
};

int argc = sizeof(args) / sizeof(args[0]) - 1;   /* don't count the NULL */

int main(void) {
    printcwd();
    int ret = pgl_setPGliteActive(1);
    printf("%d\n", ret);
    pgl_set_rw_cbs(&pglite_read, &pglite_write);
    putc(EOF, stdin);
    ret = pglite_main(argc, args);
    if (ret != PGLITE_EXIT_ALIVE) {
        printf("pglite_main failed: %d\n", ret);
        return 1;
    }
    pgl_startPGlite();
    close_db();
    printf("host application still running after closing the database\n");
    return pgl_has_exited() && pgl_get_exit_status() == 0 ? 0 : 1;
}

