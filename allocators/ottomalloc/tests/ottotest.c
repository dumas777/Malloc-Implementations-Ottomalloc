/*
 * ottomalloc test suite.
 *
 *   ./ottotest              run every test, each in a fresh process
 *   ./ottotest <name>       run one test in this process (used internally)
 *   ./ottotest -l           list the tests
 *
 * Options are read once per process, so the runner re-executes itself for
 * each test with that test's environment.  A test passes when the child ends
 * the way the table says: a clean exit, SIGABRT with a given diagnostic on
 * stderr, or SIGSEGV/SIGBUS.  Every child gets a timeout, which catches
 * deadlocks.
 */
#ifndef _REENTRANT
#define _REENTRANT		/* illumos: an errno for each thread */
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* Linux: unshare() */
#endif
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(OTTO_EXTERNAL_ARC4RANDOM)
#include <arc4random.h>		/* arc4random-musl's */
#endif

#include "../ottomalloc.h"
#include "no_core.h"
#include "raw_fork.h"

/* test hooks, in the test builds only (-DOTTO_TEST_HOOKS) */
uint32_t otto_test_uniform(uint32_t);
void	otto_test_set_uniform(uint32_t (*)(uint32_t));
void	otto_test_set_random(void (*)(void *, size_t));
int	otto_test_kernel_random(void);
void	otto_test_child_random(void *, size_t);
int	otto_test_pool_count(void);
int	otto_test_thread_pool(void);
void	otto_test_set_pool_index(int, int);
void	otto_malloc_lock(int);		/* hidden, but linked in */
void	otto_malloc_unlock(int);
int	otto_test_randmap_on(void);
void	otto_test_randmap_range(uintptr_t *);
uintptr_t otto_test_randmap_window(void);
void	otto_test_randmap_fail(int);
void	otto_test_sealed_areas(uintptr_t *);
void	otto_test_conceal_records(void *, uintptr_t *);
/* overwrite this thread's pool number, as corruption might */
void	otto_test_set_thread_pool(unsigned);
/* how many pool locks have been taken so far */
long	otto_test_locks(void);
/*
 * Taking the lock of pool n (-1: the one that setup takes) fails, once.  And f
 * runs at this thread's n-th moment from now (0: no more): there is one before
 * and one after every time the library takes or releases a lock.
 */
void	otto_test_lock_fails(int);
void	otto_test_at_moment(long, void (*)(void));
/* overwrite this thread's count of unused random bytes from the kernel */
void	otto_test_spoil_kleft(size_t);
/*
 * f runs whenever the library is about to sleep in this thread (NULL: nothing
 * does); and the system refuses to signal a thread (1), or this process (2).
 */
void	otto_test_on_sleep(void (*)(void));
void	otto_test_refuse_signals(int, int);
void	otto_test_no_abort(int);
void	otto_test_refuse_mask(void);	/* one pthread_sigmask() fails */
void	otto_test_slow_raise(void);	/* 100 ms before each */
void	otto_test_no_sigtimedwait(void);
void	otto_test_refuse_action(void);
void	otto_test_on_sigpending(void (*)(void));
void	otto_test_on_write(void (*)(void));
void	otto_test_clock(long);
/*
 * Random bytes, as malloc.c gets them; f runs once, as a signal handler may,
 * while this thread takes some that the kernel gave (fork children only); and
 * how many the pools and this thread have, not used yet.
 */
void	otto_test_random(void *, size_t);
void	otto_test_in_random(void (*)(void));
size_t	otto_test_unused_random(void);
int	otto_test_holds_lock(void);	/* whether this thread does */
/* the library's destructor, as exit() runs it, and dlclose() of a plugin */
void	otto_test_fini(void);
/*
 * As in a static program whose threads library was not ready yet when the
 * library's constructor ran: the fork handlers are still to be registered.
 */
void	otto_test_handlers_pending(void);
/* the threads library is not ready yet (1), as in such a program, or is (0) */
void	otto_test_threads_late(int);
/* whether a constructor of the library with priority 102 has run */
int	otto_test_early_constructor(void);
/*
 * The library's next n mappings succeed and the ones after them fail (n < 0:
 * none does), and its every mprotect() (1), munmap() (2) or both (3) fail or
 * not (0), as when memory or the number of mappings runs out.  With 4 the
 * mappings fail with EAGAIN, as Linux says when no more may be locked.  8:
 * there is no memory for a larger table of pages and large blocks.
 */
void	otto_test_nomem(long, int);
/* how many mappings the library has made so far */
long	otto_test_mmaps(void);
/*
 * The slots in this thread's table of pages and large blocks, out[0], and
 * how many of them are free, out[1].
 */
void	otto_test_table(size_t *);
/* page i of this thread's cache of single pages, NULL past the last one */
void	*otto_test_cached_page(int);
/*
 * All the memory that belongs to a block, from out[0] to out[1] (0: there is
 * no such block), and what a canary would be at an address (-1: none).
 */
int	otto_test_extent(void *, uintptr_t *);
int	otto_test_canary(const void *);
/*
 * Is this a set-ID program?  1, 0, or -1: cannot tell.  Sets *auxv if it was
 * getauxval() that said so.
 */
int	otto_test_issetugid(int *auxv);
/*
 * What is left of the range out[0] to out[1] for random placement if the
 * data segment may grow by lim from brk0; the same for a stack that holds the
 * address here and may grow by gap.
 */
void	otto_test_data_cut(uintptr_t *, uintptr_t brk0, uintptr_t lim);
void	otto_test_stack_cut(uintptr_t *, uintptr_t here, uintptr_t gap);

#define TIMEOUT_SECS	60

static int failures;
static const char *self_path;	/* argv[0] */
#define PRINT_POOL	"--pool"	/* argv[1]: write this thread's pool */
#define PRINT_ENV	"--env"		/* ... print OTTO_MALLOC_OPTIONS */
#define TRY_X		"--x"		/* ... abort if option X is on */

#define CHECK(cond) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "CHECK failed %s:%d: %s\n",		\
		    __FILE__, __LINE__, #cond);				\
		exit(1);						\
	}								\
} while (0)

/* This system or build gives the test nothing to check: say why. */
enum { SKIP_STATUS = 77 };

static void
skip(const char *why)
{
	fprintf(stderr, "%s", why);
	exit(SKIP_STATUS);
}

/*
 * n of 4096 bytes: the same part of a real page.  Sizes that mean "a
 * chunk", "a large block" or "n pages" must come from the page size, never
 * from 4096: with 64K pages 5000 bytes is a small chunk and 64 KiB one
 * page, so some tests failed and others passed without reaching the code
 * they are for.  From obsdmalloc.
 */
static size_t
scaled(size_t n)
{
	return n * ((size_t)sysconf(_SC_PAGESIZE) / 4096);
}

static void
fill(unsigned char *p, size_t n, unsigned seed)
{
	size_t i;

	for (i = 0; i < n; i++)
		p[i] = (unsigned char)(seed + i * 31);
}

static int
check_fill(const unsigned char *p, size_t n, unsigned seed)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (p[i] != (unsigned char)(seed + i * 31))
			return 0;
	return 1;
}

/*
 * OTTO FIX (#6), found by the build matrix: with the page cache shrunk to
 * 1 or 2 slots ('<<<<<<' / '<<<<<'), unmap() indexed the big cache with an
 * uninitialised variable when freeing a 33-512 page block.  Shown reliably
 * by the -ftrivial-auto-var-init=pattern build (tests/ottotest_pattern).
 */
static void
t_bigcache_tiny(void)
{
	int i;

	for (i = 0; i < 200; i++) {
		size_t sz = scaled((size_t)(33 + i % 400) * 4096);
		char *p = otto_malloc(sz), *q = otto_malloc(sz / 2);

		CHECK(p != NULL && q != NULL);
		memset(p, 1, sz);
		otto_free(p);
		otto_free(q);
	}
}

/*
 * The library's destructor (which releases its metadata when nothing is
 * allocated, so that dlclose() does not leak) must leave it usable: code
 * that runs later at exit -- a destructor that runs after ours, or a
 * thread still busy -- can keep allocating.
 */
static volatile int late_check_armed;

__attribute__((destructor(101)))	/* runs after default destructors */
static void
late_check(void)
{
	char *p, *q;

	if (!late_check_armed)
		return;
	p = otto_malloc(5000);
	q = otto_malloc(10);
	if (p == NULL || q == NULL)
		_exit(4);
	memset(p, 1, 5000);
	otto_free(p);
	otto_free(q);
	_exit(0);		/* the expected way out */
}

static void
t_alloc_after_destructor(void)
{
	otto_free(otto_malloc(100));	/* nothing live at exit */
	late_check_armed = 1;
	exit(3);			/* 3 if late_check never ran */
}

static void *
busy(void *arg)
{
	size_t n = (size_t)(uintptr_t)arg;

	for (;;) {
		n = (n * 1103515245 + 12345) & 0xfffff;
		otto_free(otto_malloc(n % 300000 + 1));
	}
	return NULL;
}

/*
 * exit() while other threads are allocating must still exit cleanly: 20
 * times, or as often as 30 s allow.  Exit takes every pool lock in turn,
 * which on GNU/Hurd's one CPU took up to 4.5 s.
 */
static void
t_exit_while_busy(void)
{
	struct timespec t0, now;
	int i, status;

	CHECK(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
	for (i = 0; i < 20; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			pthread_t t;
			int k;

			for (k = 0; k < 8; k++)
				pthread_create(&t, NULL, busy,
				    (void *)(uintptr_t)(k + 1));
			usleep(20000);
			exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
		if (now.tv_sec - t0.tv_sec >= 30)
			break;
	}
}

/* ---------------------------------------------------------------- basic */

static void
t_small_sizes(void)
{
	size_t sz;
	unsigned char *p;

	for (sz = 1; sz <= 4096; sz++) {
		p = otto_malloc(sz);
		CHECK(p != NULL);
		CHECK(((uintptr_t)p & 15) == 0 || sz < 16);
		fill(p, sz, (unsigned)sz);
		CHECK(check_fill(p, sz, (unsigned)sz));
		otto_free(p);
	}
}

static void
t_large_sizes(void)
{
	static const size_t sizes[] = { 4097, 8191, 8192, 65536, 100000,
	    1 << 20, (1 << 24) + 3 };
	size_t i;
	unsigned char *p;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		p = otto_malloc(sizes[i]);
		CHECK(p != NULL);
		fill(p, sizes[i], (unsigned)i);
		CHECK(check_fill(p, sizes[i], (unsigned)i));
		otto_free(p);
	}
}

static void
t_many_live(void)
{
	enum { N = 20000 };
	static unsigned char *v[N];
	int i;

	for (i = 0; i < N; i++) {
		size_t sz = 1 + (i * 7919) % 3000;
		v[i] = otto_malloc(sz);
		CHECK(v[i] != NULL);
		fill(v[i], sz, (unsigned)i);
	}
	for (i = 0; i < N; i++) {
		size_t sz = 1 + (i * 7919) % 3000;
		CHECK(check_fill(v[i], sz, (unsigned)i));
		otto_free(v[i]);
	}
}

static void
t_malloc0_unique(void)
{
	void *a = otto_malloc(0), *b = otto_malloc(0);

	CHECK(a != NULL && b != NULL && a != b);
	otto_free(a);
	otto_free(b);
}

static void
t_malloc0_faults(void)
{
	volatile char *p = otto_malloc(0);

	CHECK(p != NULL);
	(void)*p;			/* must fault: PROT_NONE page */
}

static void
t_malloc_huge_enomem(void)
{
	errno = 0;
	CHECK(otto_malloc(SIZE_MAX) == NULL);
	CHECK(errno == ENOMEM);
}

static void
t_free_null(void)
{
	otto_free(NULL);
	otto_free(otto_malloc(1));
	otto_free(NULL);
}

static void
t_errno_preserved(void)
{
	void *p;

	errno = 1234;
	p = otto_malloc(100);
	CHECK(p != NULL && errno == 1234);
	otto_free(p);
	CHECK(errno == 1234);
}

static void
t_calloc_zeroed(void)
{
	size_t n;
	unsigned char *p;

	for (n = 1; n < 200000; n = n * 3 + 1) {
		size_t i;

		/* dirty some memory first so reuse would show */
		p = otto_malloc(n);
		memset(p, 0xa5, n);
		otto_free(p);
		p = otto_calloc(n, 1);
		CHECK(p != NULL);
		for (i = 0; i < n; i++)
			CHECK(p[i] == 0);
		otto_free(p);
	}
}

/*
 * The product must be small again: until 2027-01-02 it was still too large to
 * be had, and the test passed without the check for the overflow.  From
 * obsdmalloc.
 */
static volatile size_t times_16_is_96 = SIZE_MAX / 16 + 1 + 6;

static void
t_calloc_overflow(void)
{
	errno = 0;
	CHECK(otto_calloc(SIZE_MAX / 2, 3) == NULL);
	CHECK(errno == ENOMEM);
	errno = 0;
	CHECK(otto_calloc(times_16_is_96, 16) == NULL && errno == ENOMEM);
	errno = 0;
	CHECK(otto_calloc(16, times_16_is_96) == NULL && errno == ENOMEM);
}

static void
t_realloc_preserves(void)
{
	static const size_t sizes[] = { 1, 15, 16, 17, 100, 2048, 2049,
	    4095, 4096, 4097, 10000, 65536, 300000, 40, 70000, 3 };
	size_t i, n = sizeof(sizes) / sizeof(sizes[0]);
	unsigned char *p = otto_malloc(sizes[0]);

	fill(p, sizes[0], 7);
	for (i = 1; i < n; i++) {
		size_t keep = sizes[i - 1] < sizes[i] ? sizes[i - 1] : sizes[i];

		p = otto_realloc(p, sizes[i]);
		CHECK(p != NULL);
		CHECK(check_fill(p, keep, 7));
		fill(p, sizes[i], 7);
	}
	otto_free(p);
}

static void
t_realloc_null(void)
{
	char *p = otto_realloc(NULL, 50);

	CHECK(p != NULL);
	memset(p, 1, 50);
	otto_free(p);
}

/*
 * A mapping at exactly addr, or MAP_FAILED.  A plain hint is not enough:
 * FreeBSD's address space randomisation ignores hints, and so may option
 * M's placement of what the test probes around.
 */
#if defined(MAP_EXCL)
#define EXACT_MAP	(MAP_FIXED | MAP_EXCL)		/* FreeBSD */
#elif defined(MAP_FIXED_NOREPLACE)
#define EXACT_MAP	MAP_FIXED_NOREPLACE		/* Linux 4.17 */
#elif defined(MAP_TRYFIXED)
#define EXACT_MAP	MAP_TRYFIXED	/* a hint, followed where free (DragonFly) */
#else
#define EXACT_MAP	0				/* a hint only */
#endif

static void *
map_at(void *addr, size_t len)
{
	void *q = mmap(addr, len, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE | EXACT_MAP, -1, 0);

	if (q != MAP_FAILED && q != addr) {	/* a hint, not followed */
		munmap(q, len);
		q = MAP_FAILED;
	}
	return q;
}

/*
 * Growing a large allocation in place must never clobber a mapping that
 * already sits right after it (checks the __MAP_NOREPLACE shim).
 */
static void
t_realloc_no_clobber(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	size_t sz = 16 * pg, i;		/* single pages come in batches */
	unsigned char *p = NULL, *s = MAP_FAILED;
	int try;

	/*
	 * Get a sentinel page mapped directly after a fresh 16-page block.
	 * Depending on how the kernel lays out mappings, either map the
	 * sentinel at the block's end, or map it first and hope the next
	 * block lands right below it.  Failed attempts stay allocated so
	 * they are not reused.
	 */
	for (try = 0; try < 256; try++) {
		unsigned char *q;

		p = otto_malloc(sz);
		CHECK(p != NULL);
		q = map_at(p + sz, pg);
		if (q != MAP_FAILED) {
			s = q;
			break;
		}
		q = mmap(NULL, pg, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		CHECK(q != MAP_FAILED);
		p = otto_malloc(sz);
		CHECK(p != NULL);
		if (p + sz == q) {
			s = q;
			break;
		}
	}
	CHECK(s != MAP_FAILED);		/* could not set up the layout */
	fill(p, sz, 3);
	memset(s, 0xab, pg);
	p = otto_realloc(p, 16 * sz);
	CHECK(p != NULL);
	CHECK(check_fill(p, sz, 3));
	for (i = 0; i < pg; i++)
		CHECK(s[i] == 0xab);
	otto_free(p);
	munmap(s, pg);
}

/* ... but when the space after the block is free, it does grow in place. */
static void
t_realloc_grows_in_place(void)
{
	size_t sz = 16 * (size_t)sysconf(_SC_PAGESIZE);
	int try;

	(void)otto_malloc(1);	/* allocator metadata exists from here on */
	for (try = 0; try < 256; try++) {
		unsigned char *p, *q, *r;

		/*
		 * Kernels that place mappings top-down leave no room after a
		 * fresh block, so make some: reserve three blocks' worth,
		 * free the low two, let malloc map into that hole, then free
		 * the top block above it.
		 */
		r = mmap(NULL, 3 * sz, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		CHECK(r != MAP_FAILED);
		munmap(r, 2 * sz);
		p = otto_malloc(sz);
		CHECK(p != NULL);
		munmap(r + 2 * sz, sz);
		/* are the pages after it free?  probe by mapping, then undo */
		q = map_at(p + sz, sz);
		if (q == MAP_FAILED)
			continue;	/* occupied; leak p and try again */
		munmap(q, sz);
		fill(p, sz, 5);
		q = otto_realloc(p, 2 * sz);
#if !defined(OTTO_TEST_HINT_ONLY)
		/* with only a hint (ASLR may ignore it), moving is right */
		CHECK(q == p);
#endif
		CHECK(q != NULL && check_fill(q, sz, 5));
		otto_free(q);
		return;
	}
	CHECK(!"no block with free space after it");
}

/*
 * Address space in use, in bytes, on any system that enforces RLIMIT_AS
 * on mmap(): the smallest soft limit under which one more page can still
 * be mapped, less that page, found by bisection.  Before, the test read
 * /proc/self/statm and so ran only on Linux, and nothing checked #14 on
 * NetBSD, the system it was made for (obsdmalloc, 2026-12-07).  Returns
 * 0 where the limit cannot be set or is not enforced (a page still maps
 * under a one-page limit).  Nothing else may map memory meanwhile: the
 * test is single-threaded.
 */
static size_t
vm_size(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), lo, hi, mid;
	struct rlimit old, rl;
	void *q;

	if (getrlimit(RLIMIT_AS, &old) != 0)
		return 0;
	rl = old;
	lo = 1;				/* in pages: fails here, ... */
	hi = ((size_t)1 << 46) / pg;	/* ... maps here */
	if (old.rlim_cur != RLIM_INFINITY && old.rlim_cur / pg < hi)
		hi = (size_t)(old.rlim_cur / pg);
	rl.rlim_cur = (rlim_t)lo * pg;
	if (setrlimit(RLIMIT_AS, &rl) != 0)
		return 0;
	q = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (q != MAP_FAILED) {		/* not enforced */
		munmap(q, pg);
		CHECK(setrlimit(RLIMIT_AS, &old) == 0);
		return 0;
	}
	while (hi - lo > 1) {
		mid = lo + (hi - lo) / 2;
		rl.rlim_cur = (rlim_t)mid * pg;
		CHECK(setrlimit(RLIMIT_AS, &rl) == 0);
		q = mmap(NULL, pg, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (q != MAP_FAILED) {
			munmap(q, pg);
			hi = mid;
		} else
			lo = mid;
	}
	CHECK(setrlimit(RLIMIT_AS, &old) == 0);
	return (hi - 1) * pg;
}

/*
 * OTTO FIX (#14), from obsdmalloc (OBM 1): growing a large block in place
 * maps the pages after it.  Without a flag that refuses to replace a
 * mapping (NetBSD, Solaris, and tests/ottotest_hintonly), the address is
 * only a hint, and when something is already mapped there the kernel puts
 * the pages elsewhere.  Those pages leaked, on every such realloc.  Run
 * with the page cache off ('<<<<<<<'), so freed blocks are really unmapped.
 */
static void
t_realloc_hint_no_leak(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz = 64 * 1024, before;
	int i;

	otto_free(otto_malloc(sz));
	before = vm_size();
	if (before == 0)
		skip("the system does not enforce RLIMIT_AS, which this test "
		    "measures with");
	for (i = 0; i < 200; i++) {
		unsigned char *p = otto_malloc(sz), *s, *q;

		CHECK(p != NULL);
		/* occupy the page right after the block, if it is free */
		s = map_at(p + sz, pg);
		fill(p, sz, 9);
		q = otto_realloc(p, 2 * sz);
		CHECK(q != NULL && check_fill(q, sz, 9));
		otto_free(q);
		if (s != MAP_FAILED)
			munmap(s, pg);
	}
	/* 200 leaks would be 12.5 MiB */
	CHECK(vm_size() < before + 2 * 1024 * 1024);
}

static void
t_memalign(void)
{
	size_t al, sz;

	for (al = sizeof(void *); al <= (1 << 22); al <<= 1)
		for (sz = 1; sz <= (1 << 18); sz = sz * 5 + 3) {
			void *p = NULL;

			CHECK(otto_posix_memalign(&p, al, sz) == 0);
			CHECK(p != NULL && ((uintptr_t)p & (al - 1)) == 0);
			memset(p, 0x5a, sz);
			otto_free(p);
		}
}

static void
t_memalign_invalid(void)
{
	void *p = (void *)1;

	CHECK(otto_posix_memalign(&p, 3, 10) == EINVAL);
	CHECK(otto_posix_memalign(&p, sizeof(void *) / 2, 10) == EINVAL);
	CHECK(p == (void *)1);
}

/*
 * OTTO FIX (#9): C17 and C23 dropped C11's rule that the size be a multiple
 * of the alignment, and glibc never enforced it; upstream still returned
 * EINVAL, breaking callers written for those.  Any size now works; a bad
 * alignment is still EINVAL.
 */
static void
t_aligned_alloc(void)
{
	static const size_t cases[][2] = {
		{ 64, 640 }, { 64, 100 }, { 16, 17 }, { 4096, 1 },
		{ 8192, 5000 }, { 1 << 20, 3 }, { 1, 0 }, { 2, 3 },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		size_t al = cases[i][0], sz = cases[i][1];
		char *p = otto_aligned_alloc(al, sz);

		CHECK(p != NULL && ((uintptr_t)p & (al - 1)) == 0);
		CHECK(otto_malloc_usable_size(p) >= sz);
		memset(p, 0x77, sz);
		otto_free(p);
	}
	errno = 0;
	CHECK(otto_aligned_alloc(48, 96) == NULL && errno == EINVAL);
	errno = 0;
	CHECK(otto_aligned_alloc(0, 16) == NULL && errno == EINVAL);
}

/*
 * OTTO FIX (#8): calling malloc again on a thread that is already inside
 * it (here: from a signal handler) used to deadlock silently on the pool
 * mutex, because the lock is taken before upstream's recursion check.  It
 * now aborts with "recursive call".
 */
static volatile sig_atomic_t reenter_signals;

static void
reenter(int sig)
{
	(void)sig;
	reenter_signals++;
	otto_free(otto_malloc(100));
}

/*
 * Ends when a signal lands inside malloc or free, the handler re-enters,
 * and the library aborts.  The test counts signals, not loop iterations:
 * with a fixed number of iterations (and a 50 us timer) obsdmalloc's copy
 * failed now and then on a busy FreeBSD 15.1 VM, when too few signals
 * came for one to land inside the allocator.  Now only REENTRY_SIGNALS
 * signals without a re-entry fail it, and a slow or stalled timer only
 * makes it take longer (the runner's alarm bounds it).  From obsdmalloc.
 */
#define REENTRY_SIGNALS	500

/*
 * Where there is no ITIMER_PROF (GNU/Hurd: setitimer() fails with ENOSYS
 * for it), a thread sends the SIGPROFs to the main thread instead, every
 * 10 ms.  ITIMER_REAL is no substitute: its SIGALRM is the runner's
 * watchdog.
 */
static pthread_t reentry_target;

static void *
reentry_ticker(void *arg)
{
	struct timespec ts = { 0, 10000000 };

	(void)arg;
	for (;;) {
		nanosleep(&ts, NULL);
		pthread_kill(reentry_target, SIGPROF);
	}
	return NULL;
}

static void
t_signal_reentry(void)
{
	struct itimerval it = { { 0, 10000 }, { 0, 10000 } };
	struct sigaction sa;
	sig_atomic_t seen = 0;
	unsigned long i;
	int ticker = 0;
	pthread_t t;

	/* CPU-time timer: the runner's alarm() stays as the hang watchdog,
	 * and a thread blocked on a lock gets no further SIGPROFs.  10 ms,
	 * one clock tick at hz=100: below that, FreeBSD 15.1 (VM, hz=100)
	 * sometimes stopped the timer after one or two signals.  No kernel
	 * sends SIGPROF more often than its clock ticks anyway.
	 * OTTO_TEST_REENTRY_TICKER=1 uses the thread anyway, so that it is
	 * tested where ITIMER_PROF works too (signal_reentry_ticker).
	 * sigaction(), not signal(): illumos' and Solaris' signal() resets
	 * the handler after one signal, so when the first SIGPROF landed
	 * outside malloc, the second killed the test (obsdmalloc: 1 to 2
	 * runs in 100 on OpenIndiana). */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = reenter;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGPROF, &sa, NULL) == 0);
	if (getenv("OTTO_TEST_REENTRY_TICKER") != NULL ||
	    setitimer(ITIMER_PROF, &it, NULL) != 0) {
		sigset_t set;

		/* only the main thread takes SIGPROF */
		sigemptyset(&set);
		sigaddset(&set, SIGPROF);
		reentry_target = pthread_self();
		pthread_sigmask(SIG_BLOCK, &set, NULL);
		CHECK(pthread_create(&t, NULL, reentry_ticker, NULL) == 0);
		pthread_sigmask(SIG_UNBLOCK, &set, NULL);
		ticker = 1;
	}
	for (i = 0; reenter_signals < REENTRY_SIGNALS; i++) {
		otto_free(otto_malloc(1 + (size_t)(i % 5000)));
		if (!ticker && (i & 0xfffff) == 0xfffff) {
			/* no signal for 2^20 rounds: the timer stalled */
			if (reenter_signals == seen)
				setitimer(ITIMER_PROF, &it, NULL);
			seen = reenter_signals;
		}
	}
	fprintf(stderr, "%d signals, none re-entered malloc\n",
	    (int)reenter_signals);
	CHECK(0);
}

/*
 * signal_reentry at the exact moment that needs the library's own record
 * of the locks a thread holds (OTTO FIX #8): the pool's lock is held, and
 * upstream's check (d->active) does not know yet.  Without that record,
 * Linux's mutexes deadlock here (hence the short alarm), and those that
 * refuse a second lock (EDEADLK: the BSDs, Solaris, illumos) let the
 * second call into the pool.  signal_reentry hits this moment only by
 * chance.  From obsdmalloc.
 */
static void
t_lock_reentry(void)
{
	int i, n;

	otto_free(otto_malloc(1));
	n = otto_test_pool_count();
	CHECK(n > 1);
	alarm(5);
	for (i = 1; i < n; i++)	/* whichever pool this thread uses */
		otto_malloc_lock(i);
	otto_free(otto_malloc(1));
}

static void
t_recallocarray(void)
{
	unsigned char *p = otto_calloc(10, 4);
	size_t i;

	fill(p, 40, 9);
	p = otto_recallocarray(p, 10, 1000, 4);
	CHECK(p != NULL);
	CHECK(check_fill(p, 40, 9));
	for (i = 40; i < 4000; i++)
		CHECK(p[i] == 0);
	p = otto_recallocarray(p, 1000, 5, 4);
	CHECK(p != NULL && check_fill(p, 20, 9));
	otto_free(p);
	errno = 0;
	CHECK(otto_recallocarray(NULL, 0, SIZE_MAX / 2, 3) == NULL);
	CHECK(errno == ENOMEM);
	errno = 0;
	CHECK(otto_recallocarray(NULL, 0, times_16_is_96, 16) == NULL);
	CHECK(errno == ENOMEM);
}

/*
 * OTTO FIX (#1), found by fuzzing upstream rev 1.303: posix_memalign() and
 * aligned_alloc() round small requests up (1282 bytes at 4096 alignment
 * became a 4096-byte block), and recallocarray() then rejected the correct
 * old size and aborted.  The man page allows the size of any earlier
 * allocation.
 */
static void
t_recallocarray_memalign(void)
{
	static const size_t cases[][2] = {	/* alignment, size */
		{ 4096, 1282 }, { 4096, 1 }, { 2048, 600 }, { 64, 3 },
		{ 8192, 100 }, { 65536, 3000 }, { 4096, 3000 }, { 16, 2500 },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		size_t al = cases[i][0], sz = cases[i][1];
		unsigned char *p = NULL;
		size_t j;

		CHECK(otto_posix_memalign((void **)&p, al, sz) == 0);
		fill(p, sz, 4);
		p = otto_recallocarray(p, sz, sz + 5000, 1);
		CHECK(p != NULL && check_fill(p, sz, 4));
		for (j = sz; j < sz + 5000; j++)
			CHECK(p[j] == 0);
		otto_free(p);

		p = otto_aligned_alloc(al, al * ((sz + al - 1) / al));
		CHECK(p != NULL);
		p = otto_recallocarray(p, al * ((sz + al - 1) / al), 7, 1);
		CHECK(p != NULL);
		otto_free(p);
	}
}

/* OTTO FIX (#1), found by fuzzing: zero-size aligned requests too. */
static void
t_recallocarray_aligned_zero(void)
{
	void *p = otto_aligned_alloc(256, 0);

	CHECK(p != NULL);
	p = otto_recallocarray(p, 0, 10, 1);
	CHECK(p != NULL);
	otto_free(p);
}

/*
 * OTTO FIX (#5), found by fuzzing: realloc() may shrink a large block in
 * place and keep its old recorded size (so the spare pages are unmapped
 * later).  recallocarray() with the new, correct size then failed
 * upstream's "at least half the recorded size" check: 8438 -> 4097 has a
 * recorded 8438, half of which is 4219.
 */
static void
t_recallocarray_after_shrink(void)
{
	static const size_t cases[][2] = {	/* from, to */
		{ 8438, 4097 }, { 66306, 32769 }, { 149829, 74150 },
		{ 1 << 20, (1 << 19) + 1 },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		unsigned char *p = otto_malloc(cases[i][0]);

		fill(p, cases[i][0], 2);
		p = otto_realloc(p, cases[i][1]);
		CHECK(p != NULL && check_fill(p, cases[i][1], 2));
		p = otto_recallocarray(p, cases[i][1], cases[i][1] + 1, 1);
		CHECK(p != NULL && check_fill(p, cases[i][1], 2));
		CHECK(p[cases[i][1]] == 0);
		otto_free(p);
	}
}

/* With canaries, aligned chunks get the same overflow check as malloc. */
static void
t_memalign_canary_exact(void)
{
	void *p = NULL;

	CHECK(otto_posix_memalign(&p, 1024, 100) == 0);
	CHECK(otto_malloc_usable_size(p) == 100);
	otto_free(p);
}

static void
t_memalign_canary_overflow(void)
{
	char *p = NULL;

	CHECK(otto_posix_memalign((void **)&p, 1024, 100) == 0);
	p[100] ^= 0xff;		/* 'x' matched the canary 1 time in 256 */
	otto_free(p);
}

/*
 * OTTO FIX (#18), from obsdmalloc (OBM 7): aligned blocks between half a
 * page and a page (and any smaller request with an alignment of a page
 * or more) are laid out as a whole page from its start.  Upstream
 * recorded only the page, so with canaries the slack after the request
 * went unchecked.
 */
static void
aligned_overflow(size_t al, size_t sz)
{
	char *p = NULL;

	CHECK(otto_posix_memalign((void **)&p, al, sz) == 0);
	CHECK(((uintptr_t)p & (al - 1)) == 0);
	p[sz] ^= 0xff;		/* one byte past the request */
	otto_free(p);
}

/* named after their sizes with 4K pages */
static void
t_aligned_canary_64_3000(void)
{
	aligned_overflow(64, scaled(3000));
}

static void
t_aligned_canary_4096_100(void)
{
	aligned_overflow(scaled(4096), 100);
}

static void
t_aligned_canary_4096_2100(void)
{
	aligned_overflow(scaled(4096), scaled(2100));
}

static void
t_aligned_canary_8192_100(void)
{
	aligned_overflow(scaled(8192), 100);
}

/* ... and their true size is used everywhere, with canaries on or off. */
static void
t_aligned_canary_sizes(void)
{
	const size_t cases[][2] = {		/* alignment, size */
		{ 64, scaled(3000) }, { scaled(4096), 100 },
		{ scaled(4096), scaled(2100) }, { scaled(8192), 100 },
		{ scaled(4096), 0 }, { scaled(65536), scaled(4000) },
	};
	const char *o = getenv("OTTO_MALLOC_OPTIONS");
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		size_t al = cases[i][0], sz = cases[i][1];
		unsigned char *p = NULL, *q;

		CHECK(otto_posix_memalign((void **)&p, al, sz) == 0);
		if (o != NULL && strchr(o, 'C') != NULL)
			CHECK(otto_malloc_usable_size(p) == sz);   /* exact */
		else
			CHECK(otto_malloc_usable_size(p) >= sz);
		memset(p, 0x33, otto_malloc_usable_size(p));	/* all usable */
		fill(p, sz, 6);
		q = otto_realloc(p, sz + scaled(5000));	/* grows */
		CHECK(q != NULL && check_fill(q, sz, 6));
		otto_free(q);

		CHECK(otto_posix_memalign((void **)&p, al, sz) == 0);
		fill(p, sz, 6);
		q = otto_realloc(p, sz / 2 + 1);	/* shrinks */
		CHECK(q != NULL && check_fill(q, sz / 2 + 1 < sz ?
		    sz / 2 + 1 : sz, 6));
		otto_free(q);

		CHECK(otto_posix_memalign((void **)&p, al, sz) == 0);
		fill(p, sz, 6);
		q = otto_recallocarray(p, sz, sz + 10, 1);
		CHECK(q != NULL && check_fill(q, sz, 6));
		otto_free(q);

		CHECK(otto_posix_memalign((void **)&p, al, sz) == 0);
		otto_freezero(p, sz);
		p = otto_aligned_alloc(al, sz);
		CHECK(p != NULL);
		otto_free(p);
	}
}

/* recallocarray() with a larger old size than was asked for, too */
static void
t_aligned_canary_recalloc_big(void)
{
	char *p = NULL;
	size_t sz = scaled(3000);

	CHECK(otto_posix_memalign((void **)&p, 64, sz) == 0);
	(void)otto_recallocarray(p, sz + 1, scaled(4000), 1);
}

/* realloc() moving the block copies the request, not its canary */
static void
t_aligned_canary_realloc_no_leak(void)
{
	unsigned char *p = NULL, *q;
	size_t sz = scaled(3000), i;

	CHECK(otto_posix_memalign((void **)&p, 64, sz) == 0);
	memset(p, 0, sz);
	q = otto_realloc(p, scaled(20000));	/* a new block */
	CHECK(q != NULL);
	for (i = sz; i < sz + 32; i++)
		CHECK(q[i] == 0 || q[i] == 0xdb || q[i] == 0xdf);
	otto_free(q);
}

/* freezero() with more than was asked for is caught by the true size */
static void
t_aligned_canary_freezero_big(void)
{
	char *p = NULL;
	size_t sz = scaled(3000);

	CHECK(otto_posix_memalign((void **)&p, 64, sz) == 0);
	otto_freezero(p, sz + 1);
}

/* The misuse checks that remain: an old size larger than the block ... */
static void
t_recallocarray_oldsize_too_big(void)
{
	char *p = otto_malloc(100000);

	(void)otto_recallocarray(p, 200000, 300000, 1);
}

/* ... or far smaller than a block bigger than a page. */
static void
t_recallocarray_oldsize_too_small(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	char *p = otto_malloc(25 * pg);	/* many pages, a guard page or not */

	(void)otto_recallocarray(p, 100, 75 * pg, 1);
}

/*
 * OTTO FIX (#38): with guard pages, a block of two pages and its guard
 * passed for one that realloc() had shrunk in place, which never happens
 * with guard pages, and any old size was accepted.  From obsdmalloc
 * (OBM 24).
 */
static void
t_recallocarray_oldsize_too_small_guard(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	char *p = otto_malloc(pg + 100);

	(void)otto_recallocarray(p, 100, 10 * pg, 1);
}

static void
t_freezero(void)
{
	char *p = otto_malloc(100), *q = otto_malloc(100000);

	memset(p, 1, 100);
	memset(q, 1, 100000);
	otto_freezero(p, 100);
	otto_freezero(q, 100000);
	otto_freezero(NULL, 10);
}

static void
t_conceal(void)
{
	unsigned char *p = otto_malloc_conceal(300), *q;
	size_t i;

	CHECK(p != NULL);
	fill(p, 300, 1);
	q = otto_calloc_conceal(100, 100);
	CHECK(q != NULL);
	for (i = 0; i < 10000; i++)
		CHECK(q[i] == 0);
	p = otto_realloc(p, 5000);
	CHECK(p != NULL && check_fill(p, 300, 1));
	otto_free(p);
	otto_free(q);
}

/* --------------------------------------------------------- usable size */

