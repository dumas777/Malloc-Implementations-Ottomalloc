#!/bin/sh
# Checks on the library as installed:
#  - no test hooks (otto_test_*): they read and change internals;
#  - its messages use nothing of stdio (printf and its relatives), which takes
#    locks and may allocate: an error found inside fork() hung on Solaris;
#  - built with stack protection, unless the build turned it off
#    (HARDEN_CFLAGS empty): it must call __stack_chk_fail;
#  - linked with full RELRO (-z relro -z now): BIND_NOW in its dynamic
#    section, unless hardening is off.
#   check_build.sh <lib.so> <lib.a> <expect hardening: 1 or 0>
# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e).  A tool the caller named (NM) keeps the one it
# meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
so=$1
a=$2
hard=${3:-1}
NM=${NM:-nm}
rc=0

if $NM "$a" 2>/dev/null | grep -q 'otto_test_' ||
    $NM "$so" 2>/dev/null | grep -q 'otto_test_'; then
	printf '%-24s FAIL\n' check_no_test_hooks
	$NM "$a" "$so" 2>/dev/null | grep 'otto_test_' | sed 's/^/    /' | head -5
	rc=1
else
	printf '%-24s ok\n' check_no_test_hooks
fi

want=__stack_chk_fail
undef=$($NM -P -g -D "$so" 2>/dev/null |
    awk '$2 == "U" { sub(/@.*/, "", $1); print $1 }')
if [ -z "$undef" ]; then
	# Mach-O (Darwin) has no dynamic symbol table for -D to
	# read, and names C symbols with a leading underscore.
	want=_$want
	undef=$($NM -P -g "$so" 2>/dev/null |
	    awk '$2 == "U" { print $1 }')
fi

stdio=$(printf '%s\n' "$undef" | grep -e printf -e puts -e fopen -e fdopen \
    -e fwrite)
if [ -z "$undef" ] || [ -n "$stdio" ]; then
	printf '%-24s FAIL\n' check_no_stdio
	if [ -z "$undef" ]; then
		echo "    $NM shows nothing that $so needs"
	else
		echo "    $so uses" $stdio
	fi
	rc=1
else
	printf '%-24s ok\n' check_no_stdio
fi

if [ "$hard" = 1 ]; then
	if printf '%s\n' "$undef" | grep -q "^$want\$"; then
		printf '%-24s ok\n' check_stack_protector
	else
		printf '%-24s FAIL\n' check_stack_protector
		echo "    $so does not call __stack_chk_fail"
		rc=1
	fi
	# readelf is in binutils and LLVM (llvm-readelf); either works
	READELF=${READELF:-readelf}
	if ! command -v "$READELF" >/dev/null 2>&1; then
		printf '%-24s skipped (no %s)\n' check_relro_now "$READELF"
	elif $READELF -d "$so" 2>/dev/null | grep -q -e 'BIND_NOW' \
	    -e 'FLAGS.*NOW'; then
		printf '%-24s ok\n' check_relro_now
	else
		printf '%-24s FAIL\n' check_relro_now
		echo "    $so was not linked with -z now"
		rc=1
	fi
fi
exit $rc
