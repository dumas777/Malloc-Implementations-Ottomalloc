# ottomalloc: OpenBSD malloc as a standalone library.
# Works with BSD make and GNU make 4.0 or later.
#
#   make            build libottomalloc.a and libottomalloc.so
#   make test       build and run the test suite
#   make gnu-test   clean, then test with gcc, ar, nm and ld.bfd
#   make llvm-test  clean, then test with clang, llvm-ar, llvm-nm and lld
#   make install    PREFIX (default /usr/local), DESTDIR
#   make clean
#
# malloc.c is compiled for one page size, which must equal the page size of
# the kernel it runs on (aarch64 kernels use 4K, 16K or 64K pages).  It is
# detected from the build machine; when cross-compiling, set it yourself:
#   make OTTO_PAGE_SHIFT=14        # 16 KiB pages

CC ?=		cc
CFLAGS ?=	-O2 -g
AR ?=		ar
NM ?=		nm
PREFIX ?=	/usr/local
OTTO_PAGE_SHIFT != sh ./pageshift.sh
OTTO_WRONG_SHIFT != sh ./pageshift.sh wrong
# The test program built for larger pages must also be linked for them,
# where the linker takes -z max-page-size.  Otherwise a data segment that
# is aligned to more than a page can stop the system's loader before the
# library can say anything: GNU/Hurd kills any such program, with or
# without ottomalloc.  From obsdmalloc.  (HARDEN_LDFLAGS's probe, below,
# uses the same output file and cleans it up.)
OTTO_WRONG_LDFLAGS != s=$(OTTO_WRONG_SHIFT); [ "$$s" -gt 12 ] && \
		f="-Wl,-z,max-page-size=$$((1 << s))" && \
		echo 'int main(void) { return 0; }' | $(CC) $(LDFLAGS) $$f \
		-x c -o otto_ldprobe.out - >/dev/null 2>&1 && echo "$$f"
# A C library without arc4random(3) (musl, glibc before 2.36): build
# arc4random-musl (github.com/dumas777/Arc4random-OpenBSDport) and set ARC4RANDOM
# to its directory, e.g. make test ARC4RANDOM=$$HOME/arc4random-musl.  Its
# shared library is linked (static programs get its .a), so
# libottomalloc.so still exports only otto_*.
ARC4RANDOM ?=
A4_CFLAGS !=	[ -z "$(ARC4RANDOM)" ] || \
		echo "-I$(ARC4RANDOM)/include -DOTTO_EXTERNAL_ARC4RANDOM"
A4_LIBS !=	[ -z "$(ARC4RANDOM)" ] || \
		echo "-L$(ARC4RANDOM) -larc4random -Wl,-rpath,$(ARC4RANDOM)"
# The same, linked in.  The shared one registers its fork handlers before any of
# the program's; with this one ottomalloc's can be the first (fork_signal_late).
A4_ARCHIVE !=	[ -z "$(ARC4RANDOM)" ] || echo "$(ARC4RANDOM)/libarc4random.a"
# getentropy(3), for the random bytes of fork children (OTTO FIX #37):
# declared in <unistd.h> or <sys/random.h>.  Without it they come from
# arc4random(3) there too.
ENTROPY_CFLAGS != printf '%s\n' '\#define _GNU_SOURCE' '\#include <unistd.h>' \
		    '\#if __has_include(<sys/random.h>)' \
		    '\#include <sys/random.h>' '\#endif' \
		    'int main(void) { char b[8]; return getentropy(b, 8); }' | \
		    $(CC) -Werror=implicit-function-declaration -x c \
		    -o otto_entprobe.out - >/dev/null 2>&1 && \
		    echo -DOTTO_HAVE_GETENTROPY; rm -f otto_entprobe.out
# send(2) without waiting, for the message of an error when stderr is a socket
# (OTTO FIX #85).  In libsocket on illumos: then it goes without.
SEND_CFLAGS !=	printf '%s\n' '\#include <sys/socket.h>' 'int main(void)' \
		    '{ return send(2, "", 0, MSG_DONTWAIT | MSG_NOSIGNAL) < 0; }' | \
		    $(CC) -Werror=implicit-function-declaration -x c \
		    -o otto_sendprobe.out - >/dev/null 2>&1 && \
		    echo -DOTTO_HAVE_SEND; rm -f otto_sendprobe.out
# sigtimedwait(2), to throw signals away (OTTO FIX #85): not Darwin, OpenBSD.
SIGWAIT_CFLAGS !=	printf '%s\n' '\#include <signal.h>' '\#include <time.h>' \
		    'int main(void) { struct timespec t = { 0, 0 }; sigset_t s;' \
		    'return sigemptyset(&s) == 0 && sigtimedwait(&s, 0, &t) == -1; }' | \
		    $(CC) -Werror=implicit-function-declaration -x c \
		    -o otto_sigwaitprobe.out - >/dev/null 2>&1 && \
		    echo -DOTTO_HAVE_SIGTIMEDWAIT; rm -f otto_sigwaitprobe.out
