/*
 * Copyright (c) 2026 The ottomalloc authors
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * ottomalloc: OpenBSD's malloc.c, unmodified, built as a library that
 * exports otto_malloc() and friends next to the system allocator.
 *
 * This file is the whole translation unit:
 *   1. include every system header malloc.c needs, then
 *   2. supply the OpenBSD-only pieces it expects (shims below), then
 *   3. rename its public functions to otto_*, then
 *   4. #include "openbsd/malloc.c" as is, then
 *   5. add the glue: locks, fork handling, options file, usable_size.
 * To update, replace openbsd/malloc.c with a newer upstream copy and run
 * "make test".
 */

#if defined(__linux__) || defined(__gnu_hurd__)
#define _GNU_SOURCE		/* MAP_FIXED_NOREPLACE, explicit_bzero ... */
#endif

#define MALLOC_SMALL		/* no MALLOC_STATS: needs OpenBSD's RBT_*, utrace */

#include <sys/types.h>
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <errno.h>
#if defined(__linux__)
#include <sys/syscall.h>	/* SYS_mseal */
#endif
#ifdef OTTO_TEST_OLD_HEADERS	/* a test build: as with older ones */
#undef SYS_mseal
#undef __NR_mseal
#endif
/*
 * OTTO FIX (#48): the headers' age decided whether a build could seal, not
 * the kernel it runs on.  A kernel without the call answers ENOSYS, which
 * otto_mimmutable() accepts.  The number is the same on every architecture
 * but Alpha, MIPS and x32: there sealing still needs headers that have it.
 * From obsdmalloc (OBM FIX #37).
 */
#if defined(__linux__) && !defined(SYS_mseal)
#if defined(__NR_mseal)
#define SYS_mseal	__NR_mseal
#elif !defined(__alpha__) && !defined(__mips__) && \
    !(defined(__x86_64__) && defined(__ILP32__))
#define SYS_mseal	462
#else
#pragma message("ottomalloc: no SYS_mseal in the kernel headers: this build cannot seal its memory")
#endif
#endif
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#if defined(OTTO_HAVE_GETENTROPY) && __has_include(<sys/random.h>)
#include <sys/random.h>		/* getentropy(), where not in unistd.h */
#endif
#if defined(OTTO_HAVE_HURD_IO)
#include <hurd.h>		/* file_name_lookup(), io_read() (#39) */
#include <hurd/io.h>
#endif
#if defined(__linux__) || defined(__GLIBC__)
#include <sys/auxv.h>
#endif

/* ------------------------------------------------------------------ */
/* Shims for what OpenBSD's libc provides                             */
/* ------------------------------------------------------------------ */

/* musl, old glibc: arc4random-musl's (make ARC4RANDOM=dir) */
#if defined(OTTO_EXTERNAL_ARC4RANDOM)
#include <arc4random.h>
#elif defined(__GLIBC__) && \
    (__GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 36))
#error "ottomalloc needs arc4random(3): glibc 2.36 or later, or make ARC4RANDOM=<arc4random-musl directory>"
#endif

/*
 * The page size malloc.c is compiled for.  It must EQUAL the running
 * kernel's: malloc.c finds a chunk's page by masking the pointer, and mmap
 * only aligns to the real page size.  The Makefile passes the build
 * machine's value; these defaults are the common case per architecture
 * for builds that don't.  otto_init() refuses to run on a mismatch.
 */
#ifndef OTTO_PAGE_SHIFT
#if defined(__APPLE__) && defined(__aarch64__)
#define OTTO_PAGE_SHIFT		14
#elif defined(__sparc64__) || defined(__sparc__) || defined(__alpha__)
#define OTTO_PAGE_SHIFT		13
#elif defined(__powerpc64__) && defined(__linux__)
#define OTTO_PAGE_SHIFT		16
#elif defined(__loongarch__)
#define OTTO_PAGE_SHIFT		14
#else	/* x86, aarch64 (4K kernels), arm, riscv, mips, powerpc */
#define OTTO_PAGE_SHIFT		12
#endif
#endif
/* chunk sizes are kept in u_short, so chunks (half a page) must fit */
#if OTTO_PAGE_SHIFT < 12 || OTTO_PAGE_SHIFT > 16
#error "OTTO_PAGE_SHIFT must be between 12 and 16"
#endif
#define _MAX_PAGE_SHIFT		OTTO_PAGE_SHIFT

/* <machine/param.h> on OpenBSD: round up to the ABI's basic alignment. */
#ifndef _ALIGN
#define _ALIGNBYTES		(sizeof(long) - 1)
#define _ALIGN(p)		(((unsigned long)(p) + _ALIGNBYTES) & \
				    ~_ALIGNBYTES)
#endif

#ifndef __dead
#define __dead			__attribute__((__noreturn__))
#endif

/*
 * <sys/types.h> on OpenBSD, the other BSDs and Linux; Solaris has no
 * u_int32_t (it has u_char, u_short and u_int, which malloc.c also uses).
 * A macro, not a typedef: no header can tell whether the type exists, and
 * all system headers are included above, so it renames nothing of theirs.
 * (OTTO FIX #30)
 */
#define u_int32_t		uint32_t

/* Symbol-binding macros of OpenBSD's libc; meaningless here. */
#define DEF_STRONG(x)
#define DEF_WEAK(x)
#define PROTO_NORMAL(x)

/* mimmutable(2): otto_mimmutable(), below malloc.c (OTTO FIX #24) */
static int	otto_mimmutable(void *, size_t);
static int	otto_seal_off;		/* OTTO FIX (#24) */
#define mimmutable(addr, len)	otto_mimmutable((addr), (len))

/*
 * Program name for diagnostics.  OTTO FIX (#40): this and issetugid()
 * below were chosen for Linux only, so GNU/Hurd, whose glibc has the same
 * two calls, did not build.
 */
static const char *
otto_progname(void)
{
#if defined(__linux__) || defined(__GLIBC__)
	return program_invocation_short_name;
#else
	return getprogname();
#endif
}
#define __progname		otto_progname()

/*
 * issetugid(2): Linux and GNU/Hurd have no such call; the kernel (on the
 * Hurd, the exec server) reports it via auxv.
 */
#if (defined(__linux__) || defined(__GLIBC__)) && \
    !defined(OTTO_HAVE_ISSETUGID)
#define issetugid()		(getauxval(AT_SECURE) != 0)
#endif

#if defined(__APPLE__)
static void
otto_explicit_bzero(void *p, size_t n)
{
	volatile unsigned char *v = p;

	while (n--)
		*v++ = 0;
}
#define explicit_bzero		otto_explicit_bzero
#elif defined(__NetBSD__)
#define explicit_bzero(p, n)	((void)explicit_memset((p), 0, (n)))
#endif

/*
 * MAP_CONCEAL marks the "conceal" pool (malloc_conceal()): keep it out of
 * core dumps.  malloc.c also uses a non-zero mmap_flag to recognise that
 * pool (it always clears memory freed there), so the replacement must be a
 * non-zero flag that is harmless for anonymous mappings.
 */
#if defined(MAP_CONCEAL)
/* native */
#elif defined(MAP_NOCORE)		/* FreeBSD, DragonFly */
#define MAP_CONCEAL		MAP_NOCORE
#elif defined(__APPLE__)
#define MAP_CONCEAL		MAP_NOCACHE	/* a hint only */
#elif defined(OTTO_MAP_CONCEAL)
#define MAP_CONCEAL		OTTO_MAP_CONCEAL
#else
/*
 * OTTO FIX (#3): a private bit that otto_mmap() strips before calling
 * mmap(2), and turns into madvise(MADV_DONTDUMP) where that exists (Linux).
 * OTTO FIX (#25): this was Linux only, so NetBSD, which has neither
 * MAP_CONCEAL, MAP_NOCORE nor MADV_DONTDUMP, did not build; there the
 * conceal pool is still recognised and cleared, but not kept out of core
 * dumps.  It must not collide with a flag malloc.c passes.
 */
#define OTTO_CONCEAL_PRIVATE
#define MAP_CONCEAL		0x40000000
#if (MAP_CONCEAL & (MAP_SHARED | MAP_PRIVATE | MAP_FIXED | MAP_ANON))
#error "MAP_CONCEAL collides with a real mmap flag"
#endif
#if defined(MAP_NORESERVE) && (MAP_CONCEAL & MAP_NORESERVE)
#error "MAP_CONCEAL collides with MAP_NORESERVE"
#endif
#if defined(MAP_FIXED_NOREPLACE) && (MAP_CONCEAL & MAP_FIXED_NOREPLACE)
#error "MAP_CONCEAL collides with MAP_FIXED_NOREPLACE"
#endif
#if defined(MAP_EXCL) && (MAP_CONCEAL & MAP_EXCL)
#error "MAP_CONCEAL collides with MAP_EXCL"
#endif
#endif

