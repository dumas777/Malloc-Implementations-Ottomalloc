/*
 * ottomalloc in a fully static program (OTTO FIX #28).  On DragonFly
 * (and FreeBSD) the threads library of a static program is set up by a
 * constructor of its own, and until then pthread_self() returns NULL and
 * other pthread calls may crash: ottomalloc's constructor crashed in
 * pthread_atfork().  An early constructor here also allocates, before
 * the threads library is ready; then threads and fork() must still work,
 * with the fork handlers registered.  Where any early constructor that
 * calls open() crashes, whatever the malloc (DragonFly: libthread_xu's
 * open(), tests/static_open_probe.c), the Makefile builds this with
 * -DOTTO_TEST_NO_EARLY_ALLOC; ottomalloc's own constructor still runs
 * early there.
 */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../ottomalloc.h"

#ifndef OTTO_TEST_NO_EARLY_ALLOC
static char *early;

__attribute__((constructor(101)))
static void
alloc_early(void)
{
	otto_free(otto_malloc(10));
	early = otto_malloc(100);
	if (early != NULL)
		memset(early, 'e', 100);
}
#endif

static void *
worker(void *a)
{
	int i;

	for (i = 0; i < 20000; i++)
		otto_free(otto_malloc(i % 5000 + 1));
	return a;
}

/*
 * A thread that allocates without pause while main() forks.  The child
 * frees a block from that thread's pool, which takes its lock: without
 * the fork handlers, the child often inherits it locked and hangs.
 */
static volatile int stop;
static void *volatile theirs;

static void *
spinner(void *a)
{
	theirs = otto_malloc(64);
	while (!stop)
		otto_free(otto_malloc(64));
	return a;
}

int
main(void)
{
	pthread_t t[4], s;
	int i, st;
	pid_t p;

#ifndef OTTO_TEST_NO_EARLY_ALLOC
	if (early == NULL || early[99] != 'e') {
		printf("static_test: early allocation lost\n");
		return 1;
	}
	otto_free(early);
#endif
	for (i = 0; i < 4; i++)
		if (pthread_create(&t[i], NULL, worker, NULL) != 0)
			return 1;
	for (i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	if (pthread_create(&s, NULL, spinner, NULL) != 0)
		return 1;
	while (theirs == NULL)
		sched_yield();
	for (i = 0; i < 50; i++) {
		p = fork();
		if (p == 0) {
			alarm(10);
			otto_free(theirs);
			otto_free(otto_malloc(100));
			_exit(0);
		}
		if (p < 0 || waitpid(p, &st, 0) != p ||
		    !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
			printf("static_test: fork %d: child failed (%d)\n",
			    i, st);
			return 1;
		}
	}
	stop = 1;
	pthread_join(s, NULL);
	otto_free(theirs);
	printf("static_test ok\n");
	return 0;
}
