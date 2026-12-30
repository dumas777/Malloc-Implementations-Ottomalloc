/*
 * What dlclose() does to the library.
 *
 * OTTO FIX (#78): libottomalloc.so stays loaded, since it is linked with -z
 * nodelete (dlclose_library_stays).  Unloading it is not safe while another
 * thread is inside fork(): the C library takes the library's fork handlers away
 * first, so "parent" never ran, and that thread's cancellation stayed off for
 * good (dlclose_beside_fork).  Where the system does not keep such a library,
 * both are skipped: libctl_stays.so, which has nothing to do with ottomalloc,
 * shows it.
 *
 * A plugin that has the static library linked in, and not that flag, does go
 * away; libotto_plugin.so stands for one.  Loading and unloading it repeatedly
 * must not leak more than the pool descriptors: one mapping with a guard page on
 * each side (at most 3 VMAs, ~56 KB for 8 pools), which the library deliberately
 * keeps because it cannot tell dlclose() from exit.  Before the library
 * released its pools on unload, a cycle leaked ~57 mappings and ~17 MB.
 * With option M (random placement) each kept block lies alone, so its
 * guard pages no longer merge with a neighbour's: 3 VMAs every cycle,
 * plus a fixed SLACK for libc's and ld.so's own (~20 measured).
 *
 * A second kind of cycle makes a single small allocation: the 63 spare
 * pages mapped along with its page are then still in the page cache, and
 * stayed mapped until 2026-12-28 (OTTO FIX #47).
 * Linux only: counts /proc/self/maps lines and reads VmSize.
 */
#include <sys/types.h>
#include <sys/wait.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "no_core.h"

#ifndef OTTO_SO
#define OTTO_SO "./libottomalloc.so"
#endif
#define PLUGIN	"./tests/libotto_plugin.so"
#define STAYS	"./tests/libctl_stays.so"
#define GOES	"./tests/libctl_goes.so"

#define CYCLES	100
#define SLACK	50
#define KEPT_PAGES	16	/* per cycle: the pool descriptors, 14 of 4 KB */

/* Whether the library is still loaded after dlclose(). */
static int
stays(const char *path)
{
	void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);

	if (h == NULL || dlclose(h) != 0) {
		printf("%s: %s\n", path, dlerror());
		exit(1);
	}
	h = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
	if (h == NULL)
		return 0;
	(void)dlclose(h);
	return 1;
}

/* Blocks from the library can still be used and freed after dlclose(). */
static int
library_stays(void)
{
	void *h, *(*m)(size_t);
	void (*f)(void *);
	char *p, *q;

	if (!stays(OTTO_SO))
		return 1;
	h = dlopen(OTTO_SO, RTLD_NOW | RTLD_LOCAL);
	*(void **)&m = dlsym(h, "otto_malloc");
	*(void **)&f = dlsym(h, "otto_free");
	if ((p = m(100)) == NULL)
		return 1;
	memset(p, 1, 100);
	if (dlclose(h) != 0 || (q = m(5000)) == NULL)
		return 1;
	f(q);
	f(p);
	return 0;
}

/*
 * A fork() in another thread, with a handler of the program's own.  That runs
 * between the library's, since it is older.  dlclose() comes then, and must not
 * wait for that fork() (or not for good: a C library may).
 */
enum { CANCEL_OFF = 2 };		/* a result of beside_fork() */
static int in_fork, closed;	/* atomic */
static __thread int waits_here;

static void
wait_for(int *flag, int secs)
{
	struct timespec ms1 = { 0, 1000000 };
	time_t end = time(NULL) + secs + 1;

	while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE) && time(NULL) < end)
		nanosleep(&ms1, NULL);
}

static void
waits_for_dlclose(void)
{
	if (!waits_here)
		return;
	__atomic_store_n(&in_fork, 1, __ATOMIC_RELEASE);
	wait_for(&closed, 3);
}

static void *
forks(void *arg)
{
	int state, status;
	pid_t pid;

	waits_here = 1;
	pid = fork();
	if (pid == 0)
		_exit(0);
	pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &state);
	while (pid > 0 && waitpid(pid, &status, 0) != pid && errno == EINTR)
		;
	*(int *)arg = pid > 0 && status == 0 ? state : -1;
	return NULL;
}

static int
beside_fork(void)
{
	pthread_t t;
	int state = -1;
	void *h, *(*m)(size_t);
	void (*f)(void *);

	if (pthread_atfork(waits_for_dlclose, NULL, NULL) != 0 ||
	    (h = dlopen(OTTO_SO, RTLD_NOW | RTLD_LOCAL)) == NULL)
		return 1;
	*(void **)&m = dlsym(h, "otto_malloc");
	*(void **)&f = dlsym(h, "otto_free");
	f(m(100));
	if (pthread_create(&t, NULL, forks, &state) != 0)
		return 1;
	wait_for(&in_fork, 10);
	if (dlclose(h) != 0)
		return 1;
	__atomic_store_n(&closed, 1, __ATOMIC_RELEASE);
	if (pthread_join(t, NULL) != 0)
		return 1;
	if (state != PTHREAD_CANCEL_ENABLE)
		return CANCEL_OFF;
	/* no lock is left held either */
	if ((h = dlopen(OTTO_SO, RTLD_NOW | RTLD_LOCAL)) == NULL)
		return 1;
	*(void **)&m = dlsym(h, "otto_malloc");
	*(void **)&f = dlsym(h, "otto_free");
	f(m(100));
	return 0;
}

