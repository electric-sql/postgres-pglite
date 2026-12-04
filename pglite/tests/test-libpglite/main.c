#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>
#include "pglite.h"

/*
int doPGlite(void) {
    int ret = pgl_setPGliteActive(1);
    printf("%d\n", ret);
}
*/

int printcwd(void) {
    char cwd[4096];

    if (getcwd(cwd, sizeof cwd) != NULL)
        printf("%s\n", cwd);
    else
        perror("getcwd");

    return 0;
}

int main(void) {
    void *handle = dlopen("/home/tdr/install/libpglite/lib/libpglite.so", RTLD_NOW);
    if (!handle) {
        fprintf(stderr, "%s\n", dlerror());
        return 99;
    }

    dlerror();  // Clear any prior error
    printf("Loading lib\n");
    int (*pgl_setPGliteActive)(int) = (int (*)(int)) dlsym(handle, "pgl_setPGliteActive");
    const char *error = dlerror();
    if (error) {
        fprintf(stderr, "%s\n", error);
        dlclose(handle);
        return 1;
    }

    printf("%d\n", pgl_setPGliteActive(1));
    printf("%d\n", pgl_setPGliteActive(0));

    dlclose(handle);
    printcwd();
//    doPGlite();
    return 0;
}