# GNU/Hurd's own calls to read a device: getentropy() there may hang in a
# fork child (OTTO FIX #39).
HURD_CFLAGS !=	printf '%s\n' '\#define _GNU_SOURCE' '\#include <hurd.h>' \
		    '\#include <hurd/io.h>' '\#include <fcntl.h>' \
		    'int main(void) { char b[4], *p = b;' \
		    'mach_msg_type_number_t n = 4; return io_read(' \
		    'file_name_lookup("/dev/urandom", O_RDONLY, 0),' \
		    '&p, &n, -1, 4) != 0; }' | \
		    $(CC) -Werror=implicit-function-declaration -x c \
		    -o otto_hurdprobe.out - >/dev/null 2>&1 && \
		    echo -DOTTO_HAVE_HURD_IO; rm -f otto_hurdprobe.out
# malloc.c includes <sys/queue.h>, which musl lacks: then compat/queue has
# the LIST_* macros it uses.
QUEUE_CFLAGS !=	$(CC) -E -include sys/queue.h -x c /dev/null \
		    > /dev/null 2>&1 || echo -Icompat/queue
# malloc.c type-puns pointers (*(uintptr_t *)&p), hence no strict aliasing.
OTTO_CFLAGS =	-std=gnu11 -fPIC -fvisibility=hidden -fno-strict-aliasing \
		-D_REENTRANT -Wall -Wno-unused-function -Wno-unused-variable \
		-Icompat $(QUEUE_CFLAGS) $(ENTROPY_CFLAGS) $(HURD_CFLAGS) \
		$(SEND_CFLAGS) $(SIGWAIT_CFLAGS) \
		$(A4_CFLAGS) $(HARDEN_CFLAGS)
# Compiler hardening (gcc and clang both have these).  Override with
# HARDEN_CFLAGS= to build without.  The sanitizer builds undefine FORTIFY.
# HARDEN_BRANCH: the CPU's branch protection (OTTO FIX #42, from obsdmalloc's
# OBM FIX #34), where the compiler has it for this processor (x86_64 and
# aarch64): landing pads for indirect branches, and return addresses kept on
# the CPU's shadow stack or signed.
HARDEN_BRANCH != for f in -fcf-protection=full -mbranch-protection=standard; do \
		    echo 'int main(void) { return 0; }' | $(CC) -Werror $$f \
		    -x c -o otto_ldprobe.out - >/dev/null 2>&1 && \
		    printf '%s ' "$$f"; \
		done; rm -f otto_ldprobe.out
HARDEN_CFLAGS ?= -fstack-protector-strong -fstack-clash-protection \
		$(HARDEN_BRANCH) -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
HARDEN_ON !=	[ -n "$(HARDEN_CFLAGS)" ] && echo 1 || echo 0
# ... and the linker's: read-only relocations, bound at load time.  Each
# only where this linker accepts it (Solaris ld has no -z relro).
HARDEN_LDFLAGS != for f in -Wl,-z,relro -Wl,-z,now; do \
		    echo 'int otto_x;' | $(CC) $(LDFLAGS) -shared -fPIC $$f -x c \
		    -o otto_ldprobe.out - >/dev/null 2>&1 && printf '%s ' "$$f"; \
		done; rm -f otto_ldprobe.out
# OTTO FIX (#78): the shared library stays loaded after dlclose().  Unloading it
# while another thread is inside fork() cannot be made safe (SECURITY_REVIEW.md).
# Where the linker takes the flag; tests/dlclose_test says what the system does
# with it.  A plugin that has libottomalloc.a linked in needs the flag itself.
NODELETE_LDFLAGS != f=-Wl,-z,nodelete; \
		echo 'int otto_x;' | $(CC) $(LDFLAGS) -shared -fPIC $$f -x c \
		-o otto_ldprobe.out - >/dev/null 2>&1 && echo "$$f"; \
		rm -f otto_ldprobe.out
# Where the stack protector links only when the flag is also given at link
# time (Solaris: __stack_chk_fail is in libssp, which gcc and clang then
# add), every link that takes the library's objects gets it too.  Programs
# that link libottomalloc.a there must do the same.  (OTTO FIX #32, with
# the probe of HARDEN_LDFLAGS above.)
OTTO_SSP_PROG =	printf 'int f(char *);\nint g(void) { char b[64]; return f(b); }\nint f(char *p) { return p[0]; }\nint main(void) { return g(); }\n'
HARDEN_LINK !=	case "$(HARDEN_CFLAGS)" in *-fstack-protector-strong*) \
		    $(OTTO_SSP_PROG) | $(CC) -fstack-protector-strong -x c -c - \
		    -o otto_ldprobe.o >/dev/null 2>&1; \
		    $(CC) otto_ldprobe.o -o otto_ldprobe.out >/dev/null 2>&1 || \
		    echo -fstack-protector-strong; \
		    rm -f otto_ldprobe.o otto_ldprobe.out;; esac
