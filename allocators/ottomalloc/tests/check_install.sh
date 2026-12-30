#!/bin/sh
# "make install" must put a new library in place of the old one, never
# write into the old file: running programs have that file mapped and
# crash when it changes.  If it is stopped half way (a full disk), the old
# library must still be there, whole.
#   check_install.sh <make>
# Installs below tests/install-tmp (removed by "make clean").  The second
# name (hard link) of the old file stands for the programs that still use
# it.  From obsdmalloc, but for the part about stopping.
make=$1 so=libottomalloc.so
t=tests/install-tmp
d=$(pwd)/$t
rc=0
bad() { echo "check_install: $*"; rc=1; }
old() { [ "$(head -n 1 "$1" 2>/dev/null | tr -d '\0')" = "the old library" ]; }

mkdir -p $t/p/lib $t/bin || exit 1
rm -f $t/in-use $t/p/lib/libottomalloc.*
echo "the old library" > "$d/p/lib/$so" &&
    ln "$d/p/lib/$so" "$d/in-use" || exit 1

# a cp and an install that stop after 4 KB of the library
for c in cp install; do
	cat > $t/bin/$c <<'END' && chmod 755 $t/bin/$c || exit 1
#!/bin/sh
for to; do :; done
case " $* " in
*" libottomalloc.so "*)
	[ -d "$to" ] && to=$to/libottomalloc.so
	rm -f "$to"
	dd if=libottomalloc.so of="$to" bs=1024 count=4 2>/dev/null
	echo "stopped half way"
	exit 1;;
esac
PATH=${PATH#*:}
exec "${0##*/}" "$@"
END
done
if (PATH=$d/bin:$PATH; export PATH
    $make install DESTDIR="$d" PREFIX=/p) > "$d/log" 2>&1; then
	bad "make install did not notice that the copy failed"
elif ! grep "stopped half way" "$d/log" > /dev/null; then
	cat "$d/log"; bad "make install failed before it came to the library"
fi
old "$d/p/lib/$so" || bad "stopped half way, it left no usable library"

$make install DESTDIR="$d" PREFIX=/p > "$d/log" 2>&1 ||
    { cat "$d/log"; bad "make install failed"; }

old "$d/in-use" ||
    bad "the old library was overwritten in place: programs using it crash"
cmp $so "$d/p/lib/$so" || bad "the installed library differs from the built one"
[ -x "$d/p/lib/$so" ] || bad "the installed library is not executable"
[ ! -e "$d/p/lib/$so.new" ] || bad "a temporary file was left behind"
[ $rc = 0 ] && printf '%-24s ok\n' check_install
exit $rc