#ifdef OTTO_TEST_HOOKS
/*
 * Test hook: the next n mappings succeed and the ones after them fail
 * (n < 0: none does), and every mprotect() (noprot & 1) and every munmap()
 * (noprot & 2) in malloc.c fails or not, with ENOMEM, as when memory or the
 * number of mappings runs out.  With noprot & 4 the mappings that fail do so
 * with EAGAIN, as Linux says when no more memory may be locked.
 */
void	otto_test_nomem(long, int);

static long otto_mmaps_left = -1;
static int otto_noprot;

void
otto_test_nomem(long n, int noprot)
{
	otto_mmaps_left = n;
	otto_noprot = noprot;
}

/*
 * For make fuzz-nomem (tests/fuzz_ops.c): should this call fail, with errno
 * set?  1 is mmap(), 2 mprotect(), 4 munmap().
 */
#ifdef OTTO_TEST_NOMEM
int	nomem_fail(int);
#else
#define nomem_fail(kind)	0
#endif

static int
otto_test_mprotect(void *p, size_t len, int prot)
{
	if (nomem_fail(2))
		return -1;
	if (otto_noprot & 1) {
		errno = ENOMEM;
		return -1;
	}
	return mprotect(p, len, prot);
}
#define mprotect(p, len, prot)	otto_test_mprotect((p), (len), (prot))

static int
otto_test_munmap(void *p, size_t len)
{
	if (nomem_fail(4))
		return -1;
	if (otto_noprot & 2) {
		errno = ENOMEM;
		return -1;
	}
	return munmap(p, len);
}
#define munmap(p, len)		otto_test_munmap((p), (len))
#endif /* OTTO_TEST_HOOKS */

/*
 * mmap(2) wrapper; where needed it also implements MAP_CONCEAL (#3, #25).
 * Mappings at no particular address get a random one (option M, OTTO FIX
 * #23: otto_randmap(), below malloc.c, which it needs).
 *
 * OTTO FIX (#22): where a mapping's maximum protection is fixed when it is
 * made (NetBSD's PaX MPROTECT, on for every program by default), memory
 * malloc.c maps PROT_NONE could never be made read/write again, and every
 * such mprotect() failed.  PROT_MPROTECT() allows read/write -- never
 * execute -- later.  From obsdmalloc (OBM FIX #12).
 */
static void	 otto_randmap_setup(void);
static void	*otto_randmap(size_t, int, int, int, off_t);

static void *
otto_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	void *p;

	int f = flags;

#ifdef OTTO_TEST_HOOKS
	if (nomem_fail(1))
		return MAP_FAILED;
	if (otto_mmaps_left == 0) {
		errno = (otto_noprot & 4) ? EAGAIN : ENOMEM;
		return MAP_FAILED;
	}
	if (otto_mmaps_left > 0)
		otto_mmaps_left--;
#endif
#if defined(PROT_MPROTECT)
	prot |= PROT_MPROTECT(PROT_READ | PROT_WRITE);
#endif
#if defined(OTTO_CONCEAL_PRIVATE)
	f &= ~MAP_CONCEAL;
#endif
	/* option M (OTTO FIX #23): a random address, else the kernel's */
	p = addr == NULL ? otto_randmap(len, prot, f, fd, off) : MAP_FAILED;
	if (p == MAP_FAILED)
		p = mmap(addr, len, prot, f, fd, off);
#if defined(OTTO_CONCEAL_PRIVATE) && defined(MADV_DONTDUMP)
	if (p != MAP_FAILED && (flags & MAP_CONCEAL) &&
	    madvise(p, len, MADV_DONTDUMP) != 0) {
		munmap(p, len);
		return MAP_FAILED;
	}
#endif
	return p;
}
#define mmap			otto_mmap

/*
 * __MAP_NOREPLACE: realloc() grows a large block in place with
 * mmap(hint, MAP_FIXED | __MAP_NOREPLACE), which must fail rather than
 * replace whatever is already mapped at hint.
 *   FreeBSD: MAP_FIXED | MAP_EXCL has exactly that meaning.
 *   Linux:   MAP_FIXED_NOREPLACE (4.17+).  Older kernels ignore the flag
 *            and would honour plain MAP_FIXED, so MAP_FIXED stays off until
 *            otto_init() has seen the kernel refuse to replace a mapping.
 *   Others:  no such flag; MAP_FIXED is dropped, turning the call into a
 *            hint that malloc.c already handles when the kernel ignores it.
 * malloc.c uses MAP_FIXED nowhere else.
 *   -DOTTO_NO_NOREPLACE (tests/ottotest_hintonly) takes the "Others" path
 *            on any system, so that path gets tested where it isn't native.
 */
#if defined(OTTO_NO_NOREPLACE)
#undef MAP_FIXED
#define MAP_FIXED		0
#define __MAP_NOREPLACE		0
#elif defined(MAP_EXCL)
#define __MAP_NOREPLACE		MAP_EXCL
#else
static const int otto_real_map_fixed = MAP_FIXED;
static int otto_map_fixed;		/* 0 until proven safe */
#undef MAP_FIXED
#define MAP_FIXED		otto_map_fixed
#if defined(MAP_FIXED_NOREPLACE)
#define __MAP_NOREPLACE		MAP_FIXED_NOREPLACE
#else
#define __MAP_NOREPLACE		0
#endif
#endif

/* Options: OTTO_MALLOC_OPTIONS, so that MALLOC_OPTIONS stays the system's. */
static char *
otto_getenv(const char *name)
{
	if (strcmp(name, "MALLOC_OPTIONS") == 0)
		name = "OTTO_MALLOC_OPTIONS";
	return getenv(name);
}
#define getenv(name)		otto_getenv(name)

/* ------------------------------------------------------------------ */
/* Public names                                                       */
/* ------------------------------------------------------------------ */

#pragma GCC visibility push(default)
#include "ottomalloc.h"
#pragma GCC visibility pop

/*
 * Upstream's entry points become otto_up_*; the exported otto_* functions
 * (after the #include) set the pools up on first use, then call them.
 */
#define malloc			otto_up_malloc
#define calloc			otto_up_calloc
#define realloc			otto_up_realloc
#define free			otto_up_free
#define malloc_conceal		otto_up_malloc_conceal
#define calloc_conceal		otto_up_calloc_conceal
#define freezero		otto_up_freezero
#define recallocarray		otto_up_recallocarray
#define posix_memalign		otto_up_posix_memalign
#define aligned_alloc		otto_up_aligned_alloc
#define malloc_options		otto_malloc_options
#define malloc_dump		otto_malloc_dump
#define _malloc_init		otto_malloc_init_pools

void	_malloc_init(int);

/*
 * OTTO FIX (#28): in a static program on FreeBSD and DragonFly, the
 * threads library (libthr, libthread_xu) is set up by a constructor of
 * its own; until then pthread_self() is NULL and every pthread call that
 * needs the current thread (locking, pthread_setcancelstate,
 * pthread_atfork) crashes.  Our constructor crashed in pthread_atfork()
 * on DragonFly, and an allocation from an earlier constructor crashed in
 * pthread_setcancelstate() on both.  No second thread can exist before
 * then, so the allocator does without its pthread calls until it can,
 * and registers its fork handlers on the first pool lock afterwards
 * (otto_register_atfork_late()).  Always ready elsewhere; a check on
 * every system would cost a call per lock.  obsdmalloc OBM FIX #10, #18.
 */
static inline int
otto_threads_ready(void)
{
#if defined(__FreeBSD__) || defined(__DragonFly__)
	return pthread_self() != NULL;
#else
	return 1;
#endif
}

static atomic_int otto_atfork_pending;
static void	otto_register_atfork_late(void);

/*
 * OTTO FIX (#21): malloc.c reports errors (wrterror) and warnings with
 * dprintf, a cancellation point.  A thread with a cancellation request
 * pending would end there instead of aborting: with a pool lock held,
 * and the error ignored.  These wrappers write with cancellation off.
 * OTTO FIX (#27): and leave it off.  DragonFly acts on a pending request
 * as soon as cancellation is enabled again, so restoring it after the
 * first line of an error report ended the thread there.  Every caller
 * either aborts next (wrterror) or runs during setup, where
 * otto_init_pools() has turned cancellation off already and restores it.
 */