LIBS =		-lpthread $(A4_LIBS) $(HARDEN_LINK)
# The shared library's version script (otto_exports.map, below): GNU ld
# and lld take it as is, Solaris ld only with -z gnu-version-script-compat,
# illumos ld (which has neither) as a mapfile with -M: its old mapfile
# syntax is the same text.  Mach-O linkers (Darwin's ld and ld64.lld) take
# none of these, but a plain list of symbols (otto_exports.sym, below).
# Last, and tried with a real list: GNU ld reads that option as -e and a
# file to link.  Where none works, the exports rest on visibility alone.
# From obsdmalloc.
OTTO_EXPORT_LDFLAGS != echo '{ global: otto_x; local: *; };' > otto_ldprobe.map; \
		echo _otto_x > otto_ldprobe.sym; \
		for f in -Wl,--version-script= \
		    '-Wl,-z,gnu-version-script-compat -Wl,--version-script=' \
		    -Wl,-M, -Wl,-exported_symbols_list,; do \
		    case $$f in *symbols_list*) x=sym;; *) x=map;; esac; \
		    echo 'int otto_x;' | $(CC) $(LDFLAGS) -shared -fPIC \
		    $${f}otto_ldprobe.$$x -x c \
		    -o otto_ldprobe.out - >/dev/null 2>&1 && \
		    { echo "$${f}otto_exports.$$x"; break; }; \
		done; rm -f otto_ldprobe.map otto_ldprobe.sym otto_ldprobe.out

SRCS =		ottomalloc.c openbsd/malloc.c compat/thread_private.h \
		compat/queue/sys/queue.h \
		compat/tib.h compat/sys/sysctl.h ottomalloc.h

all: libottomalloc.a libottomalloc.so

ottomalloc.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OTTO_CFLAGS) \
	    -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -c ottomalloc.c -o $@

libottomalloc.a: ottomalloc.o
	rm -f $@
	$(AR) rcs $@ ottomalloc.o

libottomalloc.so: ottomalloc.o otto_exports.map otto_exports.sym
	$(CC) $(CFLAGS) $(LDFLAGS) $(HARDEN_LDFLAGS) $(NODELETE_LDFLAGS) \
	    $(OTTO_EXPORT_LDFLAGS) -shared -o $@ ottomalloc.o $(LIBS)

# The library's exports, enforced by the linker as well as by visibility
# (OTTO FIX #31): a toolchain can link objects of its own into every
# shared library, and their symbols are exported (clang on Solaris adds
# values-Xa.o and values-xpg6.o: __xpg4, __xpg6, _lib_version, which pick
# libc's standards mode).  tests/check_exports.sh holds the same list.
OTTO_API =	otto_aligned_alloc otto_calloc otto_calloc_conceal otto_free \
		otto_freezero otto_getsize otto_malloc otto_malloc_conceal \
		otto_malloc_options otto_malloc_usable_size otto_posix_memalign \
		otto_realloc otto_recallocarray
otto_exports.map: Makefile
	{ echo '{'; echo '  global:'; \
	  for s in $(OTTO_API); do echo "    $$s;"; done; \
	  echo '  local: *;'; echo '};'; } > $@
# the same for Mach-O, where C names have a leading underscore
otto_exports.sym: Makefile
	for s in $(OTTO_API); do echo "_$$s"; done > $@

# POSIX tools only: install(1) takes different options on different
# systems (Solaris).  The library is renamed into place, never written over
# the old one: programs that use it have that file mapped and would crash,
# and a copy that fails half way leaves the old one
# (tests/check_install.sh).
install: all
	mkdir -p $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/lib
	cp ottomalloc.h $(DESTDIR)$(PREFIX)/include/
	chmod 644 $(DESTDIR)$(PREFIX)/include/ottomalloc.h
	cp libottomalloc.a $(DESTDIR)$(PREFIX)/lib/
	chmod 644 $(DESTDIR)$(PREFIX)/lib/libottomalloc.a
	cp libottomalloc.so $(DESTDIR)$(PREFIX)/lib/libottomalloc.so.new
	chmod 755 $(DESTDIR)$(PREFIX)/lib/libottomalloc.so.new
	mv -f $(DESTDIR)$(PREFIX)/lib/libottomalloc.so.new \
	    $(DESTDIR)$(PREFIX)/lib/libottomalloc.so

# --- tests ---------------------------------------------------------------

TEST_CONF =	tests/ottotest.conf
# The unit tests read no options file: they expect the defaults, and a
# machine's /etc/ottomalloc.conf (CFGSU, say) made three of them fail.  A
# path that cannot exist (/dev/null is not a directory).  -U first, so a
# -D in CPPFLAGS cannot win.  The fuzzers, the replays and static_test
# too (tests/check_noconf.sh): the file's options were added to every set
# in FUZZ_OPTS, unseen.  From obsdmalloc.
TEST_NOCONF =	-UOTTO_MALLOC_CONF \
		-DOTTO_MALLOC_CONF='"/dev/null/ottomalloc.conf"'

