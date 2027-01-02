/*
 * The system-wide options file (/etc/ottomalloc.conf in a normal build).
 * This test links against a copy of the library built with
 * -DOTTO_MALLOC_CONF=\"<path>\" and writes that file itself.  Options are
 * read when the library loads, so each case runs in a freshly exec'd
 * process.
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../ottomalloc.h"
#include "no_core.h"

#ifndef OTTO_MALLOC_CONF
#error "build with -DOTTO_MALLOC_CONF=\"path\""
#endif

static int failures;
static const char *self;
static const char *child_env;	/* OTTO_MALLOC_OPTIONS for the child */
/*
 * Markers, told apart by address.  Never "": clang gave that array the
 * address of the literal "", so conf_empty tested the FIFO once more.
 */
static const char FIFO[] = "(make the file a FIFO)";
static const char LOOP[] = "(a symbolic link to itself)";
static const char READ_FAILS[] = "(a file that opens, but cannot be read)";
#define PERM_NONE	((mode_t)-1)	/* perm: mode 0 */

/*
 * What the library says when the file is there but cannot be read or is not
 * to be trusted, and when its line is too long: only then (a missing file
 * is the normal case, and says nothing).
 */
#define WARNING	"its options are not in effect"
#define CUT	"only its first 64 options are in effect"
static int expect_cut;		/* the next file's line is too long */
/* the child acts as in a set-ID program ("1"), or as where the system cannot
 * tell ("-1") */
static const char *child_setid;

/*
 * A child still running after this long is stuck at startup.  The parent
 * kills it: on GNU/Hurd the child's own alarm() does nothing that early.
 * From obsdmalloc.
 */
#define STUCK_SECS	5

/*
 * Write conf (NULL: no file) with permissions perm (0: 0644), then
 * see whether 'X' took effect, and whether the child warned.
 */
