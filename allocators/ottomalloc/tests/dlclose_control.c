/*
 * Control for dlclose_test: a small shared library that has nothing to do with
 * ottomalloc.  Linked with -z nodelete, it shows whether this system keeps such
 * a library after dlclose(); without it, whether dlclose() takes any away.
 */
int	dlclose_control(void);

int
dlclose_control(void)
{
	return 1;
}
