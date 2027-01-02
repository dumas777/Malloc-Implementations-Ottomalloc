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
make fuzz-nomem CC=clang      # the same with mmap() and friends failing now and then
make fuzz-libfuzzer CC=clang  # coverage-guided fuzzing
make tsan CC=clang            # data races under ThreadSanitizer
make msan CC=clang            # uninitialised variables under MemorySanitizer
```

You need a C11 compiler, a make that supports `!=` (BSD make, or GNU make 4.0 or later), and a libc with `arc4random(3)` (the BSDs, macOS, glibc 2.36 or later).  For musl based systems (and glibc before 2.36), build my Arc4random-OpenBSDport repo (arc4random-musl), a port of OpenBSD's arc4random, and point `ARC4RANDOM` at its directory: `make test ARC4RANDOM=$HOME/arc4random-musl`. Its shared library is linked, so `libottomalloc.so` still exports only `otto_*`. Without `ARC4RANDOM` the system's arc4random is used. A C library without `<sys/queue.h>` (musl) gets the few `LIST_*` macros malloc.c needs from `compat/queue/`, which the Makefile adds only then.

The library is compiled for one page size, and that page size must equal the running kernel's. aarch64 kernels use 4 KiB, 16 KiB (for example Raspberry Pi 5 and Apple hardware) or 64 KiB pages. The Makefile detects the build machine's page size. When cross-compiling, pass it: `make OTTO_PAGE_SHIFT=14` (16 KiB). A mismatched build refuses to start.

`libottomalloc.so` stays loaded after `dlclose()`: it is linked with `-Wl,-z,nodelete` where the linker has that flag, because unloading it while another thread is inside `fork()` is not safe. If you link `libottomalloc.a` into a plugin of your own that programs load and unload, link the plugin with that flag too.

## Options

The option letters are OpenBSD's ([malloc(3)](https://man.openbsd.org/malloc.3)). These are all of them; each letter's lowercase form turns it off again (`j` lowers the junk level by one, and `s` undoes all of `S`). The letters are applied in order, so a later one wins.

| Letter | Default | Effect |
|---|---|---|
| `C` | off | Canaries: bytes after each chunk, checked when it is freed. |
| `F` | off | Free checks: freed chunks waiting for reuse are checked for double frees and writes after free. Also turns on `U`. |
| `G` | off | Guard pages: each allocation of a page or more is followed by an inaccessible page. |
| `J` | level 1 | More junk filling: raises the junk level by one, up to 2 (see below). |
| `M` | on | Random placement of the allocator's mappings (ottomalloc's own letter: see below). Off by default on GNU/Hurd and NetBSD. |
| `R` | off | `realloc()` always moves the block, even when it would fit where it is. |
| `S` | off | Security auditing: `CFGJ` and no page cache. |
| `U` | off | Freed pages kept in the page cache are made inaccessible, so a use after free of them crashes. |
| `X` | off | Abort when out of memory, instead of returning NULL. |
| `>` / `<` | 64 pages | Double or halve the page cache (at most 256 pages; `<` can bring it to 0). |
| `+` / `-` | 8 pools | Double or halve the number of pools (2 to 32). |

There are three junk levels:

| Level | Set by | Effect |
|---|---|---|
| 0 | `j` | No junk is written or checked. |
| 1 | the default | A few 8-byte junk words are spread over freed memory, within its first page, and checked before the memory is reused. Only chunks smaller than 64 bytes are filled completely. |
| 2 | `J`, `S` | All of a freed chunk or cached page is filled and checked, and new blocks of more than half a page are filled too. |

The default is already level 1 and 2 is the highest, so `JJ` does the same as `J`; a second `J` only matters after a `j`. With `U` or `F`, freed pages in the page cache are made inaccessible instead of filled with junk.

`S` is meant for auditing a program, not for everyday use. With no page cache, every freed page goes back to the kernel at once and the next allocation maps it afresh, so a large program keeps many more mappings, and where the kernel scatters them each needs page tables of its own, which cannot be paged out. Measured with obsdmalloc (the same allocator as the system's malloc) and Firefox on FreeBSD 15.1 with `vm.cluster_anon=0` (anonymous mappings not clustered): 217,000 mappings and 680 MB of page tables under `S`, against 23,000 and 76 MB with the system's malloc; under memory pressure the kernel then killed Firefox. With the default `vm.cluster_anon=1`, `S` needed 65 MB. For daily use, choose letters such as `CFGJU` instead.

One letter is ottomalloc's own, not OpenBSD's:
- `M`/`m`: random placement of the allocator's mappings, on by default (except on GNU/Hurd, whose kernel keeps a process's page tables until it exits: there `M` could fill the kernel's own memory map and hang the system; and on NetBSD, whose amd64 kernel panicked freeing the page tables of a process that had used it; `M` still turns it on, at that risk). OpenBSD's kernel puts every `mmap()` at a random address; Linux and the other BSDs randomise only where the mapping area starts and then pack mappings next to each other, so an overflow off the end of one large block runs into the next, and one leaked address gives away the others. With `M`, ottomalloc picks random addresses itself, never in the space kept for the stack or the data segment. `m` turns it off; when no random address can be had, the kernel places the mapping, so allocations never fail for want of one.

They are read in this order, later ones adding to earlier ones:
1. the first line of `/etc/ottomalloc.conf` (OpenBSD: the `vm.malloc_conf` sysctl),
2. `OTTO_MALLOC_OPTIONS`, which is ignored in set-user-ID and set-group-ID programs (`MALLOC_OPTIONS` is left to the system allocator). Such a program also empties it, so that the programs it runs do not see it,
3. `const char *const otto_malloc_options = "...";` defined in the program.

Every detected error is fatal: the library prints a diagnostic and calls `abort()`.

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

The file is used only if it is a regular file, owned by root (or by the program's own effective user), and not writable by group or others. Otherwise it is ignored, because anyone who could write it could weaken every program, set-user-ID ones included, and every program says so on stderr. The same happens in a container or sandbox whose user namespace does not map root: the file seems to belong to "nobody" there. A line of more than 64 letters is cut after the 64th, with a warning.

Every program must be able to read the file. One that cannot (because of its mode, or because SELinux or another security module denies it, as for confined domains such as `container_t` on Fedora) prints `cannot read /etc/ottomalloc.conf (error N); its options are not in effect` and runs without them. A set-user-ID or set-group-ID program that cannot read it uses `S` instead, so that nobody can turn protections off for it with a limit on open files. Keep the file's default SELinux label (`etc_t`, which `restorecon /etc/ottomalloc.conf` restores), and check any confined service you rely on. A missing file prints nothing.

## Acknowledgements

Special thanks to:

- **[Emery Berger](http://www.cs.umass.edu/~emery)**, whose [Malloc-Implementations](https://github.com/emeryberger/Malloc-Implementations) collection this fork started from, including the original ottomalloc port.
- **Otto Moerbeek**, who wrote most of OpenBSD's malloc, the allocator this library packages (hence the name). The other copyright holders named in `malloc.c` contributed too: Matthew Dempsky, Damien Miller, and Poul-Henning Kamp, whose phkmalloc it grew out of.

## License

ISC, the license of the OpenBSD code it is built from: see [LICENSE](LICENSE). One file has other terms, stated at its top: [`compat/queue/sys/queue.h`](allocators/ottomalloc/compat/queue/sys/queue.h), the list macros used where the C library has no `<sys/queue.h>`, is under the University of California's 3-clause BSD license.

The license covers the files in this repository now. The other allocators in its git history, from the collection it was forked from, have their own terms.

## History

This repository is a fork of [emeryberger/Malloc-Implementations](https://github.com/emeryberger/Malloc-Implementations), trimmed to ottomalloc. The previous 2010-era port (OpenBSD `malloc.c` rev 1.124) and its security fixes are tagged `ottomalloc-2010-fixed`.
