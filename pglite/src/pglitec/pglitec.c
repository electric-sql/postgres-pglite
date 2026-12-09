/*-------------------------------------------------------------------------
 *
 * pglitec.c
 *	  PGlite libc overrides
 *
 *
 *
 * NOTES
 *    this file contains "libc" function wrappers for PGlite, as well as 
 *    other flags used by PostgreSQL and needed by PGlite. These are 
 *    needed in order to emulate some system calls related to sockets, 
 *    user management etc.
 *
 *-------------------------------------------------------------------------
 */

#include <unistd.h>
#include <stdio.h>
#include <sys/shm.h>
#include <errno.h>
#include <time.h>
#include <pwd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <setjmp.h>
#include <string.h>
#include <stdlib.h>
#include <limits.h>
#include <fcntl.h>
#include <dirent.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <utime.h>
#include <libtar.h>

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
// TODO: an include for libpglite
#endif

volatile int is_pglite_active = 0;

void EMSCRIPTEN_KEEPALIVE clear_setitimer(void) {
    struct itimerval zero = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &zero, NULL);
}

int pgl_setPGliteActive(int newValue) {
	int current = is_pglite_active;
	is_pglite_active = newValue;
    if (newValue == 0) {
        clear_setitimer();
    }
	return current;
}

/* ========== Top level exception handling ==========
*
* In Postgres, the top level sigsetjmp handles exceptions encountered during executions
* In PGlite, we handle the top level sigsetjmp manually by exiting on the corresponding longjmp 
* with a predefined exit code (POSTGRES_MAIN_LONGJMP). We only need to override the longjmp 
* because setjmp already behaves as expected.
* This keeps the code changes cleaner.
*/

#define POSTGRES_MAIN_LONGJMP 100

volatile sigjmp_buf	postgresmain_sigjmp_buf;

volatile bool ignore_till_sync = false;
volatile bool send_ready_for_query = false;

/*
* This wraps the libc longjmp() to enable us to intercept and handle the main longjmp manually
*/
void EMSCRIPTEN_KEEPALIVE pgl_longjmp(jmp_buf env, int val) {
    if (is_pglite_active && memcmp(env, (void*)postgresmain_sigjmp_buf, sizeof(jmp_buf)) == 0) {
        exit(POSTGRES_MAIN_LONGJMP);
    }
    longjmp(env, val);
}

// emscripten defines siglongjmp as longjmp
void EMSCRIPTEN_KEEPALIVE pgl_siglongjmp(sigjmp_buf env, int val) {
    pgl_longjmp(env, val);
}

/* ========== Process handling functions ==========
*
* We wrap some process handling functions to emulate 
* the behavior of an OS when instantiating a new process.
* This is not available in emscripten atm, so we handle it manually
* See pglite.ts in the frontend on how we emulate this instantiation.
*/
typedef ssize_t (*pglite_system_t)(const char *command);
pglite_system_t pglite_system = NULL;

void EMSCRIPTEN_KEEPALIVE
pgl_set_system_fn(pglite_system_t system_fn) {
    pglite_system = system_fn;
}

int EMSCRIPTEN_KEEPALIVE
pgl_system(const char *command) {
    if (pglite_system) {
        return pglite_system(command);
    }
    // if pglite_system is not set, we assume we cannot exec that command and return != 0
    // we could also just call system() and let it crash, but this leads to some stderr messages on Windows
    return 123;
}

typedef FILE* (*pglite_popen_t)(const char *command, const char *mode);
pglite_popen_t pglite_popen = NULL;

void EMSCRIPTEN_KEEPALIVE
pgl_set_popen_fn(pglite_popen_t popen_fn) {
    pglite_popen = popen_fn;
}

FILE* EMSCRIPTEN_KEEPALIVE
pgl_popen(const char *command, const char *mode) {
    if (pglite_popen) {
        return pglite_popen(command, mode);
    }
    return popen(command, mode);
}

typedef int (*pglite_pclose_t)(FILE* stream);
pglite_pclose_t pglite_pclose = NULL;

void EMSCRIPTEN_KEEPALIVE
pgl_set_pclose_fn(pglite_pclose_t pclose_fn) {
    pglite_pclose = pclose_fn;
}

int EMSCRIPTEN_KEEPALIVE
pgl_pclose(FILE* stream) {
    if (pglite_pclose) {
        return pglite_pclose(stream);
    }
    return pclose(stream);
}

