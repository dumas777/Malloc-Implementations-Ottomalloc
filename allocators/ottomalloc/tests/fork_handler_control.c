/*
 * Control for ottotest's tests of fork() inside fork(): what does the C
 * library's own fork() do then?  It does not use ottomalloc.
 *
 *   signal	fork() in a signal handler that interrupted fork(), while the
 *		handlers of pthread_atfork() run
 *   returns	the same, and the child made there does not end, but returns
 *		from the handler into the outer fork()
 *   late	fork() in the handler of a signal that comes at any time while
 *		fork() works, not only while the handlers run
 *   threads	the same as "signal" in a program with a second thread
 *   handler	fork() in such a handler itself
 *   pairs	the same; does the inner fork() run a "parent" handler without
 *		its "prepare" handler?  musl's does, if the handler that forks
 *		is older than an empty set of handlers, and that is older than
 *		the one in question: the list has one position for all fork()s.
 *   held	is a signal handled at once while the handlers run?
 *   alone	fork() in a signal handler that interrupted no fork(): does it
 *		run the handlers?
 *   exit	exit() while another thread is inside fork(), in a handler that
 *		never ends
 *
 * NetBSD's fork() holds a lock of its own while it runs those handlers, so
 * the inner one waits for ever (11.1, 2026-12-29).  So does musl's, but only
 * in a program with more than one thread (1.2.6).  Solaris 11.4 refuses the
 * third with EDEADLK, holds signals back until the handlers have run, runs no
 * handlers for a fork() in a signal handler, and hangs in the last case.
 * On GNU/Hurd a child hangs that returns ("returns"), and so does a program
 * with a signal at the wrong moment ("late"; glibc 2.44, 2026-12-30).
 * Where the inner fork() hangs or is refused, the test is skipped, and says
 * so; where the C library is fixed, it is strict again by itself.
 *
 * But for "late", this says nothing about a signal that comes while no handler
 * runs: before the first, between two of them, or while fork() itself is at work.  With several
 * threads, glibc's then holds locks of its own, and the inner one hangs (2.41).
 *
 * Exits 0 when the inner fork() came back, 3 when it was refused, 4 for "pairs"
 * when it did that, 5 when the signal was held back, 6 when the handlers did not
 * run; when it hangs, SIGALRM ends this program.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t todo, inner, refused;
static int in_handler, prepares, unpaired, returns, in_child;

static time_t
seconds(void)
{
	struct timespec now;

	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec;
}

/*
 * As waitpid(), but says so by SIGALRM, and leaves nothing behind, if that
 * takes longer.
 */
static void
wait_for(pid_t pid, int longest)
{
	struct timespec ms10 = { 0, 10000000 };
	time_t start = seconds();
	int status;

	while (seconds() - start <= longest) {
		if (waitpid(pid, &status, WNOHANG) == pid)
			return;
		(void)nanosleep(&ms10, NULL);
	}
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &status, 0);
	(void)raise(SIGALRM);
}

static void
forks(int sig)
{
	int saved = errno, status;
	pid_t pid;

	(void)sig;
	todo = 0;
	pid = fork();
	if (pid == 0 && returns) {
		in_child = 1;
		errno = saved;
		return;
	}
	if (pid == 0)
		_exit(0);
	if (pid > 0 && returns) {
		wait_for(pid, 5);
		inner++;
		errno = saved;
		return;
	}
	if (pid < 0 && errno == EDEADLK)
		refused = 1;
	if (pid > 0 && waitpid(pid, &status, 0) == pid)
		inner++;
	errno = saved;
}

static void
prepare(void)
{
	if (todo && in_handler)
		forks(0);
	else if (todo)
		raise(SIGUSR1);
}

static void
counts_up(void)
{
	prepares++;
}

static void
counts_down(void)
{
	if (--prepares == 0 && !todo && inner == 0)
		unpaired = 1;		/* the outer fork() is still to come */
}

