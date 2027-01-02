/*
 * For the build of make msan, included ahead of ottomalloc.c (cc -include
 * tests/msan.h).  MemorySanitizer has to be told that arc4random_buf() (the C
 * library's or arc4random-musl's) and getentropy() filled the buffer: else it
 * reports the random bytes as uninitialised.  After obsdmalloc's.
 * ottomalloc.c replaces the first name itself, further down; hence
 * -Wno-macro-redefined in the Makefile.
 */
#ifndef OTTO_MSAN_H
#define OTTO_MSAN_H

#define _GNU_SOURCE
#include <stdlib.h>
#include <unistd.h>
#if __has_include(<sys/random.h>)
#include <sys/random.h>
#endif
#if defined(OTTO_EXTERNAL_ARC4RANDOM)
#include <arc4random.h>
#endif
#include <sanitizer/msan_interface.h>

static inline void
msan_arc4random_buf(void *buf, size_t n)
{
	arc4random_buf(buf, n);
	__msan_unpoison(buf, n);
}

static inline int
msan_getentropy(void *buf, size_t n)
{
	int r = getentropy(buf, n);

	if (r == 0)
		__msan_unpoison(buf, n);
	return r;
}
#define arc4random_buf		msan_arc4random_buf
#define getentropy(buf, n)	msan_getentropy((buf), (n))

#endif