tests/ottomalloc_conf.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OTTO_CFLAGS) \
	    -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) \
	    -DOTTO_MALLOC_CONF='"$(TEST_CONF)"' -DOTTO_TEST_SETID \
	    -c ottomalloc.c -o $@

tests/ottomalloc_wrongpage.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OTTO_CFLAGS) \
	    -DOTTO_PAGE_SHIFT=$(OTTO_WRONG_SHIFT) -c ottomalloc.c -o $@

# The test programs link objects built with the test hooks
# (-DOTTO_TEST_HOOKS); the library itself never has them.
tests/ottomalloc_hooks.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OTTO_CFLAGS) $(TEST_NOCONF) -DOTTO_TEST_HOOKS \
	    -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -c ottomalloc.c -o $@

tests/ottotest: tests/ottotest.c tests/no_core.h tests/raw_fork.h tests/ottomalloc_hooks.o
	$(CC) $(CFLAGS) $(A4_CFLAGS) $(SEND_CFLAGS) $(SIGWAIT_CFLAGS) -Wall -o $@ \
	    tests/ottotest.c \
	    tests/ottomalloc_hooks.o \
	    $(A4_ARCHIVE) -lpthread $(HARDEN_LINK)

tests/opts_global: tests/opts_global.c tests/no_core.h ottomalloc.o
	$(CC) $(CFLAGS) -Wall -o $@ tests/opts_global.c ottomalloc.o $(LIBS)

# linked with the library: its calls must not reach the program's functions
tests/own_names: tests/own_names.c tests/no_core.h tests/ottomalloc_hooks.o
	$(CC) $(CFLAGS) $(A4_CFLAGS) -Wall -o $@ tests/own_names.c \
	    tests/ottomalloc_hooks.o $(LIBS)

tests/conf_test: tests/conf_test.c tests/no_core.h tests/ottomalloc_conf.o
	$(CC) $(CFLAGS) -Wall -DOTTO_MALLOC_CONF='"$(TEST_CONF)"' -o $@ \
	    tests/conf_test.c tests/ottomalloc_conf.o $(LIBS)

tests/pagesize_test: tests/pagesize_test.c tests/ottomalloc_wrongpage.o
	$(CC) $(CFLAGS) $(OTTO_WRONG_LDFLAGS) -Wall -o $@ \
	    tests/pagesize_test.c tests/ottomalloc_wrongpage.o $(LIBS)

# The library again, with every uninitialised local filled with a garbage
# pattern, so reads of uninitialised variables misbehave reliably.  Option
# M's search also stops at 2^45 there, so on x86_64 (47-bit) and ppc64
# with 4K pages (46-bit: mappings just under 2^46) the kernel maps above
# it, as 48-bit aarch64 kernels do above the normal 2^47 (OTTO FIX #23).
# Compilers without the flag (gcc before 12, DragonFly's 8.3) still build
# it, for the 2^45 cap; make test then says the pattern is missing.
PATTERN_CFLAGS != echo 'int otto_probe;' | $(CC) -ftrivial-auto-var-init=pattern \
		-x c -c -o otto_probe.o - >/dev/null 2>&1 && \
		echo -ftrivial-auto-var-init=pattern; rm -f otto_probe.o
tests/ottomalloc_pattern.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OTTO_CFLAGS) $(TEST_NOCONF) $(PATTERN_CFLAGS) \
	    -DOTTO_VA_MAX_SHIFT=45 \
	    -DOTTO_TEST_HOOKS -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -c ottomalloc.c \
	    -o $@

tests/ottotest_pattern: tests/ottotest.c tests/no_core.h tests/raw_fork.h \
	    tests/ottomalloc_pattern.o
	$(CC) $(CFLAGS) $(A4_CFLAGS) $(SEND_CFLAGS) $(SIGWAIT_CFLAGS) -Wall -o $@ \
	    tests/ottotest.c \
	    tests/ottomalloc_pattern.o \
	    $(LIBS)

# As if the kernel could not refuse to replace a mapping (NetBSD):
# growing a block in place has only an address hint.  And as if built with
# kernel headers that do not know mseal(2) yet (OTTO FIX #48).
tests/ottomalloc_hintonly.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OTTO_CFLAGS) $(TEST_NOCONF) -DOTTO_NO_NOREPLACE \
	    -DOTTO_TEST_OLD_HEADERS \
	    -UOTTO_HAVE_GETENTROPY -DOTTO_TEST_HOOKS -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -c ottomalloc.c \
	    -o $@

tests/ottotest_hintonly: tests/ottotest.c tests/no_core.h tests/raw_fork.h \
	    tests/ottomalloc_hintonly.o
	$(CC) $(CFLAGS) $(A4_CFLAGS) $(SEND_CFLAGS) $(SIGWAIT_CFLAGS) -Wall \
	    -DOTTO_TEST_HINT_ONLY -o $@ tests/ottotest.c \
	    tests/ottomalloc_hintonly.o $(LIBS)

# asked by ottotest when a fork() inside fork() hangs
tests/fork_handler_control: tests/fork_handler_control.c
	$(CC) $(CFLAGS) -Wall -o $@ tests/fork_handler_control.c $(LIBS)

