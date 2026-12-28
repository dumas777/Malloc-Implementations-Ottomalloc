/*
 * Loading and unloading libottomalloc.so repeatedly must not leak more
 * than the pool descriptors: one mapping with a guard page on each side
 * (at most 3 VMAs, ~56 KB for 8 pools), which the library deliberately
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
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef OTTO_SO
#define OTTO_SO "./libottomalloc.so"
#endif

#define CYCLES	100
#define SLACK	50
#define KEPT_PAGES	16	/* per cycle: the pool descriptors, 14 of 4 KB */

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
	void *h = dlopen(OTTO_SO, RTLD_NOW | RTLD_LOCAL);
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
	void *h = dlopen(OTTO_SO, RTLD_NOW | RTLD_LOCAL), *p;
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
#if defined(__linux__)
	int bad = no_leak("dlclose_no_leak", cycle);

	return no_leak("dlclose_no_leak_small", cycle_small) || bad;
#else
	printf("%-24s skipped (needs /proc)\n", "dlclose_no_leak");
	printf("%-24s skipped (needs /proc)\n", "dlclose_no_leak_small");
	return 0;
#endif
}