static int
otto_vdprintf(int fd, const char *fmt, va_list ap)
{
	if (otto_threads_ready())
		(void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
	return vdprintf(fd, fmt, ap);
}

static int
otto_dprintf(int fd, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = otto_vdprintf(fd, fmt, ap);
	va_end(ap);
	return r;
}
#define dprintf			otto_dprintf
#define vdprintf		otto_vdprintf

/*
 * OTTO FIX (#34): OpenBSD's arc4random_uniform() returns 0 for any bound
 * below 2, and malloc.c relies on it: _malloc_init()'s placement bound
 * for the pool descriptors is 0 when they fill their pages exactly.
 * NetBSD's libc divides by the bound and dies of SIGFPE on 0, so keep
 * OpenBSD's contract here.  From obsdmalloc's OBM FIX #13.
 *
 * arc4random_uniform(), as malloc.c calls it.  The test objects can swap
 * in another implementation (otto_test_set_uniform) to stand in for a
 * libc that behaves differently.
 */
#ifdef OTTO_TEST_HOOKS
static uint32_t (*otto_uniform_impl)(uint32_t) = arc4random_uniform;
static void (*otto_random_impl)(void *, size_t) = arc4random_buf;
#define OTTO_UNIFORM(b)		otto_uniform_impl(b)
#define OTTO_RANDOM(p, n)	otto_random_impl(p, n)
#else
#define OTTO_UNIFORM(b)		arc4random_uniform(b)
#define OTTO_RANDOM(p, n)	arc4random_buf(p, n)
#endif

/*
 * OTTO FIX (#37): in a fork child, random bytes come from the kernel, not
 * from the C library's arc4random.  FreeBSD's libc (seen on 15.2) does not
 * reset its generator's lock in the child: when another thread of the
 * parent was in arc4random() at the fork, the lock stays held.  libc skips
 * it while the child has one thread; once the child had started another,
 * the next allocation that needed random bytes hung for good, with a pool
 * lock held.  Our own calls cannot leave it held, since the prepare
 * handler takes every pool lock; the program's can.  getentropy() takes
 * no lock.  Should it fail, arc4random is used as before.  From
 * obsdmalloc's OBM FIX #27, which has a generator of its own instead.
 *
 * Each thread fetches 256 bytes at a time: with a system call for every
 * 32-byte batch, malloc and free took about 25% longer in fork children.
 */
static int otto_forked;		/* this process is a fork child */

#ifdef OTTO_HAVE_GETENTROPY
static _Thread_local unsigned char otto_kbuf[256];	/* getentropy()'s most */
static _Thread_local size_t otto_kleft;		/* unused, at its start */

/*
 * getentropy(3), n at most 256.
 *
 * OTTO FIX (#39): on GNU/Hurd, read the random device directly.  glibc's
 * getentropy() there reads it with a lock held, which fork children
 * inherit held when another thread was in it (in the program's own
 * arc4random(), say), and never reset: the child then hung for good at its
 * first malloc.  This does what getentropy() does, without the lock: the
 * same device, looked up and read by the Hurd's own calls.  Not open():
 * that needs a free file descriptor, and is a cancellation point.  If the
 * device is not there (a chroot), getentropy() may still have it open from
 * before.  From obsdmalloc (OBM 28).
 */
static int
otto_entropy(void *buf, size_t n)
{
#if defined(OTTO_HAVE_HURD_IO)
	int saved_errno = errno;
	file_t dev = file_name_lookup("/dev/urandom", O_RDONLY, 0);
	char *to = buf;
	size_t have = 0;

	while (MACH_PORT_VALID(dev) && have < n) {
		char *p = to + have;
		mach_msg_type_number_t got = (mach_msg_type_number_t)(n - have);
		error_t err = io_read(dev, &p, &got, -1, n - have);

		if (err == EINTR)
			continue;
		if (err != 0 || got == 0)
			break;
		if (p != to + have) {	/* sent as pages of its own */
			if (got <= n - have)
				memcpy(to + have, p, got);
			explicit_bzero(p, got);
			vm_deallocate(mach_task_self(), (vm_address_t)p, got);
		}
		if (got > n - have)
			break;
		have += got;
	}
	if (MACH_PORT_VALID(dev))
		mach_port_deallocate(mach_task_self(), dev);
	errno = saved_errno;
	if (have == n)
		return 0;
#endif
	return getentropy(buf, n);
}

/* n bytes from the kernel; -1 if it has none to give */
static int
otto_kernel_random(void *buf, size_t n)
{
	size_t left = otto_kleft;	/* always in range, even if a signal
					   handler gets here too */
	int saved_errno = errno;

	if (n > sizeof(otto_kbuf))
		return -1;
	if (left < n) {
		if (otto_entropy(otto_kbuf, sizeof(otto_kbuf)) != 0) {
			errno = saved_errno;
			return -1;
		}
		left = sizeof(otto_kbuf);
	}
	left -= n;
	otto_kleft = left;
	memcpy(buf, otto_kbuf + left, n);
	explicit_bzero(otto_kbuf + left, n);
	return 0;
}
#endif

static void
otto_arc4random_buf(void *buf, size_t n)
{
#ifdef OTTO_HAVE_GETENTROPY
	if (otto_forked && otto_kernel_random(buf, n) == 0)
		return;
#endif
	OTTO_RANDOM(buf, n);
}

static inline uint32_t
otto_arc4random(void)
{
	uint32_t r;

	otto_arc4random_buf(&r, sizeof(r));
	return r;
}

static inline uint32_t
otto_arc4random_uniform(uint32_t upper_bound)
{
	uint32_t r, min;

	if (upper_bound < 2)
		return 0;
	if (!otto_forked)
		return OTTO_UNIFORM(upper_bound);
	/* OTTO FIX (#37): OpenBSD's method, on the kernel's bytes */
	min = -upper_bound % upper_bound;
	do
		r = otto_arc4random();
	while (r < min);
	return r % upper_bound;
}
#define arc4random		otto_arc4random
#define arc4random_buf		otto_arc4random_buf
#define arc4random_uniform	otto_arc4random_uniform

/*
 * Option M's default (OTTO FIX #23, random placement), which malloc.c's
 * omalloc_init() sets before reading the options.  On, except:
 *
 * OTTO FIX (#35): off on GNU/Hurd.  GNU Mach frees a process's page
 * tables only when it exits, not on munmap(), and its slab keeps the
 * memory even then.  Each new 64 MiB window costs up to 32 page table
 * pages; in obsdmalloc one test under SU took 400 MB of them, and twice
 * the whole system hung soon after.  From obsdmalloc's OBM FIX #22.
 *
 * OTTO FIX (#36): off on NetBSD.  NetBSD 11.1's kernel (amd64) panicked
 * ("fatal page fault in supervisor mode" in pmap_remove_all(), from exit)
 * when a process that had used M exited: a page table page counted more
 * entries than it held, and the exit-time scan, which stops only on that
 * count, read past its end (obsdmalloc's fork_threads under M, 2026-12-09).
 * What corrupts the count was not found, nor whether NetBSD's other
 * pmaps share it, so off on all of NetBSD, by the owner's decision.  From
 * obsdmalloc's OBM FIX #23.
 *
 * Both by system name: no program can see either quirk.  M still turns
 * random placement on there.  tests/ottotest.c's randmap_option checks
 * the default against its own copy of this rule.
 */
#ifndef OTTO_RANDMAP_DEFAULT
#if defined(__gnu_hurd__) || defined(__NetBSD__)
#define OTTO_RANDMAP_DEFAULT	0
#else
#define OTTO_RANDMAP_DEFAULT	1
#endif
#endif

/* ------------------------------------------------------------------ */

#include "openbsd/malloc.c"

#undef dprintf
#undef vdprintf
#undef mprotect
#undef munmap

/*
 * OTTO FIX (#23), option M (on by default, except on GNU/Hurd and NetBSD:
 * OTTO_RANDMAP_DEFAULT, #35, #36): every mapping made at no
 * particular address goes to a random one, as all mmap()s do on OpenBSD,
 * whose malloc relies on that.  Linux and FreeBSD randomise only where the
 * mapping area starts and then pack mappings together: an overflow off the
 * end of one large block ran into the next, and one leaked address gave
 * away the others.  From obsdmalloc (OBM FIX #15).
 *
 * Mappings go to random pages inside a 64 MiB window, itself at a random
 * aligned place on the free side of where the kernel puts mappings
 * (otto_randmap_setup(), called from omalloc_init()), and the window moves
 * every 256 mappings or when two spots in it were taken.  Fully random
 * addresses would cost a page table page for nearly every mapping.  Larger
 * mappings get an address anywhere in the range.  mmap() is asked for
 * exactly that address and never to replace what is there (MAP_FIXED |
 * __MAP_NOREPLACE; with neither, only a hint).  A few tries, then the
 * kernel's choice: a crowded address space never fails an allocation.
 * The range and the option are in mopts, read-only after setup.
 */
/*
 * OTTO FIX (#26): with only a hint (no flag that refuses to replace a
 * mapping: NetBSD, DragonFly), only the exact address counts; anything
 * else is unmapped and the next spot tried.  DragonFly ignores a plain
 * hint below where it puts its own mappings and packs the mapping after
 * the last one, so option M silently did nothing there; MAP_TRYFIXED
 * (DragonFly, NetBSD) asks it to follow the hint wherever it is free.
 */
#if defined(MAP_TRYFIXED)
#define OTTO_MAP_TRYFIXED	MAP_TRYFIXED
#else
#define OTTO_MAP_TRYFIXED	0
#endif
#define OTTO_RWIN_SHIFT		26		/* 64 MiB windows */
#define OTTO_RWIN_USES		256		/* mappings per window */
#define OTTO_RANDMAP_TRIES	4

static _Atomic(uintptr_t) otto_rwin;		/* current window, 0: none */
static atomic_uint otto_rwin_uses;
#ifdef OTTO_TEST_HOOKS
static int otto_randmap_fail;
#endif

/* a uniformly random page in [lo, lo + n pages) */
static uintptr_t
otto_random_page(uintptr_t lo, uintptr_t n)
{
	uint64_t r = (uint64_t)arc4random() << 32 | arc4random();

	return lo + (uintptr_t)(r % n) * MALLOC_PAGESIZE;
}

/*
 * Where to place mappings.  A few probe mappings show where the kernel
 * maps (with ASLR they vary).  Linux maps from the top down: its mappings
 * start high, and the space from 4 GiB up to them is free.  FreeBSD maps
 * from the bottom up, starting just above the space it keeps for the data
 * segment (brk, up to 32 GB): the free space is above its mappings, and a
 * range below them put every mapping in the data segment's space.  So the
 * space below is used only when the kernel maps in the upper half of the
 * address space, and the space above otherwise.  The top of the address
 * space comes from the kernel too (otto_va_top()): FreeBSD 15 randomises
 * the main stack low, so the stack cannot mark it.  The range never holds
 * this thread's stack and its growth space.
 */
#define OTTO_RANDMAP_PROBES	4
#ifndef OTTO_VA_MAX_SHIFT		/* a test build lowers it */
#define OTTO_VA_MAX_SHIFT	47
#endif

/* Whether the kernel maps a page at exactly a (and nothing was there). */
static int
otto_va_ok(uintptr_t a)
{
	void *p = mmap((void *)a, MALLOC_PAGESIZE, PROT_NONE,
	    MAP_ANON | MAP_PRIVATE | (MAP_FIXED | __MAP_NOREPLACE), -1, 0);

	if (p == MAP_FAILED)
		return 0;
	munmap(p, MALLOC_PAGESIZE);
	return (uintptr_t)p == a;
}

/*
 * The top of the address space, as the highest 64 MiB-aligned address
 * the kernel maps at, at most 2^47 (OTTO_VA_MAX_SHIFT; some programs keep
 * tags in the upper bits of pointers): the highest power of two from
 * there down to 2^36,
 * then narrowed down between it and the next (NetBSD's top is just under
 * 2^47).  0 if none (the address only a hint, and ignored).
 */
static uintptr_t
otto_va_top(void)
{
	uintptr_t wsz = (uintptr_t)1 << OTTO_RWIN_SHIFT, good = 0, bad, mid;
	int s, saved_errno = errno;

	for (s = OTTO_VA_MAX_SHIFT; s >= 36; s--)
		if (otto_va_ok(((uintptr_t)1 << s) - wsz)) {
			good = ((uintptr_t)1 << s) - wsz;
			break;
		}
	if (good != 0 && s < OTTO_VA_MAX_SHIFT) {
		bad = ((uintptr_t)1 << (s + 1)) - wsz;
		while (bad - good > wsz) {
			mid = good + (((bad - good) / 2) & ~(wsz - 1));
			if (otto_va_ok(mid))
				good = mid;
			else
				bad = mid;
		}
	}
	errno = saved_errno;
	return good;
}

/*
 * OTTO FIX (#29): the space the data segment may still grow into: from
 * the break up by the data size limit (the hard one where finite, since
 * a program may raise its soft limit; else the soft one; else 4 GiB).
 * Where programs sit above 4 GiB (NetBSD aarch64: 8 GiB, a 64 GiB hard
 * limit; Linux PIE), that space was inside the range and mappings there
 * would stop sbrk() early, the system malloc's too.  [0, 0) where there
 * is no sbrk() (FreeBSD aarch64 and riscv).
 */
#ifndef OTTO_HAVE_SBRK
#if defined(__FreeBSD__) && (defined(__aarch64__) || defined(__riscv))
#define OTTO_HAVE_SBRK	0
#else
#define OTTO_HAVE_SBRK	1
#endif
#endif

static void
otto_data_space(uintptr_t *a, uintptr_t *b)
{
	*a = *b = 0;
#if OTTO_HAVE_SBRK
	{
		uintptr_t lim = (uintptr_t)4 << 30, cap = (uintptr_t)1 << 40;
		struct rlimit rl;
		void *brk0 = sbrk(0);

		if (brk0 == (void *)-1)
			return;
		if (getrlimit(RLIMIT_DATA, &rl) == 0) {
			if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < cap)
				lim = (uintptr_t)rl.rlim_max;
			else if (rl.rlim_cur != RLIM_INFINITY &&
			    rl.rlim_cur < cap)
				lim = (uintptr_t)rl.rlim_cur;
		}
		*a = (uintptr_t)brk0;
		*b = *a + lim;
	}
#endif
}