tests/dlclose_test: tests/dlclose_test.c tests/no_core.h libottomalloc.so \
	    tests/libotto_plugin.so tests/libctl_stays.so tests/libctl_goes.so
	$(CC) $(CFLAGS) -Wall -o $@ tests/dlclose_test.c -lpthread

# what a plugin is to dlclose() that has the static library linked in, but was
# not linked with -z nodelete: it goes away
tests/libotto_plugin.so: ottomalloc.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ ottomalloc.o $(LIBS)

# dlclose_test's controls.  The first tries the flag itself, not
# $(NODELETE_LDFLAGS): with a library that lacks the flag by mistake, the test
# must fail, not be skipped.
tests/libctl_stays.so: tests/dlclose_control.c
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -fPIC -Wl,-z,nodelete -o $@ \
	    tests/dlclose_control.c 2>/dev/null || \
	    $(CC) $(CFLAGS) $(LDFLAGS) -shared -fPIC -o $@ \
	    tests/dlclose_control.c
tests/libctl_goes.so: tests/dlclose_control.c
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -fPIC -o $@ tests/dlclose_control.c

tests/dlopen_fork_test: tests/dlopen_fork_test.c
	$(CC) $(CFLAGS) -fno-builtin -Wall -o $@ tests/dlopen_fork_test.c

# tests/suid_check: run by make test as a set-group-ID program
# (tests/check_suid.sh).  tests/suid is the same, for a run as a set-user-ID
# one, by hand, which needs root: see tests/suid.c.
tests/suid tests/suid_check: tests/suid.c ottomalloc.o
	$(CC) $(CFLAGS) -Wall -o $@ tests/suid.c ottomalloc.o $(LIBS)

# Linked as libottomalloc.so is, plus an object that exports a symbol of
# its own, as a toolchain's start-up objects can: check_exports must not
# see it.
tests/libotto_leak.so: ottomalloc.o otto_exports.map otto_exports.sym
	echo 'int otto_export_leak = 1;' | $(CC) $(CFLAGS) -fPIC -x c -c - \
	    -o tests/export_leak.o
	$(CC) $(CFLAGS) $(LDFLAGS) $(HARDEN_LDFLAGS) $(NODELETE_LDFLAGS) \
	    $(OTTO_EXPORT_LDFLAGS) -shared -o $@ ottomalloc.o \
	    tests/export_leak.o $(LIBS)

TESTS =		tests/ottotest tests/ottotest_pattern tests/ottotest_hintonly \
		tests/opts_global \
		tests/conf_test tests/own_names tests/pagesize_test \
		tests/dlclose_test \
		tests/suid_check tests/fork_handler_control \
		tests/dlopen_fork_test

# short runs of make fuzz-nomem's fuzzer under these options
TEST_NOMEM_OPTS = none G CFGSU