static void
t_usable_size(void)
{
	static const size_t sizes[] = { 1, 7, 16, 100, 1000, 2048, 2049,
	    4000, 4096, 5000, 100000 };
	size_t i;

	CHECK(otto_malloc_usable_size(NULL) == 0);
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		unsigned char *p = otto_malloc(sizes[i]);
		size_t u = otto_malloc_usable_size(p);

		CHECK(u >= sizes[i]);
		memset(p, 0x11, u);	/* all of it really is usable */
		otto_free(p);
	}
	{
		void *z = otto_malloc(0);
		CHECK(otto_malloc_usable_size(z) == 0);
		otto_free(z);
	}
}

/*
 * Every byte malloc_usable_size() reports belongs to the program, so
 * realloc must keep all of them, also when it moves the block.  SQLite
 * sizes its arrays by malloc_usable_size(); obsdmalloc, the same code,
 * lost SQLite's last VDBE op (OP_Halt) that way and Firefox crashed.
 */
static void
t_usable_survives_realloc(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	size_t sizes[] = { 100, 1000, 2000, pg / 2 + 1, pg - 100, pg - 1,
	    pg + 1, 2 * pg - 24, 8160, 3 * pg + 5, 16 * pg + 123 };
	size_t n, i;

	for (n = 0; n < sizeof(sizes) / sizeof(sizes[0]); n++) {
		unsigned char *p = otto_malloc(sizes[n]), *q;
		void *want, *next = MAP_FAILED;
		size_t u;

		CHECK(p != NULL);
		u = otto_malloc_usable_size(p);
		CHECK(u >= sizes[n]);
		for (i = 0; i < u; i++)
			p[i] = (unsigned char)(i * 7 + 1);
		/* occupy the page after the block, so it can't grow there */
		want = (void *)(((uintptr_t)p + u + pg - 1) &
		    ~(uintptr_t)(pg - 1));
#ifdef MAP_FIXED_NOREPLACE
		next = mmap(want, pg, PROT_READ | PROT_WRITE, MAP_ANON |
		    MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0);
#endif
		if (next != MAP_FAILED && next != want) {
			munmap(next, pg);
			next = MAP_FAILED;
		}
		q = otto_realloc(p, 4 * u + pg);
		CHECK(q != NULL);
		for (i = 0; i < u; i++)
			CHECK(q[i] == (unsigned char)(i * 7 + 1));
		otto_free(q);
		if (next != MAP_FAILED)
			munmap(next, pg);
	}
}

/* With canaries, bytes past the request are canary, so report exactly. */
static void
t_usable_size_canaries(void)
{
	static const size_t sizes[] = { 1, 7, 16, 100, 1000, 2048, 2049,
	    4000, 4096, 5000, 100000 };
	size_t i;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		unsigned char *p = otto_malloc(sizes[i]);
		size_t u;

		CHECK(otto_malloc_usable_size(p) == sizes[i]);
		/*
		 * A shrinking realloc may keep the old block and its old
		 * size; what matters is that every reported byte can be
		 * written without tripping the canary check in free().
		 */
		p = otto_realloc(p, sizes[i] / 2 + 1);
		u = otto_malloc_usable_size(p);
		CHECK(u >= sizes[i] / 2 + 1 && u <= sizes[i]);
		memset(p, 0x11, u);
		otto_free(p);
	}
}

static void
t_usable_size_freed(void)
{
	char *keep = otto_malloc(64), *p = otto_malloc(64);

	otto_free(p);		/* p now waits in the delayed-free list */
	(void)otto_malloc_usable_size(p);
	otto_free(keep);
}

static void
t_usable_size_aligned(void)
{
	void *p = NULL;

	CHECK(otto_posix_memalign(&p, scaled(8192), scaled(3000)) == 0);
	CHECK(otto_malloc_usable_size(p) >= scaled(3000));
	memset(p, 0, otto_malloc_usable_size(p));
	otto_free(p);
}

static void
t_getsize_alias(void)
{
	void *p = otto_malloc(77);

	CHECK(otto_getsize(p) == otto_malloc_usable_size(p));
	otto_free(p);
}

static void
t_usable_size_bogus(void)
{
	char *p = otto_malloc(64);

	(void)otto_malloc_usable_size(p + 16);
}

/* ------------------------------------------------- error detection */

static void
t_double_free_F(void)
{
	void *p = otto_malloc(32);

	otto_free(p);
	otto_free(p);
}

/* Default options: caught at the latest when p leaves the delayed list. */
static void
t_double_free_default(void)
{
	enum { N = 1000 };
	static void *v[N];
	void *p;
	int i;

	for (i = 0; i < N; i++)
		v[i] = otto_malloc(32);
	p = otto_malloc(32);
	otto_free(p);
	otto_free(p);
	for (i = 0; i < N; i++)
		otto_free(v[i]);
}

/*
 * OTTO FIX (#2): a double free inside the delayed-free window is caught at
 * once with default options.  Upstream only caught it when both frees
 * happened to pick the same one of 16 slots, or later, and missed it
 * entirely if the chunk was handed out again in between.
 */
static void
t_double_free_immediate(void)
{
	int i, status;

	/* each child double-frees once and then carries on as if fine */
	for (i = 0; i < 32; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			void *p = otto_malloc(32);

			otto_free(p);
			otto_free(p);
			_exit(0);	/* not caught */
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	}
}

/* Upstream returned a freed chunk as live when the new size fit in it. */
static void
t_realloc_after_free(void)
{
	char *keep = otto_malloc(32), *p = otto_malloc(32);

	otto_free(p);
	p = otto_realloc(p, 30);
	otto_free(keep);
}

static void
t_freezero_after_free(void)
{
	char *p = otto_malloc(32);

	otto_free(p);
	otto_freezero(p, 32);
}

static void
t_recallocarray_after_free(void)
{
	char *p = otto_malloc(32);

	otto_free(p);
	(void)otto_recallocarray(p, 32, 33, 1);
}

/*
 * OTTO FIX (#12), from obsdmalloc (OBM 6): recallocarray() with equal old
 * and new sizes returned p at once, before any check: a freed (or never
 * allocated) pointer came back as live, and a freed large block could
 * then be handed out twice.  Upstream behaviour.
 */
static void
t_recallocarray_same_size(void)
{
	char *p = otto_calloc(1, 100), *q;

	memset(p, 7, 100);
	q = otto_recallocarray(p, 100, 100, 1);
	CHECK(q == p && q[99] == 7);
	otto_free(q);
}

static void
t_recallocarray_same_freed_small(void)
{
	char *keep = otto_malloc(32), *p = otto_malloc(32);

	otto_free(p);
	(void)otto_recallocarray(p, 32, 32, 1);
	otto_free(keep);
}

static void
t_recallocarray_same_freed_large(void)
{
	char *p = otto_malloc(100000);

	otto_free(p);
	(void)otto_recallocarray(p, 100000, 100000, 1);
}

/*
 * OTTO FIX (#13), from obsdmalloc (OBM 8): realloc() of a pointer into
 * the middle of a large block was accepted (free() rejects it): the data
 * slid, bytes past the block were read, and the interior pointer could
 * come back as live.  Upstream behaviour.
 */
static void
t_realloc_large_interior_shrink(void)
{
	char *p = otto_malloc(100000);

	(void)otto_realloc(p + 16, 90000);
}

static void
t_realloc_large_interior_moved(void)
{
	char *p = otto_malloc(scaled(3000));	/* moved to the page's end */

	(void)otto_realloc(p + 16, scaled(3500));
}

/*
 * OTTO FIX (#15), from obsdmalloc (OBM 3): each pool's lock index
 * (d->mutex) lives in its writable descriptor and selects a mutex.  If
 * corruption changed it, the next call must abort cleanly, not index the
 * lock array out of bounds, nor (with another pool's valid index) let two
 * pools share a lock.
 */
static void
corrupt_index_then_allocate(int value)
{
	int i, n;

	otto_free(otto_malloc(1));
	n = otto_test_pool_count();
	CHECK(n > 1);
	for (i = 1; i < n; i++)	/* whichever pool this thread uses */
		otto_test_set_pool_index(i, value);
	otto_free(otto_malloc(16));
}

static void
t_pool_index_high(void)
{
	corrupt_index_then_allocate(1000);
}

static void
t_pool_index_negative(void)
{
	corrupt_index_then_allocate(-5);
}

/* far out of range: even reading the pool table with it would fault */
static void
t_pool_index_huge(void)
{
	corrupt_index_then_allocate(0x7fffffff);
}

static void
t_pool_index_swapped(void)
{
	int i, n;

	otto_free(otto_malloc(1));
	n = otto_test_pool_count();
	CHECK(n > 2);
	for (i = 1; i < n; i++)
		otto_test_set_pool_index(i, i == 1 ? 2 : 1);
	otto_free(otto_malloc(16));
}

/* ... and the lock function itself refuses an index past its array */
static void
t_lock_index_range(void)
{
	otto_free(otto_malloc(1));
	otto_malloc_lock(40);
}

/* a block moved to its page's end, passed by its page's start */
static void
t_recallocarray_same_page_start(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n = pg - 100;
	char *p = otto_malloc(n);
	char *page = (char *)((uintptr_t)p & ~(uintptr_t)(pg - 1));

	CHECK(p != NULL);
	CHECK(page != p);	/* such sizes move to the page's end */
	(void)otto_recallocarray(page, n, n, 1);
}

static void
t_recallocarray_same_stack(void)
{
	char buf[64];

	otto_free(otto_malloc(1));
	(void)otto_recallocarray(buf, 8, 8, 1);
}

#if defined(__linux__)
/* Is every mapping that contains [p, p+len) marked "dd" (no dump)? */
static int
not_dumped(void *p, size_t len)
{
	FILE *f = fopen("/proc/self/smaps", "r");
	char line[512];
	uintptr_t lo = 0, hi = 0, a = (uintptr_t)p;
	int in = 0, result = -1;

	CHECK(f != NULL);
	while (fgets(line, sizeof(line), f) != NULL) {
		unsigned long s, e;

		if (sscanf(line, "%lx-%lx ", &s, &e) == 2) {
			lo = s;
			hi = e;
			in = a >= lo && a < hi;
			continue;
		}
		if (in && strncmp(line, "VmFlags:", 8) == 0) {
			result = strstr(line, " dd") != NULL;
			if (!result || a + len <= hi)
				break;
			a = hi;		/* continues in the next mapping */
		}
	}
	fclose(f);
	return result == 1;
}

/*
 * OTTO FIX (#3): memory from malloc_conceal() stays out of core dumps,
 * as on OpenBSD (MAP_CONCEAL); and ordinary memory is still dumped.
 */
static void
t_conceal_nodump(void)
{
	static const size_t sizes[] = { 10, 2000, 3000, 5000, 1 << 20 };
	size_t i;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		char *p = otto_malloc_conceal(sizes[i]);
		char *q = otto_malloc(sizes[i]);

		CHECK(p != NULL && q != NULL);
		CHECK(not_dumped(p, sizes[i]));
		CHECK(!not_dumped(q, sizes[i]));
		p = otto_realloc(p, sizes[i] * 3);	/* still concealed */
		CHECK(not_dumped(p, sizes[i] * 3));
		otto_free(p);
		otto_free(q);
	}
}
#endif

static void
t_free_interior_chunk(void)
{
	char *p = otto_malloc(64);

	otto_free(p + 16);
}

static void
t_free_misaligned_chunk(void)
{
	char *p = otto_malloc(64);

	otto_free(p + 1);
}

static void
t_free_stack(void)
{
	char buf[64];

	otto_free(otto_malloc(1));
	otto_free(buf);
}

static void
t_free_page0(void)
{
	otto_free(otto_malloc(1));
	otto_free((void *)1);
}

static void
t_free_large_interior(void)
{
	char *p = otto_malloc(100000);

	otto_free(p + 8192);
}

static void
t_free_moved_interior(void)
{
	/* between half a page and a page: shifted towards the page end */
	char *p = otto_malloc(scaled(3000));

	otto_free(p - 16);
}

static void
t_free_libc_pointer(void)
{
	otto_free(otto_malloc(1));
	otto_free(malloc(100));
}

static void
t_free_before_init(void)
{
	char buf[16];

	otto_free(buf);
}

static void
t_overflow_canary(void)
{
	char *p = otto_malloc(20);

	p[20] ^= 0xff;		/* always differs from the canary */
	otto_free(p);
}

static void
t_overflow_canary_large(void)
{
	size_t sz = scaled(5000);
	char *p = otto_malloc(sz);

	p[sz] ^= 0xff;		/* always differs from the canary */
	otto_free(p);
}

/*
 * OTTO FIX (#16), from obsdmalloc (OBM 2): upstream fills every canary
 * byte with the same random value, so an overflow that writes canary
 * bytes it has seen (or one guessed value) everywhere passes the check.
 * Here, copy the second canary byte over the first: undetectable
 * upstream, caught when each byte differs.  64 tries, so a chance match
 * cannot hide it: all 64 blocks are live at once, so each is at its own
 * address.  Freed and allocated again, a large block came back from the
 * page cache at the same address every time, so the 64 tries were one,
 * and 1 run in 256 passed by chance (obsdmalloc's copy of this test, 3
 * of 400 on FreeBSD arm64, 2026-12-04).
 */
static void
canary_copy(size_t size)
{
	char *p[64];
	int i;

	for (i = 0; i < 64; i++)
		CHECK((p[i] = otto_malloc(size)) != NULL);
	for (i = 0; i < 64; i++) {
		p[i][size] = p[i][size + 1];
		otto_free(p[i]);
	}
}

static void
t_canary_copy_small(void)
{
	canary_copy(20);
}

static void
t_canary_copy_large(void)
{
	canary_copy(scaled(5000));
}

/*
 * OTTO FIX (#17), from obsdmalloc (OBM 9): with canaries, realloc()
 * copied the old chunk's canary bytes into the new block, and growing a
 * block in place exposed them: readable canary bytes help forge an
 * overflow that keeps them.  A canary byte is never 0 or a junk byte
 * (#16), so the bytes past the old request must be only those.
 */
static int
no_canary_bytes(const unsigned char *p, size_t from, size_t to)
{
	for (; from < to; from++)
		if (p[from] != 0 && p[from] != 0xdb && p[from] != 0xdf)
			return 0;
	return 1;
}

static void
t_realloc_no_canary_leak(void)
{
	int i;

	for (i = 0; i < 100; i++) {
		unsigned char *a = otto_malloc(10), *b;

		memset(a, 0, 10);
		b = otto_realloc(a, 40);		/* a new chunk */
		CHECK(b != NULL && no_canary_bytes(b, 10, 40));
		otto_free(b);
		a = otto_malloc(20);
		memset(a, 0, 20);
		b = otto_realloc(a, 30);		/* in place, same bucket */
		CHECK(b != NULL && no_canary_bytes(b, 20, 30));
		otto_free(b);
	}
}

/* ... nor when a large block grows within its pages */
static void
t_realloc_no_canary_leak_large(void)
{
	size_t n = (size_t)sysconf(_SC_PAGESIZE) + 900;
	int i;

	for (i = 0; i < 50; i++) {
		unsigned char *a = otto_malloc(n), *b;

		memset(a, 0, n);
		b = otto_realloc(a, n + 1000);		/* same two pages */
		CHECK(b != NULL && no_canary_bytes(b, n, n + 1000));
		otto_free(b);
	}
}

/* ... nor when a large block grows in place into the pages after it */
static void
t_realloc_no_canary_leak_grow(void)
{
	/* more than one page: a smaller block is moved to its page's end */
	size_t sz = 16 * (size_t)sysconf(_SC_PAGESIZE), n = sz - 100;
	int try;

	(void)otto_malloc(1);
	for (try = 0; try < 256; try++) {
		unsigned char *p, *q, *r;

		/* make room after the block, as realloc_in_place does */
		r = mmap(NULL, 3 * sz, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		CHECK(r != MAP_FAILED);
		munmap(r, 2 * sz);
		p = otto_malloc(n);
		CHECK(p != NULL);
		munmap(r + 2 * sz, sz);
		q = map_at(p + sz, sz);
		if (q == MAP_FAILED)
			continue;
		munmap(q, sz);
		memset(p, 0, n);
		q = otto_realloc(p, 2 * sz);
		CHECK(q != NULL);
		/* moved (a hint the kernel ignored): nothing was exposed */
		if (q == p)
			CHECK(no_canary_bytes(q, n, sz));
		otto_free(q);
		return;
	}
	CHECK(!"no block with free space after it");
}

/* An overflow writing one value over the whole canary is caught too. */
static void
t_canary_uniform_overwrite(void)
{
	int i;

	for (i = 0; i < 64; i++) {
		char *p = otto_malloc(20);

		memset(p + 20, p[20], 12);
		otto_free(p);
	}
}

static void
t_freezero_short(void)
{
	char *p = otto_malloc(20);

	otto_freezero(p, 21);
}

static void
t_uaf_write(void)
{
	char *p = otto_malloc(64), *q = otto_malloc(64);

	otto_free(p);
	memset(p, 0, 64);
	otto_free(q);
}

static void
t_guard_page(void)
{
	volatile char *p = otto_malloc(65536);

	p[65535] = 1;
	p[65536] = 1;		/* must fault: guard page */
}

/* ----------------------------------------------------------- options */

static void
t_xmalloc(void)
{
	(void)otto_malloc(SIZE_MAX / 2);
}

static void
t_legacy_env_ignored(void)
{
	/* MALLOC_OPTIONS=X is set, but must not affect ottomalloc */
	CHECK(otto_malloc(SIZE_MAX / 2) == NULL);
}

/* ----------------------------------------------------------- threads */

#define NTHREADS	8

static void *
stress_thread(void *arg)
{
	enum { SLOTS = 512, ITER = 100000 };
	unsigned char *v[SLOTS] = { 0 };
	size_t sz[SLOTS] = { 0 };
	unsigned seed = (unsigned)(uintptr_t)arg * 2654435761u;
	int i;

	for (i = 0; i < ITER; i++) {
		unsigned r, s;

		seed = seed * 1103515245 + 12345;
		r = seed >> 8;
		s = r % SLOTS;
		if (v[s] != NULL) {
			if (!check_fill(v[s], sz[s], s))
				abort();
			if (r & 0x100) {
				otto_free(v[s]);
				v[s] = NULL;
				continue;
			}
		}
		sz[s] = (r & 0x7) == 0 ? (r >> 4) % 200000 : (r >> 4) % 3000;
		switch ((r >> 9) & 3) {
		case 0:
			v[s] = otto_realloc(v[s], sz[s]);
			break;
		case 1:
			otto_free(v[s]);
			v[s] = otto_calloc(1, sz[s]);
			break;
		default:
			otto_free(v[s]);
			v[s] = otto_malloc(sz[s]);
		}
		if (v[s] == NULL)
			abort();
		fill(v[s], sz[s], s);
	}
	for (i = 0; i < SLOTS; i++)
		otto_free(v[i]);
	return NULL;
}

static void
t_threads_stress(void)
{
	pthread_t t[NTHREADS];
	int i;

	for (i = 0; i < NTHREADS; i++)
		CHECK(pthread_create(&t[i], NULL, stress_thread,
		    (void *)(uintptr_t)(i + 1)) == 0);
	for (i = 0; i < NTHREADS; i++)
		pthread_join(t[i], NULL);
}

/* Memory allocated by one thread and freed by another (other pool). */
enum { XN = 4096 };
static void *xv[XN];

static void *
cross_alloc(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < XN; i++) {
		xv[i] = otto_malloc(1 + (i * 37) % 9000);
		fill(xv[i], 1 + (i * 37) % 9000, (unsigned)i);
	}
	return NULL;
}

static void *
cross_free(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < XN; i++) {
		if (!check_fill(xv[i], 1 + (i * 37) % 9000, (unsigned)i))
			abort();
		xv[i] = otto_realloc(xv[i], 100);
		otto_free(xv[i]);
	}
	return NULL;
}

static void
t_threads_cross_free(void)
{
	pthread_t a, b;
	int round;

	for (round = 0; round < 20; round++) {
		CHECK(pthread_create(&a, NULL, cross_alloc, NULL) == 0);
		pthread_join(a, NULL);
		CHECK(pthread_create(&b, NULL, cross_free, NULL) == 0);
		pthread_join(b, NULL);
	}
}

static volatile int stop_spinning;

static void *
spinner(void *arg)
{
	size_t n = 1;

	(void)arg;
	while (!stop_spinning) {
		n = (n * 7 + 13) % 10000;
		otto_free(otto_malloc(n + 1));
	}
	return NULL;
}

static void *
child_worker(void *arg)
{
	int j;

	(void)arg;
	for (j = 0; j < 1000; j++)
		otto_free(otto_malloc((size_t)j * 13));
	return NULL;
}

/*
 * OTTO FIX (#21), from obsdmalloc: a detected error must abort even in a
 * thread with a cancellation request pending.  The diagnostic is written
 * with dprintf, a cancellation point, and acting on the request there
 * would end the thread instead -- with a pool lock held, and the error
 * ignored.
 */
static void *
cancelled_double_free(void *arg)
{
	char *p = arg;

	pthread_cancel(pthread_self());	/* pending: deferred */
	otto_free(p);
	otto_free(p);
	return NULL;
}

static void
t_cancel_during_error(void)
{
	pthread_t t;

	CHECK(pthread_create(&t, NULL, cancelled_double_free,
	    otto_malloc(32)) == 0);
	pthread_join(t, NULL);
	sleep(1);			/* not reached if the error aborted */
}

/*
 * ... and the first allocation, which sets up the pools under a lock and
 * reads the options file (open and read are cancellation points), must
 * not end the thread there: the lock would stay held, and every later
 * first allocation would hang.
 */
static void *
cancelled_first_alloc(void *arg)
{
	(void)arg;
	pthread_cancel(pthread_self());	/* pending: deferred */
	otto_free(otto_malloc(32));
	return NULL;
}

static void
t_cancel_during_setup(void)
{
	pthread_t t;

	alarm(10);			/* a hang fails the test */
	CHECK(pthread_create(&t, NULL, cancelled_first_alloc, NULL) == 0);
	pthread_join(t, NULL);
	otto_free(otto_malloc(32));
}

/*
 * OTTO FIX (#33): an options file that is there but cannot be read
 * warns (tests/conf_test.c), but a missing one is the normal case and
 * says nothing, also when a directory on its path is a file (ENOTDIR).
 * The test objects read /dev/null/ottomalloc.conf, which is just that:
 * setting the pools up must write nothing on stderr.
 */
static void
t_conf_notdir_silent(void)
{
	char buf[512];
	int fd[2], saved;
	ssize_t n;

	CHECK(otto_test_pool_count() == 0);	/* the first allocation */
	CHECK(pipe(fd) == 0);
	saved = dup(STDERR_FILENO);
	CHECK(saved >= 0 && dup2(fd[1], STDERR_FILENO) == STDERR_FILENO);
	otto_free(otto_malloc(32));
	CHECK(dup2(saved, STDERR_FILENO) == STDERR_FILENO);
	close(saved);
	close(fd[1]);
	CHECK(otto_test_pool_count() > 0);
	n = read(fd[0], buf, sizeof(buf) - 1);
	close(fd[0]);
	if (n > 0) {
		buf[n] = '\0';
		fprintf(stderr, "unexpected output from setup: %s", buf);
	}
	CHECK(n == 0);
}

/*
 * OTTO FIX (#34), from obsdmalloc (OBM 13): OpenBSD's arc4random_uniform()
 * returns 0 for any bound below 2, and malloc.c relies on it (its pool
 * placement bound, d_avail, is 0 when the pool descriptors fill their
 * pages exactly).  NetBSD's libc divides by the bound and dies of SIGFPE
 * on 0.  Stand in for that libc and check the bound below 2 never gets
 * through.
 */
static uint32_t
netbsd_uniform(uint32_t upper_bound)
{
	if (upper_bound == 0)
		raise(SIGFPE);		/* as NetBSD's division does */
	return arc4random() % upper_bound;
}

static void
t_uniform_small_bounds(void)
{
	otto_test_set_uniform(netbsd_uniform);
	CHECK(otto_test_uniform(0) == 0);
	CHECK(otto_test_uniform(1) == 0);
	CHECK(otto_test_uniform(7) < 7);
}

/*
 * OTTO FIX (#19), from obsdmalloc (OBM 5): each pool keeps a batch of up
 * to 31 unused random bytes in its descriptor, which fork copies, so every
 * child started out making its parent's next choices (chunk slots,
 * delayed-free slots, cache picks).  Two siblings' first allocation must
 * match only by chance: about 1 in 127 for a 32-byte chunk.
 */
static uintptr_t
first_alloc_in_child(void)
{
	uintptr_t a = 0;
	int fd[2], status;
	pid_t pid;

	CHECK(pipe(fd) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		a = (uintptr_t)otto_malloc(32);
		(void)!write(fd[1], &a, sizeof(a));
		_exit(0);
	}
	close(fd[1]);
	CHECK(read(fd[0], &a, sizeof(a)) == sizeof(a));
	close(fd[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	return a;
}

static void
first_choices(void)
{
	int t, i, same = 0;

	for (t = 0; t < 50; t++) {
		for (i = 0; i < 1000 + t; i++)	/* batch partly used */
			otto_free(otto_malloc(32));
		if (first_alloc_in_child() == first_alloc_in_child())
			same++;
	}
	CHECK(same <= 5);
}

/* In a fork child's own children too: its random bytes come from elsewhere. */
static void
t_fork_first_choices(void)
{
	int status;
	pid_t pid;

	first_choices();
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		first_choices();
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * Which threads share a pool (OTTO FIX #41, from obsdmalloc's OBM FIX
 * #32).  OpenBSD takes the kernel's thread id modulo the number of pools,
 * and its kernel picks thread ids at random, so nobody can tell which
 * threads will allocate next to each other.  With sequential numbers the
 * first and the eighth always shared a pool.  Even so, threads must be
 * spread evenly: each round of as many threads as there are pools for them
 * uses every pool once.
 */
#define POOL_ROUNDS	8
#define MAX_POOLS	32

static void *
note_pool(void *arg)
{
	otto_free(otto_malloc(1));
	*(int *)arg = otto_test_thread_pool();
	return NULL;
}

/* the pools of n new threads, started one after the other */
static void
note_pools(int *out, int n)
{
	pthread_t t;
	int i;

	for (i = 0; i < n; i++) {
		CHECK(pthread_create(&t, NULL, note_pool, &out[i]) == 0);
		CHECK(pthread_join(t, NULL) == 0);
	}
}

static void
t_thread_pools(void)
{
	int a[POOL_ROUNDS * MAX_POOLS], i, j, n, k, periodic = 1;

	note_pool(&a[0]);			/* this thread is the first */
	n = otto_test_pool_count() - 1;		/* pool 0: malloc_conceal */
	CHECK(n > 1 && n < MAX_POOLS);
	note_pools(a + 1, POOL_ROUNDS * n - 1);
	for (i = 0; i < POOL_ROUNDS * n; i += n)
		for (j = i; j < i + n; j++) {
			CHECK(a[j] >= 1 && a[j] <= n);
			for (k = i; k < j; k++)
				CHECK(a[j] != a[k]);	/* evenly spread */
		}
	for (i = 0; i < (POOL_ROUNDS - 1) * n; i++)
		if (a[i] != a[i + n])
			periodic = 0;
	if (periodic)
		fprintf(stderr, "threads i and i + %d always share a pool\n",
		    n);
	CHECK(!periodic);			/* by chance: 7!^-7 */
}

/* ... nor may the order be the same in every process. */
static void
t_thread_pools_differ(void)
{
	int i, pool, first = 0, fds[2], status, differ = 0;
	pid_t pid;

	for (i = 0; i < 16; i++) {
		CHECK(pipe(fds) == 0);
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			dup2(fds[1], STDOUT_FILENO);
			execl(self_path, self_path, PRINT_POOL, (char *)NULL);
			_exit(127);
		}
		close(fds[1]);
		CHECK(read(fds[0], &pool, sizeof(pool)) ==
		    (ssize_t)sizeof(pool));
		close(fds[0]);
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		CHECK(pool >= 1 && pool < MAX_POOLS);
		if (i == 0)
			first = pool;
		else if (pool != first)
			differ = 1;
	}
	if (!differ)
		fprintf(stderr, "the first thread's pool is always %d\n",
		    first);
	CHECK(differ);				/* by chance: 7^-15 */
}

/*
 * ... nor in two children of one process: an attacker who took over one
 * child of a forking server would know its siblings' order.
 */
static void
t_fork_thread_pools(void)
{
	int a[2][3 * MAX_POOLS], i, n, fds[2], status;
	size_t len;
	pid_t pid;

	otto_free(otto_malloc(1));
	n = otto_test_pool_count() - 1;
	CHECK(n > 1 && n < MAX_POOLS);
	len = 3 * n * sizeof(a[0][0]);
	for (i = 0; i < 2; i++) {
		CHECK(pipe(fds) == 0);
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			note_pools(a[i], 3 * n);
			CHECK(write(fds[1], a[i], len) == (ssize_t)len);
			_exit(0);
		}
		close(fds[1]);
		CHECK(read(fds[0], a[i], len) == (ssize_t)len);
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		close(fds[0]);
	}
	if (memcmp(a[0], a[1], len) == 0)
		fprintf(stderr, "two fork children spread their threads over "
		    "the pools in the same order\n");
	CHECK(memcmp(a[0], a[1], len) != 0);	/* by chance: 7!^-2 at most */
}

/*
 * fork() while other threads hold malloc locks must not deadlock.  The
 * child runs as many threads as there can be pools, so between them they
 * take every pool lock a spinner might have held at fork time.
 *
 * Two spinners per CPU, up to 16: more only slow fork() down, which waits
 * for each pool lock in turn.  With 16 on GNU/Hurd's one CPU, 6 forks took
 * 12 s, with 2 all 50 took 2 s.  From obsdmalloc.
 */
static void
t_fork_threads(void)
{
	enum { SPIN_MAX = 16, CHILD = 32 };
	pthread_t t[SPIN_MAX];
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	int i, status, spin;

	spin = ncpu > 0 && ncpu < SPIN_MAX / 2 ? 2 * (int)ncpu : SPIN_MAX;
	for (i = 0; i < spin; i++)
		CHECK(pthread_create(&t[i], NULL, spinner, NULL) == 0);
	for (i = 0; i < 50; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			pthread_t c[CHILD];
			int j;

			alarm(10);
			for (j = 0; j < CHILD; j++)
				if (pthread_create(&c[j], NULL, child_worker,
				    NULL) != 0)
					_exit(3);
			for (j = 0; j < CHILD; j++)
				pthread_join(c[j], NULL);
			_exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
	stop_spinning = 1;
	for (i = 0; i < spin; i++)
		pthread_join(t[i], NULL);
}

/*
 * fork() while other threads of the program are inside the C library's
 * arc4random_buf(): otto_malloc() must still work in the child, from a new
 * thread too.  FreeBSD's libc keeps its generator's lock held in the child
 * and skips it only while the child has one thread.  From obsdmalloc
 * (OBM 27).
 *
 * GNU/Hurd's glibc does the same to its getentropy(), which the library
 * reads around (#39).  Where the library has nothing better than a source
 * that hangs, the test says so instead: after a failure, and only then,
 * see whether that source, called without the library, hangs too.
 */
static void *
arc4_spinner(void *arg)
{
	/* large: a generator with a lock then holds it nearly all the time */
	static char buf[2][1 << 18];
	char *b = buf[arg != NULL];

	while (!stop_spinning)
		arc4random_buf(b, sizeof(buf[0]));
	return NULL;
}

static void *
child_random_once(void *arg)
{
	char b[8];

	(void)arg;
	otto_test_child_random(b, sizeof(b));
	return NULL;
}

/*
 * Wait for a fork child; after secs seconds, kill it and return 1.  Not
 * the child's own alarm(): on GNU/Hurd, a child stuck in getentropy() does
 * not die of it.
 */
static int
child_stuck(pid_t pid, int *status, int secs)
{
	struct timespec t0, t, ms10 = { 0, 10000000 };
	pid_t r;

	CHECK(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
	while ((r = waitpid(pid, status, WNOHANG)) == 0) {
		CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
		if (t.tv_sec - t0.tv_sec > secs) {
			(void)kill(pid, SIGKILL);
			CHECK(waitpid(pid, status, 0) == pid);
			return 1;
		}
		nanosleep(&ms10, NULL);
	}
	CHECK(r == pid);
	return 0;
}

static int
child_random_hangs(void)
{
	pthread_t c;
	int i, status;

	for (i = 0; i < 20; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			if (pthread_create(&c, NULL, child_random_once,
			    NULL) != 0)
				_exit(3);
			pthread_join(c, NULL);
			_exit(0);
		}
		if (child_stuck(pid, &status, 3))
			return 1;
	}
	return 0;
}

static void
fork_libc_random(int nofile)
{
	pthread_t t[2], c;
	struct rlimit rl;
	int i, n, status;

	otto_free(otto_malloc(1));	/* set up before the fork */
	for (i = 0; i < 2; i++)
		CHECK(pthread_create(&t[i], NULL, arc4_spinner,
		    i == 0 ? NULL : &t) == 0);
	for (i = 0; i < 20; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			if (nofile) {
				/* a low limit, then use it up: GNU/Hurd's
				 * alone does not stop open() */
				if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
					_exit(4);
				rl.rlim_cur = 64;
				if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
					_exit(5);
				for (n = 0; open("/dev/null", O_RDONLY) != -1;)
					if (++n > 100000)
						_exit(6);
			}
			if (pthread_create(&c, NULL, child_worker, NULL) != 0)
				_exit(3);
			pthread_join(c, NULL);
			_exit(0);
		}
		if (child_stuck(pid, &status, 10) && child_random_hangs())
			skip(otto_test_kernel_random() ?
			    "known system bug: getentropy() hangs after fork, "
			    "without ottomalloc too" :
			    "known system bug: the C library's arc4random "
			    "hangs after fork, and this build has no "
			    "getentropy() to use instead");
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
	stop_spinning = 1;
	for (i = 0; i < 2; i++)
		pthread_join(t[i], NULL);
}

static void
t_fork_libc_random(void)
{
	fork_libc_random(0);
}

/*
 * OTTO FIX (#39): the same in a child that can open no file.  The way
 * around GNU/Hurd's getentropy() must not need a file descriptor.
 */
static void
t_fork_libc_random_nofile(void)
{
	fork_libc_random(1);
}

/*
 * The same on any system: with a stand-in for a C library whose generator
 * must not be used in a fork child, no allocation there may call it,
 * neither the first ones, which set the pools up, nor later ones, in the
 * child's first thread or a new one.
 */
static pid_t random_owner;

static void
parent_only(void)
{
	static const char msg[] = "libc's arc4random used in a fork child\n";

	if (getpid() != random_owner) {
		(void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
		_exit(9);
	}
}

static void
parent_only_random(void *buf, size_t n)
{
	parent_only();
	arc4random_buf(buf, n);
}

static uint32_t
parent_only_uniform(uint32_t upper_bound)
{
	parent_only();
	return arc4random_uniform(upper_bound);
}

static void
t_fork_child_random(void)
{
	pthread_t c;
	int i, status;

	if (!otto_test_kernel_random())
		skip("built without getentropy()");
	random_owner = getpid();
	otto_test_set_random(parent_only_random);
	otto_test_set_uniform(parent_only_uniform);
	for (i = 0; i < 2; i++) {
		pid_t pid;

		CHECK((otto_test_pool_count() > 0) == (i == 1));
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			unsigned int seen = 0, k;

			child_worker(NULL);
			for (k = 0; k < 500; k++)
				seen |= 1U << otto_test_uniform(7);
			if (seen != 0x7f)
				_exit(4);
			if (pthread_create(&c, NULL, child_worker, NULL) != 0)
				_exit(3);
			pthread_join(c, NULL);
			_exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		otto_free(otto_malloc(1));	/* now set up before the fork */
	}
}

/*
 * OTTO FIX (#43): fork() in one thread while another makes the program's
 * first allocation.  Setting the pools up draws random bytes, and on its
 * first use NetBSD's arc4random() calls pthread_atfork(), which waits until
 * a fork() in progress is over.  That fork() waits, in the library's
 * prepare handler, for the lock that setup holds: setup must not hold it
 * during libc's first use.
 *
 * This prepare handler was registered last, so it runs first: fork() is
 * then under way, and has not reached the library's handler yet.
 */
static int fork_began, fork_ended;	/* set by the handlers below */
static int setup_draws;			/* setup is in arc4random_buf() */
static int setup_stuck;			/* ... and fork() waited for it */
static int setup_standin;		/* arc4random_buf() is the stand-in */

static int
flag_set(int *flag, int secs)
{
	struct timespec ms1 = { 0, 1000000 };
	int i;

	for (i = 0; i < secs * 1000; i++) {
		if (__atomic_load_n(flag, __ATOMIC_ACQUIRE))
			return 1;
		nanosleep(&ms1, NULL);
	}
	return 0;
}

static void
fork_begins(void)
{
	struct timespec ms200 = { 0, 200000000 };

	__atomic_store_n(&fork_began, 1, __ATOMIC_RELEASE);
	if (setup_standin)
		CHECK(flag_set(&setup_draws, 10));
	else			/* time enough to get into libc's */
		nanosleep(&ms200, NULL);
}

static void
fork_ends(void)
{
	__atomic_store_n(&fork_ended, 1, __ATOMIC_RELEASE);
}

/* arc4random_buf() whose first call waits for a fork() in progress */
static void
waits_for_fork(void *buf, size_t n)
{
	if (!__atomic_exchange_n(&setup_draws, 1, __ATOMIC_ACQ_REL) &&
	    !flag_set(&fork_ended, 5))
		setup_stuck = 1;
	arc4random_buf(buf, n);
}

static void *
first_malloc(void *arg)
{
	(void)arg;
	CHECK(flag_set(&fork_began, 10));
	otto_free(otto_malloc(100));
	return NULL;
}

static void
fork_during_setup(int standin)
{
	pthread_t t;
	pid_t pid;
	int status;

	alarm(30);
	setup_standin = standin;
	if (standin)
		otto_test_set_random(waits_for_fork);
	CHECK(pthread_atfork(fork_begins, fork_ends, NULL) == 0);
	CHECK(pthread_create(&t, NULL, first_malloc, NULL) == 0);
	CHECK(otto_test_pool_count() == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		child_worker(NULL);
		_exit(0);
	}
	CHECK(!child_stuck(pid, &status, 10));
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	pthread_join(t, NULL);
	CHECK(otto_test_pool_count() > 0);
	CHECK(!setup_stuck);
}

static void
t_fork_during_setup(void)
{
	fork_during_setup(1);
}

/* the same with the C library's own generator */
static void
t_fork_during_setup_libc(void)
{
	fork_during_setup(0);
}

/*
 * OTTO FIX (#23), option M (the default): mappings land at random
 * addresses, as every mmap() does on OpenBSD.  Linux and FreeBSD randomise
 * only where the mapping area starts and then pack mappings next to each
 * other, so an overflow off the end of one large block ran into the next,
 * and one leaked address gave away the others.  Of 64 large blocks
 * allocated in a row, few may lie within 1 MiB of the one before (kernel
 * placement: all of them; random placement in 64 MiB windows: about 2).
 * With only a hint, which FreeBSD's kernel ignores, there is nothing to
 * check.
 */
static void
t_mmap_scattered(void)
{
#if !defined(OTTO_TEST_HINT_ONLY)
	enum { N = 64 };
	size_t sz = 256 * 1024;
	char *p[N];
	int i, close = 0;

	for (i = 0; i < N; i++) {
		p[i] = otto_malloc(sz);
		CHECK(p[i] != NULL);
		p[i][0] = 1;
	}
	for (i = 1; i < N; i++) {
		uintptr_t a = (uintptr_t)p[i - 1], b = (uintptr_t)p[i];

		if ((a > b ? a - b : b - a) < 1024 * 1024)
			close++;
	}
	if (close > 16)
		fprintf(stderr, "%d of %d blocks next to the previous one\n",
		    close, N - 1);
	CHECK(close <= 16);
	for (i = 0; i < N; i++)
		otto_free(p[i]);
#endif
}

/*
 * Option M's default, the test's own copy of the rule in ottomalloc.c
 * (OTTO_RANDMAP_DEFAULT): off on GNU/Hurd, where GNU Mach keeps a
 * process's page tables until it exits (#35), and on NetBSD, whose kernel
 * panicked freeing the page tables of a process that had used it (#36);
 * on everywhere else.  The tests about M ask for it with OPT("M").
 */
#if defined(__gnu_hurd__) || defined(__NetBSD__)
#define WANT_M	0
#else
#define WANT_M	1
#endif

/*
 * Option M is on by default (WANT_M); m turns it off, a later M on again.
 * An undo is tested after its own letter (Mm), never only from the
 * default, which may already be off.
 */
static void
t_randmap_option(void)
{
	const char *o = getenv("OTTO_MALLOC_OPTIONS");
	const char *on = o != NULL ? strrchr(o, 'M') : NULL;
	const char *off = o != NULL ? strrchr(o, 'm') : NULL;
	int want = WANT_M;

	if (on != NULL && (off == NULL || on > off))
		want = 1;
	else if (off != NULL)
		want = 0;
	otto_free(otto_malloc(1));		/* options are read */
	CHECK(otto_test_randmap_on() == want);
}

/*
 * Option M's range must hold neither this thread's stack (its growth
 * space below it) nor the space the system keeps for the data segment,
 * from the break up by the data size limit: the hard one where finite
 * (a program may raise its soft one to it; FreeBSD: 32 GB), else 4 GiB
 * (#29).  NetBSD aarch64 puts programs at 8 GiB, inside a range from
 * 4 GiB up.  The break is read before the first allocation sets up the
 * library: the system malloc may move it later.  FreeBSD maps from the
 * bottom up, just above that space; FreeBSD 15 also places the main stack low.
 * Where the kernel maps above the highest address tried (48-bit aarch64,
 * near 2^48; the pattern build lowers the cap so that x86_64 has it too),
 * there must still be a range.  The stack's growth space is its size
 * limit below it, the hard one where finite (a program may raise its soft
 * one to it), else the soft one, else the 512 MiB the library assumes.
 * Until 2026-12-17 only the stack's own address was checked (from
 * obsdmalloc, 2026-12-07).
 */
static void
t_randmap_range(void)
{
	extern char end;
	uintptr_t r[2], here = (uintptr_t)&r, d0 = (uintptr_t)&end, d1 = 0;
	uintptr_t cap = (uintptr_t)1 << 40, s0 = (uintptr_t)512 << 20;
	struct rlimit rl;

#if !(defined(__FreeBSD__) && (defined(__aarch64__) || defined(__riscv)))
	d0 = (uintptr_t)sbrk(0);	/* the break: Linux puts it past end */
	d1 = d0 + ((uintptr_t)4 << 30);	/* no finite limit: 4 GiB */
#endif
	otto_free(otto_malloc(1));
	otto_test_randmap_range(r);
#if !defined(OTTO_TEST_HINT_ONLY)
	CHECK(r[1] != 0);		/* there must be one */
#endif
	if (r[1] == 0)
		skip("random placement, option M, found no range here");
	CHECK(r[0] < r[1]);
	if (getrlimit(RLIMIT_STACK, &rl) == 0) {
		if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < cap)
			s0 = (uintptr_t)rl.rlim_max;
		else if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < cap)
			s0 = (uintptr_t)rl.rlim_cur;
	}
	s0 = here > s0 ? here - s0 : 0;
	if (!(r[1] <= s0 || r[0] > here))
		fprintf(stderr, "range %#lx..%#lx overlaps the stack at %#lx "
		    "or its growth space from %#lx\n", (unsigned long)r[0],
		    (unsigned long)r[1], (unsigned long)here,
		    (unsigned long)s0);
	CHECK(r[1] <= s0 || r[0] > here);
	/* the hard limit, as a program may raise its soft one */
	if (getrlimit(RLIMIT_DATA, &rl) == 0) {
		if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < cap)
			d1 = d0 + (uintptr_t)rl.rlim_max;
		else if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < cap)
			d1 = d0 + (uintptr_t)rl.rlim_cur;
	}
	if (d1 != 0) {
		if (!(r[1] <= d0 || r[0] >= d1))
			fprintf(stderr, "range %#lx..%#lx overlaps the data "
			    "segment's space %#lx..%#lx\n", (unsigned long)r[0],
			    (unsigned long)r[1], (unsigned long)d0,
			    (unsigned long)d1);
		CHECK(r[1] <= d0 || r[0] >= d1);
	}
}

