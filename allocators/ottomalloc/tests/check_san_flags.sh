#!/bin/sh
# UBSan prints an error and goes on, and the fuzzer then passes, unless the
# compiler was told -fno-sanitize-recover=all (make fuzz-libfuzzer was built
# without it until 2026-12-30).  Every use of UBSan in the Makefile needs it,
# or the variant that traps.
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
goes_on=$(sed -e ':a' -e '/\\$/{' -e 'N' -e 's/\\\n//' -e 'ba' -e '}' Makefile |
    grep '^[^#]*-fsanitize=[a-z,-]*undefined' |
    grep -v 'fno-sanitize-recover=all' | grep -v 'undefined-trap-on-error')
[ -z "$goes_on" ] && { printf '%-24s ok\n' check_san_flags; exit 0; }
printf '%-24s FAIL\n' check_san_flags
echo "    an error of UBSan would not fail this: $goes_on"
exit 1