/* Each in a process of its own: without the library it may crash or hang. */
static int
kept(const char *name, int (*test)(void))
{
	int status;
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		no_core();
		alarm(30);
		_exit(test());
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid)
		status = -1;
	if (status == 0) {
		printf("%-24s ok\n", name);
		return 0;
	}
	if (!stays(OTTO_SO) && !stays(STAYS)) {
		printf("%-24s skipped (dlclose() takes even a small library "
		    "away here that is linked with -z nodelete)\n", name);
		return 0;
	}
	printf("%-24s FAIL (status %#x)\n", name, status);
	if (WIFEXITED(status) && WEXITSTATUS(status) == CANCEL_OFF)
		printf("    cancellation is off in the thread that called "
		    "fork()\n");
	return 1;
}

#if defined(__linux__)
static long
count_maps(void)
{
	FILE *f = fopen("/proc/self/maps", "r");
	long n = 0;
	int c;

	if (f == NULL)
		return -1;
	while ((c = getc(f)) != EOF)
		if (c == '\n')
			n++;
	fclose(f);
	return n;
}

static long
vmsize_kb(void)
{
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	long kb = -1;

	if (f == NULL)
		return -1;
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "VmSize: %ld kB", &kb) == 1)
			break;
	fclose(f);
	return kb;
}

/* One load / use / unload cycle.  Returns 0 on success. */
static int
cycle(void)
{
	void *h = dlopen(PLUGIN, RTLD_NOW | RTLD_LOCAL);
	void *(*m)(size_t), *(*mc)(size_t);
	void (*f)(void *);
	int (*pm)(void **, size_t, size_t);
	void *v[600];
	int i;

	if (h == NULL) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		return 1;
	}
	*(void **)&m = dlsym(h, "otto_malloc");
	*(void **)&mc = dlsym(h, "otto_malloc_conceal");
	*(void **)&f = dlsym(h, "otto_free");
	*(void **)&pm = dlsym(h, "otto_posix_memalign");
	if (m == NULL || mc == NULL || f == NULL || pm == NULL)
		return 1;
	/* small chunks, every size class, page-cache and big-cache sizes */
	for (i = 0; i < 500; i++)
		v[i] = m((size_t)(1 + (i * 37) % 4000));
	for (; i < 560; i++)
		v[i] = m((size_t)(i - 499) * 9000);	/* up to ~540 KB */
	for (; i < 580; i++)
		if (pm(&v[i], (size_t)1 << (12 + i % 8), 3000) != 0)
			v[i] = NULL;
	for (; i < 600; i++)
		v[i] = mc((size_t)(i * 101));
	for (i = 0; i < 600; i++)
		f(v[i]);
	return dlclose(h);
}

/* The same with one small allocation. */
static int
cycle_small(void)
{
	void *h = dlopen(PLUGIN, RTLD_NOW | RTLD_LOCAL), *p;
	void *(*m)(size_t);
	void (*f)(void *);

	if (h == NULL) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		return 1;
	}
	*(void **)&m = dlsym(h, "otto_malloc");
	*(void **)&f = dlsym(h, "otto_free");
	if (m == NULL || f == NULL || (p = m(100)) == NULL)
		return 1;
	f(p);
	return dlclose(h);
}

static int
no_leak(const char *name, int (*cycle)(void))
{
	long maps0, vm0, maps1, vm1, kept_kb;
	int i;

	if (stays(PLUGIN)) {
		if (stays(GOES)) {
			printf("%-24s skipped (dlclose() takes no library away "
			    "here, not even a small one)\n", name);
			return 0;
		}
		printf("%-24s FAIL (%s stays loaded)\n", name, PLUGIN);
		return 1;
	}
	kept_kb = KEPT_PAGES * (sysconf(_SC_PAGESIZE) / 1024);
	for (i = 0; i < 5; i++)		/* warm up libc/ld.so state */
		if (cycle() != 0)
			return 1;
	maps0 = count_maps();
	vm0 = vmsize_kb();
	for (i = 0; i < CYCLES; i++)
		if (cycle() != 0)
			return 1;
	maps1 = count_maps();
	vm1 = vmsize_kb();
	if (maps1 - maps0 <= 3 * CYCLES + SLACK &&
	    vm1 - vm0 <= kept_kb * CYCLES) {
		printf("%-24s ok (+%ld mappings, +%ld KB over %d cycles)\n",
		    name, maps1 - maps0, vm1 - vm0, CYCLES);
		return 0;
	}
	printf("%-24s FAIL\n", name);
	printf("    after %d cycles: +%ld mappings, +%ld KB address space\n",
	    CYCLES, maps1 - maps0, vm1 - vm0);
	return 1;
}
#endif

int
main(void)
{
	int bad = kept("dlclose_library_stays", library_stays);

	bad |= kept("dlclose_beside_fork", beside_fork);
#if defined(__linux__)
	bad |= no_leak("dlclose_no_leak", cycle);
	bad |= no_leak("dlclose_no_leak_small", cycle_small);
#else
	printf("%-24s skipped (needs /proc)\n", "dlclose_no_leak");
	printf("%-24s skipped (needs /proc)\n", "dlclose_no_leak_small");
#endif
	return bad;
}