/*
 * A fork child starts a new placement window: one that knew the parent's
 * (it forked a server) would know where the child's next mappings go.
 */
static void
t_fork_new_window(void)
{
	int status;
	pid_t pid;

	otto_free(otto_malloc(300000));	/* a mapping: there is a window */
	if (otto_test_randmap_window() == 0)
		skip("random placement, option M, is off here");
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(otto_test_randmap_window() != 0);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * When no random address can be had (a crowded address space, Linux's
 * limit on the number of mappings), the kernel places the mapping: an
 * allocation never fails for want of a random spot.
 */
static void
t_randmap_fallback(void)
{
	char *p[8];
	int i;

	otto_test_randmap_fail(1);
	for (i = 0; i < 8; i++) {
		p[i] = otto_malloc(300000);
		CHECK(p[i] != NULL);
		memset(p[i], 1, 300000);
	}
	otto_test_randmap_fail(0);
	for (i = 0; i < 8; i++)
		otto_free(p[i]);
}

/*
 * The test's own number for mseal(2), so that a library built with headers
 * that lack it fails here instead of being excused (OTTO FIX #48).
 */
#if defined(__linux__) && !defined(SYS_mseal) && !defined(__alpha__) && \
    !defined(__mips__) && !(defined(__x86_64__) && defined(__ILP32__))
#define SYS_mseal	462
#endif

/*
 * Can this kernel lock a mapping's protection for good?  Asked of a
 * scratch mapping, independently of the library: Linux 6.10+ mseal(2),
 * FreeBSD's PROT_MAX.  0: the library cannot either, nothing to check.
 */
static int
kernel_can_seal(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	int ok = 0;
	void *p;

#if defined(SYS_mseal)
	p = mmap(NULL, pg, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED)
		return 0;
	ok = syscall(SYS_mseal, p, pg, 0) == 0 &&
	    mprotect(p, pg, PROT_READ | PROT_WRITE) != 0;
	if (!ok)
		munmap(p, pg);
#elif defined(PROT_MAX)
	p = mmap(NULL, pg, PROT_READ | PROT_MAX(PROT_READ),
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED)
		return 0;
	ok = mprotect(p, pg, PROT_READ | PROT_WRITE) != 0;
	munmap(p, pg);
#else
	(void)pg;
	(void)p;
#endif
	return ok;
}

/*
 * OTTO FIX (#24): what OpenBSD makes immutable (mimmutable(2)) is sealed
 * where the kernel can.  The guard pages of the pool block can never be
 * made writable.  With FreeBSD's PROT_MAX the options page cannot be
 * made writable again, nor the cache arrays executable.  Linux's mseal
 * also forbids unmapping, so there only the pool block is sealed (the
 * options page is in the library's data, which dlclose() of a plugin unmaps).
 */
/*
 * Can the protection of the page at p, which is read/write, still be
 * changed?  mseal refuses every mprotect(), even one that changes nothing;
 * PROT_MAX refuses only a right the page may never get.  Asked for without
 * PROT_WRITE, since a system may forbid memory that is both writable and
 * executable whether it is sealed or not (until 2026-12-28 these tests then
 * showed nothing).  Put back at once.
 */
static int
rw_page_opens(uintptr_t p)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	void *page = (void *)(p & ~(uintptr_t)(pg - 1));
#if defined(SYS_mseal)
	int ask = PROT_READ | PROT_WRITE;
#else
	int ask = PROT_READ | PROT_EXEC;
#endif

	if (mprotect(page, pg, ask) != 0)
		return 0;
	(void)mprotect(page, pg, PROT_READ | PROT_WRITE);
	return 1;
}

static void
check_sealed(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	uintptr_t a[6];
#if !defined(SYS_mseal)
	const char *o = getenv("OTTO_MALLOC_OPTIONS");
#endif

	otto_test_sealed_areas(a);
	CHECK(a[2] != 0 && a[5] == 0);
	CHECK(mprotect((void *)a[2], pg, PROT_READ | PROT_WRITE) != 0);
	CHECK(mprotect((void *)(a[2] + a[3] - pg), pg,
	    PROT_READ | PROT_WRITE) != 0);
	/* ... and the descriptors between them, first page and last */
	CHECK(!rw_page_opens(a[2] + pg));
	CHECK(!rw_page_opens(a[2] + a[3] - 2 * pg));
#if !defined(SYS_mseal)
	if (mprotect((void *)a[0], a[1], PROT_READ | PROT_WRITE) == 0)
		fprintf(stderr, "options page made writable again\n");
	CHECK(mprotect((void *)a[0], a[1], PROT_READ | PROT_WRITE) != 0);
	/* S turns the caches off: then there are no cache arrays */
	if (o != NULL && strchr(o, 'S') != NULL) {
		CHECK(a[4] == 0);
		return;
	}
	CHECK(a[4] != 0);
	CHECK(!rw_page_opens(a[4]));
#endif
}

static void
t_sealed(void)
{
	otto_free(otto_malloc(1));
	if (!kernel_can_seal())
		skip("ottomalloc cannot seal memory here: no mseal, no "
		    "PROT_MAX, or a sandbox refuses it");
	check_sealed();
}

/*
 * A refusal (EPERM, EACCES: a sandbox; ENOSYS: an old kernel) turns
 * sealing off and the program goes on; OTTO_TEST_SEAL_ERRNO makes every
 * seal fail with that errno.  Any other failure aborts (sealed_einval).
 */
static void
t_seal_refused(void)
{
	uintptr_t a[6];
	char *p = otto_malloc(100);

	CHECK(p != NULL);
	memset(p, 1, 100);
	otto_free(p);
	otto_test_sealed_areas(a);
	CHECK(a[5] == 1);
}

/*
 * A fork child never seals: a sandbox set up after startup may kill a
 * process on an unknown system call.  Here the pools are first set up in
 * the child, after a fork before any allocation.
 */
static void
t_fork_no_seal(void)
{
	int status;
	pid_t pid;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		uintptr_t a[6];
		size_t pg = (size_t)sysconf(_SC_PAGESIZE);

		otto_free(otto_malloc(1));
		otto_test_sealed_areas(a);
		if (a[5] != 1)
			_exit(1);
		/* not sealed: the guard page can be made readable again */
		if (mprotect((void *)a[2], pg, PROT_READ) != 0)
			_exit(2);
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	otto_free(otto_malloc(1));
	if (kernel_can_seal())		/* the parent still seals */
		check_sealed();
}

/* -------------------------------------------------------------- table */

enum expect { E_OK, E_ABORT, E_SEGV };

struct test {
	const char	*name;
	void		(*fn)(void);
	const char	*env;		/* "NAME=value" or NULL */
	enum expect	 expect;
	const char	*msg;		/* required in stderr for E_ABORT */
};

/* Does an access to p fault?  Tried in a child. */
static int
faults(volatile char *p)
{
	int status;
	pid_t pid = fork();

	CHECK(pid >= 0);
	if (pid == 0) {
		no_core();
		signal(SIGSEGV, SIG_DFL);
		signal(SIGBUS, SIG_DFL);
		p[0] = p[0];
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	return WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV ||
	    WTERMSIG(status) == SIGBUS);
}

/*
 * Which free chunk of a page malloc() returns is random: nobody can tell
 * where the next block will be.  The free chunks are found in groups of 16
 * (MALLOC_BITS): both the first group used on a page, and the first chunk
 * used of a group, must differ.  By chance, 1 in 16 would be the lowest.
 */
static void
t_chunk_choice_random(void)
{
	enum { GROUP = 16, PAGES = 24, CHUNK = 16 };
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), ngroups, i, c;
	static uintptr_t page[2 * PAGES];
	unsigned char *seen;
	int n = 0, k, groups = 0, low_chunk = 0, low_group = 0;

	ngroups = pg / CHUNK / GROUP;
	seen = otto_calloc(2 * PAGES, ngroups);
	CHECK(seen != NULL);
	for (i = 0; i < PAGES * (pg / CHUNK); i++) {
		uintptr_t p = (uintptr_t)otto_malloc(CHUNK);

		CHECK(p != 0);
		for (k = 0; k < n; k++)
			if (page[k] == (p & ~(pg - 1)))
				break;
		c = (p & (pg - 1)) / CHUNK;
		if (k == n) {
			if (n == 2 * PAGES)
				break;
			page[n++] = p & ~(pg - 1);
			low_group += c / GROUP == 0;
		}
		if (!seen[k * ngroups + c / GROUP]) {
			seen[k * ngroups + c / GROUP] = 1;
			groups++;
			low_chunk += c % GROUP == 0;
		}
	}
	if (low_chunk >= groups / 2 || low_group >= n / 2)
		fprintf(stderr, "the lowest chunk came first in %d of %d "
		    "groups, the lowest group in %d of %d pages\n", low_chunk,
		    groups, low_group, n);
	CHECK(n >= PAGES / 2 && low_chunk < groups / 2 && low_group < n / 2);
}

/*
 * The guard page of a freed block stays closed while the block is in the
 * page cache, small or big: until 2026-12-28 it was opened for as long as
 * the block was there.
 */
static void
t_guard_closed_in_cache(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	size_t n[] = { 1, 3, 40 }, i;
	char *p;

	for (i = 0; i < 3; i++) {
		p = otto_malloc(n[i] * pg);
		CHECK(p != NULL && faults(p + n[i] * pg));
		memset(p, 1, n[i] * pg);
		otto_free(p);
		CHECK(faults(p + n[i] * pg));
	}
}

/*
 * ... and is closed whenever a block is used, wherever it came from: new
 * memory, the cache, the library's own old tables (which have no guard page
 * and go to the cache too), or a block cut to an alignment.  All of the
 * block itself must be usable, and calloc()'s zeroed.
 */
static void
t_guard_after_reuse(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n, i;
	static void *small[20000];
	char *p;
	int round;

	for (i = 0; i < 20000; i++)	/* the tables grow, several times */
		CHECK((small[i] = otto_malloc(pg)) != NULL);
	for (i = 0; i < 20000; i++)
		otto_free(small[i]);
	for (round = 0; round < 3; round++)
		for (n = 1; n <= 63; n = 2 * n + 1) {
			p = round == 0 ? otto_malloc(n * pg) :
			    round == 1 ? otto_calloc(n, pg) : NULL;
			if (round == 2)
				CHECK(otto_posix_memalign((void **)&p, 4 * pg,
				    n * pg) == 0);
			CHECK(p != NULL);
			if (round == 1)
				for (i = 0; i < n * pg; i++)
					CHECK(p[i] == 0);
			memset(p, 1, n * pg);
			CHECK(faults(p + n * pg));
			otto_free(p);
		}
}

/*
 * When realloc() shrinks a block in place, the page after the new end
 * becomes its guard page.  The program's old bytes in it must go: the page
 * stays closed until the block is unmapped, so nothing overwrites them.
 */
static void
t_guard_shrink_cleared(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i;
	char *p = otto_malloc(8 * pg), *q;

	CHECK(p != NULL);
	memset(p, 'S', 8 * pg);
	q = otto_realloc(p, 5 * pg);
	CHECK(q != NULL);
	if (q != p)
		skip("otto_realloc() does not shrink in place here");
	CHECK(faults(q + 5 * pg));
	CHECK(mprotect(q + 5 * pg, pg, PROT_READ | PROT_WRITE) == 0);
	for (i = 0; i < pg; i++)
		CHECK(q[5 * pg + i] != 'S');
	for (i = 0; i < 5 * pg; i++)
		CHECK(q[i] == 'S');
}

/*
 * With option U and full junk (J), a reused block holds only the junk of
 * new memory (0xdb), all of it: nothing of what was there before.  The page
 * cache no longer fills such a block itself, since its caller does.
 */
static void
t_reuse_all_junk(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n[] = { 1, 3, 40 }, i, j;
	unsigned char *p;
	int round;

	for (round = 0; round < 6; round++)
		for (i = 0; i < 3; i++) {
			if (round % 2 == 0)
				p = otto_malloc(n[i] * pg);
			else
				CHECK(otto_posix_memalign((void **)&p, 2 * pg,
				    n[i] * pg) == 0);
			CHECK(p != NULL);
			for (j = 0; j < n[i] * pg; j++)
				CHECK(p[j] == 0xdb);
			memset(p, 'S', n[i] * pg);
			otto_free(p);
		}
}

/* With JJ the junk covers a freed block to its last byte, and is checked. */
static void
t_uaf_write_JJ(void)
{
	size_t sz = 40 * (size_t)sysconf(_SC_PAGESIZE);
	char *p = otto_malloc(sz);
	int i;

	CHECK(p != NULL);
	otto_free(p);
	p[sz - 1] = 1;
	for (i = 0; i < 64; i++)
		(void)otto_malloc(sz);
}

/*
 * A block of another thread's pool: findpool() starts where it found the
 * last one, since a thread that frees what another one allocates usually
 * frees many.  So after the first free of an owner's blocks, each looks
 * into one other pool.  Two owners: their pools differ, so in a fixed order
 * at most one of them can be the first.  Taking turns, every block must
 * still be found, in any pool.  Counted by the locks taken: one for the
 * thread's own pool, and one for each other pool searched.
 */
#define FOREIGN	64
static void *foreign[2][FOREIGN];

static void *
alloc_foreign(void *arg)
{
	int i;

	for (i = 0; i < FOREIGN; i++)
		CHECK((((void **)arg)[i] = otto_malloc(100 + i * 100)) != NULL);
	return NULL;
}

static void
t_findpool_last(void)
{
	pthread_t t;
	long before, tries;
	int i, j, n;

	otto_free(otto_malloc(1));
	n = otto_test_pool_count();
	if (n < 4)
		skip("too few pools for three threads with one each");
	for (i = 0; i < 2; i++) {
		CHECK(pthread_create(&t, NULL, alloc_foreign, foreign[i]) == 0);
		CHECK(pthread_join(t, NULL) == 0);
	}
	for (j = 0; j < 2; j++) {
		otto_free(foreign[j][0]);
		before = otto_test_locks();
		for (i = 1; i < FOREIGN / 2; i++)
			otto_free(foreign[j][i]);
		tries = otto_test_locks() - before - (FOREIGN / 2 - 1);
		if (tries != FOREIGN / 2 - 1)
			fprintf(stderr, "%d blocks of one owner: %ld pools "
			    "searched\n", FOREIGN / 2 - 1, tries);
		CHECK(tries == FOREIGN / 2 - 1);
	}
	for (i = FOREIGN / 2; i < FOREIGN; i++)
		for (j = 0; j < 2; j++) {
			before = otto_test_locks();
			otto_free(foreign[j][i]);
			tries = otto_test_locks() - before - 1;
			CHECK(tries >= 1 && tries < n);
		}
}

/*
 * A thread keeps its pool's number in memory a program may overwrite: one
 * out of range must stop the program, not index past the pool table.
 */
static void
t_thread_pool_range(void)
{
	otto_free(otto_malloc(1));
	otto_test_set_thread_pool(otto_test_pool_count());
	otto_free(otto_malloc(1));
}

/*
 * The table of pages and large blocks is at most half full: fuller, the
 * linear probing in it walks long runs.
 */
static void
t_table_half_full(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), t[2];
	int i;

	for (i = 0; i < 3000; i++) {
		CHECK(otto_malloc(pg) != NULL);
		otto_test_table(t);
		if (t[1] + 1 < t[0] / 2)
			fprintf(stderr, "%zu of %zu slots free\n", t[1], t[0]);
		CHECK(t[1] + 1 >= t[0] / 2);
	}
}

/*
 * OTTO FIX (#44): malloc(0) crashed when memory ran out.  Its page is made
 * inaccessible before the page's record is made; when that failed, the page
 * went to the cache, which writes junk to it.  One child for each number of
 * mappings that may still succeed, so that each step fails in one of them.
 * The last child has mappings, but its table of pages cannot grow: since OTTO
 * FIX #59 that makes malloc() fail only once the table is three quarters
 * full, which the others reach with 4K pages, but not with larger ones (from
 * obsdmalloc, where the test missed the mistake with 16K pages).
 */
static void
t_malloc0_nomem(void)
{
	int bad = 0, status;
	long n, i;
	pid_t pid;

	otto_free(otto_malloc(1));	/* set up first */
	for (n = 0; n <= 24; n++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			otto_test_nomem(n < 24 ? n : -1, n < 24 ? 0 : 8);
			for (i = 0; otto_malloc(0) != NULL; i++)
				CHECK(i < 10000000);
			CHECK(errno == ENOMEM);
			/* and it recovers */
			otto_test_nomem(-1, 0);
			for (i = 0; i < 1000; i++)
				CHECK(otto_malloc(0) != NULL && otto_malloc(100) != NULL);
			_exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		if (WIFSIGNALED(status))
			fprintf(stderr, "%ld mappings, then %s: malloc(0) "
			    "died of signal %d\n", n, n < 24 ? "none" :
			    "more, but no larger table", WTERMSIG(status));
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
			bad++;
	}
	CHECK(bad == 0);
}

/*
 * OTTO FIX (#45): the results of mprotect() were ignored.  Freeing the last
 * block of a page of malloc(0) opens the page for the cache; when that
 * failed, writing the junk crashed.  Enough blocks for some twenty pages of
 * any size: free() holds a few blocks back, and with only one page in each
 * of the four lists (5000 blocks, 64K pages) they kept every page in use.
 */
static void
t_malloc0_reopen_fails(void)
{
	size_t i, n = scaled(5000);
	void **p = otto_malloc(n * sizeof(*p));

	CHECK(p != NULL);
	for (i = 0; i < n; i++)
		CHECK((p[i] = otto_malloc(0)) != NULL);
	otto_test_nomem(-1, 1);
	for (i = 0; i < n; i++)
		otto_free(p[i]);
	otto_test_nomem(-1, 0);
	for (i = 0; i < n; i++)
		CHECK((p[i] = otto_malloc(1 + i % 100)) != NULL);
}

/*
 * ... and with option U, a block that could not be made inaccessible
 * stayed in the cache, open: a use after free went unnoticed.
 */
static void
t_close_fails(void)
{
	size_t sz = 3 * (size_t)sysconf(_SC_PAGESIZE);
	volatile char *p = otto_malloc(sz);

	CHECK(p != NULL);
	memset((char *)p, 1, sz);
	otto_test_nomem(-1, 1);
	otto_free((char *)p);
	otto_test_nomem(-1, 0);
	fprintf(stderr, "read after free: %d\n", p[0]);
}

/*
 * ... and so did the spare pages mapped along with a new one.  A thread that
 * starts gets a pool nobody has used, so its first block brings such pages.
 * Look at what the cache holds, not at the addresses near the block: pages
 * given back may be in use again at once, for something else.
 */
static void *
close_fails_fresh(void *arg)
{
	int i, noprot = *(int *)arg;
	void *q;

	otto_test_nomem(-1, noprot);
	CHECK(otto_malloc(100) != NULL);
	otto_test_nomem(-1, 0);
	for (i = 0; i < 8 && (q = otto_test_cached_page(i)) != NULL; i++)
		CHECK(faults(q));
	if (!noprot)
		CHECK(i == 8);		/* there are such pages */
	return arg;
}

static void
t_close_fails_fresh(void)
{
	pthread_t t;
	int noprot;

	otto_free(otto_malloc(1));
	for (noprot = 0; noprot < 2; noprot++) {
		CHECK(pthread_create(&t, NULL, close_fails_fresh, &noprot) ==
		    0);
		CHECK(pthread_join(t, NULL) == 0);
	}
}

/*
 * OTTO FIX (#49): with option U, a block that cannot be closed does not go to
 * the cache, but by then the big cache may have dropped another to make room.
 * That one's slot must be empty: its memory is unmapped, and may be
 * anybody's by now.
 * (Without junk, which would write all 40 pages of every block.)
 */
static void
t_close_fails_evicts(void)
{
	size_t sz = 40 * (size_t)sysconf(_SC_PAGESIZE);
	static void *p[600];
	int i;

	for (i = 0; i < 600; i++)
		CHECK((p[i] = otto_malloc(sz)) != NULL);
	for (i = 0; i < 300; i++)
		otto_free(p[i]);			/* fills the cache */
	otto_test_nomem(-1, 1);
	for (; i < 600; i++)
		otto_free(p[i]);
	otto_test_nomem(-1, 0);
	for (i = 0; i < 600; i++) {
		p[i] = otto_malloc(sz);
		if (p[i] == NULL)
			fprintf(stderr, "no memory for block %d\n", i);
		CHECK(p[i] != NULL);
		memset(p[i], i, 100);
	}
	for (i = 0; i < 600; i++)
		CHECK(*(unsigned char *)p[i] == (unsigned char)i);
}

/*
 * OTTO FIX (#45): a cached block that could not be opened again was returned
 * closed.  It must be NULL, and the block must still be good afterwards.
 */
static void
t_open_fails(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz;
	char *p, *q;
	int i;

	otto_free(otto_malloc(1));
	/* a page of chunks, the small cache, the big one */
	for (i = 0; i < 3; i++) {
		sz = i == 0 ? 100 : i == 1 ? 3 * pg : 40 * pg;
		p = otto_malloc(3 * pg);
		q = otto_malloc(40 * pg);
		CHECK(p != NULL && q != NULL);
		otto_free(p);
		otto_free(q);
		otto_test_nomem(-1, 1);
		errno = 0;
		while ((p = otto_malloc(sz)) != NULL && sz < pg)
			memset(p, 1, sz);	/* from pages open already */
		CHECK(p == NULL && errno == ENOMEM);
		otto_test_nomem(-1, 0);
		p = otto_malloc(sz);
		CHECK(p != NULL);
		memset(p, 1, sz);
		otto_free(p);
	}
}

/*
 * OTTO FIX (#49): at Linux's limit on mappings, mprotect() and munmap() of a
 * part of a mapping fail, and that aborted the program.  Here every
 * mprotect() fails: no guard page means no memory, never a block without
 * one, and all is well afterwards.
 */
static void
t_guard_fails(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz;
	volatile char *p;
	char *old;
	void *q;
	int i;

	old = otto_malloc(3 * pg);
	CHECK(old != NULL);
	memset(old, 7, 3 * pg);
	/* a small block of pages, one for the big cache, one for neither */
	for (i = 0; i < 3; i++) {
		sz = (i == 0 ? 3 : i == 1 ? 40 : 600) * pg;
		otto_test_nomem(-1, 1);
		errno = 0;
		CHECK(otto_malloc(sz) == NULL && errno == ENOMEM);
		q = NULL;
		CHECK(otto_posix_memalign(&q, 4 * pg, sz) == ENOMEM);
		CHECK(otto_realloc(old, sz + pg) == NULL);
		otto_test_nomem(-1, 0);
		p = otto_malloc(sz);
		CHECK(p != NULL);
		memset((char *)p, 1, sz);
		CHECK(faults(p + sz));
		otto_free((char *)p);
		CHECK(otto_posix_memalign(&q, 4 * pg, sz) == 0);
		memset(q, 1, sz);
		CHECK(faults((char *)q + sz));
		otto_free(q);
	}
	CHECK(old[0] == 7 && old[3 * pg - 1] == 7);
	otto_free(old);
}

/*
 * ... and a block that shrinks keeps its pages, but is otherwise as if it
 * had shrunk: the size, the canary, and no old canary left to read.
 */
static void
t_shrink_guard_fails(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz = 8 * pg - 100;
	size_t small = 2 * pg + 100, i, same = 0;
	unsigned char *p, *q, canary[32];
	const char *o = getenv("OTTO_MALLOC_OPTIONS");

	p = otto_malloc(sz);
	CHECK(p != NULL);
	for (i = 0; i < sz; i++)
		p[i] = (unsigned char)i;
	memcpy(canary, p + sz, sizeof(canary));
	otto_test_nomem(-1, 1);
	q = otto_realloc(p, small);
	otto_test_nomem(-1, 0);
	CHECK(q == p);
	for (i = 0; i < small; i++)
		CHECK(q[i] == (unsigned char)i);
	for (i = 0; i < sizeof(canary); i++)
		same += p[sz + i] == canary[i];
	if (o != NULL && strchr(o, 'C') != NULL)
		CHECK(same < sizeof(canary) / 2);
	CHECK(otto_malloc_usable_size(q) == small);
	/* its size is the new one for everyone */
	q = otto_recallocarray(q, small, small + 1, 1);
	CHECK(q != NULL && q[small - 1] == (unsigned char)(small - 1) &&
	    q[small] == 0);
	otto_freezero(q, small + 1);
}

/*
 * OTTO FIX (#50): a block that kept its pages when it shrank has its canary
 * in the middle of them.  When it was resized again, to fewer pages than it
 * had, that canary became data: readable, and so good for a forgery.
 */
static void
t_shrink_regrow_canary(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, j, k, same;
	size_t first[2] = { 2 * pg + 100, 4 * pg + 100 };
	size_t second[4] = { 3 * pg, 4 * pg, 5 * pg + 10, 6 * pg };
	unsigned char *p, *q, canary[32];

	for (i = 0; i < 2; i++) {
		for (j = 0; j < 4; j++) {
			p = otto_malloc(8 * pg);
			CHECK(p != NULL);
			memset(p, 0x11, 8 * pg);
			otto_test_nomem(-1, 1);
			q = otto_realloc(p, first[i]);
			otto_test_nomem(-1, 0);
			CHECK(q == p);
			memcpy(canary, p + first[i], sizeof(canary));
			q = otto_realloc(p, second[j]);
			CHECK(q != NULL);
			/* in the page that is closed now, if it shrank */
			if (second[j] >= first[i] + sizeof(canary)) {
				same = 0;
				for (k = 0; k < sizeof(canary); k++)
					same += q[first[i] + k] == canary[k];
				CHECK(same < sizeof(canary) / 2);
			}
			otto_free(q);
		}
	}
}

/*
 * OTTO FIX (#52): a small allocation that failed left whatever errno the
 * system had set.
 */
static void
t_nomem_errno(void)
{
	size_t i, n = 0;
	void *p;

	otto_free(otto_malloc(1));
	otto_test_nomem(0, 4);
	for (i = 0; i < 100000; i++) {
		errno = 0;
		p = otto_malloc(100);
		if (p == NULL) {
			n++;
			CHECK(errno == ENOMEM);
			break;
		}
	}
	errno = 0;
	p = otto_malloc_conceal(100);
	CHECK(p == NULL && errno == ENOMEM);
	otto_test_nomem(-1, 0);
	CHECK(n == 1);
}

static void
t_shrink_canary(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	volatile char *p = otto_malloc(8 * pg);

	CHECK(p != NULL);
	otto_test_nomem(-1, 1);
	p = otto_realloc((char *)p, 2 * pg + 100);
	otto_test_nomem(-1, 0);
	CHECK(p != NULL);
	p[2 * pg + 100] ^= 0x5a;
	otto_free((char *)p);
}

/*
 * ... and here every munmap() fails: free() and realloc() lose the pages,
 * aligned allocation fails, and what must be cleared is.
 */
static void
t_munmap_fails(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, n = 3000;
	unsigned char *p, *big[70];
	static void *small[3000];
	void *q = NULL;
	pid_t child;
	int r, k, fd[2];
	char c;

	for (i = 0; i < n; i++)
		CHECK((small[i] = otto_malloc(2000)) != NULL);
	/* more than the big cache holds, and one that no cache takes */
	for (i = 0; i < 70; i++)
		CHECK((big[i] = otto_malloc((40 + i) * pg)) != NULL);
	p = otto_malloc(600 * pg);
	CHECK(p != NULL);
	otto_test_nomem(-1, 2);
	for (i = 0; i < n; i++)
		otto_free(small[i]);
	for (i = 0; i < 70; i++)
		otto_free(big[i]);
	otto_free(p);
	p = otto_malloc(20 * pg);
	CHECK(p != NULL);
	memset(p, 3, 20 * pg);
	p = otto_realloc(p, 5 * pg);
	CHECK(p != NULL && p[0] == 3 && p[5 * pg - 1] == 3);
	otto_free(p);
	r = otto_posix_memalign(&q, 4 * pg, 3 * pg);
	CHECK(r == ENOMEM);
	/*
	 * no cache takes these.  Locked, as secrets often are, and shared
	 * with a child: the kernel then does not drop the contents by
	 * itself (Linux: if locked; Solaris, which lets only root lock
	 * memory: if shared).
	 */
	for (k = 0; k < 2; k++) {
		p = otto_malloc_conceal(3 * pg);
		CHECK(p != NULL);
		(void)mlock(p, 1);
		memset(p, 0x5a, 3 * pg);
		CHECK(pipe(fd) == 0);
		child = fork();
		CHECK(child != -1);
		if (child == 0) {
			/* until the parent is done, or gone */
			close(fd[1]);
			_exit(read(fd[0], &c, 1) == 0 ? 0 : 1);
		}
		close(fd[0]);
		/* all of the block, even if told to clear less: OTTO FIX (#53) */
		otto_freezero(p, k == 0 ? 3 * pg : 10);
		for (i = 0; i < 3 * pg; i++)
			if (((volatile unsigned char *)p)[i] != 0)
				break;
		if (i < 3 * pg)
			fprintf(stderr, "byte %zu is still there after "
			    "freezero(p, %zu)\n", i, k == 0 ? 3 * pg : 10);
		CHECK(i == 3 * pg);
		close(fd[1]);
		CHECK(waitpid(child, &r, 0) == child && r == 0);
	}
	otto_test_nomem(-1, 0);
	for (i = 0; i < n; i++) {
		CHECK((small[i] = otto_malloc(2000)) != NULL);
		memset(small[i], 1, 2000);
	}
	for (i = 0; i < n; i++)
		otto_free(small[i]);
}

#if defined(__has_include)
#if __has_include(<sys/sysctl.h>) && defined(MINCORE_SUPER)
#include <sys/sysctl.h>		/* sysctlbyname() */
#endif
#endif

/*
 * How many pages of the whole system wait to be written to swap; -1 where
 * that is not known.  Only FreeBSD has this queue.
 */
static long
pages_for_swap(void)
{
#if defined(__has_include)
#if __has_include(<sys/sysctl.h>) && defined(MINCORE_SUPER)
	unsigned int v = 0;
	size_t len = sizeof(v);

	if (sysctlbyname("vm.stats.vm.v_laundry_count", &v, &len, NULL,
	    0) == 0 && len == sizeof(v))
		return (long)v;
#endif
#endif
	return -1;
}

/*
 * Does mincore() say of a page just written that it is modified?  FreeBSD's
 * says 0 for every page on powerpc64 (e5500), which means nothing.
 */
