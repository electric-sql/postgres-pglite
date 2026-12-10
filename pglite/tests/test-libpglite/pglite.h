#include <stdbool.h>

/* 
* read FROM frontend
* Callback used for reading data from the frontend
*/
typedef ssize_t (*pgl_read_t)(void *buffer, size_t max_length);
pgl_read_t pgl_read = NULL;

/* write TO frontend
* Callback used for writing data to the frontend
*/
typedef ssize_t (*pgl_write_t)(void *buffer, size_t length);
pgl_write_t pgl_write = NULL;

typedef ssize_t (*pglite_system_t)(const char *command);
pglite_system_t pglite_system = NULL;

int pgl_setPGliteActive(int newValue);
int pgl_setLibPGliteActive(int newValue);

int PostgresMainLoopOnce(void);
void PostgresMainLongJmp(void);
void PostgresSendReadyForQueryIfNecessary(void);
int ProcessStartupPacket(
    int Port,
    bool ssl_done,
    bool gss_done
  );
bool IsTransactionBlock();
int pgl_setPGliteActive(int newValue);
void pgl_startPGlite(void);
int pgl_getMyProcPort(void);
void pgl_sendConnData(void);
void pgl_run_atexit_funcs(void);
int pq_buffer_remaining_data(void);


void pgl_set_system_fn(pglite_system_t system_fn);
void pgl_set_popen_fn(void *popen_fn);
void pgl_set_pclose_fn(void *pclose_fn);
void pgl_set_rw_cbs(pgl_read_t read_cb, pgl_write_t write_cb);
void *pgl_set_pipe_fn(void *pipe_fn);
// void *pgl_freopen(const char *restrict pathname, const char *restrict mode, FILE *restrict stream);
void pgl_pq_flush(void);

int pglite_main(int argc, char *argv[]);

/* return values of pglite_main / PostgresMainLoopOnce */
#define PGLITE_EXIT_ALIVE 99 /* backend is up, waiting for frontend messages */
#define PGLITE_EXIT_DONE 98  /* backend has exited, it cannot be used anymore */

int pgl_has_exited(void);
int pgl_get_exit_status(void);
// int fopen(int path, int mode);
// int fclose(int stream);
// fflush: (stream: number) => void