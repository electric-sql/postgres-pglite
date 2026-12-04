#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>
#include "pglite.h"

ssize_t pglite_read(void *buffer, size_t max_length) {
    return 0;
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
    pglite_main(argc, args);
    pgl_startPGlite();
    return 0;
}