static int
mincore_tells(const unsigned char *p, size_t pg)
{
#if defined(MINCORE_MODIFIED) && defined(MINCORE_MODIFIED_OTHER)
	char v = 0;

	return mincore((void *)(uintptr_t)p, pg, &v) == 0 &&
	    (v & (MINCORE_MODIFIED | MINCORE_MODIFIED_OTHER)) != 0;
#else
	(void)p;
	(void)pg;
	return 0;
#endif
}

/*
 * How many of these n pages still hold data, as far as the kernel is
 * concerned.  All were filled with bytes other than 0.  A page given back
 * reads as 0 at once on some systems.  Others take it when they need memory,
 * and until then only no longer count it as modified.  FreeBSD's mincore()
 * says so after MADV_DONTNEED too, but then the page waits to be written to
 * swap: before is what pages_for_swap() said before the pages were advised.
 * ask: what mincore_tells() said; if not, only the contents count.
 */
static size_t
pages_held(const unsigned char *p, size_t n, size_t pg, long before, int ask)
{
	long now = pages_for_swap();
	size_t i, held = 0;

	(void)ask;
	for (i = 0; i < n; i++) {
#if defined(MINCORE_MODIFIED) && defined(MINCORE_MODIFIED_OTHER)
		char v = 0;

		if (ask && mincore((void *)(uintptr_t)(p + i * pg), pg, &v) ==
		    0 &&
		    !(v & (MINCORE_MODIFIED | MINCORE_MODIFIED_OTHER)))
			continue;
#endif
		if (((const volatile unsigned char *)p)[i * pg + pg - 1] != 0)
			held++;
	}
	if (held == 0 && before >= 0 && now - before > (long)(n / 2))
		held = (size_t)(now - before);
	return held;
}

/*
 * OTTO FIX (#49): pages that could not be unmapped are lost, but their memory
 * must go back to the system.  MADV_DONTNEED does that on Linux only.
 */
static void
t_munmap_fails_memory(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n = 600, held;
	unsigned char *p, *q;
	long before;
	int ask;

	/* more than any cache takes, and enough to stand out in a count */
	if (n * pg < 16 * 1024 * 1024)
		n = 16 * 1024 * 1024 / pg;
	p = otto_malloc(n * pg);
	CHECK(p != NULL);
	memset(p, 0x5a, n * pg);
	ask = mincore_tells(p, pg);
	CHECK(pages_held(p, n, pg, -1, ask) == n);
	before = pages_for_swap();
	otto_test_nomem(-1, 2);
	otto_free(p);
	otto_test_nomem(-1, 0);
	held = pages_held(p, n, pg, before, ask);
	if (held == 0)
		return;
	/*
	 * Does this system take memory back at all, and show it?  MADV_FREE
	 * first: after MADV_DONTNEED Solaris has the pages on their way to
	 * swap, and keeps them (OTTO FIX #49).
	 */
	q = mmap(NULL, n * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
	    -1, 0);
	CHECK(q != MAP_FAILED);
	memset(q, 0x5a, n * pg);
	before = pages_for_swap();
#ifdef MADV_FREE
	(void)madvise((void *)q, n * pg, MADV_FREE);
#endif
#ifdef MADV_DONTNEED
	(void)madvise((void *)q, n * pg, MADV_DONTNEED);
#endif
	if (pages_held(q, n, pg, before, ask) != 0)
		skip("madvise() gives no memory back here, or does not show it");
	fprintf(stderr, "%zu of %zu lost pages keep their memory\n", held, n);
	CHECK(held == 0);
}

/*
 * OTTO FIX (#50): the canary of a freed block stayed in memory, for the next
 * owner to read and to use for an overflow of a later block there.  By
 * chance a byte of junk equals the canary's: count.
 */
static void
canary_gone(size_t sz)
{
	unsigned char canary[15];	/* the slot's: 208 bytes or more */
	void *keep[64];
	volatile unsigned char *p;
	size_t i, same = 0;

	for (i = 0; i < 64; i++)	/* keep its page in use */
		CHECK((keep[i] = otto_malloc(sz)) != NULL);
	p = otto_malloc(sz);
	CHECK(p != NULL);
	for (i = 0; i < sizeof(canary); i++)
		canary[i] = p[sz + i];
	otto_free((void *)p);
	if (faults((volatile char *)p))
		skip("freed memory is out of reach here");
	for (i = 0; i < sizeof(canary); i++)
		same += p[sz + i] == canary[i];
	if (same >= sizeof(canary) / 2)
		fprintf(stderr, "%zu of %zu canary bytes readable after free() "
		    "of %zu bytes\n", same, sizeof(canary), sz);
	CHECK(same < sizeof(canary) / 2);
	for (i = 0; i < 64; i++)
		otto_free(keep[i]);
}

static void
t_free_hides_canary(void)
{
	canary_gone(193);
}

static void
t_free_hides_canary_large(void)
{
	canary_gone((size_t)sysconf(_SC_PAGESIZE) + 900);
}

/*
 * OTTO FIX (#50): a block resized to just under a page starts where its page
 * does, but counts as shifted to the page's end.  realloc() wrote a canary
 * behind it, and free() neither checked nor removed it: the next owner could
 * read it.  Such blocks have a canary since #67; none may be left after free().
 */
static void
t_realloc_page_no_canary(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz = pg - 15, i, j, same;
	size_t from[3] = { pg, pg / 4 * 3, pg - 1 };
	unsigned char canary[15];
	volatile unsigned char *p;

	for (i = 0; i < 3; i++) {
		p = otto_malloc(from[i]);
		CHECK(p != NULL);
		memset((void *)p, 0x11, from[i]);
		p = otto_realloc((void *)p, sz);
		CHECK(p != NULL && p[0] == 0x11 && p[pg / 4 * 3 - 1] == 0x11);
		for (j = 0; j < sizeof(canary); j++)
			canary[j] = p[sz + j];
		otto_free((void *)p);
		if (faults((volatile char *)p))
			skip("freed memory is out of reach here");
		for (same = 0, j = 0; j < sizeof(canary); j++)
			same += p[sz + j] == canary[j];
		if (same >= sizeof(canary) / 2)
			fprintf(stderr, "the canary of a block of %zu bytes "
			    "that had %zu is readable after free()\n", sz,
			    from[i]);
		CHECK(same < sizeof(canary) / 2);
	}
}

/*
 * OTTO FIX (#50): with the canary of a freed block gone, a double free must
 * still be called that, and not "canary corrupted".  Large enough that not
 * every byte is filled when it is freed: that gave a hint.
 */
static void
t_double_free_canary(void)
{
	void *p = otto_malloc(200);

	otto_free(p);
	otto_free(p);
}

/*
 * OTTO FIX (#56): where addresses have 39 bits, a limit on the data segment
 * that is larger than that left nothing to place mappings at random in, and
 * option M was off without a word.
 */
static void
t_data_limit(void)
{
	const uintptr_t g = (uintptr_t)1 << 30;
	uintptr_t r[2] = { 4 * g, 256 * g - g / 16 };

	otto_test_data_cut(r, 5 << 20, 300 * g);		/* not PIE */
	if (r[1] <= r[0] || r[1] - r[0] < 32 * g)
		fprintf(stderr, "%ld GiB of 252 are left\n",
		    r[1] > r[0] ? (long)((r[1] - r[0]) / g) : 0L);
	CHECK(r[1] > r[0] && r[1] - r[0] >= 32 * g);
	r[0] = 4 * g;
	r[1] = 256 * g - g / 16;
	otto_test_data_cut(r, 170 * g, 1000 * g);	/* PIE */
	CHECK(r[1] > r[0] && r[1] - r[0] >= 32 * g);
	/* where there is room for all of it, none of it is used */
	r[0] = 4 * g;
	r[1] = 131072 * g;
	otto_test_data_cut(r, 8 * g, 1000 * g);
	CHECK(r[0] >= 1008 * g && r[1] == 131072 * g);
	CHECK(r[0] <= 1009 * g);	/* and no more than that is taken */
	r[0] = 4 * g;
	r[1] = 131072 * g;
	otto_test_data_cut(r, 1 * g, 2 * g);		/* below the range */
	CHECK(r[0] == 4 * g && r[1] == 131072 * g);
}

/*
 * OTTO FIX (#60): a stack that began in the last 64 MiB below the top of the
 * range was taken to be outside, and its growth space was not kept free.
 */
static void
t_stack_cut(void)
{
	const uintptr_t m = (uintptr_t)1 << 20, g = m << 10, top = 131072 * g;
	const uintptr_t grow = 8 * g;
	uintptr_t at[5], r[2];
	int i, bad = 0;

	at[0] = top - 2 * m;		/* above the range, which ends here */
	at[1] = top - 64 * m;
	at[2] = top - 70 * m;		/* in it, near its end */
	at[3] = 60000 * g;		/* in it */
	at[4] = 100 * g;		/* in it, near its start */
	for (i = 0; i < 5; i++) {
		r[0] = 4 * g;
		r[1] = top - 64 * m;
		otto_test_stack_cut(r, at[i], grow);
		if (r[1] <= r[0] || !(r[1] <= at[i] - grow || r[0] > at[i])) {
			fprintf(stderr, "stack at %#lx: the range is "
			    "%#lx..%#lx\n", (unsigned long)at[i],
			    (unsigned long)r[0], (unsigned long)r[1]);
			bad++;
		}
		CHECK(r[1] <= r[0] || r[1] - r[0] > 50000 * g);
	}
	CHECK(bad == 0);
	/* a stack below the range costs nothing, nor one far above it */
	r[0] = 200 * g;
	r[1] = 1000 * g;
	otto_test_stack_cut(r, 150 * g, grow);
	otto_test_stack_cut(r, 2000 * g, grow);
	CHECK(r[0] == 200 * g && r[1] == 1000 * g);
	/*
	 * Where addresses have 38 or 39 bits (riscv64, aarch64), a high limit
	 * on the stack's size must not take all of the range, nor nearly all
	 * of it, nor together with one on the data segment.
	 */
	for (i = 38; i <= 39; i++) {
		uintptr_t end = ((uintptr_t)1 << i) - g, lim;

		for (lim = 8 * g; lim <= 1024 * g; lim += g / 2) {
			r[0] = 4 * g;
			r[1] = end;
			otto_test_stack_cut(r, end + 700 * m, lim);
			if (r[1] > r[0] && r[1] - r[0] >= (end - 4 * g) / 2 - g)
				otto_test_data_cut(r, 5 << 20, 1000 * g);
			if (r[1] > r[0] && r[1] - r[0] >= (end - 4 * g) / 4 - g)
				continue;
			fprintf(stderr, "%d bits, a stack of up to %lu MiB: "
			    "the range is %#lx..%#lx\n", i,
			    (unsigned long)(lim / m), (unsigned long)r[0],
			    (unsigned long)r[1]);
			CHECK(0);
		}
	}
}

/*
 * A page for small blocks at hand (in the cache), but no memory for the
 * records of its blocks: malloc() fails, and the page goes back.  (Not with
 * S, which has no cache, nor with G, where a block of a page takes two.)
 */
static void
t_chunk_info_nomem(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	void *p[40], *q;
	int i;

	otto_free(otto_malloc(1));
	/* a pool that has made no small block yet */
	otto_test_set_thread_pool(otto_test_thread_pool() == 3 ? 4 : 3);
	for (i = 0; i < 40; i++)
		CHECK((p[i] = otto_malloc(pg)) != NULL);
	for (i = 0; i < 40; i++)
		otto_free(p[i]);
	CHECK(otto_test_cached_page(0) != NULL);
	otto_test_nomem(0, 0);
	for (i = 0; i < 100; i++) {
		errno = 0;
		q = otto_malloc(16 + 16 * (i % 8));
		CHECK(q == NULL && errno == ENOMEM);
	}
	otto_test_nomem(-1, 0);
	CHECK(otto_test_cached_page(0) != NULL);
	CHECK((q = otto_malloc(16)) != NULL);
	memset(q, 1, 16);
	otto_free(q);
}

/*
 * OTTO FIX (#59): with no memory for a larger table of pages and large blocks,
 * malloc() failed when half of the old one was in use, and each failed call
 * for a small block lost the record of its page: a program that tried again
 * and again used up all the memory that was left.
 */
static void
t_table_nomem(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), t[2];
	long i, n, before, fails = 0;

	otto_free(otto_malloc(1));
	otto_test_nomem(-1, 8);
	for (i = 0; otto_malloc(pg) != NULL; i++)
		CHECK(i < 1000000);
	CHECK(errno == ENOMEM);
	otto_test_table(t);
	if (t[1] * 4 > t[0])
		fprintf(stderr, "%zu of %zu slots were still free\n", t[1],
		    t[0]);
	CHECK(t[1] * 4 <= t[0]);
	/* each of the four lists of pages is full only after some more tries */
	for (i = n = 0; n < 1000; i++) {
		n = otto_malloc(1) != NULL ? 0 : n + 1;
		CHECK(i < 10000000);
	}
	before = otto_test_mmaps();
	for (i = 0; i < 50000; i++)
		fails += otto_malloc(1) == NULL;
	CHECK(fails == 50000);
	if (otto_test_mmaps() - before > 1)
		fprintf(stderr, "50000 failed calls made %ld mappings\n",
		    otto_test_mmaps() - before);
	CHECK(otto_test_mmaps() - before <= 1);
	/* and it recovers */
	otto_test_nomem(-1, 0);
	for (i = 0; i < 100000; i++)
		CHECK(otto_malloc(1) != NULL);
}

/* what another library's fork handler does in the child, see below */
static void (*volatile atfork_child_does)(void);

#if defined(__linux__)
/* OTTO FIX (#57): the options page holds the canaries' key. */
static void
t_secrets_nodump(void)
{
	uintptr_t a[6];

	otto_free(otto_malloc(1));
	otto_test_sealed_areas(a);
	CHECK(not_dumped((void *)a[0], a[1]));
}

/*
 * OTTO FIX (#77): Solaris' fork children do not inherit what madvise() keeps
 * out of core dumps: the canaries' key and all memory from malloc_conceal()
 * were in their core files.  Linux' children do inherit it, so a fork handler
 * that runs before the library's takes the marks away.
 */
static struct {
	const char *what;
	uintptr_t p;
	size_t len;
} unmarked[8];
static int nunmarked, unmark_errors;

static void
unmark_later(const char *what, uintptr_t p, size_t len)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);

	CHECK(nunmarked < 8 && p != 0 && len != 0);
	unmarked[nunmarked].what = what;
	unmarked[nunmarked].p = p & ~(uintptr_t)(pg - 1);
	unmarked[nunmarked++].len = ((p & (pg - 1)) + len + pg - 1) & ~(pg - 1);
}

static void
unmark_in_child(void)
{
	int i;

	for (i = 0; i < nunmarked; i++)
		if (madvise((void *)unmarked[i].p, unmarked[i].len,
		    MADV_DODUMP) != 0)
			unmark_errors++;
}

static void
t_fork_nodump(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sizes[4];
	uintptr_t a[6];
	void *p, *chunk = NULL;
	int i, status;
	pid_t pid;

	sizes[0] = 40;
	sizes[1] = pg / 2;
	sizes[2] = 25 * pg;
	sizes[3] = 800 * pg;
	for (i = 0; i < 4; i++) {
		p = otto_malloc_conceal(sizes[i]);
		CHECK(p != NULL);
		if (i == 0)
			chunk = p;
		unmark_later("memory from malloc_conceal()", (uintptr_t)p,
		    sizes[i]);
	}
	otto_test_sealed_areas(a);
	unmark_later("the options page", a[0], a[1]);
	otto_test_conceal_records(chunk, a);
	unmark_later("the table of malloc_conceal()'s blocks", a[0], a[1]);
	unmark_later("a record of malloc_conceal()'s chunks", a[2], a[3]);
	atfork_child_does = unmark_in_child;
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(unmark_errors == 0);
		for (i = status = 0; i < nunmarked; i++)
			if (!not_dumped((void *)unmarked[i].p,
			    unmarked[i].len)) {
				fprintf(stderr, "%s (%zu bytes) would be in a "
				    "core file\n", unmarked[i].what,
				    unmarked[i].len);
				status = 1;
			}
		_exit(status);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif

/* ------------------------------------------------ fork() inside fork() */

/*
 * Another library's fork handlers.  This constructor runs before
 * ottomalloc's own, so its handlers run between ottomalloc's: "prepare" after
 * it has taken every lock, "parent" and "child" before it releases them.
 * With LATE in the environment there are none, and ottomalloc's are the first
 * of the program.  With COUNT_DRAWS, it lets the random bytes be counted that
 * the library takes from the C library's generator; with NOT_READY, the threads
 * library is not ready yet, too.
 */
#define LATE		"OTTO_TEST_LATE_HANDLERS=1"
#define COUNT_DRAWS	"OTTO_TEST_COUNT_DRAWS=1"
#define NOT_READY	"OTTO_TEST_COUNT_DRAWS=not ready"

static int
late_handlers(void)
{
	return getenv("OTTO_TEST_LATE_HANDLERS") != NULL;
}

static void (*volatile atfork_prepare_does)(void);
static void (*volatile atfork_parent_does)(void);

static int libc_draws;

static void
counts_libc_draws(void *buf, size_t n)
{
	libc_draws++;
	arc4random_buf(buf, n);
}

static void
atfork_prepare(void)
{
	if (atfork_prepare_does != NULL)
		atfork_prepare_does();
}

static void
atfork_parent(void)
{
	if (atfork_parent_does != NULL)
		atfork_parent_does();
}

static void
atfork_child(void)
{
	if (atfork_child_does != NULL)
		atfork_child_does();
}

/*
 * Before the library's constructor, which has the priority 101.  Not the same
 * one and first at link time: gcc on MidnightBSD still uses .ctors, where those
 * with the same priority run in reverse, so the library's handlers were the
 * older ones there.  Up to 100 they are reserved for the implementation, which
 * does nothing here that this could disturb.
 */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wprio-ctor-dtor"
#endif
#define BEFORE_LIBRARY	__attribute__((constructor(100)))

BEFORE_LIBRARY
static void
register_atfork_early(void)
{
	const char *count = getenv("OTTO_TEST_COUNT_DRAWS");

	if (count != NULL) {
		otto_test_set_random(counts_libc_draws);
		otto_test_threads_late(strcmp(count, "not ready") == 0);
	}
	if (!late_handlers())
		(void)pthread_atfork(atfork_prepare, atfork_parent,
		    atfork_child);
}

/*
 * An ordinary constructor of the program: its handler must run before
 * ottomalloc's takes the locks (t_fork_ctor_order).
 */
static void (*volatile atfork_program_does)(void);

static void
atfork_program(void)
{
	if (atfork_program_does != NULL)
		atfork_program_does();
}

__attribute__((constructor))
static void
register_atfork_program(void)
{
	if (!late_handlers())
		(void)pthread_atfork(atfork_program, NULL, NULL);
}

/*
 * OTTO FIX (#69): a signal handler that forks, as one that replaces a dead
 * worker does, may interrupt fork() itself, between the library's handlers or
 * inside them: the inner fork() waited for a lock that the outer one held.
 */
static volatile sig_atomic_t handler_forks;	/* how many, so far */
static volatile sig_atomic_t child_returns;	/* the handler's child does */
static volatile sig_atomic_t in_handlers_child;

static void
fork_in_signal_handler(int sig)
{
	int saved = errno, status;
	pid_t pid;

	(void)sig;
	pid = fork();
	if (pid == 0) {
		otto_free(otto_malloc(100));
		if (!child_returns)
			_exit(0);
		in_handlers_child = 1;	/* it goes on inside the outer fork() */
	} else if (pid > 0 &&
	    (child_returns || (waitpid(pid, &status, 0) == pid && status == 0)))
		handler_forks++;
	errno = saved;
}

static void
raise_usr1(void)
{
	atfork_prepare_does = atfork_parent_does = atfork_child_does = NULL;
	raise(SIGUSR1);
}

/* This thread can use the library ... */
static void
thread_works(void)
{
	int i;

	for (i = 0; i < otto_test_pool_count(); i++) {
		otto_malloc_lock(i);
		otto_malloc_unlock(i);
	}
	otto_free(otto_malloc(100));
}

/* ... and so can another one. */
static void
library_works(void)
{
	pthread_t t;

	thread_works();
	CHECK(pthread_create(&t, NULL, child_worker, NULL) == 0);
	CHECK(pthread_join(t, NULL) == 0);
}

/* fork(), and use the library on both sides.  Returns the child's status. */
static int
fork_and_use(int (*child)(void))
{
	int status;
	pid_t pid;

	pid = fork();
	CHECK(pid >= 0);
	otto_test_at_moment(0, NULL);	/* only inside fork() */
	library_works();
	if (pid == 0)
		_exit(child != NULL ? child() : 0);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status));
	return WEXITSTATUS(status);
}

/* the signal's handler, and SIGUSR2 blocked, to see that the mask is kept */
static void
fork_test_signals(void)
{
	struct sigaction sa;
	sigset_t mask;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fork_in_signal_handler;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	CHECK(sigemptyset(&mask) == 0 && sigaddset(&mask, SIGUSR2) == 0);
	CHECK(sigprocmask(SIG_SETMASK, &mask, NULL) == 0);
}

/* The signals blocked now are SIGUSR2, and SIGPIPE if pipe is set. */
static int
mask_wrong(int pipe)
{
	sigset_t now;
	int sig, wrong = 0;

	if (sigprocmask(SIG_SETMASK, NULL, &now) != 0)
		return 1;
	for (sig = 1; sig < 32; sig++)
		if (sigismember(&now, sig) !=
		    (sig == SIGUSR2 || (pipe && sig == SIGPIPE)))
			wrong++;
	return wrong;
}

static void
forks_in_handlers(void)
{
	int i, did;

	otto_free(otto_malloc(10));
	fork_test_signals();
	for (i = 0; i < 9; i++) {
		did = handler_forks;
		atfork_prepare_does = i % 3 == 0 ? raise_usr1 : NULL;
		atfork_parent_does = i % 3 == 1 ? raise_usr1 : NULL;
		atfork_child_does = i % 3 == 2 ? raise_usr1 : NULL;
		CHECK(fork_and_use(NULL) == 0);
		CHECK(i % 3 == 2 || handler_forks == did + 1);
		CHECK(mask_wrong(0) == 0);
	}
}

/*
 * A fork handler that forks itself: the same.  Before the outer fork(), the
 * locks must stay held, or its child could get a pool that another thread was
 * just changing.  (After it that does no harm: with musl, whose fork()s share
 * one list of handlers, the inner one can release them.  There it does so before
 * the outer fork() too, if the handler that forks is older than the library's:
 * see otto_register_atfork().)
 */
static int	handlers_unpaired(void);

enum {
	REFUSED_STATUS = 78,		/* Solaris: fork() there gives EDEADLK */
	NO_SIGNAL_STATUS		/* t_fork_signal_late */
};
static volatile sig_atomic_t inner_forks;
static int got_pool, pool_kept;
static pthread_t pool_thread;

static void *
gets_pool(void *arg)
{
	(void)arg;
	otto_malloc_lock(3);
	__atomic_store_n(&got_pool, 1, __ATOMIC_RELEASE);
	otto_malloc_unlock(3);
	return NULL;
}

static void
forks_once(void)
{
	struct timespec ms100 = { 0, 100000000 };
	int status;
	pid_t pid;

	atfork_prepare_does = atfork_parent_does = atfork_child_does = NULL;
	pid = fork();
	if (pid < 0 && errno == EDEADLK)
		_exit(REFUSED_STATUS);
	if (pid == 0) {
		library_works();
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0)
		return;
	if (pthread_create(&pool_thread, NULL, gets_pool, NULL) != 0)
		return;
	nanosleep(&ms100, NULL);	/* time enough to get it */
	pool_kept = !__atomic_load_n(&got_pool, __ATOMIC_ACQUIRE);
	inner_forks++;
}

static int
no_inner_fork(void)
{
	return inner_forks != 1 || pthread_join(pool_thread, NULL) != 0;
}

static void
forks_in_fork_handlers(void)
{
	int i;

	otto_free(otto_malloc(10));
	for (i = 0; i < 3; i++) {
		inner_forks = got_pool = 0;
		atfork_prepare_does = i == 0 ? forks_once : NULL;
		atfork_parent_does = i == 1 ? forks_once : NULL;
		atfork_child_does = i == 2 ? forks_once : NULL;
		CHECK(fork_and_use(i == 2 ? no_inner_fork : NULL) == 0);
		if (i != 2) {
			CHECK(inner_forks == 1);
			CHECK(i == 1 || pool_kept || handlers_unpaired());
			CHECK(pthread_join(pool_thread, NULL) == 0);
		}
	}
}

/*
 * The signal arrives at every single moment of the library's handlers: before
 * and after each lock is taken or released.
 */
static int
signal_missed(void)
{
	return handler_forks == 0;
}

static void
forks_at_every_moment(void)
{
	int n, missed;

	otto_free(otto_malloc(10));
	fork_test_signals();
	for (n = 1, missed = 0; !missed; n++) {
		handler_forks = 0;
		otto_test_at_moment(n, raise_usr1);
		missed = fork_and_use(signal_missed) != 0 &&
		    handler_forks == 0;
		CHECK(mask_wrong(0) == 0);
	}
	/* every pool's lock, taken and released: or this tested nothing */
	CHECK(n > 4 * otto_test_pool_count());
}

/*
 * ... while other threads use the pools.  They pause now and then: next to a
 * thread that never does, one fork() on Solaris takes 30 ms and more with the
 * system's malloc too, and this test makes hundreds.
 */
static void *
uses_pools(void *arg)
{
	struct timespec us50 = { 0, 50000 };
	int i;

	(void)arg;
	while (!stop_spinning) {
		for (i = 0; i < 1000 && !stop_spinning; i++)
			otto_free(otto_malloc(100));
		nanosleep(&us50, NULL);
	}
	return NULL;
}

/*
 * The signal comes only while the library's handlers run.  At all other times
 * in fork(), between two handlers too, glibc holds locks of its own once there
 * is a second thread, and the inner fork() hangs (2.41), without ottomalloc too.
 */
static void
forks_while_others_run(void)
{
	pthread_t t[2];
	int i;

	for (i = 0; i < 2; i++)
		CHECK(pthread_create(&t[i], NULL, uses_pools, NULL) == 0);
	forks_at_every_moment();
	stop_spinning = 1;
	for (i = 0; i < 2; i++)
		CHECK(pthread_join(t[i], NULL) == 0);
}

/*
 * And the handler's child does not end there, but returns: it goes on inside
 * the outer fork(), which then has two more processes to come back in.
 */
static void
children_return(void)
{
	int n, status, wrong;
	pid_t pid;

	otto_free(otto_malloc(10));
	fork_test_signals();
	child_returns = 1;
	for (n = 1;; n++) {
		handler_forks = 0;
		in_handlers_child = 0;
		otto_test_at_moment(n, raise_usr1);
		pid = fork();
		CHECK(pid >= 0);
		otto_test_at_moment(0, NULL);
		library_works();
		CHECK(fork_and_use(NULL) == 0);
		CHECK(mask_wrong(0) == 0);
		/* one's own children: the outer fork()'s and the handler's */
		for (wrong = 0; waitpid(-1, &status, 0) > 0; )
			wrong |= !WIFEXITED(status) || WEXITSTATUS(status) == 1;
		CHECK(!wrong);
		if (pid == 0 || in_handlers_child)
			_exit(0);
		if (n > 4 * otto_test_pool_count() && handler_forks == 0)
			break;
	}
}

/*
 * The signal arrives while the kernel makes the child.  The C library holds it
 * back until that is done, and its handler then runs before the first parent
 * handler.  Here the library's handlers are the program's first (LATE), and
 * others come after.  musl keeps one position in its list of handlers for all
 * fork() calls: the inner one moved it, the outer one then skipped the
 * library's parent handler, and every lock stayed held.  No other thread may
 * ever have run: glibc's fork() then takes locks of its own, and the inner one
 * waits for them.
 */
static int timer_us;

static void
set_timer(int us)
{
	struct itimerval it;

	memset(&it, 0, sizeof(it));
	it.it_value.tv_usec = us;
	(void)setitimer(ITIMER_REAL, &it, NULL);
}

static void
starts_timer(void)
{
	if (timer_us > 0)
		set_timer(timer_us);
}

static void
forks_in_time(int sig)
{
	timer_us = -1;			/* not in the inner fork() */
	fork_in_signal_handler(sig);
}

static void
forks_with_late_signals(void)
{
	struct sigaction sa;
	int i, status;
	pid_t pid;

	otto_free(otto_malloc(10));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = forks_in_time;
	CHECK(sigaction(SIGALRM, &sa, NULL) == 0);
	CHECK(pthread_atfork(starts_timer, NULL, NULL) == 0);
	for (i = 0; i < 600; i++) {
		timer_us = i % 200 + 1;
		pid = fork();
		if (pid != 0)
			set_timer(0);	/* only inside fork() */
		CHECK(pid >= 0);
		thread_works();
		if (pid == 0)
			_exit(0);
		CHECK(waitpid(pid, &status, 0) == pid && status == 0);
	}
	if (handler_forks == 0)
		_exit(NO_SIGNAL_STATUS);
}

/*
 * What fork() itself does then, without the library: asks
 * fork_handler_control, which is next to this program or in tests/.  how:
 * "signal" (a signal handler forks), "returns" (and its child returns into the
 * outer fork()), "late" (the signal comes at any time while fork() works),
 * "threads" (the same as "signal" with a second thread),
 * "handler" (a fork handler forks), "pairs" (the same: does the inner fork()
 * run a "parent" handler without its "prepare"?), "held" (are signals held back
 * while the handlers run?), "alone" (does a fork() in a signal handler run the
 * handlers?), "exit" (does exit() end while another thread is inside fork()?).
 */
enum { FORK_WORKS, FORK_HANGS, FORK_REFUSED, FORK_UNPAIRED, SIGNALS_HELD,
	RUNS_NO_HANDLERS };
#define HOLDS_SIGNALS	"the C library itself holds signals back while fork() " \
			"runs its handlers here"
#define NO_HANDLERS	"a fork() in a signal handler runs no fork handlers " \
			"here, so the library cannot stop it"

static int
fork_itself(const char *how)
{
	static const char name[] = "fork_handler_control";
	const char *slash = strrchr(self_path, '/');
	char path[1024];
	int status;
	pid_t pid;

	snprintf(path, sizeof(path), "%.*s%s",
	    slash == NULL ? 0 : (int)(slash - self_path) + 1, self_path, name);
	if (access(path, X_OK) != 0)
		snprintf(path, sizeof(path), "tests/%s", name);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		execl(path, path, how, (char *)NULL);
		_exit(127);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
		fprintf(stderr, "cannot run %s\n", path);
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM)
		return FORK_HANGS;
	if (WIFEXITED(status) && WEXITSTATUS(status) == 3)
		return FORK_REFUSED;
	if (WIFEXITED(status) && WEXITSTATUS(status) == 5)
		return SIGNALS_HELD;
	if (WIFEXITED(status) && WEXITSTATUS(status) == 6)
		return RUNS_NO_HANDLERS;
	return WIFEXITED(status) && WEXITSTATUS(status) == 4 ? FORK_UNPAIRED :
	    FORK_WORKS;
}

static int
handlers_unpaired(void)
{
	return fork_itself("pairs") == FORK_UNPAIRED;
}

/* Run the test in a child, which may take 20 s (the timer is the test's). */
static void
may_hang(void (*test)(void), const char *how)
{
	struct timespec ms10 = { 0, 10000000 };
	int i, status;
	pid_t pid, ended = 0;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		test();
		_exit(0);
	}
	for (i = 0; i < 2000 && ended == 0; i++) {
		ended = waitpid(pid, &status, WNOHANG);
		if (ended == 0)
			nanosleep(&ms10, NULL);
	}
	if (ended == 0) {
		(void)kill(pid, SIGKILL);
		CHECK(waitpid(pid, &status, 0) == pid);
		if (fork_itself(how) == FORK_HANGS)
			skip(strcmp(how, "exit") == 0 ?
			    "exit() while another thread is inside fork() "
			    "hangs here without ottomalloc too" :
			    "fork() while a handler of another fork() runs "
			    "hangs here without ottomalloc too");
		fprintf(stderr, "it hangs, and without ottomalloc it does "
		    "not\n");
	} else
		CHECK(ended == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == SKIP_STATUS)
		_exit(SKIP_STATUS);	/* it has said why */
	if (WIFEXITED(status) && WEXITSTATUS(status) == REFUSED_STATUS &&
	    fork_itself("handler") == FORK_REFUSED)
		skip("this system refuses fork() in a fork handler, without "
		    "ottomalloc too");
	if (WIFEXITED(status) && WEXITSTATUS(status) == NO_SIGNAL_STATUS)
		skip("no signal arrived during 600 calls of fork()");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		fprintf(stderr, "it ended with status 0x%x\n",
		    (unsigned)status);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void
t_fork_handler_forks(void)
{
	may_hang(forks_in_handlers, "signal");
}

static void
t_fork_in_fork_handler(void)
{
	may_hang(forks_in_fork_handlers, "handler");
}

static void
t_fork_signal_anywhere(void)
{
	may_hang(forks_at_every_moment, "signal");
}

static void
t_fork_signal_threads(void)
{
	may_hang(forks_while_others_run, "threads");
}

static void
t_fork_signal_returns(void)
{
	may_hang(children_return, "returns");
}

static void
t_fork_signal_late(void)
{
	may_hang(forks_with_late_signals, "late");
}

/*
 * The library's handlers must not keep signals blocked from one to the next:
 * a garbage collector stops the other threads with a signal and waits for
 * their answer.  With a thread stopped that holds a lock of the C library, the
 * one in fork() waits for that lock and never answers.  And what another
 * library's handler changes in the mask must stay changed.  From obsdmalloc,
 * whose first fix did it wrong.
 */
static volatile sig_atomic_t masks_seen, masks_wrong;

static void
looks_at_mask(void)
{
	masks_seen++;
	masks_wrong += mask_wrong(0);
}

static void
changes_mask(void)
{
	sigset_t more;

	looks_at_mask();
	(void)sigemptyset(&more);
	(void)sigaddset(&more, SIGPIPE);
	(void)sigprocmask(SIG_BLOCK, &more, NULL);
}

