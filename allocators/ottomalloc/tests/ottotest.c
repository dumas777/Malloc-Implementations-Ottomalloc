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
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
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
int	otto_test_randmap_on(void);
void	otto_test_randmap_range(uintptr_t *);
uintptr_t otto_test_randmap_window(void);
void	otto_test_randmap_fail(int);
void	otto_test_sealed_areas(uintptr_t *);
/* overwrite this thread's pool number, as corruption might */
void	otto_test_set_thread_pool(unsigned);
/* how many pool locks have been taken so far */
long	otto_test_locks(void);
/*
 * The library's next n mappings succeed and the ones after them fail (n < 0:
 * none does), and its every mprotect() (1), munmap() (2) or both (3) fail or
 * not (0), as when memory or the number of mappings runs out.  With 4 the
 * mappings fail with EAGAIN, as Linux says when no more may be locked.
 */
void	otto_test_nomem(long, int);
/*
 * The slots in this thread's table of pages and large blocks, out[0], and
 * how many of them are free, out[1].
 */
void	otto_test_table(size_t *);
/* page i of this thread's cache of single pages, NULL past the last one */
void	*otto_test_cached_page(int);

#define TIMEOUT_SECS	60

static int failures;
static const char *self_path;	/* argv[0] */
#define PRINT_POOL	"--pool"	/* argv[1]: write this thread's pool */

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

static volatile int busy_stop;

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

static void
t_calloc_overflow(void)
{
	errno = 0;
	CHECK(otto_calloc(SIZE_MAX / 2, 3) == NULL);
	CHECK(errno == ENOMEM);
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
 * options page is in the library's data, which dlclose() unmaps).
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
 */
static void
t_malloc0_nomem(void)
{
	int bad = 0, status;
	long n, i;
	pid_t pid;

	otto_free(otto_malloc(1));	/* set up first */
	for (n = 0; n < 24; n++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			otto_test_nomem(n, 0);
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
			fprintf(stderr, "%ld mappings, then none: malloc(0) "
			    "died of signal %d\n", n, WTERMSIG(status));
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
 * OTTO FIX (#50): a block resized to just under a page starts where its page does, but
 * free() takes it for one that is shifted to the page's end, which has no
 * canary.  realloc() wrote one all the same: free() neither checked it nor
 * removed it, and the next owner could read it.  What lies behind such a
 * block must be all the same: junk, or the program's own old bytes.
 */
static void
t_realloc_page_no_canary(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz = pg - 15, i, j, other;
	size_t from[3] = { pg, pg / 4 * 3, pg - 1 };
	unsigned char *p;

	for (i = 0; i < 3; i++) {
		p = otto_malloc(from[i]);
		CHECK(p != NULL);
		memset(p, 0x11, from[i]);
		p = otto_realloc(p, sz);
		CHECK(p != NULL && p[0] == 0x11 && p[pg / 4 * 3 - 1] == 0x11);
		for (other = 0, j = sz + 1; j < pg; j++)
			other += p[j] != p[sz];
		if (other > 1)
			fprintf(stderr, "a canary behind a block of %zu bytes "
			    "that had %zu\n", sz, from[i]);
		CHECK(other <= 1);
		otto_free(p);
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
	{ "double_free_C",	t_double_free_canary,	OPT("C"), E_ABORT,
	    "double free 0x" },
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
	{ "realloc_preserves",	t_realloc_preserves,	NULL,	E_OK, NULL },
	{ "realloc_preserves_C", t_realloc_preserves,	OPT("C"), E_OK, NULL },
	{ "realloc_preserves_G", t_realloc_preserves,	OPT("G"), E_OK, NULL },
	{ "realloc_preserves_R", t_realloc_preserves,	OPT("R"), E_OK, NULL },
	{ "realloc_null",	t_realloc_null,		NULL,	E_OK, NULL },
	{ "realloc_no_clobber",	t_realloc_no_clobber,	NULL,	E_OK, NULL },
	{ "realloc_in_place",	t_realloc_grows_in_place, NULL,	E_OK, NULL },
	{ "realloc_hint_no_leak", t_realloc_hint_no_leak, OPT("<<<<<<<"),
	    E_OK, NULL },
	{ "memalign",		t_memalign,		NULL,	E_OK, NULL },
	{ "memalign_invalid",	t_memalign_invalid,	NULL,	E_OK, NULL },
	{ "aligned_alloc",	t_aligned_alloc,	NULL,	E_OK, NULL },
	{ "aligned_alloc_C",	t_aligned_alloc,	OPT("C"), E_OK, NULL },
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
	{ "malloc0_nomem",	t_malloc0_nomem,	NULL,	E_OK, NULL },
	{ "malloc0_reopen_fails", t_malloc0_reopen_fails, NULL,	E_OK, NULL },
	{ "close_fails",	t_close_fails,		OPT("U"), E_SEGV, NULL },
	{ "close_fails_fresh",	t_close_fails_fresh,	OPT("U"), E_OK, NULL },
	{ "open_fails",		t_open_fails,		OPT("U"), E_OK, NULL },
	{ "xmalloc_env",	t_xmalloc,		OPT("X"), E_ABORT,
	    "out of memory" },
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
	 * not end it), the whole group is killed.
	 */
	{
		struct pollfd pf;
		time_t start = time(NULL);
		int reaped = 0, killed = 0;
		char junk[512];

		pf.fd = pfd[0];
		pf.events = POLLIN;
		for (;;) {
			if (poll(&pf, 1, 1000) > 0) {
				if (len < sizeof(out) - 1)
					n = read(pfd[0], out + len,
					    sizeof(out) - 1 - len);
				else
					n = read(pfd[0], junk, sizeof(junk));
				if (n <= 0)
					break;		/* EOF */
				if (len < sizeof(out) - 1)
					len += (size_t)n;
			}
			if (!reaped && waitpid(pid, &status, WNOHANG) == pid)
				reaped = 1;
			if (!killed && (reaped ||
			    time(NULL) - start > 30 + TIMEOUT_SECS)) {
				killed = 1;
				if (kill(-pid, SIGKILL) == 0 && reaped)
					printf("%-24s note: killed processes "
					    "it left behind\n", t->name);
			}
		}
		if (!reaped)
			waitpid(pid, &status, 0);
	}
	out[len] = '\0';
	close(pfd[0]);

	if (t->expect == E_OK && WIFEXITED(status) &&
	    WEXITSTATUS(status) == SKIP_STATUS) {
		printf("%-24s skipped (%s)\n", t->name, out);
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
	if (argc == 2 && strcmp(argv[1], "-l") == 0) {
		for (i = 0; i < NTESTS; i++)
			printf("%s\n", tests[i].name);
		return 0;
	}
	if (argc == 2) {
		for (i = 0; i < NTESTS; i++)
			if (strcmp(argv[1], tests[i].name) == 0) {
				/* core dumps from expected aborts are noise */
				if (strcmp(argv[1], "conceal_nodump") != 0)
					no_core();	/* it reads /proc/self */
				alarm(TIMEOUT_SECS);
				tests[i].fn();
				return 0;
			}
		fprintf(stderr, "unknown test %s\n", argv[1]);
		return 2;
	}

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
