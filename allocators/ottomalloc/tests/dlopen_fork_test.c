/*
 * OTTO FIX (#72): fork() in a program that has loaded libottomalloc.so with
 * dlopen() must not call the system's malloc for the library.  glibc makes a
 * thread's copy of a loaded library's per-thread variables when the thread
 * first uses one, with malloc.  That was in the library's fork handler: a
 * signal handler that forks may have interrupted malloc, whose heap was then
 * corrupted.
 *
 * This program has a malloc of its own, which counts the calls and never gives
 * memory back.
 */
#include <sys/types.h>
#include <sys/wait.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef OTTO_SO
#define OTTO_SO "./libottomalloc.so"
#endif

#define MEMORY	((size_t)32 << 20)

static _Alignas(64) unsigned char memory[MEMORY];
static size_t used;
static volatile long calls;

/* n bytes whose address is a multiple of align, after a note of the size */
static void *
take(size_t align, size_t n)
{
	uintptr_t base = (uintptr_t)memory, p;

	calls++;
	if (align < 16)
		align = 16;
	p = (base + used + 16 + align - 1) & ~(uintptr_t)(align - 1);
	if (n > MEMORY || p + n > base + MEMORY) {
		errno = ENOMEM;
		return NULL;
	}
	used = p + n - base;
	memcpy((void *)(p - 16), &n, sizeof(n));
	return (void *)p;
}

void *
malloc(size_t n)
{
	return take(16, n);
}

void *
calloc(size_t n, size_t size)
{
	if (size != 0 && n > MEMORY / size)
		n = MEMORY, size = 2;
	return take(16, n * size);	/* never used before: zeros */
}

void
free(void *p)
{
	calls += p != NULL;
}

void *
realloc(void *p, size_t n)
{
	void *q = take(16, n);
	size_t old;

	if (p != NULL && q != NULL) {
		memcpy(&old, (char *)p - 16, sizeof(old));
		memcpy(q, p, old < n ? old : n);
	}
	return q;
}

int
posix_memalign(void **p, size_t align, size_t n)
{
	*p = take(align, n);
	return *p == NULL ? ENOMEM : 0;
}

void *
aligned_alloc(size_t align, size_t n)
{
	return take(align, n);
}

void *	memalign(size_t, size_t);

void *
memalign(size_t align, size_t n)
{
	return take(align, n);
}

/* how often fork() calls malloc or free; -1 if it does not work */
static long
fork_calls(void)
{
	long before = calls, during;
	int status;
	pid_t pid;

	pid = fork();
	during = calls - before;
	if (pid == 0)
		_exit(0);
	if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0)
		return -1;
	return during;
}

int
main(void)
{
	static const char name[] = "dlopen_fork_no_malloc";
	long without, with;
	void *h;

	(void)fork_calls();		/* what the first one sets up */
	without = fork_calls();
	h = dlopen(OTTO_SO, RTLD_NOW | RTLD_LOCAL);
	if (h == NULL) {
		printf("%-24s FAIL (%s)\n", name, dlerror());
		return 1;
	}
	with = fork_calls();
	if (without < 0 || with < 0 || with > without) {
		printf("%-24s FAIL\n    fork() called malloc or free %ld "
		    "times before the library was loaded, %ld after\n", name,
		    without, with);
		return 1;
	}
	printf("%-24s ok\n", name);
	return 0;
}