static void
t_fork_handlers_signals(void)
{
	int status;
	pid_t pid;

	otto_free(otto_malloc(10));
	fork_test_signals();
	atfork_prepare_does = atfork_parent_does = looks_at_mask;
	atfork_child_does = changes_mask;
	pid = fork();
	CHECK(pid >= 0);
	CHECK(masks_seen == 2);
	if (masks_wrong)
		fprintf(stderr, "in the %s: %d signals are blocked or open "
		    "that were not\n", pid == 0 ? "child" : "parent",
		    (int)masks_wrong);
	CHECK(masks_wrong == 0);
	if (pid == 0) {
		CHECK(mask_wrong(1) == 0);
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * fork() has to wait for a pool that another thread is using.  A signal that
 * arrives then is handled at once, not when the wait is over (the garbage
 * collector again: the other thread may be stopped already), and its handler
 * may fork.
 */
static int kept_pool = 3;		/* its number */
static int pool_taken, pool_wanted;	/* set by the threads below */
static pthread_t waits_in_fork;
static volatile sig_atomic_t handled_early;

static void
notes_signal(int sig)
{
	(void)sig;
	handled_early = __atomic_load_n(&pool_taken, __ATOMIC_ACQUIRE);
}

static void *
keeps_pool(void *arg)
{
	struct timespec ms200 = { 0, 200000000 };
	int sig = *(int *)arg;

	otto_malloc_lock(kept_pool);
	__atomic_store_n(&pool_taken, 1, __ATOMIC_RELEASE);
	CHECK(flag_set(&pool_wanted, 10));
	nanosleep(&ms200, NULL);	/* time enough to begin waiting */
	if (sig != 0) {
		CHECK(pthread_kill(waits_in_fork, sig) == 0);
		nanosleep(&ms200, NULL);
	}
	__atomic_store_n(&pool_taken, 0, __ATOMIC_RELEASE);
	otto_malloc_unlock(kept_pool);
	return NULL;
}

static void (*hup_handler)(int) = notes_signal;	/* for SIGHUP */

static void
wants_pool(void)		/* the program's last handler: runs first */
{
	__atomic_store_n(&pool_wanted, 1, __ATOMIC_RELEASE);
}

static void
fork_waits(int sig)
{
	struct sigaction sa;
	pthread_t t;

	otto_free(otto_malloc(10));
	CHECK(pthread_atfork(wants_pool, NULL, NULL) == 0);
	fork_test_signals();
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = hup_handler;
	CHECK(sigaction(SIGHUP, &sa, NULL) == 0);
	waits_in_fork = pthread_self();
	CHECK(pthread_create(&t, NULL, keeps_pool, &sig) == 0);
	CHECK(flag_set(&pool_taken, 10));
	CHECK(fork_and_use(NULL) == 0);
	CHECK(pthread_join(t, NULL) == 0);
}

static void
t_fork_waits_for_pool(void)
{
	alarm(20);			/* a hang fails the test */
	fork_waits(SIGHUP);
	CHECK(mask_wrong(0) == 0);
	if (!handled_early && fork_itself("held") == SIGNALS_HELD)
		skip(HOLDS_SIGNALS);
	CHECK(handled_early);
}

static void
forks_while_waiting(void)
{
	fork_waits(SIGUSR1);
	CHECK(handler_forks == 1);
}

static void
t_fork_while_waiting(void)
{
	may_hang(forks_while_waiting, "threads");
}

/*
 * A thread with a cancellation request pending must not end in that wait: it
 * would leave the locks that it has taken held for good.
 */
static void *
forks_when_cancelled(void *arg)
{
	pid_t pid;

	(void)arg;
	pthread_cancel(pthread_self());	/* pending: deferred */
	pid = fork();
	if (pid == 0)
		_exit(0);
	pthread_testcancel();
	return NULL;
}

static void
t_fork_wait_cancelled(void)
{
	pthread_t t, f;
	void *ended;
	int sig = 0;

	alarm(20);			/* a hang fails the test */
	otto_free(otto_malloc(10));
	CHECK(pthread_atfork(wants_pool, NULL, NULL) == 0);
	CHECK(pthread_create(&t, NULL, keeps_pool, &sig) == 0);
	CHECK(flag_set(&pool_taken, 10));
	CHECK(pthread_create(&f, NULL, forks_when_cancelled, NULL) == 0);
	CHECK(pthread_join(f, &ended) == 0);
	CHECK(pthread_join(t, NULL) == 0);
	library_works();
	CHECK(ended == PTHREAD_CANCELED);	/* the request is still there */
}

/*
 * A signal handler that forks or allocates while this thread sets the pools
 * up waited for this thread, for good.  It is stopped, as one that interrupts
 * malloc is.
 */
static void (*volatile setup_does)(void);

/* the first call comes before setup has taken its lock (OTTO FIX #43) */
static void
random_during_setup(void *buf, size_t n)
{
	static int calls;

	if (++calls == 2)
		setup_does();
	arc4random_buf(buf, n);
}

static void
just_forks(void)
{
	int status;
	pid_t pid;

	pid = fork();
	if (pid == 0)
		_exit(0);
	if (pid > 0)
		(void)waitpid(pid, &status, 0);
}

static void
just_allocates(void)
{
	otto_free(otto_malloc(1));
}

static void
t_fork_in_own_setup(void)
{
	alarm(5);
	setup_does = just_forks;
	otto_test_set_random(random_during_setup);
	otto_free(otto_malloc(1));
}

/* ... and right after setup has taken its lock: it has no pool's yet */
static void
t_fork_as_setup_begins(void)
{
	struct sigaction sa;

	alarm(5);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fork_in_signal_handler;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	otto_test_at_moment(2, raise_usr1);
	otto_free(otto_malloc(1));
	if (fork_itself("alone") == RUNS_NO_HANDLERS)
		skip(NO_HANDLERS);
}

static void
t_setup_reentry(void)
{
	alarm(5);
	setup_does = just_allocates;
	otto_test_set_random(random_during_setup);
	otto_free(otto_malloc(1));
}

/*
 * The same in a signal handler that interrupted malloc: the pool may be half
 * changed, so there must be no child that uses it.
 */
static void
t_fork_in_malloc(void)
{
	alarm(5);
	otto_free(otto_malloc(1));
	otto_malloc_lock(3);		/* as inside malloc */
	just_forks();
}

/*
 * Another library's fork handler that runs between the library's, when it
 * holds every lock, cannot allocate.  It is stopped; the first allocation of
 * the program waited for this thread itself, for good.
 */
static void
t_fork_handler_allocates(void)
{
	alarm(5);
	otto_free(otto_malloc(1));
	atfork_prepare_does = just_allocates;
	just_forks();
}

static void
t_fork_handler_first(void)
{
	alarm(5);
	atfork_prepare_does = just_allocates;
	just_forks();
}

/*
 * A child must not go on with its parent's unused random bytes, or it makes its
 * parent's next choices (OTTO FIX #19).  The prepare handler throws them away.
 * So not even a child whose own handler never runs has them.  With musl that
 * can happen: a signal handler that forks, in the few instructions between the
 * last prepare handler and the making of the child.
 */
static size_t unused_at_fork;

static void
counts_unused(void)
{
	unused_at_fork = otto_test_unused_random();
}

static void
leaves_random_unused(void)
{
	int i;

	for (i = 0; i < 1000 && otto_test_unused_random() == 0; i++)
		otto_free(otto_malloc(16));
	CHECK(otto_test_unused_random() > 0);
	unused_at_fork = 1;
}

static int
child_drops_too(void)		/* its own come from the kernel */
{
	leaves_random_unused();
	CHECK(fork_and_use(NULL) == 0);
	return unused_at_fork != 0;
}

static void
t_fork_random_dropped(void)
{
	leaves_random_unused();
	atfork_prepare_does = counts_unused;
	CHECK(fork_and_use(child_drops_too) == 0);
	CHECK(unused_at_fork == 0);
}

/*
 * The child's own handler throws them away too.  With musl, a fork handler
 * older than the library's can allocate, once it has forked itself.
 */
static int locks_kept;

static void
forks_and_allocates(void)
{
	atfork_prepare_does = NULL;
	just_forks();
	locks_kept = otto_test_holds_lock();
	if (!locks_kept)
		leaves_random_unused();
}

static int
some_unused(void)
{
	return unused_at_fork != 0;
}

static void
forks_in_older_handler(void)
{
	int status;
	pid_t pid;

	otto_free(otto_malloc(1));
	CHECK(pthread_atfork(NULL, NULL, counts_unused) == 0);
	atfork_prepare_does = forks_and_allocates;
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(some_unused() ? 1 : 0);
	CHECK(waitpid(pid, &status, 0) == pid);
	if (locks_kept)
		skip("a fork handler cannot allocate here: the locks stay "
		    "held");
	CHECK(status == 0);
}

static void
t_fork_random_dropped_child(void)
{
	may_hang(forks_in_older_handler, "handler");
}

/*
 * The signals that a fault raises stay open even while the others are blocked:
 * the kernel ends a program that has them blocked and needs them.  Checkpoints
 * and garbage collectors find out with SIGSEGV which pages change.
 */
static volatile sig_atomic_t moments_seen, moments_masked, faults_blocked;

static void
looks_at_faults(void)
{
	static const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT,
#ifdef SIGTRAP
	    SIGTRAP,
#endif
#ifdef SIGSYS
	    SIGSYS,
#endif
	};
	sigset_t now;
	size_t i;

	moments_seen++;
	if (sigprocmask(SIG_SETMASK, NULL, &now) != 0)
		_exit(1);
	moments_masked += sigismember(&now, SIGHUP) == 1;
	for (i = 0; i < sizeof(faults) / sizeof(faults[0]); i++)
		faults_blocked += sigismember(&now, faults[i]) == 1;
}

static void
t_fork_faults_open(void)
{
	int n;

	otto_free(otto_malloc(10));
	for (n = 1; n == 1 || moments_seen; n++) {
		moments_seen = 0;
		otto_test_at_moment(n, looks_at_faults);
		just_forks();
	}
	CHECK(moments_masked > 0);
	CHECK(faults_blocked == 0);
}

/*
 * What a child says before it ends, and how it ends.  The child runs f(),
 * after which it must not come back.
 */
static int
last_words(void (*f)(void), char *out, size_t outsz)
{
	size_t len = 0;
	ssize_t r;
	int fds[2], status;
	pid_t pid;

	CHECK(pipe(fds) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		close(fds[0]);
		close(fds[1]);
		f();
		fprintf(stderr, "the program goes on\n");
		_exit(0);
	}
	close(fds[1]);
	while (len < outsz - 1 && (r = read(fds[0], out + len, outsz - 1 -
	    len)) > 0)
		len += (size_t)r;
	out[len] = '\0';
	close(fds[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	return status;
}

/*
 * A signal handler that interrupts the wait for a pool may allocate from that
 * pool, once it is free.  When a second signal's handler interrupts that allocation and
 * forks, the pool is half changed, as in fork_in_malloc: the inner fork() took
 * it for one of the outer fork()'s, and its child used it.
 */
static void
mallocs_and_forks(int sig)
{
	(void)sig;
	otto_malloc_lock(kept_pool);	/* as inside malloc */
	just_forks();
	otto_malloc_unlock(kept_pool);
}

static void
waits_and_mallocs(void)
{
	alarm(20);
	hup_handler = mallocs_and_forks;
	fork_waits(SIGHUP);
}

static void
t_fork_in_waits_malloc(void)
{
	char out[512];
	int status = last_words(waits_and_mallocs, out, sizeof(out));

	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM &&
	    fork_itself("threads") == FORK_HANGS)
		skip("fork() while a handler of another fork() runs hangs here "
		    "without ottomalloc too");
	if (status == 0 && fork_itself("held") == SIGNALS_HELD)
		skip(HOLDS_SIGNALS);
	fprintf(stderr, "it ended with status 0x%x and said: %s\n",
	    (unsigned)status, out);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	CHECK(strstr(out, "recursive call") != NULL);
}

/*
 * A fork() that waits for one pool takes all others meanwhile.  Threads that do
 * nothing but allocate then wait too, and do not keep the CPU from the thread
 * that has the last lock (with 24 of them on 4 busy CPUs, a fork() took 66 ms
 * when it took one pool after the other, and 20 ms like this).
 */
static void
wants_last_pool(void)
{
	int last = otto_test_pool_count() - 1;

	otto_test_on_sleep(NULL);
	otto_malloc_lock(last);		/* "recursive call": fork() has it */
	otto_malloc_unlock(last);
}

static void
t_fork_takes_free_pools(void)
{
	alarm(20);
	kept_pool = 0;
	otto_test_on_sleep(wants_last_pool);
	fork_waits(0);
}

/*
 * Threads that allocate while another one is in fork() make no system call for
 * that which an allocation did not make before: a thread may have confined
 * itself to those.
 */
static long confined_allocs;

#if defined(__linux__)
/*
 * From here on this thread may not make the system calls that only fork() and
 * the wait for a lock need.  SIGSYS tells which one it was.  Returns 0 if the
 * system has no such filters.  (The numbers are the kernel's interface; musl
 * comes without the headers.)
 */
static void
refused_call(int sig, siginfo_t *si, void *context)
{
	(void)sig;
	(void)context;
	dprintf(STDERR_FILENO, "confined, and made system call %d\n",
	    si->si_syscall);
	_exit(5);
}

static int
confine(void)
{
	struct insn {
		uint16_t code;
		uint8_t yes, no;
		uint32_t k;
	} prog[] = {
#define REFUSE(nr)							\
	{ 0x15, 0, 1, (nr) },		/* equal: go on, else skip one */ \
	{ 0x06, 0, 0, 0x00030000 }	/* return SECCOMP_RET_TRAP */
		{ 0x20, 0, 0, 0 },	/* load the number of the call */
		REFUSE(SYS_rt_sigprocmask),
		REFUSE(SYS_sched_yield),
#ifdef SYS_nanosleep
		REFUSE(SYS_nanosleep),
#endif
#ifdef SYS_clock_nanosleep
		REFUSE(SYS_clock_nanosleep),
#endif
#undef REFUSE
		{ 0x06, 0, 0, 0x7fff0000 }	/* SECCOMP_RET_ALLOW */
	};
	struct { unsigned short len; struct insn *prog; } filter = {
	    sizeof(prog) / sizeof(prog[0]), prog };
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = refused_call;
	sa.sa_flags = SA_SIGINFO;
	CHECK(sigaction(SIGSYS, &sa, NULL) == 0);
	return prctl(38 /* PR_SET_NO_NEW_PRIVS */, 1L, 0L, 0L, 0L) == 0 &&
	    prctl(22 /* PR_SET_SECCOMP */, 2L /* SECCOMP_MODE_FILTER */,
	    &filter) == 0;
}
#else
static int
confine(void)
{
	return 0;
}
#endif

static void *
allocates_confined(void *arg)
{
	otto_free(otto_malloc(100));
	(void)confine();
	for (;;) {
		otto_free(otto_malloc(100));
		__atomic_fetch_add(&confined_allocs, 1, __ATOMIC_RELEASE);
	}
	return arg;
}

static void
t_fork_waits_confined(void)
{
	pthread_t t;
	long n;
	int i;

	alarm(40);
	CHECK(pthread_create(&t, NULL, allocates_confined, NULL) == 0);
	while (__atomic_load_n(&confined_allocs, __ATOMIC_ACQUIRE) == 0)
		usleep(1000);
	fork_waits(0);
	for (i = 0; i < 50; i++)
		CHECK(fork_and_use(NULL) == 0);
	n = __atomic_load_n(&confined_allocs, __ATOMIC_ACQUIRE);
	while (__atomic_load_n(&confined_allocs, __ATOMIC_ACQUIRE) <= n)
		usleep(1000);
}

#if defined(__linux__)
/* A program that has confined itself like that must still be able to end. */
static int
exits_confined(int allocates)
{
	int status;
	pid_t pid;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		if (allocates)
			otto_free(otto_malloc(100));
		if (!confine())
			_exit(7);
		exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	return status;
}

static void
t_exit_confined(void)
{
	int status = exits_confined(1);

	if (WIFEXITED(status) && WEXITSTATUS(status) == 7)
		skip("the system has no filters for system calls");
	if (status != 0 && exits_confined(0) != 0)
		skip("a program confined like that does not end here without "
		    "ottomalloc either");
	CHECK(status == 0);
}
#endif

/*
 * OTTO FIX (#73): fork handlers that an ordinary constructor of the program
 * registers run before the library's, which take the locks: they may allocate.
 */
static int priorities_work;	/* set by the constructor below */

__attribute__((constructor))
static void
checks_priorities(void)
{
	priorities_work = otto_test_early_constructor();
}

static void
t_fork_ctor_order(void)
{
	int status;
	pid_t pid;

	otto_free(otto_malloc(1));
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {			/* it may end with an error */
		atfork_program_does = just_allocates;
		just_forks();
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (status != 0 && !priorities_work)
		skip("constructors do not run in the order of their priorities "
		    "here");
	CHECK(status == 0);
}

/*
 * OTTO FIX (#75): a cancellation request that is pending must not end the
 * thread between the library's fork handlers, at a cancellation point in
 * another library's: every lock would stay held.  After fork() the request is
 * still there, and cancellation is as it was.
 */
static volatile sig_atomic_t went_on, was_enabled, childs_status;

static int
cancel_enabled(void)		/* and off from here on */
{
	int old;

	CHECK(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old) == 0);
	return old == PTHREAD_CANCEL_ENABLE;
}

static void *
forks_with_request(void *arg)
{
	int status;
	pid_t pid;

	otto_free(otto_malloc(1));
	pthread_cancel(pthread_self());	/* pending: deferred */
	pid = fork();
	went_on = 1;
	was_enabled = cancel_enabled();
	if (pid == 0)
		_exit(was_enabled ? 42 : 43);
	/* on NetBSD, a pending request interrupts the next wait even so */
	while (waitpid(pid, &status, 0) != pid)
		if (errno != EINTR)
			_exit(5);
	if (WIFEXITED(status))
		childs_status = WEXITSTATUS(status);
	pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
	pthread_testcancel();
	return arg;
}

/*
 * Where enabling cancellation ends a thread that has a request pending
 * (DragonFly), the library cannot disable it for fork(): enabling it again
 * would end the thread inside fork().
 */
static void *
enables_cancel(void *went_on)
{
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
	pthread_cancel(pthread_self());
	pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
	*(volatile int *)went_on = 1;
	return NULL;
}

static void
skip_if_enabling_ends(void)
{
	pthread_t t;
	int goes_on = 0;

	CHECK(pthread_create(&t, NULL, enables_cancel, &goes_on) == 0);
	CHECK(pthread_join(t, NULL) == 0);
	if (!goes_on)
		skip("enabling cancellation ends a thread at once here if a "
		    "request is pending");
}

static void
fork_with_request(void)
{
	pthread_t t;
	void *ended;

	went_on = was_enabled = childs_status = 0;
	CHECK(pthread_create(&t, NULL, forks_with_request, NULL) == 0);
	CHECK(pthread_join(t, &ended) == 0);
	if (!went_on || childs_status == 0)
		skip_if_enabling_ends();
	CHECK(went_on);
	CHECK(was_enabled);
	CHECK(childs_status == 42);
	CHECK(ended == PTHREAD_CANCELED);
	library_works();
}

static void
t_fork_cancel_between(void)
{
	int i;

	alarm(20);			/* a hang fails the test */
	for (i = 0; i < 4; i++) {	/* the last: nowhere */
		atfork_prepare_does = i == 0 ? pthread_testcancel : NULL;
		atfork_parent_does = i == 1 ? pthread_testcancel : NULL;
		atfork_child_does = i == 2 ? pthread_testcancel : NULL;
		fork_with_request();
	}
}

/*
 * The state is right again also if a signal handler makes the program's first
 * allocation while fork() waits for another thread's: the setup restored the
 * state for the fork(), which then took "disabled" for the old one.
 */
static int slow_began, slow_ended, slept, came_after;

static void
is_slow(void)
{
	struct timespec ms500 = { 0, 500000000 };

	atfork_prepare_does = NULL;
	__atomic_store_n(&slow_began, 1, __ATOMIC_RELEASE);
	nanosleep(&ms500, NULL);
	__atomic_store_n(&slow_ended, 1, __ATOMIC_RELEASE);
}

static void
notes_order(void)		/* before the library's handler */
{
	came_after = __atomic_load_n(&slow_ended, __ATOMIC_ACQUIRE);
}

static void *
forks_slowly(void *arg)
{
	just_forks();
	return arg;
}

static void
allocates_in_sleep(void)
{
	otto_test_on_sleep(NULL);
	just_allocates();
	slept = 1;
}

static int
cancel_disabled(void)
{
	return !cancel_enabled();
}

static void
t_fork_cancel_state(void)
{
	pthread_t t;

	alarm(20);
	atfork_prepare_does = is_slow;
	CHECK(pthread_create(&t, NULL, forks_slowly, NULL) == 0);
	CHECK(flag_set(&slow_began, 10));
	CHECK(pthread_atfork(notes_order, NULL, NULL) == 0);
	otto_test_on_sleep(allocates_in_sleep);
	CHECK(fork_and_use(cancel_disabled) == 0);
	if (!slept && came_after)
		skip("the C library runs the handlers of one fork() at a time, "
		    "so the library never waits for another thread's");
	if (!slept)
		skip_if_enabling_ends();	/* it only yields there */
	CHECK(slept);
	CHECK(!cancel_disabled());
	CHECK(pthread_join(t, NULL) == 0);
}

/* The other way round: it forks while a first allocation waits for that. */
static void
forks_in_sleep(void)
{
	otto_test_on_sleep(NULL);
	slept = 1;
	just_forks();
}

static void
t_fork_in_setup_wait(void)
{
	pthread_t t;

	alarm(20);
	atfork_prepare_does = is_slow;
	CHECK(pthread_create(&t, NULL, forks_slowly, NULL) == 0);
	CHECK(flag_set(&slow_began, 10));
	otto_test_on_sleep(forks_in_sleep);
	otto_free(otto_malloc(1));
	CHECK(slept);
	CHECK(pthread_join(t, NULL) == 0);
	library_works();
}

/*
 * And if a signal handler forks while a fork() waits, the inner one must not
 * enable cancellation: the outer one goes on waiting, and that is a
 * cancellation point.
 */
static void
sleeps_later(void)
{
	if (!slept)			/* not in the inner fork() */
		otto_test_on_sleep(forks_in_sleep);
	wants_pool();
}

static void
inner_fork_keeps_cancel(void)
{
	pthread_t t;
	int sig = 0;

	otto_free(otto_malloc(10));
	kept_pool = 0;			/* no thread's own */
	CHECK(pthread_create(&t, NULL, keeps_pool, &sig) == 0);
	CHECK(flag_set(&pool_taken, 10));
	CHECK(pthread_atfork(sleeps_later, NULL, NULL) == 0);
	fork_with_request();
	if (!slept)
		skip_if_enabling_ends();
	CHECK(slept);
	CHECK(pthread_join(t, NULL) == 0);
}

static void
t_fork_cancel_inner(void)
{
	may_hang(inner_fork_keeps_cancel, "threads");
}

/*
 * OTTO FIX (#80): a child that a signal handler makes, and that never returns
 * from there, has cancellation as the program had it, wherever in fork() the
 * signal came.  It stayed off if that was while the locks were released: the
 * library let signals in again before it had set the state back.
 */
static volatile sig_atomic_t off_in_child, off_in_parent;

/*
 * FreeBSD's threads library itself turns cancellation off while a signal
 * handler runs.  Then such a child has it off with any malloc.
 */
static volatile sig_atomic_t off_in_handler;

static void
looks_in_handler(int sig)
{
	int old;

	(void)sig;
	if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old) == 0) {
		off_in_handler = old == PTHREAD_CANCEL_DISABLE;
		pthread_setcancelstate(old, NULL);
	}
}

static void
forks_and_looks(int sig)
{
	int status;
	pid_t pid;

	(void)sig;
	pid = fork();
	if (pid < 0 && errno == EDEADLK)
		_exit(REFUSED_STATUS);
	if (pid == 0) {
		if (!cancel_enabled() && !off_in_handler)
			_exit(1);
		pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
		just_forks();		/* nor does its own fork() turn it off */
		_exit(cancel_enabled() ? 0 : 2);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0)
		off_in_child++;
	handler_forks++;
}

static int
cancel_off_after(void)
{
	return cancel_disabled() || off_in_child || off_in_parent ? 3 :
	    handler_forks == 0;
}

static void
looks_at_every_moment(void)
{
	struct sigaction sa;
	int n, missed;

	otto_free(otto_malloc(10));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = looks_in_handler;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	CHECK(raise(SIGUSR1) == 0);
	sa.sa_handler = forks_and_looks;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	for (n = 1, missed = 0; !missed; n++) {
		handler_forks = 0;
		otto_test_at_moment(n, raise_usr1);
		missed = fork_and_use(cancel_off_after);
		if (missed == 3 || off_in_child)
			fprintf(stderr, "cancellation is off in a child: moment "
			    "%d\n", n);
		CHECK(missed != 3 && !off_in_child);
		CHECK(!cancel_disabled());
		pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
		missed = missed && handler_forks == 0;
	}
	CHECK(n > 4 * otto_test_pool_count());
}

static void
t_fork_cancel_signals(void)
{
	may_hang(looks_at_every_moment, "signal");
}

/*
 * The same while the outer fork() still waits for a pool.  And if that child
 * does return, the outer fork() goes on in it.  Here it has to wait there once
 * more, for a thread of the child's, and another signal handler forks: once
 * more, this must not turn cancellation on.
 */
static pthread_t has_pool;

static void *
holds_pool(void *arg)
{
	otto_malloc_lock(0);		/* no thread's own */
	__atomic_store_n(&pool_taken, 1, __ATOMIC_RELEASE);
	(void)flag_set(&pool_wanted, 5);	/* until the fork() sleeps */
	otto_malloc_unlock(0);
	return arg;
}

static int
pool_in_use(void)
{
	pool_taken = pool_wanted = 0;
	return pthread_create(&has_pool, NULL, holds_pool, NULL) == 0 &&
	    flag_set(&pool_taken, 10);
}

static int
pool_is_free(void)
{
	__atomic_store_n(&pool_wanted, 1, __ATOMIC_RELEASE);
	return pthread_join(has_pool, NULL) == 0;
}

static void
forks_in_next_wait(void)
{
	otto_test_on_sleep(NULL);
	if (!pool_is_free())
		_exit(6);
	just_forks();
	if (!cancel_disabled())
		_exit(7);
	slept++;
}

static void
forks_after_wait(void)
{
	int status;
	pid_t pid;

	otto_test_on_sleep(NULL);
	slept = 1;
	if (!pool_is_free())
		_exit(5);
	if (!child_returns) {
		forks_and_looks(0);
		return;
	}
	pid = fork();
	if (pid < 0 && errno == EDEADLK)
		_exit(REFUSED_STATUS);
	if (pid == 0) {
		in_handlers_child = 1;
		if (!pool_in_use())
			_exit(5);
		otto_test_on_sleep(forks_in_next_wait);
	} else if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0)
		off_in_child++;
}

/*
 * As many a handler does: cancellation off, and at the end what it was before.
 * That is "off", the library's own, which the child then finds when it goes on.
 */
static void
forks_after_wait_and_restores(void)
{
	int old;

	CHECK(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old) == 0);
	forks_after_wait();
	CHECK(pthread_setcancelstate(old, NULL) == 0);
}

static void (*while_waiting)(void) = forks_after_wait;

static void
sleeps_once(void)
{
	if (!slept)			/* not in the inner fork() */
		otto_test_on_sleep(while_waiting);
}

static void
looks_while_waiting(void)
{
	int status;
	pid_t pid;

	otto_free(otto_malloc(10));
	CHECK(pool_in_use());
	CHECK(pthread_atfork(sleeps_once, NULL, NULL) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (!slept) {			/* it only yields there */
		if (pid == 0)
			_exit(0);
		skip_if_enabling_ends();
	}
	CHECK(slept == 1 + in_handlers_child);
	CHECK(!off_in_child);
	CHECK(!cancel_disabled());
	pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
	library_works();
	CHECK(fork_and_use(cancel_disabled) == 0);
	CHECK(!cancel_disabled());
	if (pid == 0)
		_exit(0);
	CHECK(waitpid(pid, &status, 0) == pid && status == 0);
	if (in_handlers_child)
		_exit(0);
}

static void
t_fork_cancel_waiting(void)
{
	may_hang(looks_while_waiting, "threads");
}

static void
returns_while_waiting(void)
{
	child_returns = 1;
	looks_while_waiting();
}

static void
t_fork_cancel_waiting_returns(void)
{
	may_hang(returns_while_waiting, "threads");
}

/* OTTO FIX (#83): cancellation then stayed off for good in that child. */
static void
t_fork_cancel_waiting_restored(void)
{
	while_waiting = forks_after_wait_and_restores;
	may_hang(returns_while_waiting, "threads");
}

/*
 * OTTO FIX (#84): the library's messages use nothing of stdio.  On Solaris,
 * fork() holds one of stdio's locks while the handlers run, and an error that
 * was found there hung instead of ending the program (fork_takes_free_pools).
 * check_build.sh looks at what the library calls; this at what it prints, for
 * every kind of format in malloc.c and ottomalloc.c.
 */
void	otto_test_message(int, const char *, ...);

/* a pipe: the library prints into the one end, printed() compares */
static int message_fds[2];

static int
message(void)
{
	CHECK(pipe(message_fds) == 0);
	return message_fds[1];
}

static void
printed(const char *want)
{
	char got[1024];
	size_t len = 0;
	ssize_t r;

	close(message_fds[1]);
	while (len < sizeof(got) - 1 && (r = read(message_fds[0], got + len,
	    sizeof(got) - 1 - len)) > 0)
		len += (size_t)r;
	got[len] = '\0';
	close(message_fds[0]);
	if (strcmp(got, want) != 0)
		fprintf(stderr, "printed \"%s\", not \"%s\"\n", got, want);
	CHECK(strcmp(got, want) == 0);
}

static void
t_messages(void)
{
	char name[300], want[400];

	otto_test_message(message(), "%s(%d) in ", "prog", 123);
	printed("prog(123) in ");
	otto_test_message(message(), "%s(%d) in ", "", -2147483647 - 1);
	printed("(-2147483648) in ");
	otto_test_message(message(), "error %d", 0);
	printed("error 0");
	otto_test_message(message(), "%zu < %zu, %zu%%", (size_t)0, SIZE_MAX,
	    (size_t)10);
	printed(sizeof(size_t) == 8 ? "0 < 18446744073709551615, 10%" :
	    "0 < 4294967295, 10%");
	otto_test_message(message(), "[%tu]@%zu/%zu%s", (ptrdiff_t)17,
	    (size_t)20, (size_t)32, " (double free?)");
	printed("[17]@20/32 (double free?)");
	otto_test_message(message(), "%lu-byte, %ld", 65536UL, -1L);
	printed("65536-byte, -1");
	otto_test_message(message(), "%hu != %zu, %u", 65535, (size_t)8, 7U);
	printed("65535 != 8, 7");
	/* some C libraries' %p says "(nil)", or has no "0x" */
	otto_test_message(message(), "double free %p", (void *)0xffff0010UL);
	printed("double free 0xffff0010");
	/* a file's path, say: not cut */
	memset(name, 'n', sizeof(name) - 1);
	name[sizeof(name) - 1] = '\0';
	snprintf(want, sizeof(want), "%s: line 7\n", name);
	otto_test_message(message(), "%s: line %d\n", name, 7);
	printed(want);
}

/*
 * OTTO FIX (#74): exit() in a signal handler that interrupted malloc ended in
 * an error ("recursive call"): the library's destructor wanted every lock.  It
 * has nothing to do then, nor in a fork(), nor while another thread is using a
 * pool, for which it waited.
 */
static void
t_exit_in_malloc(void)
{
	otto_free(otto_malloc(1));
	otto_malloc_lock(otto_test_thread_pool());	/* as inside malloc */
	exit(0);
}

static void
exits(void)
{
	exit(0);
}

static void
t_exit_in_fork_handler(void)
{
	otto_free(otto_malloc(1));
	atfork_prepare_does = exits;
	(void)fork();
	_exit(4);
}

static void *
keeps_pool_for_good(void *arg)
{
	otto_malloc_lock(3);
	__atomic_store_n(&pool_taken, 1, __ATOMIC_RELEASE);
	for (;;)
		pause();
	return arg;
}

static void
t_exit_pool_held(void)
{
	pthread_t t;

	alarm(10);			/* a hang fails the test */
	otto_free(otto_malloc(1));
	CHECK(pthread_create(&t, NULL, keeps_pool_for_good, NULL) == 0);
	CHECK(flag_set(&pool_taken, 10));
	exit(0);
}

/*
 * Nor while another thread is inside fork(), which may never end.  The first
 * version of OTTO FIX #78 waited a second for it here, and that was always in
 * vain with musl: its fork() does not come back once exit() runs destructors.
 */
static void
never_ends(void)
{
	atfork_prepare_does = NULL;
	__atomic_store_n(&slow_began, 1, __ATOMIC_RELEASE);
	for (;;)
		pause();
}

static void
notes_sleep(void)
{
	slept = 1;
}

static void
t_exit_beside_fork(void)
{
	pthread_t t;

	alarm(20);			/* a hang fails the test */
	otto_free(otto_malloc(1));
	atfork_prepare_does = never_ends;
	CHECK(pthread_create(&t, NULL, forks_slowly, NULL) == 0);
	CHECK(flag_set(&slow_began, 10));
	otto_test_on_sleep(notes_sleep);
	otto_test_fini();
	CHECK(!slept);
	CHECK(!otto_test_holds_lock());
	_exit(0);
}

/* the program's exit() ends, too, where the C library's does */
static void
exits_beside_fork(void)
{
	pthread_t t;

	otto_free(otto_malloc(1));
	atfork_prepare_does = never_ends;
	CHECK(pthread_create(&t, NULL, forks_slowly, NULL) == 0);
	CHECK(flag_set(&slow_began, 10));
	exit(0);
}

static void
t_exit_ends_beside_fork(void)
{
	may_hang(exits_beside_fork, "exit");
}

/*
 * A signal handler may still fork while exit() runs that destructor.  Only its
 * child cannot allocate: other threads may have been using the pools.  That is
 * an error, never a wait.
 */
static int moments_to;		/* the handler writes there that it ran */

static void
forks_and_waits(int sig)
{
	int status;
	pid_t pid;

	(void)sig;
	pid = fork();
	if (pid == 0)
		_exit(0);
	if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0)
		_exit(6);
	pid = fork();
	if (pid == 0) {
		alarm(10);
		just_allocates();
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid ||
	    !WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT)
		_exit(7);
	(void)!write(moments_to, "x", 1);
}

static void
t_fork_in_exit(void)
{
	struct sigaction sa;
	char x[8];
	int fds[2], n, status;
	pid_t pid;

	otto_free(otto_malloc(1));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = forks_and_waits;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	CHECK(pipe(fds) == 0);
	moments_to = fds[1];
	for (n = 1;; n++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			otto_test_at_moment(n, raise_usr1);
			exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		if (status != 0 && fork_itself("alone") == RUNS_NO_HANDLERS)
			skip(NO_HANDLERS);
		CHECK(status == 0);
		(void)!write(fds[1], ".", 1);
		CHECK(read(fds[0], x, 1) == 1);
		if (x[0] == '.')
			break;			/* no such moment */
		CHECK(read(fds[0], x, 1) == 1 && x[0] == '.');
	}
	CHECK(n > otto_test_pool_count());	/* every lock is taken */
}

/*
 * OTTO FIX (#70): a lock that could not be taken was taken for one that was:
 * two threads then worked in one pool.  FreeBSD's pthread_mutex_lock()
 * allocates at a lock's first use, and fails without memory.
 */
static void
t_lock_fails(void)
{
	otto_free(otto_malloc(100));
	otto_test_lock_fails(otto_test_thread_pool());
	otto_free(otto_malloc(100));
}

static void
t_setup_lock_fails(void)
{
	otto_test_lock_fails(-1);
	otto_free(otto_malloc(100));
}

static void
t_fork_lock_fails(void)
{
	otto_free(otto_malloc(100));
	otto_test_lock_fails(3);
	just_forks();
}

static void
t_fork_setup_lock_fails(void)
{
	otto_free(otto_malloc(100));
	otto_test_lock_fails(-1);
	just_forks();
}

/*
 * OTTO FIX (#71): the count of a fork child's unused random bytes is in
 * writable memory, and was used unchecked: overwritten, it made the library
 * copy and clear memory out of bounds.  The error must end the program too,
 * not a thread with a cancellation request pending (cancel_during_error).
 */
static void *
cancelled_bad_random(void *arg)
{
	int i;

	otto_free(otto_malloc(1));
	pthread_cancel(pthread_self());	/* pending: deferred */
	otto_test_spoil_kleft(300);	/* of 256 */
	for (i = 0; i < 100; i++)
		otto_free(otto_malloc(16));
	return arg;
}

static void
t_fork_random_spoiled(void)
{
	pthread_t t;
	char out[512];
	size_t len = 0;
	ssize_t r;
	int fds[2], status;
	pid_t pid;

	if (!otto_test_kernel_random())
		skip("built without getentropy(): fork children keep no random "
		    "bytes of their own");
	otto_free(otto_malloc(1));
	CHECK(pipe(fds) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		close(fds[0]);
		close(fds[1]);
		CHECK(pthread_create(&t, NULL, cancelled_bad_random,
		    NULL) == 0);
		pthread_join(t, NULL);
		fprintf(stderr, "the program goes on\n");
		_exit(0);
	}
	close(fds[1]);
	while (len < sizeof(out) - 1 &&
	    (r = read(fds[0], out + len, sizeof(out) - 1 - len)) > 0)
		len += (size_t)r;
	out[len] = '\0';
	CHECK(waitpid(pid, &status, 0) == pid);
	fprintf(stderr, "the child ended with status 0x%x and said: %s\n",
	    (unsigned)status, out);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	CHECK(strstr(out, "random generator's state modified") != NULL);
}

/*
 * After an error the program must end at once.  Where the system refuses to
 * signal the thread as Darwin does (ESRCH), the library signals the process and
 * waits for that.  A sandbox may refuse both, or only signals to threads, and
 * then with another error: waiting only gave the other threads a second more,
 * in the second case if the program handles, ignores or blocks SIGABRT.
 */
static int thread_error, all_refused;

static void
returns_from_signal(int sig)
{
	(void)sig;
}

static void
others_go_on(void)
{
	otto_test_on_sleep(NULL);
	(void)!write(STDERR_FILENO, "waiting\n", 8);
}

/* not with signal(): on Solaris that is for one signal only */
static void
on_every(int sig, void (*handler)(int))
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(sig, &sa, NULL) == 0);
}

static int action_refused;	/* what SIGABRT does stays as it is */

static void
frees_twice(void)
{
	char *volatile p = otto_malloc(100);

	on_every(SIGABRT, returns_from_signal);
	if (action_refused)
		otto_test_refuse_action();
	otto_test_on_sleep(others_go_on);
	otto_test_refuse_signals(thread_error, all_refused);
	otto_free(p);
	otto_free(p);
}

static void
t_abort_no_signals(void)
{
	char out[512];
	int i, status;

	for (i = 0; i < 7; i++) {
		if (i == 3)	/* the same if the program catches SIGABRT */
			signal(SIGABRT, returns_from_signal);
		action_refused = i == 6;
		/* any signal; any, but as on Darwin; only those to threads */
		thread_error = i % 3 == 1 ? ESRCH : EPERM;
		all_refused = i % 3 != 2 && !action_refused;
		status = last_words(frees_twice, out, sizeof(out));
		fprintf(stderr, "%d: it ended with status 0x%x and said: %s\n",
		    i, (unsigned)status, out);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) ==
		    (action_refused ? SIGKILL : SIGABRT));
		CHECK(strstr(out, "double free") != NULL);
		CHECK(strstr(out, "waiting") == NULL);
	}
}

/*
 * A detected error ends the program whatever the rest of it is doing, and by
 * SIGABRT (OTTO FIX #85).  POSIX lets abort() write out first what stdio still
 * holds.  FreeBSD's, NetBSD's and Solaris' do: with data for a pipe that nobody
 * reads, the program never ended, and its other threads went on after an error
 * in the heap.  Solaris' also waited for the locks of stdio, which fork() holds
 * while the handlers run, or another thread.  From obsdmalloc's OBM FIX #76.
 */