test: $(TESTS) libottomalloc.so libottomalloc.a tests/fuzz_ops_plain \
	    tests/fuzz_ops_nomem \
	    tests/libotto_leak.so
	@rc=0; \
	run() { \
	    n=$$1; shift; \
	    if "$$@" > tests/log-$$n.txt 2>&1; then r=0; else r=$$?; fi; \
	    if [ "$$n" = ottotest ]; then cat tests/log-$$n.txt; else \
	    grep -v ' ok$$' tests/log-$$n.txt || true; fi; \
	    [ $$r = 0 ] || { rc=1; echo "*** $$n: exit status $$r;" \
	        "full output in tests/log-$$n.txt"; }; \
	}; \
	run ottotest ./tests/ottotest; \
	if [ -n "$(PATTERN_CFLAGS)" ]; then \
	echo "--- again, uninitialised locals filled with a pattern"; else \
	echo "--- again, with the 2^45 cap only: $(CC) has no -ftrivial-auto-var-init"; fi; \
	run pattern ./tests/ottotest_pattern; \
	echo "--- again, as if mmap could not refuse to replace a mapping"; \
	run hintonly ./tests/ottotest_hintonly; \
	if sh tests/noaslr.sh true; then \
	    echo "--- option M again, without address randomisation"; \
	    run noaslr sh tests/noaslr.sh ./tests/ottotest \
	        -t randmap_range mmap_scattered; \
	else \
	    echo "--- address randomisation cannot be turned off here: run" \
	        "without it skipped"; \
	fi; \
	if ./tests/ottotest -t randmap_range no_such_test >/dev/null 2>&1; then \
	    printf '%-24s FAIL (it passed)\n' runner_unknown_name; rc=1; else \
	    printf '%-24s ok\n' runner_unknown_name; fi; \
	./tests/opts_global || rc=1; \
	./tests/conf_test || rc=1; \
	./tests/own_names || rc=1; \
	sh tests/check_pagesize.sh tests/pagesize_test || rc=1; \
	sh tests/check_suid.sh ./tests/suid_check || rc=1; \
	NM="$(NM)" sh tests/check_exports.sh libottomalloc.so || rc=1; \
	NM="$(NM)" sh tests/check_exports.sh tests/libotto_leak.so \
	    check_exports_leak || rc=1; \
	NM="$(NM)" sh tests/check_build.sh libottomalloc.so libottomalloc.a \
	    $(HARDEN_ON) || rc=1; \
	sh tests/check_install.sh "$(MAKE)" || rc=1; \
	sh tests/check_san_flags.sh || rc=1; \
	sh tests/check_branch.sh libottomalloc.so \
	    "$(CC) $(CFLAGS) $(LDFLAGS)" $(HARDEN_ON) || rc=1; \
	./tests/dlclose_test || rc=1; \
	./tests/dlopen_fork_test || rc=1; \
	sh tests/check_no_static.sh tests/static-tmp || rc=1; \
	early=; \
	if $(CC) $(CFLAGS) -static -o otto_probe_static.out \
	    tests/static_open_probe.c $(LIBS) > /dev/null 2>&1 && \
	    ! (ulimit -c 0; ./otto_probe_static.out) > /dev/null 2>&1; then \
	    early=-DOTTO_TEST_NO_EARLY_ALLOC; \
	    echo "static_test: no allocation from an early constructor:" \
	        "open() crashes there in a static program, whatever the malloc"; \
	fi; \
	rm -f otto_probe_static.out; \
	if why=$$(sh tests/why_no_static.sh "$(CC) $(CFLAGS)" "$(LIBS)"); then \
	echo "static_test: $$why; skipped"; \
	elif $(CC) $(CFLAGS) -Wall $$early -static -o tests/static_test \
	    tests/static_test.c tests/ottomalloc_hooks.o $(LIBS) > tests/log-static-link.txt 2>&1; \
	then run static ./tests/static_test; else \
	rc=1; cat tests/log-static-link.txt; \
	echo "*** tests/static_test could not be built"; fi; \
	$(MAKE) tests/fuzz_ops >/dev/null 2>&1 || \
	    echo "replay: no sanitizer runtime to link tests/fuzz_ops with"; \
	for o in $(TEST_NOMEM_OPTS); do \
	    [ $$o = none ] && v= || v=$$o; \
	    if OTTO_MALLOC_OPTIONS=$$v ./tests/fuzz_ops_nomem -j 2 -t 2 \
	        -o tests/fuzz-crash-nomem-$$o.bin \
	        >tests/log-nomem-$$o.txt 2>&1; \
	    then printf '%-24s ok\n' fuzz_ops_nomem_$$o; \
	    else printf '%-24s FAIL (tests/log-nomem-%s.txt)\n' \
	        fuzz_ops_nomem_$$o $$o; rc=1; fi; \
	done; \
	sh tests/replay.sh tests/fuzz_ops tests/fuzz_ops_plain || rc=1; \
	sh tests/check_noconf.sh tests/ottotest tests/ottotest_pattern \
	    tests/ottotest_hintonly tests/fuzz_ops tests/fuzz_ops_plain \
	    tests/fuzz_ops_nomem \
	    tests/static_test || rc=1; \
	exit $$rc

# --- fuzzing -------------------------------------------------------------
#
#   make fuzz                 built-in random driver under ASan+UBSan,
#                             FUZZ_SECS seconds per option set
#   make fuzz-libfuzzer CC=clang      coverage-guided, needs libFuzzer;
#                             FUZZ_M_SECS with the default options, then
#                             FUZZ_SECS under m (see the target)
#   make fuzz-nomem           make fuzz with mmap(), mprotect() and munmap()
#                             failing now and then, as they do when memory
#                             or the kernel's limit on mappings runs out
#   make tsan                 the threaded driver under ThreadSanitizer,
#                             split as make fuzz-libfuzzer is
#   make msan CC=clang        make fuzz under MemorySanitizer (clang only)
#
# tests/fuzz_ops, _tsan, _msan and _libfuzzer depend on the sources only, not on
# CC: delete them before running with the other compiler, or the old
# binary runs again.
#
# A failing input is saved as tests/fuzz-crash-<options>.bin; replay it
# with: OTTO_MALLOC_OPTIONS=<options> ./tests/fuzz_ops <file>

SAN =		-fsanitize=address,undefined -fno-sanitize-recover=all \
		-fno-omit-frame-pointer
FUZZ_SECS =	30
FUZZ_M_SECS =	20
FUZZ_OPTS =	none C F G J JJ S R U CFGJ "<<<<<<" ">>>>" "++++" "--"

tests/ottomalloc_san.o: $(SRCS)
	$(CC) -O1 -g $(SAN) $(CPPFLAGS) $(OTTO_CFLAGS) $(TEST_NOCONF) \
	    -U_FORTIFY_SOURCE -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -c ottomalloc.c -o $@

tests/fuzz_ops: tests/fuzz_ops.c tests/ottomalloc_san.o
	$(CC) -O1 -g $(SAN) -Wall -o $@ tests/fuzz_ops.c \
	    tests/ottomalloc_san.o $(LIBS)