/* ========== User related functions ==========
*
* PostgreSQL code expects the current user to fulfill certain criteria to be allowed to run the process, otherwise it exits. 
* This is irrelevant in WASM/emscripten, so we fake the expected data to match what Postgres wants.
*/

#define PGLITE_UID 123

uid_t EMSCRIPTEN_KEEPALIVE
pgl_geteuid(void) {
    return PGLITE_UID;
}

uid_t EMSCRIPTEN_KEEPALIVE
pgl_getuid(void) {
    return PGLITE_UID;
}

struct passwd* EMSCRIPTEN_KEEPALIVE
pgl_getpwuid(uid_t uid) {
    static struct passwd pw;
    static char name[] = "postgres";
    static char passwd[] = "x";
    static char gecos[] = "Static User";
    static char dir[] = "/home/postgres";
    static char shell[] = "/bin/sh";

    pw.pw_name   = name;
    pw.pw_passwd = passwd;
    pw.pw_uid    = uid;
    pw.pw_gid    = uid;
    pw.pw_gecos  = gecos;
    pw.pw_dir    = dir;
    pw.pw_shell  = shell;

    return &pw;
}

/* ========== atexit functions ==========
*
* atexit registered functions provide important functionality in Postgres
* we need to be able to run them when closing PGlite.
*/
#define MAX_ATEXIT_FUNCS 32

static void (*atexit_funcs[MAX_ATEXIT_FUNCS])(void);
static int atexit_func_count = 0;

int EMSCRIPTEN_KEEPALIVE pgl_atexit(void (*function)(void)) {
    if (atexit_func_count >= MAX_ATEXIT_FUNCS) {
        // According to the C standard, atexit returns nonzero on failure.
        return -1;
    }
    atexit_funcs[atexit_func_count++] = function;
    return 0;
}

void EMSCRIPTEN_KEEPALIVE pgl_run_atexit_funcs(void) {
    // Call in reverse registration order
    for (int i = atexit_func_count - 1; i >= 0; --i) {
        if (atexit_funcs[i]) {
            atexit_funcs[i]();
        }
    }
    atexit_func_count = 0;
}

/* ========== streams functions ==========
*
* initdb communicates with postgres via stdin<->stdout redirection
* we need to handle this manually mainly because we're also handling processes manually
*/

FILE* pgl_stdin = NULL;
FILE* pgl_stdout = NULL;

/*
* we override exit() to make sure we cleanup the stdin/stdout file descriptors
*/
void EMSCRIPTEN_KEEPALIVE
pgl_exit(int status) {
    if (pgl_stdin != NULL) {
        fclose(pgl_stdin);
        pgl_stdin = NULL;
    }
    if (pgl_stdout != NULL) {
        fflush(pgl_stdout);
        fclose(pgl_stdout);
        pgl_stdout = NULL;
    }
    optind = 1;
    exit(status);
}

/*
* Overrides freopen() libc function to allow initdb<->PGlite comm via standard streams (see initdb.ts in frontend)
*/
FILE * EMSCRIPTEN_KEEPALIVE
pgl_freopen(const char *pathname, const char *mode, int streamid) {
    if (streamid == 0) {
        pgl_stdin = freopen(pathname, mode, stdin);
        return pgl_stdin;
    }
    if (streamid == 1) {
        pgl_stdout = freopen(pathname, mode, stdout);
        return pgl_stdout;
    }
    if (streamid == 2) {
        return freopen(pathname, mode, stderr);
    }
    return NULL;
}

// ============ SHM ===============

typedef struct ShmSegment {
    int shmid;
    key_t key;
    size_t size;
    void *addr;
    int shmflg;
    struct ShmSegment *next;
} ShmSegment;

static ShmSegment *shm_list = NULL;
static unsigned int next_shmid = 1;