enum error_in { PLAIN, CAUGHT, BLOCKED, IGNORED, HANDLER_FAILS, OWN_ABORT,
	OWN_CRASH, OWN_CRASH_NO_MASK, FULL_PIPE, FULL_STDERR,
	FULL_STDERR_SIGNALS, FULL_STDERR_NO_MASK, FULL_STDERR_HEARTBEAT,
	FULL_STDERR_ABORTED, FULL_SOCKET, FULL_STDERR_JUMPS,
	FULL_STDERR_JUMPS_BLOCKED,
	FULL_STDERR_JUMPS_IGNORED, FULL_STDERR_JUMPS_CAUGHT,
	FULL_STDERR_JUMPS_FULL_MASK, READER_GONE, READER_GONE_JUMPS,
	READER_GONE_THREADS, STREAM_LOCKED, IN_FORK, IN_FORK_CAUGHT,
	ERRORS_IN };
#define JUMPS(w)	((w) >= FULL_STDERR_JUMPS && \
			(w) <= FULL_STDERR_JUMPS_FULL_MASK)
static const char *const error_in_name[] = { "a plain program",
	"one that catches SIGABRT", "one that blocks it",
	"one that ignores it", "one whose handler for it makes one, too",
	"the handler of a program that raised SIGABRT itself",
	"the handler of a program that crashed",
	"the handler of one that crashed, installed with signal()",
	"one with unwritten data for a full pipe",
	"one whose stderr is a full pipe",
	"one whose stderr is a full pipe, with signals all the time",
	"one whose stderr is a full pipe, with signals all the time that it "
	"may not block",
	"one whose stderr is a full pipe, whose handler for SIGABRT hangs, and "
	"whose timer ends it then",
	"one that catches SIGABRT, whose stderr is a full pipe, and somebody "
	"sends it SIGABRT meanwhile",
	"one whose stderr is a full socket",
	"one whose stderr is a full pipe, and a signal handler jumps out",
	"one that blocks SIGABRT, whose stderr is a full pipe, and a signal "
	"handler jumps out",
	"one that ignores SIGABRT, whose stderr is a full pipe, and a signal "
	"handler jumps out",
	"one that catches SIGABRT, whose stderr is a full pipe, and a signal "
	"handler jumps out",
	"one whose stderr is a full pipe, and the handler for a signal to the "
	"thread jumps out and leaves all signals blocked",
	"one whose stderr nobody reads any more",
	"one whose stderr nobody reads any more, and its handler for SIGPIPE "
	"jumps out",
	"one with two threads whose stderr nobody reads any more",
	"one whose other thread has locked a stream",
	"a fork handler", "a fork handler, and the program catches SIGABRT" };
static int abort_seen[2];		/* a pipe: the handler ran */
static FILE *locked_stream;

static void
notes_abort(int sig)
{
	(void)sig;
	(void)!write(abort_seen[1], "x", 1);
}

static int in_random;		/* the error is one in the random bytes */
static volatile sig_atomic_t erring;	/* makes_error() has come to it */

static void
makes_error(void)
{
	char *p;
	int i;

	if (in_random) {	/* in a fork child */
		otto_free(otto_malloc(1));
		otto_test_spoil_kleft(300);	/* of 256 */
		for (i = 0; i < 100; i++)
			otto_free(otto_malloc(16));
	}
	p = otto_malloc(200000);	/* a large block, whatever the page size */
	otto_free(p);
	erring = 1;
	otto_free(p);
}

/* crash reporters allocate, and the heap is damaged */
static void
error_in_handler(int sig)
{
	notes_abort(sig);
	makes_error();
}

/* a crash reporter that takes a lock of its own: called twice, it waits for
   itself */
static void
crash_handler(int sig)
{
	static atomic_flag lock = ATOMIC_FLAG_INIT;

	(void)sig;
	while (atomic_flag_test_and_set(&lock))
		usleep(1000);
	makes_error();
}

static sigjmp_buf out_of_error;

static void
jumps_out(int sig)
{
	struct itimerval again = { { 0, 0 }, { 0, 30000 } };

	if (!erring && sig == SIGALRM)	/* a busy machine: not there yet */
		(void)setitimer(ITIMER_REAL, &again, NULL);
	else
		siglongjmp(out_of_error, 1);
}

static volatile sig_atomic_t hanging;

static void
hangs(int sig)
{
	(void)sig;
	hanging = 1;
	for (;;)
		pause();
}

/* a watchdog: the handler of an interval timer */
static void
heartbeat(int sig)
{
	sigset_t set;

	(void)sig;
	if (!hanging)
		return;
	signal(SIGABRT, SIG_DFL);
	sigemptyset(&set);
	sigaddset(&set, SIGABRT);
	(void)pthread_sigmask(SIG_UNBLOCK, &set, NULL);
	(void)raise(SIGABRT);
}

static void *
only_waits(void *arg)
{
	*(volatile char *)arg = 1;
	for (;;)
		pause();
	return arg;
}

/*
 * A full socket.  On Linux a TCP one that has something in its error queue
 * (here: when data was sent): poll() then says POLLERR for good, and a write()
 * would wait.
 */
static int
full_socket(void)
{
#ifdef OTTO_HAVE_SEND
	static char block[4096];
	int fds[2], i;

	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
#ifdef SO_TIMESTAMPING
	{
		struct sockaddr_in to;
		socklen_t n = sizeof(to);
		int in = socket(AF_INET, SOCK_STREAM, 0);
		int out = socket(AF_INET, SOCK_STREAM, 0);
		int when = 1 << 1 | 1 << 4 | 1 << 11;	/* TX_SOFTWARE, */
						/* SOFTWARE, OPT_TSONLY */

		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (in != -1 && out != -1 &&
		    bind(in, (struct sockaddr *)&to, n) == 0 &&
		    listen(in, 1) == 0 &&
		    getsockname(in, (struct sockaddr *)&to, &n) == 0 &&
		    connect(out, (struct sockaddr *)&to, n) == 0 &&
		    setsockopt(out, SOL_SOCKET, SO_TIMESTAMPING, &when,
		    sizeof(when)) == 0)
			fds[1] = out;
	}
#endif
	CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
	for (i = 0; i < 10; i++) {	/* its buffer grows meanwhile */
		while (write(fds[1], block, sizeof(block)) > 0)
			;
		while (write(fds[1], block, 1) > 0)
			;
		usleep(20000);
	}
	CHECK(fcntl(fds[1], F_SETFL, 0) == 0);
	return fds[1];
#else				/* sockets need a library here */
	return open("/dev/null", O_WRONLY);
#endif
}

static void *
interrupts(void *arg)
{
	while (!erring)
		usleep(1000);
	usleep(30000);
	(void)pthread_kill(*(pthread_t *)arg, SIGINT);
	for (;;)
		pause();
	return arg;
}

/* as a service manager does when a program has not answered for too long */
static void *
aborts_process(void *arg)
{
	while (!erring)
		usleep(1000);
	usleep(30000);
	(void)kill(getpid(), SIGABRT);
	for (;;)
		pause();
	return arg;
}

/* can this system take a signal that waits, and forget it? */
static int
takes_signals(void)
{
#ifdef OTTO_HAVE_SIGTIMEDWAIT
	struct timespec none = { 0, 0 };
	sigset_t set, was, waiting;
	int taken;

	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	CHECK(sigprocmask(SIG_BLOCK, &set, &was) == 0);
	signal(SIGUSR2, returns_from_signal);
	CHECK(kill(getpid(), SIGUSR2) == 0);
	taken = sigtimedwait(&set, NULL, &none) == SIGUSR2;
	/* GNU/Hurd's (glibc 2.44) returns it, and it goes on waiting */
	CHECK(sigpending(&waiting) == 0);
	taken = taken && sigismember(&waiting, SIGUSR2) == 0;
	CHECK(sigprocmask(SIG_SETMASK, &was, NULL) == 0);
	return taken;
#else
	return 0;
#endif
}

static void *
locks_stream(void *arg)
{
	flockfile(locked_stream);
	*(volatile char *)arg = 1;
	for (;;)
		pause();
	return arg;
}

/*
 * A signal every half a millisecond, for as long as this process lives, but
 * 15 s at most.  From another process: a timer may tick only 100 times a second
 * (NetBSD).
 */
static void
signals_all_the_time(void)
{
	struct timespec t0, t;
	struct sigaction sa;
	pid_t target = getpid(), pid;
	long i, us;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = returns_from_signal;
	sa.sa_flags = SA_RESTART;
	CHECK(sigaction(SIGALRM, &sa, NULL) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid > 0)
		return;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
	for (i = 1; i < 30000 && getppid() == target; i++) {
		(void)kill(target, SIGALRM);
		do {
			CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
			us = (t.tv_sec - t0.tv_sec) * 1000000 +
			    (t.tv_nsec - t0.tv_nsec) / 1000;
		} while (us < i * 500);
	}
	_exit(0);
}

static void
error_in(enum error_in where)
{
	static volatile char locked;
	static char block[4096];
	struct itimerval every = { { 0, 1000 }, { 0, 30000 } };
	struct sigaction sa;
	sigset_t set;
	pthread_t t, self = pthread_self();
	int fds[2];

	/* only what goes wrong is to be seen */
	CHECK(dup2(open("/dev/null", O_WRONLY), STDERR_FILENO) ==
	    STDERR_FILENO);
	if (where == CAUGHT || where == IN_FORK_CAUGHT ||
	    where == FULL_STDERR_ABORTED || where == FULL_STDERR_JUMPS_CAUGHT)
		on_every(SIGABRT, notes_abort);
	if (where == IGNORED || where == FULL_STDERR_JUMPS_IGNORED)
		signal(SIGABRT, SIG_IGN);
	if (where == HANDLER_FAILS) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = error_in_handler;
		sa.sa_flags = SA_NODEFER;
		CHECK(sigaction(SIGABRT, &sa, NULL) == 0);
	}
	if (where == BLOCKED || where == FULL_STDERR_JUMPS_BLOCKED) {
		sigemptyset(&set);
		sigaddset(&set, SIGABRT);
		CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
	}
	if (where == FULL_STDERR_SIGNALS || where == FULL_STDERR_NO_MASK)
		signals_all_the_time();
	if (where == OWN_ABORT || where == OWN_CRASH ||
	    where == OWN_CRASH_NO_MASK) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = crash_handler;
		if (where == OWN_CRASH) {	/* the others: as signal() */
			sigaddset(&sa.sa_mask, SIGABRT);
			sigaddset(&sa.sa_mask, SIGSEGV);
		}
		CHECK(sigaction(SIGABRT, &sa, NULL) == 0);
		CHECK(sigaction(SIGSEGV, &sa, NULL) == 0);
		(void)raise(where == OWN_ABORT ? SIGABRT : SIGSEGV);
		_exit(4);
	}
	if (where == READER_GONE || where == READER_GONE_JUMPS ||
	    where == READER_GONE_THREADS) {
		CHECK(pipe(fds) == 0 && close(fds[0]) == 0);
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		signal(SIGPIPE, where == READER_GONE_JUMPS ? jumps_out :
		    SIG_DFL);
		if (where == READER_GONE_JUMPS)
			signal(SIGABRT, notes_abort);
	}
	if (where == READER_GONE_THREADS) {	/* SIGPIPE to the process? */
		otto_test_slow_raise();
		CHECK(pthread_create(&t, NULL, only_waits, (void *)&locked) ==
		    0);
		while (!locked)
			usleep(1000);
	}
	if (where == FULL_SOCKET)
		CHECK(dup2(full_socket(), STDERR_FILENO) == STDERR_FILENO);
	if (where == FULL_PIPE || where == FULL_STDERR ||
	    where == FULL_STDERR_SIGNALS || where == FULL_STDERR_NO_MASK ||
	    where == FULL_STDERR_HEARTBEAT || where == FULL_STDERR_ABORTED ||
	    JUMPS(where)) {
		CHECK(pipe(fds) == 0);
		CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
		while (write(fds[1], block, sizeof(block)) > 0)
			;
		while (write(fds[1], block, 1) > 0)
			;
		CHECK(fcntl(fds[1], F_SETFL, 0) == 0);
		if (where != FULL_PIPE)
			CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		else {
			locked_stream = fdopen(fds[1], "w");
			CHECK(locked_stream != NULL &&
			    fputs("x", locked_stream) >= 0);
		}
	}
	if (where == STREAM_LOCKED || where == IN_FORK ||
	    where == IN_FORK_CAUGHT) {	/* the last two: a second thread */
		locked_stream = fopen("/dev/null", "w");
		CHECK(locked_stream != NULL && fputs("x", locked_stream) >= 0);
		CHECK(pthread_create(&t, NULL, locks_stream,
		    (void *)&locked) == 0);
		while (!locked)
			usleep(1000);
	}
	if (where == IN_FORK || where == IN_FORK_CAUGHT) {
		CHECK(pthread_atfork(makes_error, NULL, NULL) == 0);
		(void)fork();
	} else if (sigsetjmp(out_of_error,
	    where != FULL_STDERR_JUMPS_FULL_MASK) == 0) {
		if (where == FULL_STDERR_JUMPS_FULL_MASK) {
			memset(&sa, 0, sizeof(sa));
			sa.sa_handler = jumps_out;
			(void)sigfillset(&sa.sa_mask);
			CHECK(sigaction(SIGINT, &sa, NULL) == 0);
			CHECK(pthread_create(&t, NULL, interrupts, &self) ==
			    0);
		} else if (JUMPS(where)) {
			signal(SIGALRM, jumps_out);
			/* only one that waits already: the program's handler
			   for SIGABRT runs with the others open */
			if (where == FULL_STDERR_JUMPS_CAUGHT)
				every.it_interval.tv_usec = 0;
			CHECK(setitimer(ITIMER_REAL, &every, NULL) == 0);
		}
		if (where == FULL_STDERR_ABORTED) {
			/* the signal waits for the thread with the error */
			sigemptyset(&set);
			sigaddset(&set, SIGABRT);
			CHECK(pthread_sigmask(SIG_BLOCK, &set, NULL) == 0);
			CHECK(pthread_create(&t, NULL, aborts_process, NULL) ==
			    0);
			CHECK(pthread_sigmask(SIG_UNBLOCK, &set, NULL) == 0);
		}
		if (where == FULL_STDERR_HEARTBEAT) {
			memset(&sa, 0, sizeof(sa));
			sa.sa_handler = heartbeat;
			CHECK(sigaction(SIGALRM, &sa, NULL) == 0);
			signal(SIGABRT, hangs);
			every.it_interval.tv_usec = 30000;
			CHECK(setitimer(ITIMER_REAL, &every, NULL) == 0);
		}
		if (where == FULL_STDERR_NO_MASK)	/* as a sandbox may */
			otto_test_refuse_mask();
		makes_error();
	}
	_exit(3);
}

static int no_sigtimedwait;		/* otto_test_no_sigtimedwait() */

/* no_abort: the C library's abort() is not needed for it, either */
static void
errors_end_program(int no_abort, unsigned int cases)
{
	int again = 0, bad = 0, i, ran, status, tries, most = 1000;
	pid_t pid, ended;
	char x[4];

	for (i = 0; i < ERRORS_IN; i++) {
		if (!(cases & 1U << i))
			continue;
		CHECK(pipe(abort_seen) == 0);
		CHECK(fcntl(abort_seen[0], F_SETFL, O_NONBLOCK) == 0);
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			if (no_abort)
				otto_test_no_abort(1);
			error_in((enum error_in)i);
		}
		for (tries = ended = 0; tries < most && ended == 0; tries++) {
			ended = waitpid(pid, &status, WNOHANG);
			if (ended == 0)
				usleep(10000);
		}
		if (ended == 0) {
			(void)kill(pid, SIGKILL);
			CHECK(waitpid(pid, &status, 0) == pid);
			fprintf(stderr, "an error in %s does not end it\n",
			    error_in_name[i]);
			bad++;
			most = 100;	/* it has failed: be quick now */
		} else if (i == IN_FORK_CAUGHT && WIFSIGNALED(status) &&
		    WTERMSIG(status) == SIGKILL) {
			;	/* the last step where fork() blocks SIGABRT */
		} else if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) {
			fprintf(stderr, "an error in %s ended it with status "
			    "%#x\n", error_in_name[i], (unsigned)status);
			bad++;
		}
		/*
		 * The handler runs once, as with abort().  Twice if somebody
		 * else sent the signal, too, and the library cannot take it
		 * away; or if a busy machine sent it late.
		 */
		ran = (int)read(abort_seen[0], x, sizeof(x));
		if (i == FULL_STDERR_ABORTED && ran == 2 &&
		    (no_sigtimedwait || !takes_signals()))
			ran = 1;
		if (i == FULL_STDERR_ABORTED && ran != 1 && again++ < 2)
			i--;
		else if ((i == CAUGHT || i == HANDLER_FAILS ||
		    i == FULL_STDERR_ABORTED ||
		    i == FULL_STDERR_JUMPS_CAUGHT) && ran != 1) {
			fprintf(stderr, "the handler for SIGABRT of %s did not "
			    "run once\n", error_in_name[i]);
			bad++;
		}
		close(abort_seen[0]);
		close(abort_seen[1]);
	}
	CHECK(!bad);
}

static void
t_error_ends_program(void)
{
	errors_end_program(0, ~0U);
}

/*
 * The message arrives wherever stderr takes it in time, although poll() may
 * say that it does not (a socket in part full, on Linux and Solaris), and
 * although signals interrupt the wait for a slow reader.  In a pipe in packet
 * mode (Linux) each write() takes a slot: a message in pieces waited for the
 * second one, for good.
 */
enum message_to { SOCKET, PACKETS, SLOW_READER, TERMINAL, PLAIN_FILE,
	MESSAGES_TO };
static const char *const message_to_name[] = { "a socket that is a third full",
	"a pipe with room for one packet", "a pipe whose reader is slow",
	"a terminal", "a file" };

static int
fill_fd(int fd, size_t most)
{
	static char block[1000];
	size_t n = 0;
	ssize_t r;

	while (n < most && (r = write(fd, block, sizeof(block))) > 0)
		n += (size_t)r;
	return (int)n;
}

/* does send(2) wait for room in a full local socket, whatever the flags? */
static int
send_waits(void)
{
#ifdef OTTO_HAVE_SEND
	int fds[2], status, flags = MSG_DONTWAIT;
	pid_t pid;

#ifdef MSG_NBIO
	flags |= MSG_NBIO;
#endif
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
	(void)fill_fd(fds[1], (size_t)-1);
	while (write(fds[1], "", 1) > 0)
		;
	CHECK(fcntl(fds[1], F_SETFL, 0) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		signal(SIGALRM, SIG_DFL);
		alarm(2);
		(void)!send(fds[1], "x", 1, flags);
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	close(fds[0]);
	close(fds[1]);
	return !WIFEXITED(status);
#else
	return 0;
#endif
}

/* returns 1 if the message arrived, 0 if not, -1 if there is no such stderr */
static int
message_arrives(enum message_to where, int *status)
{
	/* more than a pipe holds: with 64K pages that is 1M */
	static char got[2 << 20];
	static volatile char *ready;	/* the child comes to its error */
	size_t n = 0;
	ssize_t r;
	int fds[2], full, tries;
	pid_t pid, ended = 0;

	if (where == SOCKET) {
#ifdef OTTO_HAVE_SEND
		CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
#else
		return -1;
#endif
	} else if (where == PACKETS) {
#ifdef O_DIRECT
		if (pipe2(fds, O_DIRECT) != 0)
			return -1;
#else
		return -1;
#endif
	} else if (where == TERMINAL) {
		fds[0] = posix_openpt(O_RDWR | O_NOCTTY);
		if (fds[0] == -1 || grantpt(fds[0]) != 0 ||
		    unlockpt(fds[0]) != 0 || ptsname(fds[0]) == NULL)
			return -1;
		fds[1] = open(ptsname(fds[0]), O_RDWR | O_NOCTTY);
		if (fds[1] == -1)
			return -1;
	} else if (where == PLAIN_FILE) {
		char name[] = "/tmp/ottotest.XXXXXX";

		fds[1] = mkstemp(name);
		if (fds[1] == -1)
			return -1;
		fds[0] = open(name, O_RDONLY);
		CHECK(unlink(name) == 0 && fds[0] != -1);
	} else
		CHECK(pipe(fds) == 0);
	CHECK(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0);
	CHECK(fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK) == 0);
	/* GNU/Hurd: to the last byte, or poll() promises room at once */
	while (where == SLOW_READER && write(fds[1], got, 512) > 0)
		;
	full = where < TERMINAL ? fill_fd(fds[1], (size_t)-1) : 0;
	while (where == SLOW_READER && write(fds[1], "", 1) > 0)
		;		/* no room for the message (Solaris) */
	if (where == SOCKET) {
		for (r = tries = 0; r == 0 && tries < 500; tries++) {
			while (read(fds[0], got, sizeof(got)) > 0)
				;	/* Solaris: not all at once */
			r = fill_fd(fds[1], (size_t)full / 3);
			if (r == 0)
				usleep(10000);
		}
		CHECK(r > 0);
	} else if (where == PACKETS)
		CHECK(read(fds[0], got, 1000) == 1000);
	CHECK(fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) & ~O_NONBLOCK) ==
	    0);
	if (ready == NULL)
		ready = mmap(NULL, 1, PROT_READ | PROT_WRITE, MAP_SHARED |
		    MAP_ANONYMOUS, -1, 0);
	CHECK(ready != MAP_FAILED);
	*ready = 0;
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		if (where == SLOW_READER)
			signals_all_the_time();
		*ready = 1;
		makes_error();
		_exit(3);
	}
	if (where != TERMINAL)	/* what it holds may be lost at the last close */
		close(fds[1]);
	for (tries = 0; where == SLOW_READER && !*ready && tries < 1000;
	    tries++)
		usleep(1000);
	if (where == SLOW_READER)
		usleep(50000);
	for (tries = 0; tries < 1000 && ended == 0; tries++) {
		ended = waitpid(pid, status, WNOHANG);
		if (where == SLOW_READER || ended != 0)
			while (n < sizeof(got) - 1 && (r = read(fds[0], got + n,
			    sizeof(got) - 1 - n)) > 0)
				n += (size_t)r;
		if (ended == 0)
			usleep(10000);
	}
	if (ended == 0) {
		(void)kill(pid, SIGKILL);
		CHECK(waitpid(pid, status, 0) == pid);
	}
	close(fds[0]);
	if (where == TERMINAL)
		close(fds[1]);
	for (full = 0; (size_t)full + 9 <= n; full++)
		if (memcmp(got + full, "in free()", 9) == 0)
			return 1;
	return 0;
}

static void
t_error_message_arrives(void)
{
	int bad = 0, i, n, r, status = 0, tries;

	for (i = 0; i < MESSAGES_TO; i++) {
		/*
		 * A busy machine may be too slow for the slow reader, or hold
		 * up the message until he reads: not every try, and not one.
		 */
		n = i == SLOW_READER ? 5 : 1;
		tries = i == SLOW_READER ? 20 : 1;
		do {
			r = message_arrives((enum message_to)i, &status);
			if (r == 1)
				n--;
		} while (r != -1 && n > 0 && --tries > 0);
		if (r != -1)
			r = n == 0;
		if (r == -1) {
			fprintf(stderr, "%s: there is none here\n",
			    message_to_name[i]);
			continue;
		}
		if (r == 0 && i == SOCKET && WIFSIGNALED(status) &&
		    WTERMSIG(status) == SIGABRT && send_waits()) {
			fprintf(stderr, "%s: the message was lost, as it may "
			    "be here: poll() can say that there is no room, "
			    "and send() waits for it whatever the flags\n",
			    message_to_name[i]);
			continue;
		}
		if (r == 0 || !WIFSIGNALED(status) ||
		    WTERMSIG(status) != SIGABRT) {
			fprintf(stderr, "the message to %s %s, status %#x\n",
			    message_to_name[i], r ? "arrived" : "was lost",
			    (unsigned)status);
			bad++;
		}
	}
	usleep(50000);		/* signals_all_the_time() ends */
	CHECK(!bad);
}

/* A very long program name leaves room for the message itself. */
static void
t_error_long_name(void)
{
	static char name[2000];
	char out[1024];
	size_t n = 0;
	ssize_t r;
	int fds[2], status;
	pid_t pid;

	memset(name, 'n', sizeof(name) - 1);
	CHECK(pipe(fds) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		close(fds[0]);
		close(fds[1]);
		execl(self_path, name, "lock_reentry", (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	while (n < sizeof(out) - 1 &&
	    (r = read(fds[0], out + n, sizeof(out) - 1 - n)) > 0)
		n += (size_t)r;
	out[n] = '\0';
	close(fds[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	if (!WIFSIGNALED(status) || strstr(out, "recursive call") == NULL)
		fprintf(stderr, "it ended with status %#x and said: %s\n",
		    (unsigned)status, out);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	CHECK(strstr(out, "recursive call") != NULL);
	if (strspn(out, "n") < 200)	/* Solaris: 127 */
		skip("the C library cuts a program's name short here itself");
}

static void
t_error_without_abort(void)
{
	errors_end_program(1, ~0U);
}

/*
 * Without sigtimedwait() (Darwin, OpenBSD).  Not with the timer: on Linux it
 * does not go on then, which cannot be helped there.
 */
static void
t_error_no_sigtimedwait(void)
{
	otto_test_no_sigtimedwait();
	no_sigtimedwait = 1;
	errors_end_program(1, ~(1U << FULL_STDERR_HEARTBEAT));
}

static void *
makes_error_thread(void *arg)
{
	makes_error();
	return arg;
}

static void *
spins(void *arg)
{
	for (;;)
		__asm__ volatile("");
	return arg;
}

/*
 * A sandbox may refuse a signal to one thread and allow it to the process.
 * With the error in a second thread, the system gives SIGABRT to the first one,
 * perhaps, and SIGKILL must not come before that thread has taken it.  A crash
 * that leaves no core file, and looks as if somebody had killed the program, is
 * hard to explain.  With more busy threads than processors, the first one may
 * have to wait.
 */
static void
t_abort_refused_thread(void)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	int i, status, killed = 0;
	sigset_t set, was;
	pid_t pid;
	pthread_t t;

	n = n < 1 ? 2 : n > 16 ? 32 : 2 * n;
	for (i = 0; i < 30; i++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			otto_test_refuse_signals(EPERM, 0);
			(void)sigfillset(&set);
			CHECK(pthread_sigmask(SIG_BLOCK, &set, &was) == 0);
			while (n-- > 0)
				CHECK(pthread_create(&t, NULL, spins, NULL) ==
				    0);
			CHECK(pthread_sigmask(SIG_SETMASK, &was, NULL) == 0);
			CHECK(pthread_create(&t, NULL, makes_error_thread,
			    NULL) == 0);
			(void)spins(NULL);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status));
		if (WTERMSIG(status) != SIGABRT)
			killed++;
	}
	if (killed != 0)
		fprintf(stderr, "%d of 30 ended by another signal\n", killed);
	CHECK(killed == 0);
}

/*
 * A sandbox may end a thread, not the program, for a system call that it does
 * not expect; after an error the other threads would go on.  So what arrived
 * meanwhile is asked for only if the message took its time.
 */
static void
sigpending_is_asked(void)
{
	_exit(33);
}

/* 1: the library asked; 0: it did not, and the program ended */
static int
error_asks(int full)
{
	static char block[4096];
	int fds[2], status;
	pid_t pid;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(pipe(fds) == 0);
		CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
		while (full && write(fds[1], block, sizeof(block)) > 0)
			;
		CHECK(fcntl(fds[1], F_SETFL, 0) == 0);
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		signal(SIGABRT, returns_from_signal);
		otto_test_on_sigpending(sigpending_is_asked);
		if (!full)	/* on a slow or busy machine, too */
			otto_test_clock(1000);
		makes_error();
		_exit(3);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 33)
		return 1;
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	return 0;
}

static void
t_error_asks_little(void)
{
	CHECK(!error_asks(0));
}

static void
t_error_waited_asks(void)
{
	CHECK(error_asks(1));
}

/*
 * poll() may say at once that there is room, and the write() takes long all the
 * same: a file on a busy disk.  A signal that arrives then is one whose handler
 * must not run, since it could jump out of the error.
 */
static void
signal_during_write(void)
{
	(void)kill(getpid(), SIGUSR1);
}

static void
handler_runs(int sig)
{
	(void)sig;
	_exit(34);
}

static void
slow_write_takes(long ns)
{
	int status;
	pid_t pid;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		on_every(SIGABRT, returns_from_signal);
		on_every(SIGUSR1, handler_runs);
		otto_test_on_write(signal_during_write);
		otto_test_clock(ns);
		makes_error();
		_exit(3);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 34)
		fprintf(stderr, "another signal's handler ran in the error\n");
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}

static void
t_error_slow_write(void)
{
	slow_write_takes(1000000);
}

/* a clock with steps of 10 ms (GNU/Hurd) mostly says that no time went by */
static void
t_error_coarse_clock(void)
{
	slow_write_takes(0);
}

#ifdef CLONE_NEWPID
static void
sleeps_on(void)
{
	_exit(34);
}

/*
 * Linux ignores every signal that process 1 of a container sends itself and
 * does not catch, SIGKILL too: only the trap that ends abort() is left.  If the
 * program catches the trap's signal and the handler returns, the trap comes
 * again, for good.
 */
static int
error_ends_pid1(int catches, int old_abort, int refused)
{
	pid_t pid, ended = 0;
	int status, tries;

	if (unshare(CLONE_NEWUSER | CLONE_NEWPID) != 0)
		return 77;
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		if (refused) {
			otto_test_refuse_signals(EPERM, 0);
			otto_test_on_sleep(sleeps_on);
		}
		if (catches) {
			signal(SIGSEGV, returns_from_signal);
			signal(SIGBUS, returns_from_signal);
			signal(SIGILL, returns_from_signal);
			signal(SIGTRAP, returns_from_signal);
		}
		if (old_abort)
			otto_test_no_abort(2);
		if (getpid() == 1)
			makes_error();
		_exit(3);
	}
	for (tries = 0; tries < 1000 && ended == 0; tries++) {
		ended = waitpid(pid, &status, WNOHANG);
		if (ended == 0)
			usleep(10000);
	}
	if (ended == 0)
		(void)kill(pid, SIGKILL);	/* from outside it works */
	if (refused && ended == pid && WIFEXITED(status) &&
	    WEXITSTATUS(status) == 34)
		return 2;
	return ended == pid && WIFSIGNALED(status) ? 0 : 1;
}

static void
errors_end_pid1(int old_abort)
{
	int catches, status, bad = 0;
	pid_t pid;

	for (catches = 0; catches < 2; catches++) {
		pid = fork();		/* one such container for each process */
		CHECK(pid >= 0);
		if (pid == 0)
			_exit(error_ends_pid1(catches, old_abort, 0));
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status));
		if (WEXITSTATUS(status) == 77)
			skip("this program may not make a PID namespace here");
		if (WEXITSTATUS(status) != 0) {
			fprintf(stderr, "an error in process 1 of a container "
			    "did not end it%s\n", catches ? ", which catches "
			    "the signals of faults" : "");
			bad++;
		}
	}
	CHECK(!bad);
}

static void
t_error_ends_pid1(void)
{
	errors_end_pid1(0);
}

/* glibc's abort() before 2.41 (a stand-in for it) */
static void
t_old_abort_ends_pid1(void)
{
	errors_end_pid1(1);
}

/*
 * Where a sandbox refuses the signal to the thread, the library waits for the
 * one to the process to end it (abort_refused_thread), but not here: the other
 * threads would go on for a second.
 */
static void
t_abort_refused_pid1(void)
{
	int status;
	pid_t pid;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(error_ends_pid1(0, 0, 1));
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status));
	if (WEXITSTATUS(status) == 77)
		skip("this program may not make a PID namespace here");
	if (WEXITSTATUS(status) == 2)
		fprintf(stderr, "it waits\n");
	CHECK(WEXITSTATUS(status) == 0);
}
#endif

#ifdef HAVE_RAW_FORK
/*
 * An error in a child made past the C library's fork() ends that child, not its
 * parent.  musl's raise(), pthread_kill() and abort() signal the thread ID that
 * the library remembers, which there is one of the parent's, and FreeBSD's
 * pthread_kill() does nothing at all.  From obsdmalloc.
 */
static void
t_raw_fork_error_spares_parent(void)
{
	pid_t parent, child;
	sigset_t set;
	int control, status;

	otto_free(otto_malloc(1));
	parent = fork();
	CHECK(parent >= 0);
	if (parent == 0) {
		child = raw_fork();
		CHECK(child >= 0);
		if (child == 0) {
			makes_error();
			_exit(3);
		}
		CHECK(waitpid(child, &status, 0) == child);
		CHECK(WIFSIGNALED(status));	/* it ended, in any case */
		if (WTERMSIG(status) == SIGABRT)
			_exit(0);
		child = raw_fork();		/* and without an error? */
		CHECK(child >= 0);
		if (child == 0) {
			sigemptyset(&set);
			(void)pthread_sigmask(SIG_BLOCK, &set, NULL);
			_exit(0);
		}
		CHECK(waitpid(child, &control, 0) == child);
		if (control == status)
			_exit(4);
		fprintf(stderr, "the child ended with status %#x\n",
		    (unsigned)status);
		_exit(1);
	}
	CHECK(waitpid(parent, &status, 0) == parent);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 4)
		skip("the C library's own pthread_sigmask() crashes in such a "
		    "child here; the parent goes on");
	if (WIFSIGNALED(status))
		fprintf(stderr, "the parent was ended by signal %d\n",
		    WTERMSIG(status));
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif

static void
t_random_error_ends(void)
{
	if (!otto_test_kernel_random())
		skip("built without getentropy(): fork children keep no random "
		    "bytes of their own");
	otto_free(otto_malloc(1));
	in_random = 1;
	errors_end_program(0, 1U << PLAIN | 1U << HANDLER_FAILS |
	    1U << FULL_STDERR);
}

/*
 * OTTO FIX (#76): a signal handler that allocates while this thread takes
 * random bytes from those that the kernel gave: both got the same ones, or the
 * thread got zeros.
 */
static unsigned char handlers_random[32];

static void
takes_random(void)
{
	otto_test_random(handlers_random, sizeof(handlers_random));
}

static int
random_in_random(void)
{
	static const unsigned char zeros[32];
	unsigned char b[32], later[256];
	int i;

	for (i = 0; i < 30; i++) {	/* the kernel gives 256 at a time */
		memset(handlers_random, 0, sizeof(handlers_random));
		otto_test_in_random(takes_random);
		otto_test_random(b, sizeof(b));
		CHECK(memcmp(handlers_random, zeros, 32) != 0);
		CHECK(memcmp(b, zeros, 32) != 0);
		CHECK(memcmp(b, handlers_random, 32) != 0);
	}
	for (i = 0; i < 8; i++)		/* nor zeros left behind */
		otto_test_random(later + 32 * i, 32);
	for (i = 0; i < 8; i++)
		CHECK(memcmp(later + 32 * i, zeros, 32) != 0);
	return 0;
}

static void
t_fork_random_reentry(void)
{
	if (!otto_test_kernel_random())
		skip("built without getentropy(): fork children keep no random "
		    "bytes of their own");
	otto_free(otto_malloc(1));
	CHECK(fork_and_use(random_in_random) == 0);
}

/*
 * OTTO FIX (#79): the same moment, and the signal handler forks.  The thread
 * went on with the bytes that it had seen, in the parent and in the child: both
 * had the same ones, now and later.
 */
static pid_t forked_inside;

static void
forks_inside(void)
{
	forked_inside = fork();
}

static int
fork_in_random(void)
{
	unsigned char mine[64], childs[64];
	int fds[2], i, status;

	for (i = 0; i < 10; i++) {	/* the kernel gives 256 at a time */
		CHECK(pipe(fds) == 0);
		forked_inside = -1;
		otto_test_in_random(forks_inside);
		otto_test_random(mine, 32);
		otto_test_random(mine + 32, 32);
		CHECK(forked_inside >= 0);
		if (forked_inside == 0)
			_exit(write(fds[1], mine, 64) == 64 ? 0 : 1);
		CHECK(read(fds[0], childs, 64) == 64);
		CHECK(waitpid(forked_inside, &status, 0) == forked_inside);
		CHECK(status == 0);
		close(fds[0]);
		close(fds[1]);
		CHECK(memcmp(mine + 32, childs + 32, 32) != 0);
		CHECK(memcmp(mine, childs, 32) != 0);
	}
	return 0;
}

static void
t_fork_random_inside(void)
{
	if (!otto_test_kernel_random())
		skip("built without getentropy(): fork children keep no random "
		    "bytes of their own");
	otto_free(otto_malloc(1));
	CHECK(fork_and_use(fork_in_random) == 0);
}

/*
 * OTTO FIX (#81): where the library's constructor could not register the fork
 * handlers, the process may be a child that has run none.  Its random bytes
 * must come from the kernel, not from the C library's generator, whose lock may
 * be held for good there (OTTO FIX #37).
 */
static void
t_late_handlers_random(void)
{
	int i;

	if (!otto_test_kernel_random())
		skip("built without getentropy(): there is no other source");
	otto_test_handlers_pending();
	otto_test_set_random(counts_libc_draws);
	for (i = 0; i < 1000; i++)
		otto_free(otto_malloc(16));
	fprintf(stderr, "%d draws from the C library's generator\n",
	    libc_draws);
	CHECK(libc_draws == 0);
	CHECK(fork_and_use(NULL) == 0);
}

/*
 * OTTO FIX (#82): the library's constructor uses the C library's random
 * generator once, so that its first use is never inside a fork().  But not
 * before the threads library is ready, in a static program on FreeBSD or
 * DragonFly: that first use may take a lock or open a file, which crashes
 * there then.  The library works all the same, also for a constructor that
 * comes earlier still.
 */
static void
t_ctor_draws(void)
{
	CHECK(libc_draws > 0);
}

