#!/bin/sh
# Replay fuzzer inputs that once found bugs.  File names end in
# -<options>-j<threads>.bin, "none" meaning no options.
# A second argument is a fuzzer built without sanitizers, used when the
# first cannot run at all (FreeBSD's gcc ASan refuses to run with ASLR on;
# DragonFly's gcc cannot link it, so it does not exist).
fuzz=${1:-tests/fuzz_ops}
rc=0
ulimit -c 0
if [ -n "$2" ] && ! "$fuzz" /dev/null >/dev/null 2>&1; then
	echo "replay: $fuzz cannot run here; replaying with $2 (no sanitizers)"
	fuzz=$2
fi
for f in tests/regressions/*.bin; do
	[ -f "$f" ] || continue
	base=${f##*/}
	o=${base%-j*.bin}
	o=${o##*-}
	[ "$o" = none ] && o=
	if OTTO_MALLOC_OPTIONS="$o" "$fuzz" "$f" >/dev/null 2>&1; then
		printf '%-24s ok\n' "replay ${base%.bin}"
	else
		printf '%-24s FAIL\n' "replay ${base%.bin}"
		rc=1
	fi
done
exit $rc