// shmget replacement
int EMSCRIPTEN_KEEPALIVE
pgl_shmget(key_t key, size_t size, int shmflg) {
    ShmSegment *seg = shm_list;

    // Search for existing segment
    while (seg) {
        if (seg->key == key) return seg->shmid;
        seg = seg->next;
    }

    // If IPC_CREAT is set, create new segment
    if (shmflg & IPC_CREAT) {
        int pagesize = getpagesize();
        while (pagesize < size) pagesize += pagesize;
        void *mem = malloc(pagesize);
        if (!mem) {
            errno = ENOMEM;
            return -1;
        }

        ShmSegment *new_seg = malloc(sizeof(ShmSegment));
        if (!new_seg) {
            free(mem);
            errno = ENOMEM;
            return -1;
        }

        new_seg->shmid = next_shmid++;
        new_seg->key = key;
        new_seg->size = size;
        new_seg->addr = mem;
        new_seg->shmflg = shmflg;
        new_seg->next = shm_list;
        shm_list = new_seg;

        return new_seg->shmid;
    }

    errno = ENOENT;
    return -1;
}

// shmat replacement
void EMSCRIPTEN_KEEPALIVE
*pgl_shmat(int shmid, const void *shmaddr, int shmflg) {
    ShmSegment *seg = shm_list;

    while (seg) {
        if (seg->shmid == shmid) {
            return seg->addr;
        }
        seg = seg->next;
    }

    errno = EINVAL;
    return (void *)-1;
}

// shmdt replacement
int EMSCRIPTEN_KEEPALIVE
pgl_shmdt(const void *shmaddr) {
    ShmSegment *seg = shm_list;

    while (seg) {
        if (seg->addr == shmaddr) {
            return 0;
        }
        seg = seg->next;
    }

    errno = EINVAL;
    return -1;
}

// shmctl replacement
int EMSCRIPTEN_KEEPALIVE
pgl_shmctl(int shmid, int cmd, struct shmid_ds *buf) {
    ShmSegment *seg = shm_list;
    ShmSegment *prev = NULL;

    while (seg) {
        if (seg->shmid == shmid) {
            if (cmd == IPC_RMID) {
                free(seg->addr);
                if (prev) prev->next = seg->next;
                else shm_list = seg->next;
                free(seg);
                return 0;
            } else if (cmd == IPC_STAT && buf != NULL) {
                buf->shm_segsz = seg->size;
                buf->shm_perm.__key = seg->key;
                buf->shm_nattch = 0;
                buf->shm_atime = buf->shm_dtime = buf->shm_ctime = time(NULL);
                return 0;
            } else if (cmd == IPC_SET && buf != NULL) {
                seg->size = buf->shm_segsz;
                return 0;
            } else {
                fprintf(stderr, "pglitec: shmctl: no such cmd %d\n", cmd);
                errno = EINVAL;
                return -1;
            }
        }
        prev = seg;
        seg = seg->next;
    }

    fprintf(stderr, "pglitec: shmctl: no such segment %d\n", shmid);
    errno = EINVAL;
    return -1;
}

/* ========== MMAP/MUNMAP ==========
 * Dummy munmap implementation for emscripten.
 * Emscripten's munmap can corrupt unrelated files in MEMFS,
 * so we just return success without doing anything.
 * Memory will be reclaimed when the WASM instance terminates.
 */
int EMSCRIPTEN_KEEPALIVE
pgl_munmap(void *addr, size_t length) {
    (void)addr;
    (void)length;
    // dummy
    return 0;
}

/* ============ SOCKET EMULATION =============
*
* To exchange data between the backend (Postgres) and frontend (JS part of PGlite),
* we emulate a socket by overriding the following libc functions.
*/

int pgl_socket(int domain, int type, int protocol) {
    return 10;
}

/* 
* read FROM JS
* Callback used for reading data from the frontend
*/
typedef ssize_t (*pgl_read_t)(void *buffer, size_t max_length);
pgl_read_t pgl_read = NULL;

/* write TO JS
* Callback used for writing data to the frontend
*/
typedef ssize_t (*pgl_write_t)(void *buffer, size_t length);
pgl_write_t pgl_write = NULL;

/*
* Set the above callbacks
*/
void EMSCRIPTEN_KEEPALIVE
pgl_set_rw_cbs(pgl_read_t read_cb, pgl_write_t write_cb) {
    pgl_read = read_cb;
    pgl_write = write_cb;
}

int EMSCRIPTEN_KEEPALIVE pgl_fcntl(int __fd, int __cmd, ...) {
	// dummy 
	return 0;
}

int EMSCRIPTEN_KEEPALIVE pgl_setsockopt(int __fd, int __level, int __optname,
	const void *__optval, socklen_t __optlen) {
	// dummy 
	return 0;
}