# Without sanitizers, for the replays where the sanitizer build cannot run
# at all (FreeBSD's gcc ASan refuses a system with ASLR on) or cannot be
# linked (DragonFly's gcc has no sanitizer runtime).
tests/fuzz_ops_plain: tests/fuzz_ops.c tests/ottomalloc_hooks.o
	$(CC) $(CFLAGS) -Wall -o $@ tests/fuzz_ops.c tests/ottomalloc_hooks.o \
	    $(LIBS)

# The same with mmap(), mprotect() and munmap() failing now and then, as
# they do when memory or the kernel's limit on mappings runs out (OTTO FIX
# #49): make fuzz-nomem.  From obsdmalloc.
tests/ottomalloc_nomem.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OTTO_CFLAGS) $(TEST_NOCONF) -DOTTO_TEST_HOOKS \
	    -DOTTO_TEST_NOMEM -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -c ottomalloc.c -o $@
tests/ottomalloc_nomem_san.o: $(SRCS)
	$(CC) -O1 -g $(SAN) $(CPPFLAGS) $(OTTO_CFLAGS) $(TEST_NOCONF) -DOTTO_TEST_HOOKS \
	    -DOTTO_TEST_NOMEM -U_FORTIFY_SOURCE \
	    -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -c ottomalloc.c -o $@
tests/fuzz_ops_nomem: tests/fuzz_ops.c tests/ottomalloc_nomem.o
	$(CC) $(CFLAGS) -Wall -DOTTO_NOMEM -o $@ tests/fuzz_ops.c \
	    tests/ottomalloc_nomem.o $(LIBS)
tests/fuzz_ops_nomem_san: tests/fuzz_ops.c tests/ottomalloc_nomem_san.o
	$(CC) -O1 -g $(SAN) -Wall -DOTTO_NOMEM -o $@ tests/fuzz_ops.c \
	    tests/ottomalloc_nomem_san.o $(LIBS)

fuzz-nomem:
	$(MAKE) fuzz FUZZ_PROG=tests/fuzz_ops_nomem_san

# which fuzzer make fuzz runs, and options to add to every set
FUZZ_PROG =	tests/fuzz_ops
FUZZ_ADD =

fuzz: $(FUZZ_PROG)
	@sh tests/check_noconf.sh $(FUZZ_PROG)
	@rc=0; for o in $(FUZZ_OPTS); do \
	    [ "$$o" = none ] && v= || v=$$o; \
	    v="$${v}$(FUZZ_ADD)"; \
	    for j in 1 4; do \
	        OTTO_MALLOC_OPTIONS="$$v" ./$(FUZZ_PROG) -j $$j \
	            -t $(FUZZ_SECS) -o "tests/fuzz-crash-$$o-j$$j.bin" \
	            || { echo "FAILED: options '$$v', $$j thread(s)"; rc=1; }; \
	    done; \
	done; exit $$rc

# MemorySanitizer (clang only) finds the use of uninitialised variables, which
# ASan does not look for.  Memory from mmap() counts as initialised, so what a
# program reads from a new block is not reported.  From obsdmalloc, which
# measured the following.  -O0: with -O1 clang decides what an uninitialised
# variable holds before MemorySanitizer looks, and OTTO FIX (#6), taken out,
# went unnoticed.  Option M gets five inputs only: the shadow memory grows by
# about 100 MB for each (Linux x86_64), so all other runs are under m.
# abort_on_error: only then does the fuzzer save the input.
MSAN =		-fsanitize=memory -fno-omit-frame-pointer
tests/ottomalloc_msan.o: tests/msan.h $(SRCS)
	$(CC) -O0 -g $(MSAN) $(CPPFLAGS) $(OTTO_CFLAGS) $(TEST_NOCONF) \
	    -U_FORTIFY_SOURCE -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) \
	    -include tests/msan.h -Wno-macro-redefined -c ottomalloc.c -o $@
tests/fuzz_ops_msan: tests/fuzz_ops.c tests/ottomalloc_msan.o
	$(CC) -O0 -g $(MSAN) -Wall -o $@ tests/fuzz_ops.c \
	    tests/ottomalloc_msan.o $(LIBS)

msan: tests/fuzz_ops_msan
	@sh tests/check_noconf.sh tests/fuzz_ops_msan
	MSAN_OPTIONS="abort_on_error=1:$$MSAN_OPTIONS" OTTO_MALLOC_OPTIONS=M \
	    ./tests/fuzz_ops_msan -j 1 -n 5 -o tests/fuzz-crash-msan-M.bin
	MSAN_OPTIONS="abort_on_error=1:$$MSAN_OPTIONS" \
	    $(MAKE) fuzz FUZZ_PROG=tests/fuzz_ops_msan FUZZ_ADD=m

# Data races: the threaded fuzz driver under ThreadSanitizer (clang or gcc);
# TSan exits non-zero on any report.
tests/fuzz_ops_tsan: tests/fuzz_ops.c $(SRCS)
	$(CC) -O1 -g -fsanitize=thread $(CPPFLAGS) $(OTTO_CFLAGS) $(TEST_NOCONF) \
	    -U_FORTIFY_SOURCE -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -o $@ tests/fuzz_ops.c \
	    ottomalloc.c $(LIBS)