static void
check_perm(const char *name, const char *conf, int expect_abort,
    const char *mode, mode_t perm)
{
	int status, aborted, warned, expect_warn, stuck = 0, fds[2];
	time_t start;
	char err[4096];
	size_t len = 0;
	ssize_t n;
	pid_t pid;

	unlink(OTTO_MALLOC_CONF);
	expect_warn = conf == LOOP || conf == FIFO || conf == READ_FAILS ||
	    perm == PERM_NONE || (perm & (S_IWGRP | S_IWOTH)) != 0;
	if (conf == LOOP) {
		/* a link to itself: open() fails with ELOOP, even for root */
		const char *base = strrchr(OTTO_MALLOC_CONF, '/');

		base = base != NULL ? base + 1 : OTTO_MALLOC_CONF;
		if (symlink(base, OTTO_MALLOC_CONF) != 0) {
			perror("symlink");
			failures++;
			return;
		}
	} else if (conf == READ_FAILS) {
		/*
		 * A regular file of this user's that opens, but whose first
		 * page cannot be read: Linux has one, the program's memory.
		 * From obsdmalloc.
		 */
		static const char mem[] = "/proc/self/mem";
		struct stat st;
		char c;
		int fd = open(mem, O_RDONLY);
		int fits = fd >= 0 && fstat(fd, &st) == 0 &&
		    S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
		    (st.st_mode & 022) == 0 && read(fd, &c, 1) < 0;

		if (fd >= 0)
			close(fd);
		if (!fits) {
			printf("%-24s skipped (no file here that opens but "
			    "cannot be read)\n", name);
			return;
		}
		if (symlink(mem, OTTO_MALLOC_CONF) != 0) {
			perror("symlink");
			failures++;
			return;
		}
	} else if (conf == FIFO) {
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
		if (chmod(OTTO_MALLOC_CONF, perm == PERM_NONE ? 0 :
		    perm != 0 ? perm : 0644) != 0) {
			perror("chmod");
			failures++;
			return;
		}
		if (perm == PERM_NONE && access(OTTO_MALLOC_CONF, R_OK) == 0) {
			/* root (or a user namespace's) reads it all the same */
			printf("%-24s skipped (file readable at mode 0)\n", name);
			return;
		}
	}
	if (pipe(fds) != 0) {
		perror("pipe");
		failures++;
		return;
	}
	pid = fork();
	if (pid == 0) {
		close(fds[0]);
		dup2(fds[1], STDERR_FILENO);
		if (child_env != NULL)
			setenv("OTTO_MALLOC_OPTIONS", child_env, 1);
		if (child_setid != NULL)
			setenv("OTTO_TEST_SETID", child_setid, 1);
		execl(self, self, mode, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	start = time(NULL);
	for (;;) {
		struct pollfd pf = { .fd = fds[0], .events = POLLIN };

		if (poll(&pf, 1, 500) > 0) {
			n = read(fds[0], err + len, sizeof(err) - 1 - len);
			if (n == 0 || (n < 0 && errno != EINTR))
				break;
			if (n > 0)
				len += (size_t)n;
		} else if (!stuck && time(NULL) - start > STUCK_SECS) {
			stuck = 1;
			kill(pid, SIGKILL);
		}
	}
	close(fds[0]);
	err[len] = '\0';
	waitpid(pid, &status, 0);
	aborted = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
	/* warned exactly when options are left out, and of the right thing */
	warned = strstr(err, WARNING) != NULL;
	if ((strstr(err, CUT) != NULL) != expect_cut) {
		printf("%-24s FAIL\n    %s warning about the length; "
		    "stderr: %s\n", name, expect_cut ? "no" : "unexpected", err);
		failures++;
		return;
	}
	if (stuck) {
		printf("%-24s FAIL\n    stuck at startup: killed after %d s\n",
		    name, STUCK_SECS);
		failures++;
	} else if (warned != expect_warn) {
		printf("%-24s FAIL\n    %s warning; stderr: %s\n", name,
		    warned ? "unexpected" : "no", err);
		failures++;
	} else if (aborted == expect_abort && (aborted ||
	    (WIFEXITED(status) && WEXITSTATUS(status) == 0)))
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
		no_core();
		(void)otto_malloc(SIZE_MAX / 2);
		return 0;		/* 'X' was not seen */
	}
	if (argc == 2 && strcmp(argv[1], "child") == 0) {
		no_core();
		(void)otto_malloc(SIZE_MAX / 2);
		return 0;		/* returned NULL: no 'X' */
	}
	if (argc == 2 && strcmp(argv[1], "canary") == 0) {
		volatile size_t sz = 20;
		volatile char *p = otto_malloc(sz);

		no_core();
		p[sz] ^= 1;		/* noticed with C, and so with S */
		otto_free((void *)p);
		return 0;
	}
	self = argv[0];
	unsetenv("OTTO_MALLOC_OPTIONS");
	check("conf_missing", NULL, 0);
	check("conf_x", "X\n", 1);
	check("conf_x_no_newline", "X", 1);
	check("conf_only_first_line", "J\nX\n", 0);
	/* the README's example form: several letters, no prefix */
	check("conf_several_options", "CGJX\n", 1);
	/* more than OpenBSD's 15: those at the end were lost (OTTO FIX #51) */
	check("conf_20_letters", ">>>>>>>>+++++++CFGJX\n", 1);
	check("conf_64_letters", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
	    "xxxxxxxxxxxxxxxxxxxxxxxX\n# a comment\n", 1);
	/* longer than that: truncated, with a warning, never overflowed */
	expect_cut = 1;
	check("conf_65_letters", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
	    "xxxxxxxxxxxxxxxxxxxxxxxxX\n", 0);
	check("conf_long_line", "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX"
	    "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\n", 1);
	expect_cut = 0;
	check("conf_empty", "", 0);
	/* OTTO FIX (#4): a FIFO must not hang every program at startup */
	check("conf_fifo_ignored", FIFO, 0);
	/*
	 * A file that others can write to must be ignored: any local user
	 * could otherwise weaken every program, setuid ones included.
	 * Found in obsdmalloc.  Not silently (OTTO FIX #51).
	 */
	check_perm("conf_writable_ignored", "X\n", 0, "child", 0666);
	check_perm("conf_group_writable_ignored", "X\n", 0, "child", 0620);
	check_perm("conf_read_only_used", "X\n", 1, "child", 0444);
	/*
	 * A file that is there but cannot be read (a confined SELinux domain,
	 * a mode that leaves the user out) is left out with a warning: never
	 * silently, as if there were no file.  The owner's choice, 2026-12-05
	 * (from obsdmalloc).
	 */
	check_perm("conf_unreadable_warns", "X\n", 0, "child", PERM_NONE);
	check_perm("conf_loop_warns", LOOP, 0, "child", 0);
	/*
	 * "canary" allocates before no_core(), "child" after: a program that
	 * can have no core file cannot open its /proc/self/mem either.
	 */
	check_perm("conf_read_fails_warns", READ_FAILS, 0, "canary", 0);
	/*
	 * OTTO FIX (#55): who starts a set-ID program can keep it from reading
	 * the file; it then uses S.  Not where the file is only missing, or
	 * readable, nor in another program.
	 */
	check_perm("conf_unreadable_plain", LOOP, 0, "canary", 0);
	child_setid = "1";
	check_perm("conf_setid_uses_S", LOOP, 1, "canary", 0);
	check_perm("conf_setid_read_fails", READ_FAILS, 1, "canary", 0);
	check_mode("conf_setid_missing", NULL, 0, "canary");
	check_mode("conf_setid_readable", "j\n", 0, "canary");
	check_mode("conf_setid_C", "C\n", 1, "canary");
	/* where the system cannot tell, any program may be one */
	child_setid = "-1";
	check_perm("conf_unknown_setid_uses_S", LOOP, 1, "canary", 0);
	check_mode("conf_unknown_setid_missing", NULL, 0, "canary");
	child_setid = NULL;
	/* nothing at load time: the file appears before the first malloc */
	check_mode("conf_read_at_first_use", NULL, 1, "child-late");
	/*
	 * The sources apply in order (file, then OTTO_MALLOC_OPTIONS, then
	 * otto_malloc_options), each letter overriding the earlier ones: a
	 * user may undo what the administrator's file turned on, and the
	 * other way round.  From obsdmalloc.
	 */
	child_env = "x";
	check("conf_then_env_undo", "X\n", 0);
	child_env = "X";
	check("conf_then_env_redo", "x\n", 1);
	child_env = NULL;
	unlink(OTTO_MALLOC_CONF);
	return failures != 0;
}