int EMSCRIPTEN_KEEPALIVE pgl_getsockopt(int __fd, int __level, int __optname,
	void *__restrict __optval,
	socklen_t *__restrict __optlen) {
	// dummy 
	return 0;
}

int EMSCRIPTEN_KEEPALIVE pgl_getsockname(int __fd, struct sockaddr * __addr,
	socklen_t *__restrict __len) {
	// dummy 
	return 0;
}

/*
* Overrides the recv() libc function
*/

ssize_t EMSCRIPTEN_KEEPALIVE pgl_recv(int __fd, void *__buf, size_t __n, int __flags) {
	ssize_t got = pgl_read(__buf, __n);
	return got;
}

/*
* Overrides the send() libc function
*/

ssize_t EMSCRIPTEN_KEEPALIVE pgl_send(int __fd, const void *__buf, size_t __n, int __flags) {
	ssize_t wrote = pgl_write(__buf, __n);
	return wrote;
}

int EMSCRIPTEN_KEEPALIVE pgl_connect(int socket, const struct sockaddr *address, socklen_t address_len) {
	// dummy
	return 0;
}

struct pollfd {
    int   fd;         /* file descriptor */
    short events;     /* requested events */
	short revents;    /* returned events */
};

int EMSCRIPTEN_KEEPALIVE pgl_poll(struct pollfd fds[], ssize_t nfds, int timeout) {
    // dummy
	return nfds;
}

/* ========== tar ==========
*
* Tarballs of a directory tree (dumpDataDir/loadDataDir, the initdb result, ICU data, extension bundles)
* are created and unpacked with libtar (https://github.com/tklauser/libtar).
* libtar is built to a side module by the pglite-builder image and shipped inside the pglite package,
* we load it on first use.
*
* libtar takes care of the archive format. Two things we do ourselves, because they are what makes it fast:
* - the archive is not a file: it is streamed in big chunks to/from a callback given by the frontend
*   (libtar lets us replace open/close/read/write on the archive, see tartype_t)
* - the content of regular files is copied in chunks as big as possible, straight between the file and
*   the archive buffer, instead of libtar's block (512 bytes) at a time
*
* pgl_tar_create and pgl_tar_extract return 0 on success and an errno value on failure.
*/
#define PGL_LIBTAR_PATH "/pglite/lib/libtar.so"
#define PGL_TAR_BUFFER_SIZE (1024 * 1024)

/*
* When creating a tarball: receives the next `length` bytes of it, returns `length`.
* When unpacking a tarball: fills `data` with up to `length` bytes of it, returns their number, 0 at the end.
*/
typedef int (*pgl_tar_cb_t)(char *data, int length);

static struct {
    void *handle;
    int (*tar_open)(TAR **t, const char *pathname, tartype_t *type, int oflags, int mode, int options);
    int (*tar_close)(TAR *t);
    int (*tar_append_eof)(TAR *t);
    int (*tar_extract_file)(TAR *t, char *realname);
    int (*th_read)(TAR *t);
    int (*th_write)(TAR *t);
    void (*th_set_from_stat)(TAR *t, struct stat *s);
    void (*th_set_path)(TAR *t, const char *pathname);
    void (*th_set_link)(TAR *t, const char *linkname);
    char *(*th_get_pathname)(TAR *t);
    mode_t (*th_get_mode)(TAR *t);
    int (*oct_to_int)(char *oct);
    size_t (*oct_to_size)(char *oct);
    int (*mkdirhier)(char *path);
} pgl_libtar;

static int
pgl_libtar_load(void) {
    if (pgl_libtar.handle != NULL)
        return 0;

    void *handle = dlopen(PGL_LIBTAR_PATH, RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL) {
        fprintf(stderr, "pglite: could not load %s: %s\n", PGL_LIBTAR_PATH, dlerror());
        return ELIBACC;
    }

    int missing = 0;
#define PGL_LIBTAR_SYM(name) missing |= (pgl_libtar.name = dlsym(handle, #name)) == NULL
    PGL_LIBTAR_SYM(tar_open);
    PGL_LIBTAR_SYM(tar_close);
    PGL_LIBTAR_SYM(tar_append_eof);
    PGL_LIBTAR_SYM(tar_extract_file);
    PGL_LIBTAR_SYM(th_read);
    PGL_LIBTAR_SYM(th_write);
    PGL_LIBTAR_SYM(th_set_from_stat);
    PGL_LIBTAR_SYM(th_set_path);
    PGL_LIBTAR_SYM(th_set_link);
    PGL_LIBTAR_SYM(th_get_pathname);
    PGL_LIBTAR_SYM(th_get_mode);
    PGL_LIBTAR_SYM(oct_to_int);
    PGL_LIBTAR_SYM(oct_to_size);
    PGL_LIBTAR_SYM(mkdirhier);
#undef PGL_LIBTAR_SYM
    if (missing) {
        fprintf(stderr, "pglite: %s is missing expected symbols\n", PGL_LIBTAR_PATH);
        dlclose(handle);
        return ELIBBAD;
    }

    pgl_libtar.handle = handle;
    return 0;
}

