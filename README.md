# ottomalloc

The current OpenBSD `malloc(3)` (Otto Moerbeek's allocator), packaged as a library for other systems. It runs **alongside** the system allocator: it exports `otto_malloc()`, `otto_free()` and friends, and never replaces `malloc`.

- Source: [`allocators/ottomalloc`](allocators/ottomalloc). Upstream `lib/libc/stdlib/malloc.c` is in `openbsd/malloc.c`, with bug fixes marked `OTTO FIX (#n)`. The same fixes are in [`openbsd/patches/ottomalloc-fixes.patch`](allocators/ottomalloc/openbsd/patches/ottomalloc-fixes.patch) against the pristine upstream file. All porting code is in `ottomalloc.c` and `compat/`.
- Security: [`SECURITY_REVIEW.md`](allocators/ottomalloc/SECURITY_REVIEW.md) lists the findings and fixes, and describes how the code was tested.
- API: [`ottomalloc.h`](allocators/ottomalloc/ottomalloc.h).
- Targets: FreeBSD and Linux on x86_64 and aarch64. Other OpenBSD architectures, macOS and NetBSD are best-effort.

## Build

```sh
cd allocators/ottomalloc
make            # libottomalloc.a, libottomalloc.so
make test                     # unit tests, regression replays
make gnu-test                 # clean, then test with gcc and GNU binutils
make llvm-test                # clean, then test with clang and LLVM tools
make install                  # PREFIX=/usr/local, DESTDIR
make fuzz CC=clang            # op-sequence fuzzer under ASan+UBSan
make fuzz-libfuzzer CC=clang  # coverage-guided fuzzing
make tsan CC=clang            # data races under ThreadSanitizer
```

You need a C11 compiler, a make that supports `!=` (BSD make, or GNU make 4.0 or later), and a libc with `arc4random(3)` (the BSDs, macOS, glibc 2.36 or later).  For musl based systems (and glibc before 2.36), build my Arc4random-OpenBSDport repo (arc4random-musl), a port of OpenBSD's arc4random, and point `ARC4RANDOM` at its directory: `make test ARC4RANDOM=$HOME/arc4random-musl`. Its shared library is linked, so `libottomalloc.so` still exports only `otto_*`. Without `ARC4RANDOM` the system's arc4random is used. A C library without `<sys/queue.h>` (musl) gets the few `LIST_*` macros malloc.c needs from `compat/queue/`, which the Makefile adds only then.

The library is compiled for one page size, and that page size must equal the running kernel's. aarch64 kernels use 4 KiB, 16 KiB (for example Raspberry Pi 5 and Apple hardware) or 64 KiB pages. The Makefile detects the build machine's page size. When cross-compiling, pass it: `make OTTO_PAGE_SHIFT=14` (16 KiB). A mismatched build refuses to start.

## Options

The option letters are OpenBSD's (see its `malloc(3)`), read from:
1. the first line of `/etc/ottomalloc.conf` (OpenBSD: the `vm.malloc_conf` sysctl),
2. `OTTO_MALLOC_OPTIONS`, which is ignored in set-user-ID and set-group-ID programs (`MALLOC_OPTIONS` is left to the system allocator),
3. `const char *const otto_malloc_options = "...";` defined in the program.

Every detected error is fatal: the library prints a diagnostic and calls `abort()`.

One letter is ottomalloc's own: `M` (on by default) puts every mapping the allocator makes at a random address, as OpenBSD's kernel does for every `mmap()`; Linux and FreeBSD pack mappings together, so an overflow off the end of one large block runs into the next. `m` turns it off.

### The options file

`/etc/ottomalloc.conf` sets options for every program that uses ottomalloc. It takes the place of OpenBSD's `vm.malloc_conf` sysctl, but its format is simpler: the first line is just the option letters, exactly as you would write them in `OTTO_MALLOC_OPTIONS`. There is no `vm.malloc_conf=` prefix and no `KEY=value` syntax, and any lines after the first are ignored.

For example, to turn on canaries, guard pages and more junk filling for everything (as root):

```sh
printf 'CGJ\n' > /etc/ottomalloc.conf
chown root /etc/ottomalloc.conf
chmod 644 /etc/ottomalloc.conf
```

The file then contains this one line:

```
CGJ
```

Written OpenBSD's way (`vm.malloc_conf=CGJ`), the letters after `=` still take effect, but every program prints a "malloc() warning: unknown char in MALLOC_OPTIONS" line for each of the other characters. (Two of them are option letters: `c`, which `C` overrides here, and `f`, which is the default anyway.)

The file is used only if it is a regular file, owned by root (or by the program's own effective user), and not writable by group or others. Otherwise it is silently ignored, because anyone who could write it could weaken every program, set-user-ID ones included.

Every program must be able to read the file. One that cannot (because of its mode, or because SELinux or another security module denies it, as for confined domains such as `container_t` on Fedora) prints `cannot read /etc/ottomalloc.conf (error N); its options are not in effect` and runs without them. Keep the file's default SELinux label (`etc_t`, which `restorecon /etc/ottomalloc.conf` restores), and check any confined service you rely on. A missing file prints nothing.

## Acknowledgements

Special thanks to:

- **[Emery Berger](http://www.cs.umass.edu/~emery)**, whose [Malloc-Implementations](https://github.com/emeryberger/Malloc-Implementations) collection this fork started from, including the original ottomalloc port.
- **Otto Moerbeek**, who wrote most of OpenBSD's malloc, the allocator this library packages (hence the name). The other copyright holders named in `malloc.c` contributed too: Matthew Dempsky, Damien Miller, and Poul-Henning Kamp, whose phkmalloc it grew out of.

## History

This repository is a fork of [emeryberger/Malloc-Implementations](https://github.com/emeryberger/Malloc-Implementations), trimmed to ottomalloc. The previous 2010-era port (OpenBSD `malloc.c` rev 1.124) and its security fixes are tagged `ottomalloc-2010-fixed`.