static void
t_ctor_draws_not_ready(void)
{
	void *p;

	CHECK(libc_draws == 0);
	CHECK((p = otto_malloc(100)) != NULL);
	memset(p, 1, 100);
	otto_test_threads_late(0);	/* now that constructor has run */
	otto_free(p);
	library_works();
	CHECK(fork_and_use(NULL) == 0);
}

/*
 * Start this program again, with only one argument, and read what it writes
 * on standard output and standard error.  Returns the status waitpid() gives.
 */
static int
run_self(const char *arg, char *out, size_t outsz)
{
	char drain[256];
	size_t n = 0;
	ssize_t r;
	pid_t pid;
	int fds[2], st;

	CHECK(pipe(fds) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		if (dup2(fds[1], 1) < 0 || dup2(fds[1], 2) < 0)
			_exit(126);
		close(fds[0]);
		close(fds[1]);
		execl(self_path, self_path, arg, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	while ((r = read(fds[0], n < outsz - 1 ? out + n : drain,
	    n < outsz - 1 ? outsz - 1 - n : sizeof(drain))) != 0) {
		if (r < 0) {
			CHECK(errno == EINTR);
			continue;
		}
		if (n < outsz - 1)
			n += (size_t)r;
	}
	out[n] = '\0';
	close(fds[0]);
	CHECK(waitpid(pid, &st, 0) == pid);
	return st;
}

/*
 * OTTO FIX (#54): a set-ID program ignores OTTO_MALLOC_OPTIONS, but passed it
 * on: a program that it starts, once it has taken on its new IDs for good,
 * obeyed the options of whoever started the first.  Twice in the
 * environment, since a shell passes on the last one.  OTTO_TEST_SETID=1 makes
 * test builds act as in a set-ID program.
 */
static void
t_setid_env(void)
{
	char out[512];
	int st;

	CHECK(setenv("OTTO_MALLOC_OPTIONS", "cfgujm", 1) == 0);
	st = run_self(PRINT_ENV, out, sizeof(out));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	CHECK(strcmp(out, "OTTO_MALLOC_OPTIONS=cfgujm\n"
	    "OTTO_MALLOC_OPTIONS=second\n") == 0);
	CHECK(setenv("OTTO_TEST_SETID", "1", 1) == 0);
	st = run_self(PRINT_ENV, out, sizeof(out));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	if (strstr(out, "cfgujm") != NULL || strstr(out, "second") != NULL)
		fprintf(stderr, "passed on: %s", out);
	CHECK(strcmp(out, "OTTO_MALLOC_OPTIONS=\nOTTO_MALLOC_OPTIONS=\n") == 0);
}

/*
 * An empty value is left alone: a program that sets it itself, to be on the
 * safe side, may do so with a string that cannot be written.  In a page of its
 * own: clang puts the program's strings into .data.rel.ro on powerpc64, which
 * FreeBSD makes read-only only when the constructors have run.
 */
BEFORE_LIBRARY
static void
empty_value_read_only(void)
{
	static const char empty[] = "OTTO_MALLOC_OPTIONS=";
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	extern char **environ;
	char **e, *p;

	if (getenv("OTTO_TEST_EMPTY_ENV") == NULL)
		return;
	p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1,
	    0);
	if (p == MAP_FAILED)
		_exit(125);
	memcpy(p, empty, sizeof(empty));
	if (mprotect(p, pg, PROT_READ) != 0)
		_exit(125);
	for (e = environ; *e != NULL; e++)
		if (strncmp(*e, empty, sizeof(empty) - 1) == 0)
			*e = p;
}

static void
t_setid_env_empty(void)
{
	char out[512];
	int st;

	CHECK(setenv("OTTO_TEST_SETID", "1", 1) == 0);
	CHECK(setenv("OTTO_TEST_EMPTY_ENV", "1", 1) == 0);
	CHECK(setenv("OTTO_MALLOC_OPTIONS", "x", 1) == 0);
	st = run_self(TRY_X, out, sizeof(out));
	if (WIFSIGNALED(st))
		fprintf(stderr, "killed by signal %d\n", WTERMSIG(st));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* ... and it does ignore them, without a word. */
static void
t_setid_ignores_env(void)
{
	char out[512];
	int st;

	CHECK(setenv("OTTO_MALLOC_OPTIONS", "X", 1) == 0);
	st = run_self(TRY_X, out, sizeof(out));
	CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
	CHECK(setenv("OTTO_TEST_SETID", "1", 1) == 0);
	st = run_self(TRY_X, out, sizeof(out));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && out[0] == '\0');
}

/*
 * OTTO FIX (#58): getauxval() returns 0 for an entry that the kernel did not
 * give, too: AT_SECURE missing was taken for "not a set-ID program".
 */
static void
t_no_at_secure(void)
{
	char out[1024];
	int st, auxv = 0;

	(void)otto_test_issetugid(&auxv);
	if (!auxv)
		skip("the set-ID test here does not ask getauxval()");
	CHECK(setenv("OTTO_TEST_SETID", "missing", 1) == 0);
	CHECK(otto_test_issetugid(&auxv) == -1);
	/* nothing to ignore: nothing to say */
	CHECK(unsetenv("OTTO_MALLOC_OPTIONS") == 0);
	st = run_self(TRY_X, out, sizeof(out));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && out[0] == '\0');
	CHECK(setenv("OTTO_MALLOC_OPTIONS", "X", 1) == 0);
	st = run_self(TRY_X, out, sizeof(out));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	CHECK(strstr(out, "OTTO_MALLOC_OPTIONS ignored") != NULL);
}

static void
t_setid_errno(void)
{
	int plain, auxv;

	errno = 0;
	plain = otto_test_issetugid(&auxv);
	CHECK(errno == 0);
	/* the program's own errno neither changes the answer nor is changed */
	errno = ENOENT;
	CHECK(otto_test_issetugid(&auxv) == plain);
	CHECK(errno == ENOENT);
}

/*
 * Every way to give memory back or to resize it, for every kind of block.
 * Most mistakes found in this code were in one such path that forgot what the
 * others do.  After each step, in all the memory that belonged to the block
 * and can still be read, outside the block that is live now:
 * - no canary is left (option C) but the live block's own;
 * - nothing is left of the program's data, where the interface says that it
 *   is cleared: freezero(), recallocarray(), malloc_conceal()'s blocks;
 * and the live block holds the data it should.  A step that fails must leave
 * the block as it was.  The system may refuse to close pages (1), to unmap
 * them (2), or both (3).
 */
enum { W_FREE, W_FREEZERO, W_FREEZERO_PART, W_RECALLOC_LESS, W_RECALLOC_MORE,
    W_HALF, W_LESS, W_SOME, W_DOUBLE, W_PAGE, W_WAYS };
static const char *way_name[W_WAYS] = { "free", "freezero",
    "freezero of a part", "recallocarray to half",
    "recallocarray to double", "realloc to half", "realloc to 1 less",
    "realloc to a little more", "realloc to double", "realloc to a page - 15" };
#define SECRET	0x5a

static sigjmp_buf out_of_peek;
static volatile sig_atomic_t peeking;

static void
page_is_closed(int sig)
{
	if (peeking)
		siglongjmp(out_of_peek, 1);
	signal(sig, SIG_DFL);	/* not peek()'s: an error, which comes again */
}

/*
 * Read memory that may be closed or gone: -1 if it cannot be read.  Not by
 * giving it to write(): GNU/Hurd's copies it in the program, and crashes.
 */
static int
peek(uintptr_t at, unsigned char *buf, size_t n)
{
	struct stat st;

	if (sigsetjmp(out_of_peek, 0) != 0) {
		peeking = 0;
		/*
		 * On GNU/Hurd, two such jumps in a row make the next mapping
		 * call fail once (measured without obsdmalloc).  Any call that
		 * sends a message in between prevents that.
		 */
		(void)fstat(STDERR_FILENO, &st);
		return -1;
	}
	peeking = 1;
	atomic_signal_fence(memory_order_seq_cst);
	memcpy(buf, (const void *)at, n);
	atomic_signal_fence(memory_order_seq_cst);
	peeking = 0;
	return 0;
}

/*
 * Fill a block with the program's data, or count how much of it is still
 * there: of a long one the ends and the middle only.
 */
static size_t
secret(unsigned char *p, size_t n, size_t upto, int fill)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, from, to;

	for (i = 0; i < 3; i++) {
		from = i == 0 ? 0 : i == 1 ? n / 2 - pg : n - 2 * pg;
		to = from + 2 * pg;
		if (n <= 16 * pg) {
			from = 0;
			to = n;
			i = 3;
		}
		if (to > upto)
			to = upto;
		if (fill)
			memset(p + from, SECRET, to - from);
		for (; !fill && from < to; from++)
			if (p[from] != SECRET)
				return from;
	}
	return upto;
}

struct relblock {
	unsigned char	*p;		/* the block, NULL: gone */
	size_t		 n;		/* as asked for */
	int		 conceal;
	uintptr_t	 mem[2];	/* all that belongs to it */
};

/* What is wrong with the memory of block o, now that l is live?  NULL: nothing */
static const char *
left_behind(const struct relblock *o, const struct relblock *l,
    int cleared, uintptr_t *where)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, step, canary = 0, data = 0;
	uintptr_t at, a, live = (uintptr_t)l->p, end = live + l->n, own = 0;
	uintptr_t old = (uintptr_t)o->p;
	static unsigned char buf[4096];

	/*
	 * A block that shrinks by less than half may stay as it is, its size
	 * and its canary too: malloc_usable_size() says where that is.
	 */
	if (l->p != NULL)
		own = live + otto_malloc_usable_size(l->p);

	for (at = o->mem[0]; at < o->mem[1]; at += step) {
		step = sizeof(buf) - at % sizeof(buf);
		if (step > o->mem[1] - at)
			step = o->mem[1] - at;
		/* of long blocks, the ends, and around the old and new end */
		if (at > o->mem[0] + 3 * pg && at + 4 * pg < o->mem[1] &&
		    (at + pg < old + o->n || at > old + o->n + pg) &&
		    (l->p == NULL || at + pg < end || at > end + pg))
			continue;
		if (peek(at, buf, step) == -1) {
			canary = data = 0;
			continue;
		}
		for (i = 0; i < step; i++) {
			a = at + i;
			*where = a;
			if (l->p != NULL && a >= own && a < own + 32)
				canary = 0;	/* its own */
			else if (buf[i] == SECRET)
				;	/* four canary bytes may be this too */
			else if (buf[i] == otto_test_canary((void *)a)) {
				if (++canary == 4)
					return "a canary";
			} else
				canary = 0;
			/* if it is gone, or moved: all that belonged to it */
			if (cleared && (l->p == NULL || live != old ||
			    (a >= old && a < old + o->n)) &&
			    !(l->p != NULL && a >= live && a < end) &&
			    buf[i] == SECRET) {
				if (++data == 4)
					return "data";
			} else
				data = 0;
		}
	}
	/* and what the block brought along from its old place, past its data */
	for (at = live + (l->n < o->n ? l->n : o->n), canary = 0;
	    l->p != NULL && live != old && at < own && at < live + o->n + 32;
	    at++) {
		*where = old + (at - live);
		if (*(unsigned char *)at != otto_test_canary((void *)*where))
			canary = 0;
		else if (++canary == 4)
			return "copied, a canary";
	}
	return NULL;
}

/* One step; the block afterwards in b (p NULL: gone).  0: nothing to do */
static int
release_step(struct relblock *b, int way, int refuse, char *what,
    size_t whatsz)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, keep, lock;
	struct relblock o = *b;
	const char *wrong;
	uintptr_t at = 0;
	int cleared = b->conceal;

	if (way >= W_RECALLOC_LESS && b->n < 40)
		return 0;
	secret(b->p, b->n, b->n, 1);
	CHECK(otto_test_extent(b->p, o.mem) == 1);
	/*
	 * Linux clears pages that it is told to take back, and so hides what
	 * the library left there, unless they are locked.
	 */
	lock = refuse && o.mem[1] - o.mem[0] <= 6 * pg ? b->n : 0;
	if (lock)
		(void)mlock(b->p, lock);
	otto_test_nomem(-1, refuse);
	switch (way) {
	case W_FREE:
		otto_free(b->p);
		b->n = 0;
		break;
	case W_FREEZERO:
		otto_freezero(b->p, b->n);
		b->n = 0;
		cleared = 1;
		break;
	case W_FREEZERO_PART:
		otto_freezero(b->p, b->n > 10 ? 10 : b->n);
		b->n = 0;
		break;
	case W_RECALLOC_LESS:
	case W_RECALLOC_MORE:
		b->n = way == W_RECALLOC_LESS ? b->n / 2 : b->n * 2;
		b->p = otto_recallocarray(b->p, o.n, b->n, 1);
		cleared = 1;
		break;
	default:
		b->n = way == W_HALF ? b->n / 2 : way == W_LESS ? b->n - 1 :
		    way == W_SOME ? b->n + b->n / 9 : way == W_DOUBLE ? b->n * 2 :
		    pg - 15;
		b->p = otto_realloc(b->p, b->n);
		break;
	}
	otto_test_nomem(-1, 0);
	if (b->n == 0)
		b->p = NULL;
	else if (b->p == NULL) {	/* failed: it is still there, whole */
		CHECK(refuse);
		*b = o;
	}
	keep = b->n < o.n ? b->n : o.n;
	if ((i = keep == 0 ? 0 : secret(b->p, o.n, keep, 0)) < keep)
		snprintf(what, whatsz, "byte %zu of %zu is lost", i, b->n);
	else if ((wrong = left_behind(&o, b, cleared, &at)) != NULL) {
		snprintf(what, whatsz, "%s left at byte %ld", wrong,
		    (long)(at - (uintptr_t)o.p));
	}
	if (lock)
		(void)munlock(o.p, lock);
	return 1;
}

static void
t_release_ways(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), k, bad = 0, steps = 0;
	size_t pairs = 0;
	const struct { size_t align, n; } kind[] = {
		{ 0, 1 }, { 0, 16 }, { 0, 100 }, { 0, 193 }, { 0, 900 },
		{ 0, pg / 4 }, { 0, pg / 2 - 7 }, { 0, pg / 2 },
		{ 0, pg / 2 + 1 }, { 0, pg - 100 }, { 0, pg - 16 },
		{ 0, pg - 1 }, { 0, pg }, { 0, pg + 1 }, { 0, 2 * pg - 20 },
		{ 0, 3 * pg + 100 }, { 0, 40 * pg + 5 }, { 0, 600 * pg + 7 },
		{ 256, 100 }, { 256, pg / 4 * 3 }, { pg, 100 },
		{ pg, pg - 100 }, { pg, pg - 15 }, { 4 * pg, 2 * pg + 5 },
	};
	int w1, w2, r1, r2, conceal, skip;
	struct sigaction sa;
	char what[100];
	unsigned char *page;
	struct relblock b;

#if defined(OTTO_TEST_HINT_ONLY) && defined(__gnu_hurd__)
	/*
	 * By the system's name, since to ask it would be to crash it: the whole
	 * system went down in release_ways_CU of this build when the tests ran
	 * one at a time, and at about this point in each of three complete runs
	 * (GNU Mach 1.8, 2026-12-30).  G and S were not tried.  The other
	 * builds run all of them.
	 */
	if (strpbrk(getenv("OTTO_MALLOC_OPTIONS"), "UGS") != NULL)
		skip("in this build it crashes GNU/Hurd itself");
#endif
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = page_is_closed;
	sa.sa_flags = SA_NODEFER;	/* peek() jumps out of it */
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	page = mmap(NULL, pg, PROT_NONE
#ifdef PROT_MPROTECT
	    | PROT_MPROTECT(PROT_READ | PROT_WRITE)	/* NetBSD: to be opened */
#endif
	    , MAP_PRIVATE | MAP_ANON, -1, 0);
	CHECK(page != MAP_FAILED);
	CHECK(peek((uintptr_t)page, (unsigned char *)what, 10) == -1);
	CHECK(mprotect(page, pg, PROT_READ) == 0);
	CHECK(peek((uintptr_t)page, (unsigned char *)what, 10) == 0);
	otto_free(otto_malloc(1));
	for (k = 0; k < 2 * sizeof(kind) / sizeof(kind[0]); k++)
	for (w1 = 0; w1 < W_WAYS; w1++)
	for (r1 = 0; r1 < 4; r1++)
	for (w2 = 0; w2 < W_WAYS; w2++)
	for (r2 = 0; r2 < 4; r2++) {
		size_t al = kind[k / 2].align;
		int once = kind[k / 2].n > 16 * pg;	/* these take long */
		void *q = NULL;

		conceal = k % 2;
		if (conceal && al != 0)
			break;		/* there is no such call */
		if (r1 != 0 && r2 != 0 && r1 != r2)
			continue;
		/*
		 * Larger pages take longer: not every pair there.  Every first
		 * step once, but not again for a pair that is left out: with
		 * 64K pages that took most of a minute.
		 */
		skip = !once && pairs++ % (pg / 4096 | 1) != 0;
		if (skip && (w2 != 0 || r2 != 0))
			continue;
		memset(&b, 0, sizeof(b));
		b.n = kind[k / 2].n;
		b.conceal = conceal;
		if (al != 0)
			CHECK(otto_posix_memalign(&q, al, b.n) == 0);
		else
			q = conceal ? otto_malloc_conceal(b.n) : otto_malloc(b.n);
		CHECK(q != NULL);
		b.p = q;
		what[0] = 0;
		steps += (size_t)release_step(&b, w1, r1, what,
		    sizeof(what));
		if (what[0] != 0) {
			if (bad++ < 40)
				fprintf(stderr, "%s%s%zu bytes, %s%s: %s\n",
				    conceal ? "conceal, " : "",
				    al ? "aligned, " : "", kind[k / 2].n,
				    way_name[w1], r1 ? r1 == 1 ?
				    " (closing refused)" : r1 == 2 ?
				    " (unmapping refused)" : " (both refused)" :
				    "", what);
			w2 = W_WAYS;	/* the second step says no more */
			r2 = 4;
		} else if (b.p != NULL && !once) {
			if (skip) {
				otto_free(b.p);
				continue;
			}
			steps += (size_t)release_step(&b, w2, r2, what,
			    sizeof(what));
			if (what[0] != 0 && bad++ < 40)
				fprintf(stderr, "%s%s%zu bytes, %s (%d), then "
				    "%s (%d): %s\n", conceal ? "conceal, " :
				    "", al ? "aligned, " : "", kind[k / 2].n,
				    way_name[w1], r1, way_name[w2], r2, what);
		} else {
			w2 = W_WAYS;	/* there is no second step */
			r2 = 4;
		}
		otto_free(b.p);
	}
	if (bad > 0)
		fprintf(stderr, "%zu of %zu steps left something behind\n",
		    bad, steps);
	CHECK(steps > 1000);
	CHECK(bad == 0);
}

/*
 * OTTO FIX (#61): nor may pages of malloc(0) that can be neither opened nor
 * unmapped keep theirs.  They are pages that were used before: the cache's.
 */
static int
by_address(const void *a, const void *b)
{
	uintptr_t x = (uintptr_t)*(void *const *)a;
	uintptr_t y = (uintptr_t)*(void *const *)b;

	return x < y ? -1 : x > y;
}

static void
t_malloc0_lost_memory(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n = 10000 * (pg / 4096), i;
	void **p = otto_malloc(n * sizeof(*p));
	uintptr_t page = 0;
	size_t pages = 0, held = 0;
	unsigned char *q;
	void *used[300];

	CHECK(p != NULL);
	for (i = 0; i < 300; i++) {
		CHECK((used[i] = otto_malloc(pg)) != NULL);
		memset(used[i], 0x5a, pg);
	}
	for (i = 0; i < 300; i++)
		otto_free(used[i]);
	for (i = 0; i < n; i++)
		CHECK((p[i] = otto_malloc(0)) != NULL);
	otto_test_nomem(-1, 3);
	for (i = 0; i < n; i++)
		otto_free(p[i]);
	/* let go of the blocks that free() holds back */
	for (i = 0; i < 2000; i++)
		otto_free(otto_malloc(100));
	otto_test_nomem(-1, 0);
	qsort(p, n, sizeof(*p), by_address);
	for (i = 0; i < n; i++) {
		if (((uintptr_t)p[i] & ~(uintptr_t)(pg - 1)) == page)
			continue;		/* its neighbour's */
		page = (uintptr_t)p[i] & ~(uintptr_t)(pg - 1);
		if (mprotect((void *)page, pg, PROT_READ | PROT_WRITE) != 0)
			continue;
		pages++;
		held += pages_held((void *)page, 1, pg, -1, 0);
	}
	CHECK(pages > 10);
	if (held <= pages / 4)
		return;		/* those that were still in use */
	/*
	 * The system's own way, on a page in the middle of a mapping, as those
	 * are: NetBSD 11.1 gives such a part nothing back, but a whole one.
	 */
	q = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
	    -1, 0);
	CHECK(q != MAP_FAILED);
	memset(q, 0x5a, 3 * pg);
	q += pg;
	CHECK(mprotect(q, pg, PROT_NONE) == 0);
#ifdef MADV_FREE
	(void)madvise((void *)q, pg, MADV_FREE);
#endif
#ifdef MADV_DONTNEED
	(void)madvise((void *)q, pg, MADV_DONTNEED);
#endif
	CHECK(mprotect(q, pg, PROT_READ | PROT_WRITE) == 0);
	if (pages_held(q, 1, pg, -1, 0) != 0)
		skip("madvise() gives no memory back here, or does not show it");
	fprintf(stderr, "%zu of %zu lost pages keep their memory\n", held,
	    pages);
	CHECK(held <= pages / 4);
}

static void *volatile stale_sink;

/*
 * OTTO FIX (#62): without canaries, realloc() took any pointer into a page of
 * small blocks: freed long ago, it came back as live, and the next malloc()
 * of that size returned it once more.
 */
static void
t_realloc_freed_long_ago(void)
{
	char *near[64], *p;
	int i;

	for (i = 0; i < 64; i++)	/* keep its page in use */
		CHECK((near[i] = otto_malloc(100)) != NULL);
	p = near[32];
	otto_free(p);
	/*
	 * No longer among those held back.  Blocks of another size, which
	 * cannot be the same one again.
	 */
	for (i = 0; i < 2000; i++)
		otto_free(otto_malloc(1000));
	stale_sink = otto_realloc(p, 100);
}

static void
t_realloc_chunk_interior(void)
{
	volatile size_t off = 16;
	char *p = otto_malloc(100);

	CHECK(p != NULL);
	stale_sink = otto_realloc(p + off, 100);
}

static void
t_realloc_zero_interior(void)
{
	volatile size_t off = 5;
	char *p = otto_malloc(0);

	CHECK(p != NULL);
	stale_sink = otto_realloc(p + off, 0);
}

/*
 * OTTO FIX (#63): a realloc() that left the block in place overwrote its
 * canary without a look at it: an overflow before that went unnoticed.
 */
static void
overflow_then_realloc(size_t sz, size_t newsz)
{
	volatile char *p = otto_malloc(sz);
	volatile size_t at = sz;

	CHECK(p != NULL);
	p[at] ^= 1;
	otto_free(otto_realloc((void *)p, newsz));
}

static void
t_realloc_canary_chunk(void)
{
	overflow_then_realloc(20, 24);
}

static void
t_realloc_canary_same_pages(void)
{
	overflow_then_realloc(scaled(5000), scaled(5100));
}

static void
t_realloc_canary_shrink(void)
{
	overflow_then_realloc(scaled(9000), scaled(5000));
}

/*
 * OTTO FIX (#64): malloc_usable_size() says that all of a small block may be
 * used, but calloc() cleared only what was asked for: the rest was junk, or
 * what the last owner had left.
 */
static void
t_calloc_usable_zero(void)
{
	static const size_t sizes[] = { 1, 17, 100, 700, 1025, 2000 };
	size_t i, j, k, n, bad = 0;
	char *p, *q;

	for (k = 0; k < 2; k++)
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
	for (j = 0; j < 50; j++) {
		p = otto_malloc(sizes[i]);
		CHECK(p != NULL);
		memset(p, 0x5a, otto_malloc_usable_size(p));
		if (k == 0) {
			otto_free(p);
			q = otto_calloc(1, sizes[i]);
		} else {
			memset(p, 0, otto_malloc_usable_size(p));
			q = otto_recallocarray(p, 1, sizes[i] + 1, 1);
		}
		CHECK(q != NULL);
		for (n = 0; n < otto_malloc_usable_size(q); n++)
			if (q[n] != 0)
				break;
		if (n < otto_malloc_usable_size(q))
			bad++;
		otto_free(q);
	}
	if (bad != 0)
		fprintf(stderr, "%zu of 600 blocks are not all zero\n", bad);
	CHECK(bad == 0);
}

/*
 * OTTO FIX (#65): a realloc() to more than half of a large block's pages keeps
 * them all, and recorded nothing: an overflow of up to half of the block went
 * unnoticed, and the old size still counted as the block's.
 */
static void
t_realloc_shrink_recorded(void)
{
	size_t was = scaled(40000), is = scaled(25000);
	char *p = otto_malloc(was);

	CHECK(p != NULL);
	p = otto_realloc(p, is);
	CHECK(p != NULL);
	if (otto_malloc_usable_size(p) != is)
		fprintf(stderr, "usable size %zu, not %zu\n",
		    otto_malloc_usable_size(p), is);
	CHECK(otto_malloc_usable_size(p) == is);
	/* the block may be resized and freed as any other */
	p = otto_recallocarray(p, is, is + 100, 1);
	CHECK(p != NULL && otto_malloc_usable_size(p) >= is + 100);
	p = otto_realloc(p, was);
	CHECK(p != NULL);
	p = otto_realloc(p, is);
	CHECK(p != NULL);
	otto_freezero(p, is);
}

static void
t_realloc_shrink_overflow(void)
{
	volatile char *p = otto_malloc(scaled(40000));
	volatile size_t at = scaled(25000);

	CHECK(p != NULL);
	p = otto_realloc((void *)p, at);
	CHECK(p != NULL);
	p[at] ^= 1;
	otto_free((void *)p);
}

/*
 * OTTO FIX (#66): recallocarray() copied from a pointer into the middle of a
 * block before it looked at it, and crashed on the guard page.
 */
static void
t_recallocarray_interior_copy(void)
{
	volatile size_t off = scaled(4000);
	char *p = otto_malloc(scaled(5000));

	CHECK(p != NULL);
	stale_sink = otto_recallocarray(p + off, scaled(5000), scaled(6000), 1);
}

/*
 * OTTO FIX (#67): a block of half a page to a page lies at the end of its
 * page, but for up to 15 bytes, which had no canary.
 */
static void
t_shifted_C(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz;
	char *p;

	/* no overflow: every way to such a block, and on from it */
	for (sz = pg / 2 + 1; sz < pg; sz += pg / 512 + 1) {
		p = otto_malloc(sz);
		CHECK(p != NULL);
		memset(p, 1, sz);
		p = otto_realloc(p, pg / 2 + 1 + (sz * 7) % (pg / 2 - 1));
		CHECK(p != NULL);
		p = otto_realloc(p, 3 * pg);
		CHECK(p != NULL);
		p = otto_realloc(p, sz);
		CHECK(p != NULL && p[0] == 1);
		p = otto_realloc(p, 2 * pg);
		CHECK(p != NULL);
		otto_free(p);
		p = otto_calloc(1, sz);
		CHECK(p != NULL && p[sz - 1] == 0);
		p = otto_recallocarray(p, sz, pg - 1, 1);
		CHECK(p != NULL);
		otto_freezero(p, pg - 1);
	}
}

/* ... and the canary of one that was shrunk without an overflow is good */
static void
t_realloc_shrink_recorded_C(void)
{
	char *p = otto_malloc(scaled(40000));

	CHECK(p != NULL);
	p = otto_realloc(p, scaled(25000));
	CHECK(p != NULL);
	p = otto_realloc(p, scaled(39000));
	CHECK(p != NULL);
	p = otto_realloc(p, scaled(24000));
	CHECK(p != NULL);
	otto_free(p);
}

/* recallocarray() that changes nothing looked at no canary either (#63) */
static void
overflow_then_recalloc(size_t sz)
{
	volatile char *p = otto_malloc(sz);
	volatile size_t at = sz;

	CHECK(p != NULL);
	p[at] ^= 1;
	stale_sink = otto_recallocarray((void *)p, sz, sz, 1);
}

static void
t_recalloc_same_canary(void)
{
	overflow_then_recalloc(20);
}

static void
t_recalloc_same_canary_large(void)
{
	overflow_then_recalloc(scaled(5000));
}

static void
t_shifted_overflow(void)
{
	volatile size_t at = scaled(3072) - 7;
	volatile char *p = otto_malloc(at);

	CHECK(p != NULL);
	p[at] ^= 1;
	otto_free((void *)p);
}

static void
t_shifted_overflow_realloc(void)
{
	volatile size_t at = scaled(3072) - 7;
	volatile char *p = otto_malloc(at + 500);

	CHECK(p != NULL);
	p = otto_realloc((void *)p, at);
	CHECK(p != NULL);
	p[at] ^= 1;
	otto_free((void *)p);
}

/* shifted by 0 bytes (OTTO FIX #50) */
static void
t_shifted_overflow_last(void)
{
	volatile size_t at = (size_t)sysconf(_SC_PAGESIZE) - 3;
	volatile char *p = otto_malloc(at);

	CHECK(p != NULL);
	p[at] ^= 1;
	otto_free((void *)p);
}

/* A thread sees the library's errors in its own errno (obsdmalloc's #48). */
static void *
errno_thread(void *arg)
{
	/* the library refuses the first by itself, the kernel the second */
	volatile size_t most = SIZE_MAX - 100, huge = SIZE_MAX / 2;
	void *p, *q = NULL;

	errno = 0;
	p = otto_malloc(most);
	CHECK(p == NULL && errno == ENOMEM);
	errno = 0;
	p = otto_calloc(most, 2);
	CHECK(p == NULL && errno == ENOMEM);
	errno = 0;
	p = otto_malloc(huge);
	CHECK(p == NULL && errno == ENOMEM);
	CHECK(otto_posix_memalign(&q, 4096, most) == ENOMEM && q == NULL);
	CHECK(otto_posix_memalign(&q, 4096, huge) == ENOMEM && q == NULL);
	return arg;
}

static void
t_errno_in_thread(void)
{
	pthread_t t;

	CHECK(pthread_create(&t, NULL, errno_thread, NULL) == 0);
	CHECK(pthread_join(t, NULL) == 0);
}

/* ------------------------- cases found by looking at what no test reached */

/*
 * What the tests below do had no test until 2027-01-02.  The library did all
 * of it right.  From obsdmalloc, which measured what its tests reach.
 */
static volatile size_t too_big = SIZE_MAX - 10;	/* rounded up, it is small */

/* Runs f in a child; what it wrote to stderr goes to out.  Its status. */
static int
in_child(void (*f)(void), char *out, size_t outsz)
{
	size_t len = 0;
	ssize_t n;
	int fds[2], status;
	pid_t pid;

	CHECK(pipe(fds) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(20);
		dup2(fds[1], STDERR_FILENO);
		close(fds[0]);
		close(fds[1]);
		f();
		_exit(0);
	}
	close(fds[1]);
	while (len < outsz - 1 &&
	    (n = read(fds[0], out + len, outsz - 1 - len)) != 0) {
		if (n < 0 && errno != EINTR)
			break;
		if (n > 0)
			len += (size_t)n;
	}
	out[len] = '\0';
	close(fds[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	return status;
}

/* Afterwards the pool must be usable: not locked, nor taken for in use. */
static void
t_calloc_conceal_overflow(void)
{
	unsigned char *p;

	errno = 0;
	CHECK(otto_calloc_conceal(times_16_is_96, 16) == NULL &&
	    errno == ENOMEM);
	errno = 0;
	CHECK(otto_calloc_conceal(16, times_16_is_96) == NULL &&
	    errno == ENOMEM);
	p = otto_calloc_conceal(10, 10);
	CHECK(p != NULL && p[0] == 0 && p[99] == 0);
	otto_free(p);
}

/* An old size that no block can have: EINVAL, as OpenBSD's man page says. */
static void
t_recallocarray_old_overflow(void)
{
	unsigned char *p = otto_malloc(100);

	CHECK(p != NULL);
	fill(p, 100, 4);
	errno = 0;
	CHECK(otto_recallocarray(p, times_16_is_96, 10, 16) == NULL &&
	    errno == EINVAL);
	CHECK(check_fill(p, 100, 4));
	p = otto_recallocarray(p, 100, 200, 1);
	CHECK(p != NULL && check_fill(p, 100, 4) && p[100] == 0);
	otto_free(p);
}

/* As recallocarray_too_big and _too_small, for a small block. */
static void
t_recallocarray_small_too_big(void)
{
	stale_sink = otto_recallocarray(otto_malloc(100), 1000, 10, 1);
}

static void
t_recallocarray_small_too_small(void)
{
	stale_sink = otto_recallocarray(otto_malloc(100), 50, 200, 1);
}

/*
 * free_large_interior is about another page than the block's first one, which
 * is no block's at all.  Here the block is found, and must not be freed.
 */
static void
t_free_large_first_page(void)
{
	char *p = otto_malloc(scaled(100000));

	otto_free(p + 16);
}

static void
t_usable_size_large_first_page(void)
{
	char *p = otto_malloc(scaled(100000));

	(void)otto_malloc_usable_size(p + 16);
}

/* ... and in a block that was moved towards the end of its page */
static void
t_usable_size_moved_interior(void)
{
	char *p = otto_malloc((size_t)sysconf(_SC_PAGESIZE) * 3 / 4);

	(void)otto_malloc_usable_size(p - 16);
}

/* realloc() to a size that cannot be had leaves the old block as it was. */
static void
t_realloc_huge(void)
{
	size_t sizes[] = { 100, scaled(3000), scaled(100000) };
	size_t huge[] = { SIZE_MAX, too_big,
	    SIZE_MAX - (size_t)sysconf(_SC_PAGESIZE), SIZE_MAX / 2 };
	size_t i, j;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
		for (j = 0; j < sizeof(huge) / sizeof(huge[0]); j++) {
			unsigned char *p = otto_malloc(sizes[i]);

			CHECK(p != NULL);
			fill(p, sizes[i], 3);
			errno = 0;
			CHECK(otto_realloc(p, huge[j]) == NULL &&
			    errno == ENOMEM);
			CHECK(check_fill(p, sizes[i], 3));
			otto_free(p);
		}
}

static void
t_aligned_huge(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), al;
	void *p = &p;

	for (al = 64; al <= 4 * pg; al *= 4) {
		errno = 0;
		CHECK(otto_aligned_alloc(al, too_big) == NULL &&
		    errno == ENOMEM);
		errno = 0;	/* which posix_memalign() does not set */
		CHECK(otto_posix_memalign(&p, al, too_big) == ENOMEM);
		CHECK(errno == 0 && p == &p);
	}
}

/* The option X, for every function that can run out of memory. */
static void x_malloc(void) { stale_sink = otto_malloc(too_big); }
static void x_conceal(void) { stale_sink = otto_malloc_conceal(too_big); }
static void x_calloc(void) { stale_sink = otto_calloc(too_big, 3); }
static void x_calloc_conceal(void)
{ stale_sink = otto_calloc_conceal(too_big, 3); }
static void x_realloc(void)
{ stale_sink = otto_realloc(otto_malloc(10), too_big); }
static void x_recallocarray(void)
{ stale_sink = otto_recallocarray(otto_malloc(10), 1, too_big, 10); }
static void x_aligned_alloc(void)
{ stale_sink = otto_aligned_alloc(64, too_big); }
static void x_posix_memalign(void)
{ void *p; (void)!otto_posix_memalign(&p, 64, too_big); }

/*
 * asks_first: Darwin's libmalloc, through which a program's calls come unless
 * the library is linked in, refuses a size within two pages of SIZE_MAX itself.
 * The library never hears of it, so these ask for a little less there.
 */
static void
t_xmalloc_every_way(void)
{
	static const struct {
		const char *name;
		void (*f)(void);
	} ways[] = {
		{ "malloc", x_malloc }, { "malloc_conceal", x_conceal },
		{ "calloc", x_calloc }, { "calloc_conceal", x_calloc_conceal },
		{ "realloc", x_realloc },
		{ "recallocarray", x_recallocarray },
		{ "aligned_alloc", x_aligned_alloc },
		{ "posix_memalign", x_posix_memalign },
	};
	char out[512];
	size_t i;
	int st, failures = 0;

	for (i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
		st = in_child(ways[i].f, out, sizeof(out));
		if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGABRT ||
		    strstr(out, "out of memory") == NULL) {
			fprintf(stderr, "%s: status %#x, \"%s\"\n",
			    ways[i].name, (unsigned)st, out);
			failures++;
		}
	}
	CHECK(failures == 0);
}

#define OPT(o)	"OTTO_MALLOC_OPTIONS=" o

