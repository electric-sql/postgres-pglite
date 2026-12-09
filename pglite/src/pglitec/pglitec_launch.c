/*-------------------------------------------------------------------------
 *
 * pglitec_launch.c
 *	  Capture the parameters of a postmaster child launch
 *
 * NOTES
 *    Linked with -Wl,--wrap=postmaster_child_launch: every call to
 *    postmaster_child_launch() made by Postgres lands here first.
 *    (Further down: find_other_exec and ProcessInterrupts.)
 *
 *    With EXEC_BACKEND, postmaster_child_launch() writes the child's
 *    parameters to a temp file and then calls fork() + execv(). Our fork()
 *    (pgl_fork in pglitec.c) takes no arguments, so we record here what
 *    execv() would have received: the child kind and the parameter file.
 *
 *    This lives in its own object file so that it is only pulled into the
 *    backend link; the other programs linking libpglitec.a do not have
 *    postmaster_child_launch().
 *
 *-------------------------------------------------------------------------
 */

#include <stdio.h>
#include <stddef.h>
#include <sys/types.h>

/* launch parameters consumed by pgl_fork() */
extern int pglite_child_type;
extern const char *pglite_child_kind;
extern char pglite_child_param_file[1024];
extern size_t pglite_child_startup_data_len;

extern pid_t pgl_getpid(void);

/* from Postgres */
extern const char *PostmasterChildName(int child_type);
extern pid_t __real_postmaster_child_launch(int child_type,
											char *startup_data,
											size_t startup_data_len,
											void *client_sock);

/*
 * Mirrors the counter in internal_forkexec() (launch_backend.c), which
 * names the parameter file
 *   PG_TEMP_FILES_DIR/PG_TEMP_FILE_PREFIX.backend_var.<pid>.<counter>
 * and increments the counter once per launch.
 */
static unsigned long backend_file_num = 0;

pid_t
__wrap_postmaster_child_launch(int child_type,
							   char *startup_data,
							   size_t startup_data_len,
							   void *client_sock)
{
	pid_t		pid;

	pglite_child_type = child_type;
	pglite_child_kind = PostmasterChildName(child_type);
	pglite_child_startup_data_len = startup_data_len;
	snprintf(pglite_child_param_file, sizeof(pglite_child_param_file),
			 "pgsql_tmp/pgsql_tmp.backend_var.%d.%lu",
			 (int) pgl_getpid(), ++backend_file_num);

	pid = __real_postmaster_child_launch(child_type, startup_data,
										 startup_data_len, client_sock);

	pglite_child_kind = NULL;
	return pid;
}

/*
 * Linked with -Wl,--wrap=find_other_exec.
 *
 * With EXEC_BACKEND the postmaster looks for the postgres executable it will
 * start its children from, and checks its version by running "postgres -V".
 * Children are new instances of the very module that is running, so there is
 * nothing to look for: answer with our own path.
 */
extern char my_exec_path[];

int
__wrap_find_other_exec(const char *argv0, const char *target,
					   const char *versionstr, char *retpath)
{
	(void) argv0;
	(void) target;
	(void) versionstr;
	snprintf(retpath, 1024 /* MAXPGPATH */ , "%s", my_exec_path);
	return 0;
}

/*
 * Linked with -Wl,--wrap=ProcessInterrupts.
 *
 * Signals are not asynchronous here: the frontend runs the handler of a
 * signal when the process looks around, which it only does where it waits
 * (poll). A process that is busy computing would never see a cancel
 * request, a termination or a timeout.
 *
 * Postgres checks for interrupts all the time while it computes:
 * CHECK_FOR_INTERRUPTS() tests InterruptPending and calls
 * ProcessInterrupts(). So whoever sends a signal also sets the
 * InterruptPending of the target (all processes are in the same memory, the
 * frontend knows where the variable is from hlp_interrupt_pending_addr),
 * and the call lands here: the handlers of the pending signals run first,
 * and set what ProcessInterrupts() then acts upon.
 */
#include <signal.h>
#include <string.h>

extern volatile sig_atomic_t InterruptPending;
extern void __real_ProcessInterrupts(void);

typedef void (*pglite_interrupts_t)(void);
static pglite_interrupts_t pglite_interrupts = NULL;

void
pgl_set_interrupts_fn(pglite_interrupts_t interrupts_fn)
{
	pglite_interrupts = interrupts_fn;
}

void *
hlp_interrupt_pending_addr(void)
{
	return (void *) &InterruptPending;
}

void
__wrap_ProcessInterrupts(void)
{
	if (pglite_interrupts)
		pglite_interrupts();
	__real_ProcessInterrupts();
}

/*
 * Linked with -Wl,--wrap=setitimer.
 *
 * The C library keeps track of the timer itself and raises SIGALRM with
 * raise() when it finds it expired, which it checks whenever the process
 * sleeps (usleep). It knows nothing of the handlers of Postgres, which are
 * kept by the frontend (pgl_sigaction): for the library the signal has no
 * handler, and its default action ends the process (exit status 142).
 * That hit the startup process of a standby, which sleeps with a timer
 * running while it waits for a recovery conflict to go away.
 *
 * So a process with a frontend that delivers signals (the one that set
 * pgl_set_interrupts_fn) gives the timer to the frontend alone.
 */
#include <sys/time.h>

extern int __real_setitimer(int which, const struct itimerval *restrict new_value,
							struct itimerval *restrict old_value);
extern int _setitimer_js(int which, double timeout_ms);

int
__wrap_setitimer(int which, const struct itimerval *restrict new_value,
				 struct itimerval *restrict old_value)
{
	if (!pglite_interrupts)
		return __real_setitimer(which, new_value, old_value);
	if (old_value)
		memset(old_value, 0, sizeof(*old_value));
	return _setitimer_js(which,
						 new_value->it_value.tv_sec * 1000.0 +
						 new_value->it_value.tv_usec / 1000.0);
}
