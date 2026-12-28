#!/bin/sh
# The test programs and fuzzers must not read the machine's options file:
# its options would be added, unseen, to every set being tested.  Each is
# built with a path that cannot exist (the Makefile's TEST_NOCONF), and
# that path must be in the program.  Until 2026-12-27 the fuzzers and the
# replays read /etc/ottomalloc.conf (found in obsdmalloc).
#   check_noconf.sh <program> [...]		prints failures, and one "ok"
# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e).
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
rc=0
for prog in "$@"; do
	[ -f "$prog" ] || continue		# not built on this system
	# one string to a line: grep need not read binary files (Solaris'
	# POSIX one found nothing past the first bytes: every program failed)
	if ! LC_ALL=C tr '\000' '\n' < "$prog" |
	    LC_ALL=C grep -q -e '/dev/null/ottomalloc[.]conf'; then
		[ $rc = 1 ] || printf '%-24s FAIL\n' check_noconf
		echo "    $prog reads the system's options file:" \
		    "delete it and run make again (TEST_NOCONF in the Makefile)"
		rc=1
	fi
done
[ $rc = 1 ] || printf '%-24s ok\n' check_noconf
exit $rc
