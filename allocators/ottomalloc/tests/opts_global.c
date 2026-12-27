/*
 * A program that defines otto_malloc_options gets those options by default.
 * Here "X" (xmalloc): an allocation that fails must abort instead of
 * returning NULL.  Exits 0 only if that happens.
 */
#include <sys/wait.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../ottomalloc.h"
#include "no_core.h"

const char *const otto_malloc_options = "X";

int
main(void)
{
	int status;
	pid_t pid;

	no_core();
	pid = fork();
	if (pid == 0) {
		(void)otto_malloc(SIZE_MAX / 2);
		_exit(0);		/* returned NULL: option ignored */
	}
	waitpid(pid, &status, 0);
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT) {
		printf("%-24s ok\n", "opts_global");
		return 0;
	}
	printf("%-24s FAIL\n", "opts_global");
	return 1;
}
