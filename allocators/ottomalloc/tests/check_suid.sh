#!/bin/sh
# tests/suid.c is a manual test: it means something only when run
# set-user-ID with OTTO_MALLOC_OPTIONS=X.  Run any other way, it must say
# the run is invalid (exit 2), never "ok".  This runs it the wrong ways.
# From obsdmalloc.
#   check_suid.sh <tests/suid built normally, not set-user-ID>

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r).
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
prog=$1
ulimit -c 0
rc=0

# name, the reason it must give, then the environment to run with ("-u
# NAME": without it)
check() {
	name=$1
	why=$2
	shift 2
	# POSIX env has no -u, nor has illumos': unset it in the subshell
	if [ "$1" = -u ]; then
		out=$(unset "$2"; shift 2; env "$@" "$prog" 2>&1)
	else
		out=$(env "$@" "$prog" 2>&1)
	fi
	st=$?
	if [ "$st" -eq 2 ] && echo "$out" | grep -q "INVALID: $why"; then
		printf '%-24s ok\n' "$name"
	else
		printf '%-24s FAIL\n' "$name"
		echo "    exit status $st, output: $out"
		rc=1
	fi
}

# not set-user-ID: X is honoured, so it would abort (or, without the
# check, a reader might take an abort for the test's verdict)
check suid_not_setuid "not set-user-ID" OTTO_MALLOC_OPTIONS=X
# X missing: the allocation fails either way, proving nothing
check suid_without_x "run with OTTO_MALLOC_OPTIONS=X" -u OTTO_MALLOC_OPTIONS
check suid_other_opts "run with OTTO_MALLOC_OPTIONS=X" OTTO_MALLOC_OPTIONS=J
exit $rc