/* Keep the larger part of [*lo, *hi) outside [a, b), window-aligned. */
static void
otto_range_avoid(uintptr_t *lo, uintptr_t *hi, uintptr_t a, uintptr_t b,
    uintptr_t wsz)
{
	uintptr_t below, above;

	if (a >= b || b <= *lo || a >= *hi)
		return;
	a &= ~(wsz - 1);
	b = (b + wsz - 1) & ~(wsz - 1);
	below = a > *lo ? a - *lo : 0;
	above = *hi > b ? *hi - b : 0;
	if (below >= above)
		*hi = a > *lo ? a : *lo;
	else
		*lo = b;
}

static void
otto_randmap_setup(void)
{
	uintptr_t wsz = (uintptr_t)1 << OTTO_RWIN_SHIFT, kmin = UINTPTR_MAX;
	uintptr_t kmax = 0, lo4 = (uintptr_t)1 << 32;
	uintptr_t here = (uintptr_t)&kmin, gap, top, lo, hi, da, db;
	void *k[OTTO_RANDMAP_PROBES];
	struct rlimit rl;
	int i, n = 0;

	mopts.randmap_lo = mopts.randmap_hi = 0;
	for (i = 0; i < OTTO_RANDMAP_PROBES; i++) {
		k[i] = mmap(NULL, MALLOC_PAGESIZE, PROT_NONE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (k[i] == MAP_FAILED)
			break;
		n++;
		if ((uintptr_t)k[i] < kmin)
			kmin = (uintptr_t)k[i];
		if ((uintptr_t)k[i] > kmax)
			kmax = (uintptr_t)k[i];
	}
	for (i = 0; i < n; i++)
		munmap(k[i], MALLOC_PAGESIZE);
	top = otto_va_top();
	if (n == 0 || top == 0)
		return;
	/* the kernel maps above the 2^47 cap (aarch64, 48-bit): all below it */
	if (kmin > top)
		kmin = top;
	kmin &= ~(wsz - 1);
	kmax = (kmax + 2 * wsz) & ~(wsz - 1);
	if (kmin - lo4 > top - kmin && kmin > lo4) {
		lo = lo4;		/* the kernel maps high: below it */
		hi = kmin;
	} else {
		lo = kmax;		/* the kernel maps low: above it */
		hi = top;
	}
	/* not the space the data segment (brk) may grow into (#29) */
	otto_data_space(&da, &db);
	otto_range_avoid(&lo, &hi, da, db, wsz);
	/* not this thread's stack, nor its growth (at least 512 MiB + 4 GiB) */
	gap = (uintptr_t)512 << 20;
	if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_max != RLIM_INFINITY &&
	    rl.rlim_max > gap && rl.rlim_max < ((uintptr_t)1 << 40))
		gap = (uintptr_t)rl.rlim_max;
	gap += (uintptr_t)4 << 30;
	if (here >= lo && here < hi) {
		if (here - lo > hi - here)
			hi = here > gap ? (here - gap) & ~(wsz - 1) : lo;
		else
			lo = (here + 2 * wsz) & ~(wsz - 1);
	}
	if (hi > lo && hi - lo >= 4 * wsz) {
		mopts.randmap_lo = lo;
		mopts.randmap_hi = hi;
	}
}

