/*
 * The system-wide options file (/etc/ottomalloc.conf in a normal build).
 * This test links against a copy of the library built with
 * -DOTTO_MALLOC_CONF=\"<path>\" and writes that file itself.  Options are
 * read when the library loads, so each case runs in a freshly exec'd
 * process.
 */
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../ottomalloc.h"

#ifndef OTTO_MALLOC_CONF
#error "build with -DOTTO_MALLOC_CONF=\"path\""
#endif

static int failures;
static const char *self;
static const char FIFO[] = "";	/* marker: make the file a FIFO */

/*
 * Write conf (NULL: no file) with permissions perm (0: 0644), then
 * see whether 'X' took effect.
 */
static void
check_perm(const char *name, const char *conf, int expect_abort,
    const char *mode, mode_t perm)
{
	int status, aborted;
	pid_t pid;

	unlink(OTTO_MALLOC_CONF);
	if (conf == FIFO) {
		if (mkfifo(OTTO_MALLOC_CONF, 0600) != 0) {
			perror("mkfifo");
			failures++;
			return;
		}
	} else if (conf != NULL) {
		FILE *f = fopen(OTTO_MALLOC_CONF, "w");

		if (f == NULL) {
			perror(OTTO_MALLOC_CONF);
			failures++;
			return;
		}
		fputs(conf, f);
		fclose(f);
		/* the umask must not decide: group-writable is ignored */
		if (chmod(OTTO_MALLOC_CONF, perm != 0 ? perm : 0644) != 0) {
			perror("chmod");
			failures++;
			return;
		}
	}
	pid = fork();
	if (pid == 0) {
		alarm(5);		/* a hang at startup fails the test */
		execl(self, self, mode, (char *)NULL);
		_exit(127);
	}
	waitpid(pid, &status, 0);
	aborted = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
	if (aborted == expect_abort && (aborted || (WIFEXITED(status) &&
	    WEXITSTATUS(status) == 0)))
		printf("%-24s ok\n", name);
	else {
		printf("%-24s FAIL\n", name);
		failures++;
	}
}

static void
check_mode(const char *name, const char *conf, int expect_abort,
    const char *mode)
{
	check_perm(name, conf, expect_abort, mode, 0);
}

static void
check(const char *name, const char *conf, int expect_abort)
{
	check_mode(name, conf, expect_abort, "child");
}

int
main(int argc, char *argv[])
{
	struct rlimit rl = { 0, 0 };

	if (argc == 2 && strcmp(argv[1], "child-late") == 0) {
		/*
		 * Lazy init: options are read on the first allocation, not
		 * when the library loads.  Write the file only now.
		 */
		FILE *f = fopen(OTTO_MALLOC_CONF, "w");

		if (f == NULL)
			return 2;
		fputs("X\n", f);
		fclose(f);
		if (chmod(OTTO_MALLOC_CONF, 0644) != 0)	/* not the umask's */
			return 2;
		setrlimit(RLIMIT_CORE, &rl);
		(void)otto_malloc(SIZE_MAX / 2);
		return 0;		/* 'X' was not seen */
	}
	if (argc == 2 && strcmp(argv[1], "child") == 0) {
		setrlimit(RLIMIT_CORE, &rl);
		(void)otto_malloc(SIZE_MAX / 2);
		return 0;		/* returned NULL: no 'X' */
	}
	self = argv[0];
	unsetenv("OTTO_MALLOC_OPTIONS");
	check("conf_missing", NULL, 0);
	check("conf_x", "X\n", 1);
	check("conf_x_no_newline", "X", 1);
	check("conf_only_first_line", "J\nX\n", 0);
	/* the README's example form: several letters, no prefix */
	check("conf_several_options", "CGJX\n", 1);
	/* longer than the internal buffer: truncated, never overflowed */
	check("conf_long_line", "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX"
	    "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\n", 1);
	check("conf_empty", "", 0);
	/* OTTO FIX (#4): a FIFO must not hang every program at startup */
	check("conf_fifo_ignored", FIFO, 0);
	/*
	 * A file that others can write to must be ignored: any local user
	 * could otherwise weaken every program, setuid ones included.
	 * Found in obsdmalloc.
	 */
	check_perm("conf_writable_ignored", "X\n", 0, "child", 0666);
	check_perm("conf_group_writable_ignored", "X\n", 0, "child", 0620);
	check_perm("conf_read_only_used", "X\n", 1, "child", 0444);
	/* nothing at load time: the file appears before the first malloc */
	check_mode("conf_read_at_first_use", NULL, 1, "child-late");
	unlink(OTTO_MALLOC_CONF);
	return failures != 0;
}
