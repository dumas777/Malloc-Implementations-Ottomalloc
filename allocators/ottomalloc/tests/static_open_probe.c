/*
 * Can a constructor that runs early in a static program call open()?
 * Not on DragonFly (libthread_xu not set up yet; whatever the malloc), so
 * there tests/static_test allocates no memory that early (the Makefile).
 */
#include <fcntl.h>
#include <unistd.h>

static int fd = -2;

__attribute__((constructor(101)))
static void
open_early(void)
{
	fd = open("/dev/null", O_RDONLY);
}

int
main(void)
{
	return fd < 0;
}
