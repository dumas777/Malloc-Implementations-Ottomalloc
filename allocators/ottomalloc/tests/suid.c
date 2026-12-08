/*
 * Manual test: OTTO_MALLOC_OPTIONS must be ignored in set-user-ID programs.
 * Needs root, so "make test" doesn't run it:
 *
 *   make tests/suid
 *   sudo chown root tests/suid && sudo chmod 4755 tests/suid
 *   OTTO_MALLOC_OPTIONS=X ./tests/suid        # as a normal user
 *
 * With 'X' honoured, the failed allocation below would abort with
 * "out of memory"; ignored, it returns NULL and this prints "ok".
 *
 * Run any other way, the result would prove nothing: without 'X' the
 * allocation fails quietly either way, and without set-user-ID 'X' is
 * rightly honoured.  Then this says the run is INVALID and exits 2,
 * before allocating.  "make test" checks that (tests/check_suid.sh).
 * From obsdmalloc.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../ottomalloc.h"

int
main(void)
{
	const char *opts = getenv("OTTO_MALLOC_OPTIONS");

	/* getenv, strchr and the uid calls don't allocate */
	if (opts == NULL || strchr(opts, 'X') == NULL) {
		printf("suid INVALID: run with OTTO_MALLOC_OPTIONS=X\n");
		return 2;
	}
	if (geteuid() == getuid()) {
		printf("suid INVALID: not set-user-ID "
		    "(chown root, chmod 4755, run as another user)\n");
		return 2;
	}
	if (otto_malloc(SIZE_MAX / 2) == NULL) {
		printf("suid ok: OTTO_MALLOC_OPTIONS was ignored\n");
		return 0;
	}
	printf("suid FAIL: allocation unexpectedly succeeded\n");
	return 1;
}