static int
pgl_tar_errno(void) {
    return errno != 0 ? errno : EIO;
}

/*
* The archive, as libtar sees it: one buffer that is flushed to (when creating) or refilled from
* (when unpacking) the callback. There is only ever one archive open.
*/
static struct {
    pgl_tar_cb_t cb;
    char *data;
    size_t length;   /* number of valid bytes in data */
    size_t position; /* when unpacking: the next byte to hand out */
    int eof;
} pgl_tar_io;

static int
pgl_tar_io_flush(void) {
    if (pgl_tar_io.length > 0) {
        if (pgl_tar_io.cb(pgl_tar_io.data, (int) pgl_tar_io.length) != (int) pgl_tar_io.length) {
            errno = EIO;
            return -1;
        }
        pgl_tar_io.length = 0;
    }
    return 0;
}

/* returns the number of bytes now available, 0 at the end of the archive, -1 on error */
static int
pgl_tar_io_fill(void) {
    if (pgl_tar_io.position < pgl_tar_io.length)
        return (int) (pgl_tar_io.length - pgl_tar_io.position);
    if (pgl_tar_io.eof)
        return 0;

    int length = pgl_tar_io.cb(pgl_tar_io.data, PGL_TAR_BUFFER_SIZE);
    if (length < 0 || length > PGL_TAR_BUFFER_SIZE) {
        errno = EIO;
        return -1;
    }
    if (length == 0)
        pgl_tar_io.eof = 1;
    pgl_tar_io.position = 0;
    pgl_tar_io.length = length;
    return length;
}

static int
pgl_tar_io_open(const char *pathname, int oflags, ...) {
    pgl_tar_io.data = malloc(PGL_TAR_BUFFER_SIZE);
    if (pgl_tar_io.data == NULL)
        return -1;
    pgl_tar_io.length = 0;
    pgl_tar_io.position = 0;
    pgl_tar_io.eof = 0;
    return 0; /* libtar wants a file descriptor, we have no use for it */
}

static int
pgl_tar_io_close(int fd) {
    free(pgl_tar_io.data);
    pgl_tar_io.data = NULL;
    return 0;
}

static ssize_t
pgl_tar_io_read(int fd, void *buffer, size_t length) {
    size_t done = 0;
    while (done < length) {
        int available = pgl_tar_io_fill();
        if (available < 0)
            return -1;
        if (available == 0)
            break;
        size_t chunk = length - done < (size_t) available ? length - done : (size_t) available;
        memcpy((char *) buffer + done, pgl_tar_io.data + pgl_tar_io.position, chunk);
        pgl_tar_io.position += chunk;
        done += chunk;
    }
    return (ssize_t) done;
}

static ssize_t
pgl_tar_io_write(int fd, const void *buffer, size_t length) {
    size_t done = 0;
    while (done < length) {
        if (pgl_tar_io.length == PGL_TAR_BUFFER_SIZE && pgl_tar_io_flush() != 0)
            return -1;
        size_t space = PGL_TAR_BUFFER_SIZE - pgl_tar_io.length;
        size_t chunk = length - done < space ? length - done : space;
        memcpy(pgl_tar_io.data + pgl_tar_io.length, (const char *) buffer + done, chunk);
        pgl_tar_io.length += chunk;
        done += chunk;
    }
    return (ssize_t) length;
}

static tartype_t pgl_tar_type = { pgl_tar_io_open, pgl_tar_io_close, pgl_tar_io_read, pgl_tar_io_write };