/* the last three questions */
static volatile sig_atomic_t handled, ran, stays;

static void
notes(int sig)
{
	(void)sig;
	handled = 1;
}

static void
notes_and_stays(void)
{
	ran = 1;
	while (stays)
		pause();
}

static void
raises(void)
{
	raise(SIGUSR2);
	ran = handled ? 0 : 5;
}

static void *
just_forks(void *arg)
{
	if (fork() == 0)
		_exit(0);
	return arg;
}

static int
other_question(const char *how)
{
	struct sigaction sa;
	pthread_t t;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = strcmp(how, "held") == 0 ? notes : forks;
	if (sigaction(SIGUSR2, &sa, NULL) != 0)
		return 2;
	alarm(10);
	if (strcmp(how, "held") == 0) {
		if (pthread_atfork(raises, NULL, NULL) != 0)
			return 2;
		(void)just_forks(NULL);
		return ran;
	}
	if (pthread_atfork(notes_and_stays, NULL, NULL) != 0)
		return 2;
	if (strcmp(how, "alone") == 0) {
		raise(SIGUSR2);
		return inner != 1 ? 2 : ran ? 0 : 6;
	}
	stays = 1;
	if (pthread_create(&t, NULL, just_forks, NULL) != 0)
		return 2;
	while (!ran)
		(void)usleep(1000);
	exit(0);
}

/* "late": for 5 seconds, a timer that goes off 1 to 200 us after fork() began */
static int timer_us;

static void
sets_timer(void)
{
	struct itimerval it;

	memset(&it, 0, sizeof(it));
	it.it_value.tv_usec = timer_us;
	(void)setitimer(ITIMER_REAL, &it, NULL);
	timer_us = 0;			/* not in the inner fork() */
}

static int
signals_at_any_time(void)
{
	struct sigaction sa;
	time_t start = seconds();
	int i, status;
	pid_t pid;

	pid = fork();
	if (pid > 0) {
		wait_for(pid, 12);
		return 0;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = forks;
	if (pid < 0 || sigaction(SIGALRM, &sa, NULL) != 0 ||
	    pthread_atfork(sets_timer, NULL, NULL) != 0)
		_exit(2);
	for (i = 0; i < 600 && seconds() - start < 5; i++) {
		timer_us = i % 200 + 1;
		pid = fork();
		if (pid == 0)
			_exit(0);
		sets_timer();
		(void)waitpid(pid, &status, 0);
	}
	_exit(0);
}

static void *
waits(void *arg)
{
	for (;;)
		pause();
	return arg;
}

int
main(int argc, char *argv[])
{
	const char *how = argc > 1 ? argv[1] : "signal";
	struct sigaction sa;
	pthread_t t;
	int status;
	pid_t pid;

	if (strcmp(how, "held") == 0 || strcmp(how, "alone") == 0 ||
	    strcmp(how, "exit") == 0)
		return other_question(how);
	if (strcmp(how, "late") == 0)
		return signals_at_any_time();
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = forks;
	if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
	    pthread_atfork(prepare, NULL, NULL) != 0)
		return 2;
	returns = strcmp(how, "returns") == 0;
	in_handler = strcmp(how, "handler") == 0 || strcmp(how, "pairs") == 0;
	if (strcmp(how, "pairs") == 0 && (pthread_atfork(NULL, NULL, NULL) != 0 ||
	    pthread_atfork(counts_up, counts_down, NULL) != 0))
		return 2;
	if (strcmp(how, "threads") == 0 &&
	    pthread_create(&t, NULL, waits, NULL) != 0)
		return 2;
	alarm(10);
	todo = 1;
	pid = fork();
	if (pid == 0)
		_exit(0);
	if (pid < 0 || waitpid(pid, &status, 0) != pid)
		return 2;
	if (in_child)
		_exit(0);
	if (refused)
		return 3;
	if (unpaired)
		return 4;
	return inner == 1 ? 0 : 2;
}
