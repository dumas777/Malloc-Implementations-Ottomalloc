/*
 * Stand-in for OpenBSD's <tib.h> (thread information block).  OpenBSD's
 * malloc.c works out a thread's pool from the thread id in there.
 * ottomalloc hands out the pools itself, random enough that nobody can tell
 * which threads share one (OTTO FIX #41), and keeps each thread's number
 * (OTTO FIX #46).
 */
#ifndef OTTO_TIB_H
#define OTTO_TIB_H

/* 0: no pool yet; else the number of this thread's pool, 1 and up */
static _Thread_local unsigned int otto_my_pool;

/* where findpool() last found a block of another pool for this thread */
static _Thread_local unsigned int otto_last_found;

static inline unsigned int	otto_thread_pool(void);

#endif /* OTTO_TIB_H */