static void *
otto_randmap(size_t len, int prot, int flags, int fd, off_t off)
{
	uintptr_t lo = mopts.randmap_lo, hi = mopts.randmap_hi;
	uintptr_t win, a, wsz = (uintptr_t)1 << OTTO_RWIN_SHIFT;
	void *p;
	int t;

	if (!mopts.randmap || hi == 0 || len == 0 || len > (hi - lo) / 2)
		return MAP_FAILED;
#ifdef OTTO_TEST_HOOKS
	if (otto_randmap_fail)
		return MAP_FAILED;
#endif
	for (t = 0; t < OTTO_RANDMAP_TRIES; t++) {
		if (len > wsz / 2)
			a = otto_random_page(lo, (hi - lo - len) /
			    MALLOC_PAGESIZE);
		else {
			win = atomic_load_explicit(&otto_rwin,
			    memory_order_relaxed);
			/*
			 * A new window: none yet, used up, or crowded (two
			 * spots in it taken; one taken spot is no reason).
			 * Windows are aligned, so that each needs at most
			 * 32 page table pages.
			 */
			if (win == 0 || t > 1 ||
			    (t == 0 && atomic_fetch_add_explicit(
			    &otto_rwin_uses, 1, memory_order_relaxed) %
			    OTTO_RWIN_USES == 0)) {
				win = otto_random_page(lo, (hi - lo - wsz) /
				    MALLOC_PAGESIZE) & ~(wsz - 1);
				atomic_store_explicit(&otto_rwin, win,
				    memory_order_relaxed);
			}
			a = otto_random_page(win, (wsz - len) /
			    MALLOC_PAGESIZE + 1);
		}
		p = mmap((void *)a, len, prot, flags | (MAP_FIXED | __MAP_NOREPLACE) |
		    OTTO_MAP_TRYFIXED, fd, off);
		if (p == (void *)a)
			return p;
		/* a hint the kernel did not follow: not random (OTTO FIX #26) */
		if (p != MAP_FAILED)
			munmap(p, len);
	}
	return MAP_FAILED;
}

/*
 * OTTO FIX (#24): mimmutable(2).  OpenBSD makes the options page (option
 * values, the table of pools), the block of pool descriptors with its
 * guard pages, and each pool's cache arrays immutable, so that not even
 * code able to call mprotect() can make the page writable or the guard
 * pages accessible.  Before, this was a no-op here.  From obsdmalloc
 * (OBM FIX #16).
 *   FreeBSD: PROT_MAX; the protection can never be raised.  PROT_MAX(
 *	PROT_NONE) is 0, meaning "no maximum", so the guard pages get
 *	read-only as theirs: never writable.  Unmapping stays possible.
 *   Linux 6.10+: mseal(2), which also forbids munmap, so only the block of
 *	pool descriptors is sealed, which this library keeps for good
 *	anyway (see Unload/exit).  The options page is in the library's own
 *	data, which dlclose() must unmap, and the cache arrays are unmapped
 *	on unload (otto_release_all()).
 *   Elsewhere: nothing.
 * The three calls are told apart by what they are given: the options page
 * by its address, the pool block because no pool is set up yet when it
 * comes, the cache arrays because pools are.
 *
 * Refused is not an error: a kernel without mseal (ENOSYS), or a sandbox
 * that filters system calls (seccomp in containers and systemd services
 * fails one it does not know with EPERM or EACCES), leaves the process as
 * unsealed as one on such a kernel; aborting there would kill every
 * program.  Any other failure returns -1 and malloc.c aborts.  After one
 * refusal nothing more is tried, and a fork child never seals
 * (otto_seal_off): a sandbox set up after startup may kill a process on
 * an unknown system call, and a child that sets up the pools first would.
 * For the same reason a program that installs such a sandbox itself must
 * allocate once before it does: the pools are set up, and sealed, by the
 * first allocation.
 */
static uintptr_t otto_sealed_block;	/* for the tests */
static size_t otto_sealed_block_len;

#ifdef OTTO_TEST_HOOKS
/*
 * OTTO_TEST_SEAL_ERRNO names the errno (EPERM, EACCES, EINVAL, ENOSYS),
 * so that the tests never write its number: GNU/Hurd's EPERM is
 * 0x40000001, and "1" there would be another error, which aborts.  A
 * number is still taken as one.  From obsdmalloc (2026-12-05).
 */
static int
otto_test_errno(const char *s)
{
	if (strcmp(s, "EPERM") == 0)
		return EPERM;
	if (strcmp(s, "EACCES") == 0)
		return EACCES;
	if (strcmp(s, "EINVAL") == 0)
		return EINVAL;
	if (strcmp(s, "ENOSYS") == 0)
		return ENOSYS;
	return atoi(s);
}
#endif

static int
otto_seal(void *p, size_t len, int prot)
{
	int r = 0;

#if defined(SYS_mseal)
	(void)prot;
	r = (int)syscall(SYS_mseal, p, len, 0);
#elif defined(PROT_MAX)
	r = mprotect(p, len, prot | PROT_MAX(prot != PROT_NONE ? prot :
	    PROT_READ));
#else
	(void)p;
	(void)len;
	(void)prot;
#endif
#ifdef OTTO_TEST_HOOKS
	if (getenv("OTTO_TEST_SEAL_ERRNO") != NULL) {
		r = -1;
		errno = otto_test_errno(getenv("OTTO_TEST_SEAL_ERRNO"));
	}
#endif
	return r;
}

static int
otto_mimmutable(void *addr, size_t len)
{
	char *p = addr;
	int saved_errno = errno, r = 0;

	if (addr != (void *)&malloc_readonly && mopts.malloc_pool[0] == NULL) {
		otto_sealed_block = (uintptr_t)p;
		otto_sealed_block_len = len;
	}
	if (otto_seal_off)
		return 0;
	if (addr == (void *)&malloc_readonly) {
#if !defined(SYS_mseal)
		r = otto_seal(p, len, PROT_READ);
#endif
	} else if (mopts.malloc_pool[0] == NULL) {
#if defined(SYS_mseal)
		r = otto_seal(p, len, PROT_NONE);
#else
		r = otto_seal(p, MALLOC_PAGESIZE, PROT_NONE);
		if (r == 0)
			r = otto_seal(p + MALLOC_PAGESIZE,
			    len - 2 * MALLOC_PAGESIZE, PROT_READ | PROT_WRITE);
		if (r == 0)
			r = otto_seal(p + len - MALLOC_PAGESIZE,
			    MALLOC_PAGESIZE, PROT_NONE);
#endif
	} else {
#if !defined(SYS_mseal)
		r = otto_seal(p, len, PROT_READ | PROT_WRITE);
#endif
	}
	if (r != 0 && (errno == ENOSYS || errno == EPERM || errno == EACCES)) {
		otto_seal_off = 1;
		r = 0;
	}
	if (r == 0)
		errno = saved_errno;
	return r;
}

/* ------------------------------------------------------------------ */
/* Glue                                                               */
/* ------------------------------------------------------------------ */

pthread_mutex_t otto_mutexes[_MALLOC_MUTEXES] = {
	[0 ... _MALLOC_MUTEXES - 1] = PTHREAD_MUTEX_INITIALIZER
};

/*
 * OTTO FIX (#8): bit n set = this thread holds (or is waiting for)
 * otto_mutexes[n].  Upstream's recursion check (d->active) runs only after
 * the lock is taken, so with real mutexes a thread re-entering malloc
 * (from a signal handler) deadlocked on its own lock.  The bit is set
 * before waiting so that no window is left unguarded.
 */
static _Thread_local uint32_t otto_held;

#if _MALLOC_MUTEXES > 32
#error "otto_held needs more bits"
#endif

/* OTTO FIX (#15): never index otto_mutexes[] or shift by a bad index. */
static inline void
otto_check_index(int n)
{
	if ((u_int)n >= _MALLOC_MUTEXES)
		wrterror(NULL, "bad pool index %d", n);
}

#ifdef OTTO_TEST_HOOKS
static atomic_long otto_locks_taken;
#endif

void
otto_malloc_lock(int n)
{
	uint32_t bit;

	otto_check_index(n);
#ifdef OTTO_TEST_HOOKS
	atomic_fetch_add_explicit(&otto_locks_taken, 1, memory_order_relaxed);
#endif
	if (atomic_load_explicit(&otto_atfork_pending, memory_order_relaxed))
		otto_register_atfork_late();	/* OTTO FIX (#28) */
	bit = (uint32_t)1 << n;
	if (otto_held & bit)
		wrterror(NULL, "recursive call");
	otto_held |= bit;
	if (otto_threads_ready())
		pthread_mutex_lock(&otto_mutexes[n]);
}

void
otto_malloc_unlock(int n)
{
	otto_check_index(n);
	if (otto_threads_ready())
		pthread_mutex_unlock(&otto_mutexes[n]);
	otto_held &= ~((uint32_t)1 << n);
}

/*
 * OTTO FIX (#41): which pool a thread allocates from.  OpenBSD takes the
 * thread id modulo the number of pools.  Its kernel picks thread ids
 * at random, so nobody can tell which threads will share a pool; the
 * sequential numbers used here before told: the first and the eighth
 * thread always did.
 *
 * Threads now go to the pools in rounds.  A round is as many threads as
 * there are pools for them, and uses each pool once, in a random order of
 * its own, so they stay evenly spread.  The order comes from a secret of
 * this process, not straight from the random source: getpool() comes
 * before any lock is taken, so a signal handler that allocates may
 * interrupt it.  Only the first thread here draws random bytes, for the
 * key, with pool 1 locked as malloc would (a handler that interrupts that
 * gets malloc's "recursive call").  A fork child draws a key of its own
 * (otto_atfork_child()): its siblings must not share its order.  From
 * obsdmalloc (OBM FIX #32).
 */
