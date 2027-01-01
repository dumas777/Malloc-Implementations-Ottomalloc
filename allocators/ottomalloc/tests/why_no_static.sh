#!/bin/sh
# tests/static_test, the test program linked with -static, could not be
# built or does not run.  If this system is the reason, say why in one line
# and exit with 0.  Otherwise exit with 1: the mistake is ours.
#   why_no_static.sh "<compiler and flags>" "<libraries>"
# What it builds is otto_probe_static.out, which make clean removes.
why=
if ! echo 'int main(void) { return 0; }' | $1 -static -x c \
    -o otto_probe_static.out - $2 >/dev/null 2>&1; then
	why="no static C library for this compiler"
elif ! (ulimit -c 0; ./otto_probe_static.out) >/dev/null 2>&1; then
	why="static programs from this compiler do not run here"
fi
[ -n "$why" ] && echo "$why"