# Option M (random placement) only for FUZZ_M_SECS: TSan maps shadow
# memory for every region the program maps and never unmaps it, and
# scattered regions' shadow never merges, so under M the process gains
# about 1,100 mappings a second until vm.max_map_count (65530 on Linux)
# stops TSan's own mmap (ENOMEM, about 50 s in; measured in obsdmalloc,
# whose M is the same code).  The rest of the run is under m; any options
# in OTTO_MALLOC_OPTIONS apply to both parts (M where they turn it on).
# Where M is off by default (GNU/Hurd, NetBSD), both parts run under m.
tsan: tests/fuzz_ops_tsan
	@sh tests/check_noconf.sh tests/fuzz_ops_tsan
	./tests/fuzz_ops_tsan -j 4 -t $(FUZZ_M_SECS)
	OTTO_MALLOC_OPTIONS="$${OTTO_MALLOC_OPTIONS}m" \
	    ./tests/fuzz_ops_tsan -j 4 -t $(FUZZ_SECS)

tests/fuzz_ops_libfuzzer: tests/fuzz_ops.c $(SRCS)
	$(CC) -O1 -g -fsanitize=fuzzer,address,undefined \
	    -fno-sanitize-recover=all $(CPPFLAGS) \
	    $(OTTO_CFLAGS) $(TEST_NOCONF) -U_FORTIFY_SOURCE \
	    -DOTTO_PAGE_SHIFT=$(OTTO_PAGE_SHIFT) -DOTTO_LIBFUZZER -o $@ tests/fuzz_ops.c ottomalloc.c $(LIBS)

# The same split as make tsan, for ASan's shadow: in obsdmalloc, under M,
# RSS grew by about 25 MB per 1,000 inputs and passed libFuzzer's 2 GB
# limit after about 80,000 (75 s); under m, 377 MB after 200,000.
fuzz-libfuzzer: tests/fuzz_ops_libfuzzer
	@sh tests/check_noconf.sh tests/fuzz_ops_libfuzzer
	mkdir -p tests/corpus
	./tests/fuzz_ops_libfuzzer -max_total_time=$(FUZZ_M_SECS) tests/corpus
	OTTO_MALLOC_OPTIONS="$${OTTO_MALLOC_OPTIONS}m" \
	    ./tests/fuzz_ops_libfuzzer -max_total_time=$(FUZZ_SECS) tests/corpus

clean:
	rm -f ottomalloc.o libottomalloc.a libottomalloc.so \
	    tests/ottomalloc_conf.o tests/ottomalloc_wrongpage.o \
	    tests/ottomalloc_san.o tests/ottomalloc_pattern.o tests/ottomalloc_hintonly.o tests/ottomalloc_hooks.o tests/fuzz_ops tests/fuzz_ops_plain tests/fuzz_ops_libfuzzer tests/fuzz_ops_tsan \
	    tests/fuzz_ops_nomem tests/fuzz_ops_nomem_san tests/ottomalloc_nomem.o \
	    tests/ottomalloc_nomem_san.o tests/ottomalloc_msan.o \
	    tests/fuzz_ops_msan tests/log-*.txt tests/static_test \
	    otto_probe_static.out otto_ldprobe.o otto_ldprobe.out otto_entprobe.out \
	    otto_hurdprobe.out otto_sendprobe.out otto_sigwaitprobe.out \
	    otto_exports.map otto_exports.sym otto_ldprobe.map otto_ldprobe.sym \
	    tests/libotto_leak.so tests/export_leak.o tests/ottotest.noaslr \
	    tests/libotto_plugin.so tests/libctl_stays.so tests/libctl_goes.so \
	    tests/entry_marks \
	    $(TESTS) tests/suid tests/suid_setgid $(TEST_CONF)
	rm -f tests/install-tmp/in-use tests/install-tmp/log \
	    tests/install-tmp/bin/cp tests/install-tmp/bin/install \
	    tests/install-tmp/p/lib/libottomalloc.* \
	    tests/install-tmp/p/include/ottomalloc.h
	for d in tests/install-tmp/bin tests/install-tmp/p/include \
	    tests/install-tmp/p/lib tests/install-tmp/p tests/install-tmp; do \
	    if [ -d $$d ]; then rmdir $$d; fi; done

gnu-test:
	$(MAKE) clean
	$(MAKE) test CC=gcc AR=ar NM=nm LDFLAGS="$(LDFLAGS) -fuse-ld=bfd"

llvm-test:
	$(MAKE) clean
	$(MAKE) test CC=clang AR=llvm-ar NM=llvm-nm \
	    LDFLAGS="$(LDFLAGS) -fuse-ld=lld"

.PHONY: all test clean install gnu-test llvm-test fuzz fuzz-nomem \
	fuzz-libfuzzer msan tsan