static _Atomic uint64_t otto_thread_key;	/* 0: none yet */

/* the splitmix64 finaliser */
static inline uint64_t
otto_mix64(uint64_t x)
{
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

static __attribute__((__noinline__)) unsigned int
otto_new_thread_pool(void)
{
	static atomic_uint threads;
	unsigned int n = mopts.malloc_mutexes - 1, seq, i, j;
	unsigned char order[_MALLOC_MUTEXES], t;
	uint64_t key, x;

	key = atomic_load_explicit(&otto_thread_key, memory_order_relaxed);
	if (key == 0) {
		otto_malloc_lock(1);
		key = atomic_load_explicit(&otto_thread_key,
		    memory_order_relaxed);
		while (key == 0)
			arc4random_buf(&key, sizeof(key));
		atomic_store_explicit(&otto_thread_key, key,
		    memory_order_relaxed);
		otto_malloc_unlock(1);
	}
	seq = atomic_fetch_add_explicit(&threads, 1, memory_order_relaxed);

	/* this round's order (Fisher and Yates' shuffle) */
	x = otto_mix64(key ^ otto_mix64((uint64_t)(seq / n) + 1));
	for (i = 0; i < n; i++)
		order[i] = i;
	for (i = n - 1; i > 0; i--) {
		x += 0x9e3779b97f4a7c15ULL;
		j = otto_mix64(x) % (i + 1);
		t = order[i];
		order[i] = order[j];
		order[j] = t;
	}
	return 1 + order[seq % n];		/* pool 0: malloc_conceal() */
}

/*
 * This thread's pool.  Its number is kept (OTTO FIX #46), not worked out for
 * every call; it is in writable memory, so it is checked before it is used.
 */
static inline unsigned int
otto_thread_pool(void)
{
	unsigned int n = otto_my_pool;

	if (n == 0)
		otto_my_pool = n = otto_new_thread_pool();
	if (n >= mopts.malloc_mutexes)		/* overwritten */
		wrterror(NULL, "bad pool index %u", n);
	return n;
}

#ifndef OTTO_MALLOC_CONF
#define OTTO_MALLOC_CONF	"/etc/ottomalloc.conf"
#endif

/*
 * OTTO FIX (#33): a file that is there but cannot be opened or read (a
 * confined SELinux domain without read access to it, a mode that leaves
 * the user out) is left out with a warning on stderr: its options, often
 * security options, must not vanish without a word.  A missing file
 * (ENOENT, or ENOTDIR from a path component) is the normal case and says
 * nothing.  The owner's choice, 2026-12-05; from obsdmalloc.
 */
static void
otto_conf_unreadable(int err)
{
	otto_dprintf(STDERR_FILENO, "%s: cannot read %s (error %d); its "
	    "options are not in effect\n", otto_progname(), OTTO_MALLOC_CONF,
	    err);
}

/*
 * sysctl(vm.malloc_conf) replacement: the first line of OTTO_MALLOC_CONF,
 * at most OTTO_CONF_LETTERS of it, in a buffer with room for one more.
 * Returns 0 on success, -1 if there is no such file.
 * OTTO FIX (#51): a file that is not trusted, and what is left of a line
 * that is too long, were dropped without a word.
 */
int
otto_read_conf(char *buf, size_t *lenp)
{
	struct stat st;
	ssize_t n;
	int fd;

	if (*lenp == 0)
		return -1;
	/*
	 * OTTO FIX (#4): every program reads this at startup, so a FIFO or
	 * device here must not hang or affect them all: open without
	 * blocking and only read a regular file.
	 */
	fd = open(OTTO_MALLOC_CONF, O_RDONLY | O_CLOEXEC | O_NONBLOCK |
	    O_NOCTTY);
	if (fd < 0) {
		if (errno != ENOENT && errno != ENOTDIR)
			otto_conf_unreadable(errno);
		return -1;
	}
	/*
	 * OTTO FIX (#20): ... and only one owned by root or by this
	 * program's effective user, not writable by group or others:
	 * otherwise any local user could weaken every program, setuid
	 * ones included.  In a user namespace that does not map root,
	 * root's files belong to the "nobody" ID, like those of every other
	 * unmapped user: not to be trusted either.
	 */
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    (st.st_uid != 0 && st.st_uid != geteuid()) ||
	    (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
		otto_dprintf(STDERR_FILENO, "%s: %s is not a regular file "
		    "that belongs to root or this user and that only its "
		    "owner can write to; its options are not in effect\n",
		    otto_progname(), OTTO_MALLOC_CONF);
		close(fd);
		return -1;
	}
	do
		n = read(fd, buf, *lenp - 1);
	while (n < 0 && errno == EINTR);
	if (n < 0)
		otto_conf_unreadable(errno);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';
	if (strlen(buf) > OTTO_CONF_LETTERS) {
		buf[OTTO_CONF_LETTERS] = '\0';
		otto_dprintf(STDERR_FILENO, "%s: %s: the line is too long; "
		    "only its first %d options are in effect\n",
		    otto_progname(), OTTO_MALLOC_CONF, OTTO_CONF_LETTERS);
	}
	*lenp = strlen(buf) + 1;
	return 0;
}

/*
 * fork(2): take every malloc lock so the child never inherits one held by
 * a thread that does not exist there.  malloc.c never holds two pool locks
 * at once, so taking them all in order cannot deadlock.
 */
static pthread_mutex_t otto_init_lock = PTHREAD_MUTEX_INITIALIZER;

static void
otto_atfork_prepare(void)
{
	int i;

	pthread_mutex_lock(&otto_init_lock);	/* taken before pool locks */
	for (i = 0; i < _MALLOC_MUTEXES; i++)
		_MALLOC_LOCK(i);
}

static void
otto_atfork_release(void)
{
	int i;

	for (i = _MALLOC_MUTEXES - 1; i >= 0; i--)
		_MALLOC_UNLOCK(i);
	pthread_mutex_unlock(&otto_init_lock);
}

/*
 * OTTO FIX (#19): each pool keeps a batch of unused random bytes in its
 * descriptor, which fork copies, so every child began by making its
 * parent's next choices (chunk slots, delayed-free slots, cache picks):
 * sibling children handed out the same first address.  The child throws
 * each batch away, so its next choice draws on fresh bytes, the kernel's
 * (OTTO FIX #37).  (A child made without libc's fork, by a raw clone(2),
 * runs no handler and still repeats them.)
 */
static void
otto_atfork_child(void)
{
	u_int i;

	otto_forked = 1;		/* see otto_arc4random_buf(), #37 */
#ifdef OTTO_HAVE_GETENTROPY
	otto_kleft = 0;			/* the parent's, if it is a child too */
#endif
	otto_seal_off = 1;		/* see otto_mimmutable() */
	/* its own order of threads over the pools (OTTO FIX #41) */
	atomic_store_explicit(&otto_thread_key, 0, memory_order_relaxed);

	/* a new placement window, not the parent's (option M, OTTO FIX #23) */
	atomic_store_explicit(&otto_rwin, 0, memory_order_relaxed);
	atomic_store_explicit(&otto_rwin_uses, 0, memory_order_relaxed);

	if (mopts.malloc_pool[1] != NULL)	/* pools set up */
		for (i = 0; i < mopts.malloc_mutexes; i++)
			mopts.malloc_pool[i]->rbytesused =
			    sizeof(mopts.malloc_pool[i]->rbytes);
	otto_atfork_release();
}

#if !defined(OTTO_NO_NOREPLACE) && !defined(MAP_EXCL) && \
    defined(MAP_FIXED_NOREPLACE)
/* Does this kernel refuse MAP_FIXED | MAP_FIXED_NOREPLACE over a mapping? */
static int
otto_noreplace_works(void)
{
	size_t pg = MALLOC_PAGESIZE;
	char *p, *q;
	int ok;

	p = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (p == MAP_FAILED)
		return 0;
	p[pg] = 1;
	q = mmap(p + pg, pg, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE | otto_real_map_fixed | MAP_FIXED_NOREPLACE,
	    -1, 0);
	ok = q == MAP_FAILED && errno == EEXIST && p[pg] == 1;
	if (q != MAP_FAILED && q != p + pg)
		munmap(q, pg);
	munmap(p, 2 * pg);
	return ok;
}
#endif

__attribute__((constructor))
static void
otto_init(void)
{
	int saved_errno = errno;
	long pg = sysconf(_SC_PAGESIZE);

	if (pg <= 0 || (unsigned long)pg != MALLOC_PAGESIZE) {
		dprintf(STDERR_FILENO, "%s: ottomalloc was built for %lu-byte "
		    "pages but this system uses %ld-byte pages; rebuild with "
		    "OTTO_PAGE_SHIFT set to match\n",
		    __progname, (unsigned long)MALLOC_PAGESIZE, pg);
		abort();
	}
#if !defined(OTTO_NO_NOREPLACE) && !defined(MAP_EXCL) && \
    defined(MAP_FIXED_NOREPLACE)
	if (otto_noreplace_works())
		otto_map_fixed = otto_real_map_fixed;
#endif
	/* now, or on the first pool lock once threads are ready (#28) */
	atomic_store_explicit(&otto_atfork_pending, 1, memory_order_relaxed);
	otto_register_atfork_late();
	/* The pools are set up on first use: otto_init_pools(). */
#ifndef OTTO_HAVE_GETENTROPY
	/*
	 * OTTO FIX (#43): but let the C library set its random generator up
	 * now, before there are threads.  Fork children have no other source
	 * here, and NetBSD's would hang for good in a child forked while
	 * another thread was in its first use.
	 */
	(void)arc4random();
#endif
	errno = saved_errno;
}

/*
 * Register the fork handlers, once, as soon as the threads library can
 * be used (OTTO FIX #28).  pthread_atfork() may call malloc: the
 * system's, never ours, so a pool lock may be held here.
 */
static void
otto_register_atfork_late(void)
{
	int expect = 1;

	if (!otto_threads_ready() ||
	    !atomic_compare_exchange_strong(&otto_atfork_pending, &expect, 0))
		return;
	if (pthread_atfork(otto_atfork_prepare, otto_atfork_release,
	    otto_atfork_child) != 0)
		wrterror(NULL, "pthread_atfork failed: fork() would be unsafe");
}

/*
 * Pool memory is set up on the first allocation, not when the library
 * loads, so that a program that never calls otto_* never pays for it (and
 * cannot be aborted by it, e.g. under a tight address-space limit).  It is
 * set up in multi-pool mode at once: OpenBSD switches when libpthread
 * starts its first thread, which we cannot observe.
 */
static atomic_int otto_ready;

static void
otto_init_pools(void)
{
	int saved_errno = errno, cancel;

	/*
	 * OTTO FIX (#21): setup reads the options file (open, read: both
	 * cancellation points) under otto_init_lock; a thread cancelled
	 * there would leave it held for good.
	 */
	int threads = otto_threads_ready();	/* OTTO FIX (#28) */

	if (threads) {
		(void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel);
		/*
		 * OTTO FIX (#43): let the C library set its random generator
		 * up now, with no lock of ours held.  On the first use,
		 * NetBSD's calls pthread_atfork(), which waits until a fork()
		 * in another thread is over.  Under otto_init_lock, which that
		 * fork() waits for (otto_atfork_prepare()), both hung for good.
		 */
		(void)arc4random();
		pthread_mutex_lock(&otto_init_lock);
	}
	if (!atomic_load_explicit(&otto_ready, memory_order_relaxed)) {
		_malloc_init(1);
		atomic_store_explicit(&otto_ready, 1, memory_order_release);
	}
	if (threads) {
		pthread_mutex_unlock(&otto_init_lock);
		(void)pthread_setcancelstate(cancel, NULL);
	}
	errno = saved_errno;
}

#define OTTO_READY()							\
	do {								\
		if (!atomic_load_explicit(&otto_ready,			\
		    memory_order_acquire))				\
			otto_init_pools();				\
	} while (0)

/* Allocating entry points set up the pools; freeing ones never do, so
 * that a free() before any allocation is reported as exactly that. */
void *
otto_malloc(size_t size)
{
	OTTO_READY();
	return otto_up_malloc(size);
}

void *
otto_calloc(size_t nmemb, size_t size)
{
	OTTO_READY();
	return otto_up_calloc(nmemb, size);
}

void *
otto_realloc(void *ptr, size_t size)
{
	OTTO_READY();
	return otto_up_realloc(ptr, size);
}

void
otto_free(void *ptr)
{
	otto_up_free(ptr);
}

void *
otto_malloc_conceal(size_t size)
{
	OTTO_READY();
	return otto_up_malloc_conceal(size);
}

void *
otto_calloc_conceal(size_t nmemb, size_t size)
{
	OTTO_READY();
	return otto_up_calloc_conceal(nmemb, size);
}

void
otto_freezero(void *ptr, size_t size)
{
	otto_up_freezero(ptr, size);
}

void *
otto_recallocarray(void *ptr, size_t oldnmemb, size_t nmemb, size_t size)
{
	OTTO_READY();
	return otto_up_recallocarray(ptr, oldnmemb, nmemb, size);
}

int
otto_posix_memalign(void **memptr, size_t alignment, size_t size)
{
	OTTO_READY();
	return otto_up_posix_memalign(memptr, alignment, size);
}

void *
otto_aligned_alloc(size_t alignment, size_t size)
{
	OTTO_READY();
	return otto_up_aligned_alloc(alignment, size);
}

/*
 * On unload (dlclose) and at exit: release everything the pools hold once
 * nothing is allocated any more -- region tables, cached free pages and
 * the cache arrays, chunk bookkeeping pages.  Before, every dlopen/dlclose
 * cycle leaked all of it (tens of MB with full caches).
 *
 * The pools themselves stay valid, just empty and with caching off,
 * because this also runs at exit, where other destructors or threads still
 * running may allocate afterwards.  So the pool descriptors (one mapping
 * with a guard page on each side, ~56 KB for 8 pools) are the one thing
 * kept: a thread may hold a pointer to its pool, and there is no portable
 * way to tell dlclose() from exit.  If anything is still allocated,
 * nothing is released: that memory must stay valid.
 * Called with every lock held.
 */
#define OTTO_CHUNK_PAGES	64	/* chunk_pages in alloc_chunk_info() */
#define OTTO_MAX_CI_PAGES	8192
static void *otto_ci_pages[OTTO_MAX_CI_PAGES];

static int
otto_add_page(size_t *n, void *pg)
{
	size_t i;

	for (i = 0; i < *n; i++)
		if (otto_ci_pages[i] == pg)
			return 0;
	if (*n == OTTO_MAX_CI_PAGES)
		return -1;
	otto_ci_pages[(*n)++] = pg;
	return 0;
}

static int
otto_release_all(void)
{
	struct dir_info *d;
	struct region_info *r;
	struct chunk_info *ci;
	size_t n = 0, i, k;
	u_int p, b, j;

	/* finish the frees still waiting in the delayed lists */
	for (p = 0; p < mopts.malloc_mutexes; p++) {
		d = mopts.malloc_pool[p];
		for (k = 0; k <= MALLOC_DELAYED_CHUNK_MASK; k++) {
			void *q = d->delayed_chunks[k];

			if (q == NULL)
				continue;
			d->delayed_chunks[k] = NULL;
			if ((r = find(d, q)) != NULL)
				free_bytes(d, r, q);
		}
	}
	for (p = 0; p < mopts.malloc_mutexes; p++)
		if (mopts.malloc_pool[p]->regions_free !=
		    mopts.malloc_pool[p]->regions_total)
			return 0;			/* still in use */
	for (p = 0; p < mopts.malloc_mutexes; p++) {
		d = mopts.malloc_pool[p];
		for (b = 0; b <= BUCKETS; b++)
			LIST_FOREACH(ci, &d->chunk_info_list[b], entries)
				if (otto_add_page(&n, MASK_POINTER(ci)))
					return 0;
		if (d->chunk_pages != NULL)
			for (k = 0; k < OTTO_CHUNK_PAGES; k++)
				if (otto_add_page(&n, (char *)d->chunk_pages +
				    k * MALLOC_PAGESIZE))
					return 0;
	}

	for (p = 0; p < mopts.malloc_mutexes; p++) {
		d = mopts.malloc_pool[p];
		if (d->r != NULL)
			munmap(d->r, PAGEROUND(d->regions_total *
			    sizeof(struct region_info)));
		d->r = NULL;
		d->regions_total = d->regions_free = 0;
		for (j = 0; j < MAX_SMALLCACHEABLE_SIZE; j++) {
			struct smallcache *c = &d->smallcache[j];

			/*
			 * OTTO FIX (#47): the address of a page that was
			 * never used has its lowest bit set, and munmap()
			 * refused it: up to 63 pages stayed mapped.
			 */
			for (k = 0; k < c->length; k++)
				munmap(MASK_POINTER(c->pages[k]),
				    (j + 1) * MALLOC_PAGESIZE);
			c->length = 0;
		}
		for (k = 0; k < d->bigcache_size; k++)
			if (d->bigcache[k].psize != 0) {
				munmap(d->bigcache[k].page,
				    d->bigcache[k].psize << MALLOC_PAGESHIFT);
				d->bigcache[k].page = NULL;
				d->bigcache[k].psize = 0;
			}
		d->bigcache_used = 0;
		/* the cache arrays: one mapping, laid out by _malloc_init() */
		{
			size_t sz = d->bigcache_size * sizeof(struct bigcache);
			void *base = d->smallcache[0].pages;

			for (j = 0; j < MAX_SMALLCACHEABLE_SIZE; j++) {
				sz += d->smallcache[j].max * sizeof(void *);
				d->smallcache[j].max = 0;
				d->smallcache[j].pages = NULL;
			}
			if (sz > 0 && base != NULL)
				munmap(base, sz);
			d->bigcache_size = 0;
			d->bigcache = NULL;
		}
		for (b = 0; b <= BUCKETS; b++) {
			LIST_INIT(&d->chunk_info_list[b]);
			for (j = 0; j < MALLOC_CHUNK_LISTS; j++)
				LIST_INIT(&d->chunk_dir[b][j]);
		}
		d->chunk_pages = NULL;
		d->chunk_pages_used = 0;
	}
	for (i = 0; i < n; i++)
		munmap(otto_ci_pages[i], MALLOC_PAGESIZE);
	return 1;
}

__attribute__((destructor))
static void
otto_fini(void)
{
	int saved_errno = errno;

	if (!atomic_load_explicit(&otto_ready, memory_order_acquire))
		return;
	otto_atfork_prepare();			/* every lock */
	(void)otto_release_all();
	otto_atfork_release();
	errno = saved_errno;
}

/*
 * malloc_usable_size(): not in OpenBSD's API (removed upstream), kept for
 * existing ottomalloc users.  Validates p like free() does.  With chunk
 * canaries the bytes after the request are canary, so only the requested
 * size is usable.
 */
size_t
otto_malloc_usable_size(void *p)
{
	struct dir_info *d, *pool;
	struct region_info *r;
	struct chunk_info *info;
	const char *saved_function = NULL;
	uint32_t chunknum;
	size_t sz, ret;
	u_int i;
	int saved_errno = errno;

	if (p == NULL)
		return 0;
	d = getpool();
	if (d == NULL)
		wrterror(d, "malloc_usable_size() called before allocation");
	_MALLOC_LOCK(pool_mutex(d));
	d->func = "malloc_usable_size";
	if (d->active++) {
		malloc_recurse(d);
		return 0;
	}
	r = findpool(p, d, &pool, &saved_function);
	REALSIZE(sz, r);
	if (sz <= MALLOC_MAXCHUNK) {
		info = (struct chunk_info *)r->size;
		if (B2SIZE(info->bucket) != sz)
			wrterror(pool, "internal struct corrupt");
		chunknum = find_chunknum(pool, info, p, 0);
		for (i = 0; i <= MALLOC_DELAYED_CHUNK_MASK; i++)
			if (pool->delayed_chunks[i] == p)
				wrterror(pool, "pointer already freed %p", p);
		if (sz == 0)
			ret = 0;
		else if (mopts.chunk_canaries)
			ret = info->bits[info->offset + chunknum];
		else
			ret = sz;
	} else {
		if (sz < mopts.malloc_guard)
			wrterror(pool, "guard size");
		/*
		 * OTTO FIX (#11): report exactly what realloc keeps when it
		 * moves the block (oldsz), never the page's slack.  SQLite
		 * fills every usable byte and lost its tail.
		 */
		if (!MALLOC_MOVE_COND(sz)) {
			if (r->p != p)
				wrterror(pool, "bogus pointer %p", p);
		} else {
			if (p != MALLOC_MOVE(r->p, sz))
				wrterror(pool, "bogus moved pointer %p", p);
		}
		ret = REQSIZE(r, sz);	/* #11; the request with #18 */
	}
	if (d != pool) {
		pool->func = saved_function;
		d = pool;
	}
	d->active--;
	_MALLOC_UNLOCK(pool_mutex(d));
	errno = saved_errno;
	return ret;
}

size_t
otto_getsize(void *p)
{
	return otto_malloc_usable_size(p);
}

#ifdef OTTO_TEST_HOOKS
/*
 * Test hooks, compiled only into the test programs' objects
 * (tests/ottomalloc_hooks.o and the other test builds), never into the
 * library.  They read and change internals, as corruption might.
 */
int	otto_test_pool_count(void);
void	otto_test_set_pool_index(int, int);

/* arc4random_uniform() as malloc.c sees it, and its stand-in. */
uint32_t otto_test_uniform(uint32_t);
void	otto_test_set_uniform(uint32_t (*)(uint32_t));
void	otto_test_set_random(void (*)(void *, size_t));
int	otto_test_kernel_random(void);
void	otto_test_child_random(void *, size_t);

uint32_t
otto_test_uniform(uint32_t upper_bound)
{
	return arc4random_uniform(upper_bound);
}

void
otto_test_set_uniform(uint32_t (*f)(uint32_t))
{
	otto_uniform_impl = f;
}

/* ... and for arc4random() and arc4random_buf(). */
void
otto_test_set_random(void (*f)(void *, size_t))
{
	otto_random_impl = f;
}

/*
 * What fork children draw random bytes from (#37), called directly, and
 * whether that is the kernel's (otto_entropy()).
 */
void
otto_test_child_random(void *buf, size_t n)
{
#ifdef OTTO_HAVE_GETENTROPY
	if (otto_entropy(buf, n) != 0)
		abort();
#else
	OTTO_RANDOM(buf, n);
#endif
}

int
otto_test_kernel_random(void)
{
#ifdef OTTO_HAVE_GETENTROPY
	return 1;
#else
	return 0;
#endif
}

/* The number of pools, 0 before they exist. */
int
otto_test_pool_count(void)
{
	return mopts.malloc_pool[1] == NULL ? 0 : (int)mopts.malloc_mutexes;
}

/* The pool this thread allocates from (1 and up), as in getpool(). */
int	otto_test_thread_pool(void);

int
otto_test_thread_pool(void)
{
	return otto_thread_pool();
}

/* Overwrite this thread's pool number. */
void	otto_test_set_thread_pool(unsigned);

void
otto_test_set_thread_pool(unsigned n)
{
	otto_my_pool = n;
}

/* The pool locks taken so far. */
long	otto_test_locks(void);

long
otto_test_locks(void)
{
	return atomic_load_explicit(&otto_locks_taken, memory_order_relaxed);
}

/*
 * The slots in this thread's table of pages and large blocks, out[0], and
 * how many of them are free, out[1].
 */
void	otto_test_table(size_t *);

void
otto_test_table(size_t *out)
{
	struct dir_info *d = getpool();

	out[0] = d->regions_total;
	out[1] = d->regions_free;
}

/*
 * Test hook: page i of this thread's cache of single pages, NULL past
 * the last one.
 */
void	*otto_test_cached_page(int);

void *
otto_test_cached_page(int i)
{
	struct smallcache *c = &getpool()->smallcache[0];

	return i < c->length ? MASK_POINTER(c->pages[i]) : NULL;
}

/*
 * What otto_mimmutable() sealed (OTTO FIX #24): the options page, the
 * block of pool descriptors with its guard pages, pool 1's cache arrays,
 * each as address and length; and whether sealing is off.
 */
void	otto_test_sealed_areas(uintptr_t *);

void
otto_test_sealed_areas(uintptr_t *out)
{
	out[0] = (uintptr_t)&malloc_readonly;
	out[1] = sizeof(malloc_readonly);
	out[2] = otto_sealed_block;
	out[3] = otto_sealed_block_len;
	out[4] = (uintptr_t)(mopts.malloc_pool[1] != NULL ?
	    mopts.malloc_pool[1]->smallcache[0].pages : NULL);
	out[5] = otto_seal_off;
}

/* Option M (OTTO FIX #23): on or off, the range, the current window. */
int	otto_test_randmap_on(void);
void	otto_test_randmap_range(uintptr_t *);
uintptr_t otto_test_randmap_window(void);
void	otto_test_randmap_fail(int);

int
otto_test_randmap_on(void)
{
	return mopts.randmap;
}

void
otto_test_randmap_range(uintptr_t *out)
{
	out[0] = mopts.randmap_lo;
	out[1] = mopts.randmap_hi;
}

uintptr_t
otto_test_randmap_window(void)
{
	return atomic_load_explicit(&otto_rwin, memory_order_relaxed);
}

/* every random spot "taken": the kernel's choice must be used */
void
otto_test_randmap_fail(int on)
{
	otto_randmap_fail = on;
}

/* Overwrite pool i's lock index. */
void
otto_test_set_pool_index(int i, int value)
{
	if (otto_test_pool_count() > 0 && i >= 0 &&
	    (u_int)i < mopts.malloc_mutexes)
		mopts.malloc_pool[i]->mutex = value;
}
#endif