static const struct test tests[] = {
	{ "small_sizes",	t_small_sizes,		NULL,	E_OK, NULL },
	/* about M: asked for, whatever the default (off on GNU/Hurd, NetBSD) */
	{ "mmap_scattered",	t_mmap_scattered,	OPT("M"), E_OK, NULL },
	{ "mmap_scattered_S",	t_mmap_scattered,	OPT("SM"), E_OK, NULL },
	{ "randmap_option",	t_randmap_option,	NULL,	E_OK, NULL },
	{ "randmap_option_M",	t_randmap_option,	OPT("M"), E_OK, NULL },
	{ "randmap_option_m",	t_randmap_option,	OPT("m"), E_OK, NULL },
	{ "randmap_option_mM",	t_randmap_option,	OPT("mM"), E_OK, NULL },
	/* m must undo M where M is off by default too (GNU/Hurd, NetBSD) */
	{ "randmap_option_Mm",	t_randmap_option,	OPT("Mm"), E_OK, NULL },
	{ "randmap_range",	t_randmap_range,	OPT("M"), E_OK, NULL },
	{ "randmap_fallback",	t_randmap_fallback,	OPT("M"), E_OK, NULL },
	{ "fork_new_window",	t_fork_new_window,	OPT("M"), E_OK, NULL },
	{ "sealed",		t_sealed,		NULL,	E_OK, NULL },
	{ "sealed_S",		t_sealed,		OPT("S"), E_OK, NULL },
	/* by name, never number: GNU/Hurd's EPERM is 0x40000001 */
	{ "seal_refused_eperm",	t_seal_refused,	"OTTO_TEST_SEAL_ERRNO=EPERM", E_OK,
	    NULL },
	{ "seal_refused_eacces", t_seal_refused, "OTTO_TEST_SEAL_ERRNO=EACCES",
	    E_OK, NULL },
	{ "seal_einval_aborts",	t_seal_refused,	"OTTO_TEST_SEAL_ERRNO=EINVAL",
	    E_ABORT, "mimmutable1 failed" },
	{ "fork_no_seal",	t_fork_no_seal,		NULL,	E_OK, NULL },
	{ "small_sizes_S",	t_small_sizes,		OPT("S"), E_OK, NULL },
	{ "errno_in_thread",	t_errno_in_thread,	NULL,	E_OK, NULL },
	{ "guard_fails",	t_guard_fails,		OPT("G"), E_OK, NULL },
	{ "close_fails_evicts",	t_close_fails_evicts,	OPT("jjU"), E_OK, NULL },
	{ "guard_fails_all",	t_guard_fails,		OPT("CFGJJU"), E_OK, NULL },
	{ "shrink_guard_fails",	t_shrink_guard_fails,	OPT("CG"), E_OK, NULL },
	{ "shrink_guard_fails_G", t_shrink_guard_fails,	OPT("G"), E_OK, NULL },
	{ "shrink_regrow_canary", t_shrink_regrow_canary, OPT("CG"), E_OK, NULL },
	{ "shrink_canary",	t_shrink_canary,	OPT("CG"), E_ABORT,
	    "canary corrupted" },
	{ "nomem_errno",	t_nomem_errno,		NULL,	E_OK, NULL },
	{ "munmap_fails",	t_munmap_fails,		NULL,	E_OK, NULL },
	{ "munmap_fails_CGU",	t_munmap_fails,		OPT("CGU"), E_OK, NULL },
	{ "munmap_fails_memory", t_munmap_fails_memory,	NULL,	E_OK, NULL },
	{ "free_hides_canary",	t_free_hides_canary,	OPT("C"), E_OK, NULL },
	{ "free_hides_canary_large", t_free_hides_canary_large, OPT("C"), E_OK,
	    NULL },
	{ "realloc_page_no_canary", t_realloc_page_no_canary, OPT("C"),
	    E_OK, NULL },
	/* no "0x": Solaris' %p prints none */
	{ "double_free_C",	t_double_free_canary,	OPT("C"), E_ABORT,
	    "in free(): double free " },
	{ "large_sizes",	t_large_sizes,		NULL,	E_OK, NULL },
	{ "bigcache_1_slot",	t_bigcache_tiny,	OPT("<<<<<<"), E_OK, NULL },
	{ "bigcache_2_slots",	t_bigcache_tiny,	OPT("<<<<<"), E_OK, NULL },
	{ "bigcache_4_slots",	t_bigcache_tiny,	OPT("<<<<"), E_OK, NULL },
	{ "bigcache_off",	t_bigcache_tiny,	OPT("<<<<<<<"), E_OK, NULL },
	{ "large_sizes_GJ",	t_large_sizes,		OPT("GJ"), E_OK, NULL },
	{ "many_live",		t_many_live,		NULL,	E_OK, NULL },
	{ "many_live_C",	t_many_live,		OPT("C"), E_OK, NULL },
	{ "malloc0_unique",	t_malloc0_unique,	NULL,	E_OK, NULL },
	{ "malloc0_faults",	t_malloc0_faults,	NULL,	E_SEGV, NULL },
	{ "malloc_huge_enomem",	t_malloc_huge_enomem,	NULL,	E_OK, NULL },
	{ "free_null",		t_free_null,		NULL,	E_OK, NULL },
	{ "errno_preserved",	t_errno_preserved,	NULL,	E_OK, NULL },
	{ "calloc_zeroed",	t_calloc_zeroed,	NULL,	E_OK, NULL },
	{ "calloc_zeroed_J",	t_calloc_zeroed,	OPT("JJ"), E_OK, NULL },
	{ "calloc_overflow",	t_calloc_overflow,	NULL,	E_OK, NULL },
	{ "calloc_conceal_overflow", t_calloc_conceal_overflow, NULL, E_OK,
	    NULL },
	{ "realloc_preserves",	t_realloc_preserves,	NULL,	E_OK, NULL },
	{ "realloc_preserves_C", t_realloc_preserves,	OPT("C"), E_OK, NULL },
	{ "realloc_preserves_G", t_realloc_preserves,	OPT("G"), E_OK, NULL },
	{ "realloc_preserves_R", t_realloc_preserves,	OPT("R"), E_OK, NULL },
	{ "realloc_null",	t_realloc_null,		NULL,	E_OK, NULL },
	{ "realloc_huge",	t_realloc_huge,		NULL,	E_OK, NULL },
	{ "realloc_huge_G",	t_realloc_huge,		OPT("G"), E_OK, NULL },
	{ "realloc_no_clobber",	t_realloc_no_clobber,	NULL,	E_OK, NULL },
	{ "realloc_in_place",	t_realloc_grows_in_place, NULL,	E_OK, NULL },
	{ "realloc_hint_no_leak", t_realloc_hint_no_leak, OPT("<<<<<<<"),
	    E_OK, NULL },
	{ "memalign",		t_memalign,		NULL,	E_OK, NULL },
	{ "memalign_invalid",	t_memalign_invalid,	NULL,	E_OK, NULL },
	{ "aligned_alloc",	t_aligned_alloc,	NULL,	E_OK, NULL },
	{ "aligned_alloc_C",	t_aligned_alloc,	OPT("C"), E_OK, NULL },
	{ "aligned_huge",	t_aligned_huge,		NULL,	E_OK, NULL },
	{ "aligned_huge_G",	t_aligned_huge,		OPT("G"), E_OK, NULL },
	{ "signal_reentry",	t_signal_reentry,	NULL,	E_ABORT,
	    "recursive call" },
	{ "signal_reentry_ticker", t_signal_reentry, "OTTO_TEST_REENTRY_TICKER=1",
	    E_ABORT, "recursive call" },
	{ "lock_reentry",	t_lock_reentry,		NULL,	E_ABORT,
	    "recursive call" },
	{ "recallocarray",	t_recallocarray,	NULL,	E_OK, NULL },
	{ "recallocarray_memalign", t_recallocarray_memalign, NULL, E_OK, NULL },
	{ "recallocarray_memalign_C", t_recallocarray_memalign, OPT("C"),
	    E_OK, NULL },
	{ "recallocarray_memalign_G", t_recallocarray_memalign, OPT("G"),
	    E_OK, NULL },
	{ "recallocarray_aligned_zero", t_recallocarray_aligned_zero, NULL,
	    E_OK, NULL },
	{ "recallocarray_aligned_zero_C", t_recallocarray_aligned_zero,
	    OPT("C"), E_OK, NULL },
	{ "recallocarray_after_shrink", t_recallocarray_after_shrink, NULL,
	    E_OK, NULL },
	{ "recallocarray_after_shrink_F", t_recallocarray_after_shrink,
	    OPT("F"), E_OK, NULL },
	{ "recallocarray_after_shrink_G", t_recallocarray_after_shrink,
	    OPT("G"), E_OK, NULL },
	{ "memalign_canary_exact", t_memalign_canary_exact, OPT("C"),
	    E_OK, NULL },
	{ "memalign_canary_overflow", t_memalign_canary_overflow, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_64_3000", t_aligned_canary_64_3000, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_4096_100", t_aligned_canary_4096_100, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_4096_2100", t_aligned_canary_4096_2100, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_8192_100", t_aligned_canary_8192_100, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_sizes", t_aligned_canary_sizes, OPT("C"), E_OK, NULL },
	{ "aligned_canary_sizes_G", t_aligned_canary_sizes, OPT("CG"), E_OK,
	    NULL },
	{ "aligned_sizes_nocanary", t_aligned_canary_sizes, NULL, E_OK, NULL },
	{ "aligned_canary_freezero_big", t_aligned_canary_freezero_big,
	    OPT("C"), E_ABORT, "recorded size" },
	{ "aligned_canary_recalloc_big", t_aligned_canary_recalloc_big,
	    OPT("C"), E_ABORT, "recorded size" },
	{ "aligned_canary_realloc_no_leak", t_aligned_canary_realloc_no_leak,
	    OPT("CJ"), E_OK, NULL },
	{ "recallocarray_too_big", t_recallocarray_oldsize_too_big, NULL,
	    E_ABORT, "recorded size" },
	{ "recallocarray_too_small", t_recallocarray_oldsize_too_small, NULL,
	    E_ABORT, "inconsistent" },
	{ "recallocarray_too_small_G", t_recallocarray_oldsize_too_small_guard,
	    OPT("G"), E_ABORT, "inconsistent" },
	{ "recallocarray_old_overflow", t_recallocarray_old_overflow, NULL,
	    E_OK, NULL },
	/* C: then the message is "recorded size", and too small is noticed */
	{ "recallocarray_small_too_big", t_recallocarray_small_too_big, NULL,
	    E_ABORT, "chunk size" },
	{ "recallocarray_small_too_big_C", t_recallocarray_small_too_big,
	    OPT("C"), E_ABORT, "recorded size 100 != 1000" },
	{ "recallocarray_small_too_small_C", t_recallocarray_small_too_small,
	    OPT("C"), E_ABORT, "recorded size 100 != 50" },
	{ "freezero",		t_freezero,		NULL,	E_OK, NULL },
	{ "freezero_C",		t_freezero,		OPT("C"), E_OK, NULL },
	{ "conceal",		t_conceal,		NULL,	E_OK, NULL },
	{ "usable_size",	t_usable_size,		NULL,	E_OK, NULL },
	{ "usable_size_G",	t_usable_size,		OPT("G"), E_OK, NULL },
	{ "usable_size_C",	t_usable_size_canaries,	OPT("C"), E_OK, NULL },
	{ "usable_realloc",	t_usable_survives_realloc, NULL, E_OK, NULL },
	{ "usable_realloc_R",	t_usable_survives_realloc, OPT("R"), E_OK, NULL },
	{ "usable_realloc_G",	t_usable_survives_realloc, OPT("G"), E_OK, NULL },
	{ "usable_realloc_C",	t_usable_survives_realloc, OPT("C"), E_OK, NULL },
	{ "usable_size_aligned", t_usable_size_aligned,	NULL,	E_OK, NULL },
	{ "getsize_alias",	t_getsize_alias,	NULL,	E_OK, NULL },
	{ "usable_size_bogus",	t_usable_size_bogus,	NULL,	E_ABORT,
	    "modified chunk-pointer" },
	{ "usable_size_large_first_page", t_usable_size_large_first_page, NULL,
	    E_ABORT, "malloc_usable_size(): bogus pointer" },
	{ "usable_size_moved_interior", t_usable_size_moved_interior, NULL,
	    E_ABORT, "malloc_usable_size(): bogus moved pointer" },
	{ "double_free_F",	t_double_free_F,	OPT("F"), E_ABORT,
	    "double free" },
	{ "double_free_default", t_double_free_default,	NULL,	E_ABORT,
	    "double free" },
	{ "double_free_immediate", t_double_free_immediate, NULL, E_OK, NULL },
	{ "realloc_after_free",	t_realloc_after_free,	NULL,	E_ABORT,
	    "realloc of freed pointer" },
	{ "realloc_after_free_F", t_realloc_after_free,	OPT("F"), E_ABORT,
	    "realloc of freed pointer" },
	{ "freezero_after_free", t_freezero_after_free,	NULL,	E_ABORT,
	    "double free" },
	{ "recallocarray_after_free", t_recallocarray_after_free, NULL,
	    E_ABORT, "double free" },
	{ "recallocarray_same_size", t_recallocarray_same_size, NULL, E_OK,
	    NULL },
	{ "recallocarray_same_size_C", t_recallocarray_same_size, OPT("C"),
	    E_OK, NULL },
	{ "recallocarray_same_freed_small", t_recallocarray_same_freed_small,
	    NULL, E_ABORT, "double free" },
	{ "recallocarray_same_freed_large", t_recallocarray_same_freed_large,
	    NULL, E_ABORT, "bogus pointer" },
	{ "recallocarray_same_stack", t_recallocarray_same_stack, NULL,
	    E_ABORT, "bogus pointer" },
	{ "recallocarray_same_page_start", t_recallocarray_same_page_start,
	    NULL, E_ABORT, "bogus pointer" },
	{ "realloc_large_interior_shrink", t_realloc_large_interior_shrink,
	    NULL, E_ABORT, "bogus" },
	{ "realloc_large_interior_moved", t_realloc_large_interior_moved, NULL,
	    E_ABORT, "bogus" },
	{ "pool_index_high",	t_pool_index_high,	NULL,	E_ABORT,
	    "bad pool index" },
	{ "pool_index_negative", t_pool_index_negative,	NULL,	E_ABORT,
	    "bad pool index" },
	{ "pool_index_huge",	t_pool_index_huge,	NULL,	E_ABORT,
	    "bad pool index" },
	{ "pool_index_swapped",	t_pool_index_swapped,	NULL,	E_ABORT,
	    "bad pool index" },
	{ "lock_index_range",	t_lock_index_range,	NULL,	E_ABORT,
	    "bad pool index" },
#if defined(__linux__)
	{ "conceal_nodump",	t_conceal_nodump,	NULL,	E_OK, NULL },
#endif
	{ "free_interior_chunk", t_free_interior_chunk,	NULL,	E_ABORT,
	    "modified chunk-pointer" },
	{ "free_misaligned_chunk", t_free_misaligned_chunk, NULL, E_ABORT,
	    "modified chunk-pointer" },
	{ "free_stack",		t_free_stack,		NULL,	E_ABORT,
	    "bogus pointer" },
	{ "free_page0",		t_free_page0,		NULL,	E_ABORT,
	    "bogus pointer" },
	{ "free_large_interior", t_free_large_interior,	NULL,	E_ABORT,
	    "bogus pointer" },
	{ "free_large_first_page", t_free_large_first_page, NULL, E_ABORT,
	    "bogus pointer" },
	{ "free_moved_interior", t_free_moved_interior,	NULL,	E_ABORT,
	    "bogus" },
	{ "free_libc_pointer",	t_free_libc_pointer,	NULL,	E_ABORT,
	    "bogus pointer" },
	{ "free_before_init",	t_free_before_init,	NULL,	E_ABORT,
	    "called before allocation" },
	{ "alloc_after_destructor", t_alloc_after_destructor, NULL, E_OK, NULL },
	{ "exit_while_busy",	t_exit_while_busy,	NULL,	E_OK, NULL },
	{ "usable_size_freed",	t_usable_size_freed,	NULL,	E_ABORT,
	    "already freed" },
	{ "overflow_canary",	t_overflow_canary,	OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "overflow_canary_large", t_overflow_canary_large, OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "canary_copy_small",	t_canary_copy_small,	OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "canary_copy_large",	t_canary_copy_large,	OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "canary_uniform_overwrite", t_canary_uniform_overwrite, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "realloc_no_canary_leak", t_realloc_no_canary_leak, OPT("C"), E_OK,
	    NULL },
	{ "realloc_no_canary_leak_large", t_realloc_no_canary_leak_large,
	    OPT("C"), E_OK, NULL },
	{ "realloc_no_canary_leak_grow", t_realloc_no_canary_leak_grow,
	    OPT("C"), E_OK, NULL },
	{ "freezero_short",	t_freezero_short,	OPT("C"), E_ABORT,
	    "recorded size" },
	{ "uaf_write",		t_uaf_write,		OPT("F"), E_ABORT,
	    "write to free mem" },
	{ "guard_page",		t_guard_page,		OPT("G"), E_SEGV, NULL },
	{ "chunk_choice_random", t_chunk_choice_random,	NULL,	E_OK, NULL },
	{ "guard_closed_in_cache", t_guard_closed_in_cache, OPT("G"), E_OK,
	    NULL },
	{ "guard_after_reuse",	t_guard_after_reuse,	OPT("G"), E_OK, NULL },
	{ "guard_after_reuse_GU", t_guard_after_reuse,	OPT("GU"), E_OK, NULL },
	{ "guard_after_reuse_GUJ", t_guard_after_reuse,	OPT("GUJ"), E_OK, NULL },
	{ "guard_shrink_cleared", t_guard_shrink_cleared, OPT("G"), E_OK, NULL },
	{ "reuse_all_junk_UJ",	t_reuse_all_junk,	OPT("UJ"), E_OK, NULL },
	{ "reuse_all_junk_GUJ",	t_reuse_all_junk,	OPT("GUJ"), E_OK, NULL },
	{ "uaf_write_JJ",	t_uaf_write_JJ,		OPT("JJ"), E_ABORT,
	    "write to free mem" },
	{ "findpool_last",	t_findpool_last,	NULL,	E_OK, NULL },
	{ "thread_pool_range",	t_thread_pool_range,	NULL,	E_ABORT,
	    "bad pool index" },
	{ "table_half_full",	t_table_half_full,	NULL,	E_OK, NULL },
	{ "release_ways",	t_release_ways,		OPT("jj"), E_OK, NULL },
	{ "release_ways_C",	t_release_ways,		OPT("jjC"), E_OK, NULL },
	{ "release_ways_CU",	t_release_ways,		OPT("jjCU"), E_OK, NULL },
	{ "release_ways_CG",	t_release_ways,		OPT("jjCG"), E_OK, NULL },
	{ "release_ways_CS",	t_release_ways,		OPT("CS"), E_OK, NULL },
	{ "setid_env",		t_setid_env,		NULL,	E_OK, NULL },
	{ "setid_env_empty",	t_setid_env_empty,	NULL,	E_OK, NULL },
	{ "setid_ignores_env",	t_setid_ignores_env,	NULL,	E_OK, NULL },
	{ "no_at_secure",	t_no_at_secure,		NULL,	E_OK, NULL },
	{ "setid_errno",	t_setid_errno,		NULL,	E_OK, NULL },
	{ "data_limit",		t_data_limit,		NULL,	E_OK, NULL },
	{ "stack_cut",		t_stack_cut,		NULL,	E_OK, NULL },
#if defined(__linux__)
	{ "secrets_nodump",	t_secrets_nodump,	NULL,	E_OK, NULL },
	{ "fork_nodump",	t_fork_nodump,	NULL,	E_OK, NULL },
#endif
	{ "table_nomem",	t_table_nomem,		NULL,	E_OK, NULL },
	{ "chunk_info_nomem",	t_chunk_info_nomem,	NULL,	E_OK, NULL },
	{ "malloc0_lost_memory", t_malloc0_lost_memory,	NULL,	E_OK, NULL },
	{ "realloc_freed_long_ago", t_realloc_freed_long_ago, NULL, E_ABORT,
	    "double free" },
	{ "realloc_chunk_interior", t_realloc_chunk_interior, NULL, E_ABORT,
	    "modified chunk-pointer" },
	{ "realloc_zero_interior", t_realloc_zero_interior, NULL, E_ABORT,
	    "modified chunk-pointer" },
	{ "realloc_canary_chunk", t_realloc_canary_chunk, OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "realloc_canary_same_pages", t_realloc_canary_same_pages, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "realloc_canary_shrink", t_realloc_canary_shrink, OPT("CG"), E_ABORT,
	    "canary corrupted" },
	{ "recallocarray_same_canary", t_recalloc_same_canary, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "recallocarray_same_canary_large", t_recalloc_same_canary_large,
	    OPT("C"), E_ABORT, "canary corrupted" },
	{ "calloc_usable_zero",	t_calloc_usable_zero,	NULL,	E_OK, NULL },
	{ "realloc_shrink_recorded", t_realloc_shrink_recorded, NULL, E_OK,
	    NULL },
	{ "realloc_shrink_recorded_C", t_realloc_shrink_recorded_C, OPT("C"),
	    E_OK, NULL },
	{ "realloc_shrink_overflow", t_realloc_shrink_overflow, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "recallocarray_interior_copy", t_recallocarray_interior_copy,
	    OPT("G"), E_ABORT, "bogus pointer" },
	{ "shifted_C",		t_shifted_C,		OPT("C"), E_OK, NULL },
	{ "shifted_CGJ",	t_shifted_C,		OPT("CGJ"), E_OK, NULL },
	{ "shifted_overflow",	t_shifted_overflow,	OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "shifted_overflow_realloc", t_shifted_overflow_realloc, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "shifted_overflow_last", t_shifted_overflow_last, OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "malloc0_nomem",	t_malloc0_nomem,	NULL,	E_OK, NULL },
	{ "malloc0_reopen_fails", t_malloc0_reopen_fails, NULL,	E_OK, NULL },
	{ "close_fails",	t_close_fails,		OPT("U"), E_SEGV, NULL },
	{ "close_fails_fresh",	t_close_fails_fresh,	OPT("U"), E_OK, NULL },
	{ "open_fails",		t_open_fails,		OPT("U"), E_OK, NULL },
	{ "xmalloc_env",	t_xmalloc,		OPT("X"), E_ABORT,
	    "out of memory" },
	{ "xmalloc_every_way",	t_xmalloc_every_way,	OPT("X"), E_OK, NULL },
	{ "legacy_env_ignored",	t_legacy_env_ignored,	"MALLOC_OPTIONS=X",
	    E_OK, NULL },
	{ "threads_stress",	t_threads_stress,	NULL,	E_OK, NULL },
	{ "threads_stress_CJG",	t_threads_stress,	OPT("CJG"), E_OK, NULL },
	{ "threads_stress_F",	t_threads_stress,	OPT("F"), E_OK, NULL },
	{ "threads_cross_free",	t_threads_cross_free,	NULL,	E_OK, NULL },
	{ "fork_threads",	t_fork_threads,		NULL,	E_OK, NULL },
	{ "fork_libc_random",	t_fork_libc_random,	NULL,	E_OK, NULL },
	{ "fork_libc_random_nofile", t_fork_libc_random_nofile, NULL, E_OK,
	    NULL },
	{ "fork_child_random",	t_fork_child_random,	NULL,	E_OK, NULL },
	{ "fork_during_setup",	t_fork_during_setup,	NULL,	E_OK, NULL },
	{ "fork_during_setup_libc", t_fork_during_setup_libc, NULL, E_OK, NULL },
	{ "fork_first_choices",	t_fork_first_choices,	NULL,	E_OK, NULL },
	{ "fork_handler_forks",	t_fork_handler_forks,	NULL,	E_OK, NULL },
	{ "fork_in_fork_handler", t_fork_in_fork_handler, NULL,	E_OK, NULL },
	{ "fork_signal_anywhere", t_fork_signal_anywhere, NULL,	E_OK, NULL },
	{ "fork_signal_threads", t_fork_signal_threads, NULL,	E_OK, NULL },
	{ "fork_signal_returns", t_fork_signal_returns, NULL,	E_OK, NULL },
	{ "fork_handlers_signals", t_fork_handlers_signals, NULL, E_OK, NULL },
	{ "fork_waits_for_pool", t_fork_waits_for_pool, NULL,	E_OK, NULL },
	{ "fork_while_waiting",	t_fork_while_waiting,	NULL,	E_OK, NULL },
	{ "fork_wait_cancelled", t_fork_wait_cancelled, NULL,	E_OK, NULL },
	{ "fork_in_own_setup",	t_fork_in_own_setup,	NULL,	E_ABORT,
	    "recursive call" },
	{ "fork_as_setup_begins", t_fork_as_setup_begins, NULL,	E_ABORT,
	    "recursive call" },
	{ "setup_reentry",	t_setup_reentry,	NULL,	E_ABORT,
	    "recursive call" },
	{ "fork_in_malloc",	t_fork_in_malloc,	NULL,	E_ABORT,
	    "recursive call" },
	{ "fork_handler_allocates", t_fork_handler_allocates, NULL, E_ABORT,
	    "recursive call" },
	{ "fork_handler_first",	t_fork_handler_first,	NULL,	E_ABORT,
	    "recursive call" },
	{ "lock_fails",		t_lock_fails,		NULL,	E_ABORT,
	    "cannot take a lock" },
	{ "setup_lock_fails",	t_setup_lock_fails,	NULL,	E_ABORT,
	    "cannot take a lock" },
	{ "fork_lock_fails",	t_fork_lock_fails,	NULL,	E_ABORT,
	    "cannot take a lock" },
	{ "fork_setup_lock_fails", t_fork_setup_lock_fails, NULL, E_ABORT,
	    "cannot take a lock" },
	{ "fork_random_spoiled", t_fork_random_spoiled, NULL,	E_OK, NULL },
	{ "fork_signal_late",	t_fork_signal_late,	LATE,	E_OK, NULL },
	{ "fork_random_dropped", t_fork_random_dropped, NULL,	E_OK, NULL },
	{ "fork_random_dropped_child", t_fork_random_dropped_child, NULL,
	    E_OK, NULL },
	{ "fork_faults_open",	t_fork_faults_open,	NULL,	E_OK, NULL },
	{ "fork_in_waits_malloc", t_fork_in_waits_malloc, NULL,	E_OK, NULL },
	{ "fork_takes_free_pools", t_fork_takes_free_pools, NULL, E_ABORT,
	    "recursive call" },
	{ "fork_waits_confined", t_fork_waits_confined,	NULL,	E_OK, NULL },
	{ "fork_ctor_order",	t_fork_ctor_order,	NULL,	E_OK, NULL },
	{ "fork_cancel_between", t_fork_cancel_between, NULL,	E_OK, NULL },
	{ "fork_cancel_state",	t_fork_cancel_state,	NULL,	E_OK, NULL },
	{ "fork_cancel_inner",	t_fork_cancel_inner,	NULL,	E_OK, NULL },
	{ "fork_in_setup_wait",	t_fork_in_setup_wait,	NULL,	E_OK, NULL },
	{ "fork_cancel_signals", t_fork_cancel_signals, NULL,	E_OK, NULL },
	{ "fork_cancel_waiting", t_fork_cancel_waiting, NULL,	E_OK, NULL },
	{ "fork_cancel_waiting_returns", t_fork_cancel_waiting_returns, NULL,
	    E_OK, NULL },
	{ "fork_cancel_waiting_restored", t_fork_cancel_waiting_restored, NULL,
	    E_OK, NULL },
	{ "messages",		t_messages,		NULL,	E_OK, NULL },
	{ "exit_in_malloc",	t_exit_in_malloc,	NULL,	E_OK, NULL },
	{ "exit_in_fork_handler", t_exit_in_fork_handler, NULL,	E_OK, NULL },
	{ "exit_pool_held",	t_exit_pool_held,	NULL,	E_OK, NULL },
	{ "exit_beside_fork",	t_exit_beside_fork,	NULL,	E_OK, NULL },
	{ "exit_ends_beside_fork", t_exit_ends_beside_fork, NULL, E_OK, NULL },
	{ "fork_in_exit",	t_fork_in_exit,		NULL,	E_OK, NULL },
#if defined(__linux__)
	{ "exit_confined",	t_exit_confined,	NULL,	E_OK, NULL },
#endif
	{ "abort_no_signals",	t_abort_no_signals,	NULL,	E_OK, NULL },
	{ "abort_refused_thread", t_abort_refused_thread, NULL,	E_OK, NULL },
	{ "error_ends_program",	t_error_ends_program,	NULL,	E_OK, NULL },
	{ "error_long_name",	t_error_long_name,	NULL,	E_OK, NULL },
	{ "error_message_arrives", t_error_message_arrives, NULL, E_OK, NULL },
	{ "error_without_abort", t_error_without_abort,	NULL,	E_OK, NULL },
	{ "error_no_sigtimedwait", t_error_no_sigtimedwait, NULL, E_OK, NULL },
	{ "error_asks_little",	t_error_asks_little,	NULL,	E_OK, NULL },
	{ "error_waited_asks",	t_error_waited_asks,	NULL,	E_OK, NULL },
	{ "error_slow_write",	t_error_slow_write,	NULL,	E_OK, NULL },
	{ "error_coarse_clock",	t_error_coarse_clock,	NULL,	E_OK, NULL },
	{ "random_error_ends",	t_random_error_ends,	NULL,	E_OK, NULL },
#ifdef HAVE_RAW_FORK
	{ "raw_fork_error_spares_parent", t_raw_fork_error_spares_parent, NULL,
	    E_OK, NULL },
#endif
#ifdef CLONE_NEWPID
	{ "error_ends_pid1",	t_error_ends_pid1,	NULL,	E_OK, NULL },
	{ "old_abort_ends_pid1", t_old_abort_ends_pid1, NULL, E_OK, NULL },
	{ "abort_refused_pid1", t_abort_refused_pid1,	NULL,	E_OK, NULL },
#endif
	{ "fork_random_reentry", t_fork_random_reentry, NULL,	E_OK, NULL },
	{ "fork_random_inside",	t_fork_random_inside,	NULL,	E_OK, NULL },
	{ "late_handlers_random", t_late_handlers_random, NULL,	E_OK, NULL },
	{ "ctor_draws",		t_ctor_draws,	COUNT_DRAWS,	E_OK, NULL },
	{ "ctor_draws_not_ready", t_ctor_draws_not_ready, NOT_READY, E_OK, NULL },
	{ "thread_pools",	t_thread_pools,		NULL,	E_OK, NULL },
	{ "thread_pools_differ", t_thread_pools_differ, NULL,	E_OK, NULL },
	{ "fork_thread_pools",	t_fork_thread_pools,	NULL,	E_OK, NULL },
	{ "uniform_small_bounds", t_uniform_small_bounds, NULL,	E_OK, NULL },
	{ "cancel_during_error", t_cancel_during_error, NULL,	E_ABORT,
	    "double free" },
	{ "cancel_during_setup", t_cancel_during_setup, NULL,	E_OK, NULL },
	{ "conf_notdir_silent",	t_conf_notdir_silent,	NULL,	E_OK, NULL },
};
#define NTESTS	(sizeof(tests) / sizeof(tests[0]))

/* ------------------------------------------------------------- runner */

static int
run_one(const char *self, const struct test *t)
{
	int pfd[2], status, ok;
	char out[8192];
	size_t len = 0;
	ssize_t n;
	pid_t pid;

	if (pipe(pfd) != 0)
		return 0;
	pid = fork();
	if (pid < 0)
		return 0;
	if (pid == 0) {
		(void)setpgid(0, 0);	/* its own group: see below */
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		if (t->env != NULL)
			putenv((char *)t->env);
		execl(self, self, t->name, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	(void)setpgid(pid, pid);
	/*
	 * Read until EOF, reaping the test as it goes.  A process the test
	 * left behind keeps the pipe open (obsdmalloc on NetBSD: a fork child
	 * stuck on the dynamic linker's lock with every signal blocked, so
	 * its alarm() never fired, hung make test for 71 minutes).  So once
	 * the test has ended, or the deadline has passed (its own alarm() did
	 * not end it), the whole group is killed.  Not even that ends a process whose
	 * system call crashed in the kernel: half a minute later the next test
	 * goes on without it.
	 */
	{
		struct pollfd pf;
		time_t start = time(NULL), killed_at = 0;
		long limit = 30 + TIMEOUT_SECS;
		int reaped = 0, killed = 0, eof = 0;
		char junk[512];

		pf.fd = pfd[0];
		pf.events = POLLIN;
		while (!eof || !reaped) {
			if (eof)
				usleep(10000);
			else if (poll(&pf, 1, 1000) > 0) {
				if (len < sizeof(out) - 1)
					n = read(pfd[0], out + len,
					    sizeof(out) - 1 - len);
				else
					n = read(pfd[0], junk, sizeof(junk));
				if (n <= 0)
					eof = 1;
				else if (len < sizeof(out) - 1)
					len += (size_t)n;
			}
			if (!reaped && waitpid(pid, &status, WNOHANG) == pid)
				reaped = 1;
			if (!killed && (reaped || time(NULL) - start > limit)) {
				killed = 1;
				killed_at = time(NULL);
				if (kill(-pid, SIGKILL) == 0 && reaped)
					printf("%-24s note: killed processes "
					    "it left behind\n", t->name);
			}
			if (killed && time(NULL) - killed_at > 30) {
				printf("%-24s note: SIGKILL did not end all of it: "
				    "see the kernel's messages\n", t->name);
				if (!reaped)
					status = SIGKILL;
				break;
			}
		}
	}
	out[len] = '\0';
	close(pfd[0]);

	if (WIFEXITED(status) && WEXITSTATUS(status) == SKIP_STATUS) {
		char *why = strrchr(out, '\n');	/* skip()'s line */

		printf("%-24s skipped (%s)\n", t->name,
		    why != NULL ? why + 1 : out);
		return 1;
	}
	switch (t->expect) {
	case E_OK:
		ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
		break;
	case E_ABORT:
		ok = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT &&
		    strstr(out, t->msg) != NULL;
		break;
	default:
		ok = WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV ||
		    WTERMSIG(status) == SIGBUS);
	}
	printf("%-24s %s\n", t->name, ok ? "ok" : "FAIL");
	if (!ok) {
		if (WIFSIGNALED(status))
			printf("    killed by signal %d\n", WTERMSIG(status));
		else
			printf("    exit status %d\n", WEXITSTATUS(status));
		if (len > 0)
			printf("    stderr: %.*s\n", (int)(len > 600 ? 600 : len),
			    out);
	}
	return ok;
}

/*
 * For setid_env: start this program again with OTTO_MALLOC_OPTIONS in its
 * environment twice, which then prints them.
 */
static int
print_env_twice(char *argv[])
{
	extern char **environ;
	static const char name[] = "OTTO_MALLOC_OPTIONS=";
	static char *env[4096];
	int i, n = 0, twice = 0;

	for (i = 0; environ[i] != NULL; i++) {
		if (n == sizeof(env) / sizeof(env[0]) - 2)
			return 3;	/* no room: never start this for ever */
		env[n] = environ[i];
		if (strncmp(environ[i], name, sizeof(name) - 1) == 0 &&
		    twice++ == 0)	/* it may be empty by now */
			env[n] = (char *)"OTTO_MALLOC_OPTIONS=cfgujm";
		n++;
	}
	if (twice == 1) {
		env[n++] = (char *)"OTTO_MALLOC_OPTIONS=second";
		env[n] = NULL;
		execve(argv[0], argv, env);
		return 3;
	}
	for (i = 0; environ[i] != NULL; i++)
		if (strncmp(environ[i], name, sizeof(name) - 1) == 0)
			puts(environ[i]);
	return 0;
}

int
main(int argc, char *argv[])
{
	size_t i, ran = 0;
	int j, only;

	self_path = argv[0];
	if (argc == 2 && strcmp(argv[1], PRINT_POOL) == 0) {
		note_pool(&j);
		return write(STDOUT_FILENO, &j, sizeof(j)) != sizeof(j);
	}
	if (argc == 2 && strcmp(argv[1], PRINT_ENV) == 0)
		return print_env_twice(argv);
	if (argc == 2 && strcmp(argv[1], TRY_X) == 0) {
		volatile size_t most = SIZE_MAX / 2;

		no_core();
		return otto_malloc(most) != NULL;
	}
	if (argc == 2 && strcmp(argv[1], "-l") == 0) {
		for (i = 0; i < NTESTS; i++)
			printf("%s\n", tests[i].name);
		return 0;
	}
	if (argc == 2) {
		for (i = 0; i < NTESTS; i++)
			if (strcmp(argv[1], tests[i].name) == 0) {
				/* core dumps from expected aborts are noise */
				if (strstr(argv[1], "_nodump") == NULL)
					no_core();	/* these read /proc/self */
				alarm(TIMEOUT_SECS);
				tests[i].fn();
				return 0;
			}
		fprintf(stderr, "unknown test %s\n", argv[1]);
		return 2;
	}

	/* each result at once, in a log too: a hang shows its test */
	(void)setvbuf(stdout, NULL, _IOLBF, 0);
	unsetenv("OTTO_MALLOC_OPTIONS");
	unsetenv("MALLOC_OPTIONS");
	/* -t name ...: only these, still checked against the table */
	only = argc > 2 && strcmp(argv[1], "-t") == 0;
	for (j = 2; only && j < argc; j++) {
		for (i = 0; i < NTESTS && strcmp(argv[j], tests[i].name) != 0; )
			i++;
		if (i == NTESTS) {	/* or a typo would pass */
			fprintf(stderr, "unknown test: %s\n", argv[j]);
			return 2;
		}
	}
	for (i = 0; i < NTESTS; i++) {
		for (j = 2; only && j < argc; j++)
			if (strcmp(argv[j], tests[i].name) == 0)
				break;
		if (only && j == argc)
			continue;
		ran++;
		if (!run_one(argv[0], &tests[i]))
			failures++;
	}
	printf("\n%zu tests, %d failed\n", ran, failures);
	return failures != 0;
}
