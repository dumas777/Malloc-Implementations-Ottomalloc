#!/bin/sh
# A library built for a different page size than the running kernel's must
# refuse to start (abort with a clear message) rather than corrupt memory.
# POSIX utilities first (Solaris' /usr/bin/grep is older).
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
prog=${1:-tests/pagesize_test}
ulimit -c 0

out=$("$prog" 2>&1)
rc=$?
# 134 = 128 + SIGABRT; ksh (Solaris' sh) reports 262 = 256 + SIGABRT
if { [ "$rc" -eq 134 ] || [ "$rc" -eq 262 ]; } &&
    echo "$out" | grep -q 'OTTO_PAGE_SHIFT'; then
	printf '%-24s ok\n' check_pagesize
	exit 0
fi
printf '%-24s FAIL\n' check_pagesize
echo "    exit status $rc, output: $out"
exit 1