/* how many bytes follow `size` bytes of content to complete the last block */
static size_t
pgl_tar_padding(size_t size) {
    return (T_BLOCKSIZE - size % T_BLOCKSIZE) % T_BLOCKSIZE;
}

/*
* Appends one file, directory or symbolic link.
* This is libtar's tar_append_file(), minus the detection of hard links (which keeps every inode
* of the tree in a hash) and with the content of the file read straight into the archive buffer.
*/
static int
pgl_tar_append_file(TAR *t, const char *realname, const char *savename, struct stat *st) {
    free(t->th_buf.gnu_longname);
    free(t->th_buf.gnu_longlink);
    memset(&(t->th_buf), 0, sizeof(struct tar_header));
    pgl_libtar.th_set_from_stat(t, st);
    pgl_libtar.th_set_path(t, savename);

    if (S_ISLNK(st->st_mode)) {
        char target[PATH_MAX];
        ssize_t length = readlink(realname, target, sizeof(target) - 1);
        if (length < 0)
            return -1;
        target[length] = '\0';
        pgl_libtar.th_set_link(t, target);
    }

    if (pgl_libtar.th_write(t) != 0)
        return -1;

    if (!S_ISREG(st->st_mode) || st->st_size == 0)
        return 0;

    int fd = open(realname, O_RDONLY);
    if (fd < 0)
        return -1;

    int result = 0;
    size_t left = (size_t) st->st_size;
    while (left > 0) {
        if (pgl_tar_io.length == PGL_TAR_BUFFER_SIZE && pgl_tar_io_flush() != 0) {
            result = -1;
            break;
        }
        size_t space = PGL_TAR_BUFFER_SIZE - pgl_tar_io.length;
        ssize_t length = read(fd, pgl_tar_io.data + pgl_tar_io.length, left < space ? left : space);
        if (length <= 0) {
            /* the header says there is more, we can not take that back */
            if (length == 0)
                errno = EIO;
            result = -1;
            break;
        }
        pgl_tar_io.length += length;
        left -= length;
    }

    int saved_errno = errno;
    close(fd);
    errno = saved_errno;

    if (result == 0) {
        static const char zeros[T_BLOCKSIZE];
        size_t padding = pgl_tar_padding((size_t) st->st_size);
        if (padding > 0 && pgl_tar_io_write(0, zeros, padding) < 0)
            result = -1;
    }
    return result;
}

/*
* Appends everything below the directory `path` (but not the directory itself).
* `path` is a PATH_MAX buffer that we extend in place while descending, `len` is its current length.
* Members are named relative to the root of the tree, with a leading '/': "/PG_VERSION", "/base/1/1259", ...
*/
static int
pgl_tar_append_dir(TAR *t, char *path, size_t len, size_t rootlen) {
    DIR *dir = opendir(path);
    if (dir == NULL)
        return -1;

    int result = 0;
    struct dirent *entry;
    while (result == 0 && (entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        size_t namelen = strlen(entry->d_name);
        if (len + 1 + namelen >= PATH_MAX) {
            errno = ENAMETOOLONG;
            result = -1;
            break;
        }
        path[len] = '/';
        memcpy(path + len + 1, entry->d_name, namelen + 1);

        struct stat st;
        result = lstat(path, &st);
        if (result == 0)
            result = pgl_tar_append_file(t, path, path + rootlen, &st);
        if (result == 0 && S_ISDIR(st.st_mode))
            result = pgl_tar_append_dir(t, path, len + 1 + namelen, rootlen);
    }

    int saved_errno = errno;
    closedir(dir);
    errno = saved_errno;
    path[len] = '\0';
    return result;
}

/*
* Creates a tarball with the contents of the directory `dirpath`, handing it piece by piece to `write_cb`.
*/
int EMSCRIPTEN_KEEPALIVE
pgl_tar_create(const char *dirpath, pgl_tar_cb_t write_cb) {
    int result = pgl_libtar_load();
    if (result != 0)
        return result;

    char path[PATH_MAX];
    size_t len = strlen(dirpath);
    while (len > 1 && dirpath[len - 1] == '/')
        len--;
    if (len >= PATH_MAX)
        return ENAMETOOLONG;
    memcpy(path, dirpath, len);
    path[len] = '\0';

    /* TAR_GNU: names that do not fit the 100 bytes of the header are stored as GNU long names */
    TAR *t;
    pgl_tar_io.cb = write_cb;
    if (pgl_libtar.tar_open(&t, "", &pgl_tar_type, O_WRONLY, 0, TAR_GNU) != 0)
        return pgl_tar_errno();

    if (pgl_tar_append_dir(t, path, len, len) != 0 || pgl_libtar.tar_append_eof(t) != 0 || pgl_tar_io_flush() != 0)
        result = pgl_tar_errno();

    free(t->th_buf.gnu_longname);
    free(t->th_buf.gnu_longlink);
    t->th_buf.gnu_longname = t->th_buf.gnu_longlink = NULL;
    pgl_libtar.tar_close(t);
    return result;
}

static int
pgl_tar_open_for_writing(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0 && errno == ENOENT) {
        /* archives list a directory before its content, so we only get here when one does not */
        char parent[PATH_MAX];
        snprintf(parent, sizeof(parent), "%s", path);
        char *slash = strrchr(parent, '/');
        if (slash == NULL || slash == parent)
            return -1;
        *slash = '\0';
        if (pgl_libtar.mkdirhier(parent) < 0)
            return -1;
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }
    return fd;
}

/*
* Extracts the regular file whose header was just read.
* This is libtar's tar_extract_regfile(), with the content written straight from the archive buffer.
* Files do not get an owner: there are no users to speak of on our filesystems.
*/
static int
pgl_tar_extract_regfile(TAR *t, const char *path) {
    size_t size = pgl_libtar.oct_to_size(t->th_buf.size);

    int fd = pgl_tar_open_for_writing(path);
    if (fd < 0)
        return -1;

    int result = 0;
    size_t left = size;
    while (left > 0) {
        int available = pgl_tar_io_fill();
        if (available <= 0) {
            /* the archive ends in the middle of the file */
            if (available == 0)
                errno = EINVAL;
            result = -1;
            break;
        }
        ssize_t length = write(fd, pgl_tar_io.data + pgl_tar_io.position, left < (size_t) available ? left : (size_t) available);
        if (length <= 0) {
            if (length == 0)
                errno = EIO;
            result = -1;
            break;
        }
        pgl_tar_io.position += length;
        left -= length;
    }

    int saved_errno = errno;
    if (close(fd) != 0 && result == 0) {
        saved_errno = errno;
        result = -1;
    }
    errno = saved_errno;
    if (result != 0)
        return -1;

    char padding[T_BLOCKSIZE];
    size_t padding_size = pgl_tar_padding(size);
    if (pgl_tar_io_read(0, padding, padding_size) != (ssize_t) padding_size) {
        errno = EINVAL;
        return -1;
    }

    struct utimbuf times;
    times.actime = times.modtime = pgl_libtar.oct_to_int(t->th_buf.mtime);
    if (utime(path, &times) != 0)
        return -1;
    return chmod(path, pgl_libtar.th_get_mode(t) & 07777);
}

/*
* Unpacks into the directory `dirpath` the tarball that `read_cb` hands us piece by piece.
*/
int EMSCRIPTEN_KEEPALIVE
pgl_tar_extract(pgl_tar_cb_t read_cb, const char *dirpath) {
    int result = pgl_libtar_load();
    if (result != 0)
        return result;

    TAR *t;
    pgl_tar_io.cb = read_cb;
    if (pgl_libtar.tar_open(&t, "", &pgl_tar_type, O_RDONLY, 0, 0) != 0)
        return pgl_tar_errno();

    char path[PATH_MAX];
    int status;
    while ((status = pgl_libtar.th_read(t)) == 0) {
        /* libtar makes the name relative, also removing any "../" */
        char *name = pgl_libtar.th_get_pathname(t);
        if (name == NULL || snprintf(path, sizeof(path), "%s/%s", dirpath, name) >= (int) sizeof(path)) {
            errno = ENAMETOOLONG;
            status = -1;
            break;
        }

        char typeflag = t->th_buf.typeflag;
        if (typeflag == REGTYPE || typeflag == AREGTYPE || typeflag == CONTTYPE)
            status = pgl_tar_extract_regfile(t, path);
        else
            status = pgl_libtar.tar_extract_file(t, path); /* directories, links, ... */
        if (status != 0) {
            status = -1;
            break;
        }
    }
    /* th_read returns 1 at the end of the archive */
    if (status < 0)
        result = pgl_tar_errno();

    pgl_libtar.tar_close(t);
    return result;
}
