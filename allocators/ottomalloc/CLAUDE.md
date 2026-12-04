# ottomalloc: project context

## What this is
- This is the current OpenBSD `malloc.c` (rev 1.303, fetched from the openbsd/src GitHub mirror on 2026-11-28), built as a library that exports only `otto_*` functions (see `ottomalloc.h`). It never replaces the system `malloc`.
- `openbsd/malloc.c` is upstream rev 1.303 **plus ottomalloc's fixes**, each marked `OTTO FIX (#n)`. The owner wants upstream bugs fixed here.
  - The pristine import is the git commit "Import OpenBSD malloc.c rev 1.303, unmodified".
  - `openbsd/patches/ottomalloc-fixes.patch` holds all the malloc.c fixes as one patch against it. Regenerate the patch after every malloc.c change, and check that applying it to the pristine file reproduces the source.
- Porting code stays out of malloc.c. `ottomalloc.c` includes system headers, sets up shims and `#define` renames (`malloc` becomes `otto_malloc`, and so on), then `#include`s `openbsd/malloc.c`, then adds the glue. `compat/` shadows OpenBSD-only headers (`thread_private.h`, `tib.h`, `sys/sysctl.h`).
- To update upstream: take the new malloc.c, apply the patch (drop any fixes upstream has adopted), then run `make test`.
- The fork (github.com/dumas777/Malloc-Implementations-OpenBSD-) contains only this allocator. The 2010 port with 13 security fixes is tagged `ottomalloc-2010-fixed`; its review is `allocators/ottomalloc/SECURITY_REVIEW.md` at that tag (`git show ottomalloc-2010-fixed:allocators/ottomalloc/SECURITY_REVIEW.md`).

## Requirements (from the owner)
- Must build and work on **x86_64 and aarch64**. Other OpenBSD architectures are a stretch goal. FreeBSD 15.1 amd64 is the main target, and Linux (glibc 2.36 or later) must keep working. Cygwin is nice to have. Native Windows is out of scope.
- The code must stay portable. Any architecture-specific optimisation must also be done for aarch64.
- Use **test-driven development**: write or extend tests in `tests/` first, see them fail, then implement. Check new tests by mutation (break the code on purpose and confirm the test fails).
- Fix upstream bugs in this repo, marked `OTTO FIX (#n)`, each with a test.
- Every detected error aborts (upstream behaviour). The 2010 non-fatal `a` option is intentionally gone.

## Design decisions
- **Page size.** malloc.c's compile-time page size must **equal** the kernel's, because it finds a chunk's page by masking the pointer. The Makefile detects it (`pageshift.sh`), cross builds pass `OTTO_PAGE_SHIFT`, and `otto_init()` aborts with a clear message on a mismatch. The valid range is 12 to 16, because chunk sizes are stored in a u_short.
- **Locks.** An array of 32 `pthread_mutex_t`. That is safe because pthread allocating through the system malloc never re-enters this library. A `_Thread_local` bitmask of held locks turns same-thread re-entry (for example from a signal handler) into a "recursive call" abort instead of a deadlock (#8). `pthread_atfork` takes all the locks in order; malloc.c never holds two pool locks at once. Every pool lock goes through `pool_mutex(d)`, which aborts unless `d->mutex` is in range and the pool's own by the read-only pool table, and `otto_malloc_lock()` range-checks too (#15). The child fork handler (`otto_atfork_child`) also discards each pool's unused random bytes, so children don't repeat the parent's choices (#19).
- **Initialisation.** The constructor `otto_init()` only checks the page size, probes `MAP_FIXED_NOREPLACE` and registers the fork handlers. The pools are set up lazily: upstream's entry points are renamed `otto_up_*`, and the exported `otto_*` wrappers call `otto_init_pools()` (`_malloc_init(1)` under `otto_init_lock`, so the library is always in multi-pool mode) on the first allocating call. `otto_free`/`otto_freezero` never initialise. The thread id is a sequential `_Thread_local` counter. Thread cancellation is off during setup and in error reports: malloc.c's `dprintf`/`vdprintf` are wrapped in `ottomalloc.c` (#21).
- **Unload/exit.** The destructor `otto_fini()` takes every lock, flushes the delayed-free lists, and, only if nothing is allocated, releases the region tables, caches (turning caching off), cache arrays and chunk_info pages. The pools stay valid. The pool-descriptor mapping is deliberately kept (about 56 KB per dlopen cycle), because at exit a running thread may still hold a pointer to it. Don't put PROT_NONE guard pages in the library's static data: LeakSanitizer and conservative GCs scan it.
- **`__MAP_NOREPLACE`.** It is `MAP_EXCL` on FreeBSD. On Linux it is `MAP_FIXED_NOREPLACE`, and `MAP_FIXED` is enabled only after a probe shows the kernel refuses to replace a mapping. Elsewhere `MAP_FIXED` is 0, which turns the call into a hint.
- **`MAP_CONCEAL`.** It must be **non-zero**, because malloc.c recognises the conceal pool by `mmap_flag != 0`.
  - FreeBSD: `MAP_NOCORE`.
  - Linux: a private bit that the `otto_mmap()` wrapper strips and turns into `madvise(MADV_DONTDUMP)` (#3).
  - macOS: only a hint.
- **Options.**
  - Sources, in order: the first line of `/etc/ottomalloc.conf` (instead of `sysctl vm.malloc_conf`); `OTTO_MALLOC_OPTIONS`, through a wrapped getenv, ignored when issetugid; then `otto_malloc_options`.
  - The config file is read only if it is a regular file (#4), owned by root or the effective user and not group- or other-writable (#20); it is opened non-blocking. Its first line is the bare option letters, with no `vm.malloc_conf=` prefix (README).
- **PaX MPROTECT (#22).** `otto_mmap()` adds `PROT_MPROTECT(PROT_READ | PROT_WRITE)` where defined (NetBSD fixes the maximum protection at mmap time). Never execute. Only NetBSD can show it.
- **Option `M` (#23, default on; `m` off).** Every `otto_mmap()` with no address asks `otto_randmap()` first: a random page in a 64 MiB window at a random aligned place on the free side of the kernel's mappings (`otto_randmap_setup()`, called from `omalloc_init()`; never this thread's stack, nor the data segment's space; the top of the address space capped at 2^`OTTO_VA_MAX_SHIFT`, 47). The window moves every 256 mappings or after two taken spots; larger mappings go anywhere in the range. `MAP_FIXED | __MAP_NOREPLACE` (plus `MAP_TRYFIXED` where defined, #26), only the exact address accepted, 4 tries, then the kernel's choice. DragonFly ignores plain hints below its own mappings. A fork child starts a new window. `tests/ottotest_pattern` is built with `-DOTTO_VA_MAX_SHIFT=46`, so x86_64 also tests the kernel mapping above the cap. Copied from obsdmalloc's OBM FIX #15.
- **Sealing (#24).** `mimmutable()` is `otto_mimmutable()`, which tells upstream's three calls apart (the options page by address, the pool block because no pool exists yet, the cache arrays). FreeBSD: `PROT_MAX` on all three. Linux 6.10+: `mseal` on the pool block only, because mseal forbids `munmap` and the other two are unmapped on `dlclose()`. A refusal (ENOSYS, EPERM, EACCES) sets `otto_seal_off`; anything else aborts ("mimmutable1 failed"). Fork children never seal. Hook env `OTTO_TEST_SEAL_ERRNO` (test objects only).
- **Cancellation in error reports (#21, #27).** malloc.c's `dprintf`/`vdprintf` are wrapped to turn cancellation off and leave it off: DragonFly acts on a pending request the moment cancellation is enabled again.
- **Threads not ready yet (#28).** In a static program on FreeBSD and DragonFly, `pthread_self()` is NULL until the threads library's own constructor runs, and pthread calls crash before then. `otto_threads_ready()` (true elsewhere) gates every pthread call in the glue: pool and init locks, `pthread_setcancelstate`, and `pthread_atfork`, which `otto_register_atfork_late()` makes on the first pool lock once ready (`otto_atfork_pending`). Don't call pthread functions directly in new glue code. `tests/static_test.c` (in `make test`, skipped where static linking fails) allocates from an early constructor, then forks while another thread allocates, and the child frees that thread's block. Where an early `open()` crashes whatever the malloc (DragonFly with `-lpthread`, `tests/static_open_probe.c`), it is built with `-DOTTO_TEST_NO_EARLY_ALLOC`. Copied from obsdmalloc's OBM FIX #10 and #18.
- **No `MALLOC_STATS`** (`MALLOC_SMALL`): it needs OpenBSD's `RBT_*`, `utrace` and `ktrace`.
- **`otto_malloc_usable_size`** is not in upstream. It validates the pointer the way `free` does, also rejects pointers still in the delayed-free list, and returns the requested size when canaries (`C`) are on. For large blocks it must return exactly what `realloc` keeps when it moves one (`sz - guard`), never the page's slack (#11), and with canaries the request recorded for aligned blocks (#18).
- **Canaries.** Each canary byte is `canary_byte(addr)`, a keyed mix of its address with `mopts.canary_key` (#16), never 0 or junk. Aligned page-sized blocks asked for less record the request in `region_info.req` (+1; 0 = none) and get a canary after it (`REQSIZE()`, #18); `region_info` is 24 bytes, so `MALLOC_INITIAL_REGIONS` is PAGESIZE/32. `orealloc` copies only `datasz` (the request) and `hide_canary()` junks old canary bytes before a block grows in place (#17). `orealloc` rejects pointers into a large block (#13); `recallocarray` with equal sizes validates the block first (#12); in-place growth unmaps pages the kernel put away from the hint (#14).
- **Sync with obsdmalloc.** obsdmalloc (`~/dev/obsdmalloc`, github.com/dumas777/obsdmalloc) is a sibling port of the same malloc.c that replaces the system allocator. #11 to #24 came from its OBM fixes and hardening; #26 was found here and went the other way (OBM FIX #17); SECURITY_REVIEW.md names each source. When either project fixes something in the shared malloc.c code, check the other.
- **`aligned_alloc`** follows C17/C23 and accepts any size (#9).

## Testing
- `make test` runs:
  - the unit suite three times: as built, with `-ftrivial-auto-var-init=pattern` (`tests/ottotest_pattern`), and as if the kernel could not refuse to replace a mapping (`-DOTTO_NO_NOREPLACE`, `tests/ottotest_hintonly`, where `realloc_in_place` accepts a moved block);
  - the config, page-size, export and build checks (`check_build.sh`: no test hooks, stack protector, full RELRO);
  - replays of `tests/regressions/*.bin`.
- `make gnu-test` and `make llvm-test` clean and run `make test` with the GNU and LLVM toolchains. Both must pass. `AR` and `NM` can be overridden.
- The test programs link objects built with `-DOTTO_TEST_HOOKS` (`tests/ottomalloc_hooks.o` and the pattern and hint-only objects): `otto_test_*` hooks that corrupt internals for the tests. The library never has them.
- Every test object reads no options file (`TEST_NOCONF`: `/dev/null/ottomalloc.conf`, which cannot exist): a system file such as `CFGSU` made three unit tests fail.
- Tests that need a mapping at an exact address use `map_at()` (`MAP_FIXED | MAP_EXCL`, `MAP_FIXED_NOREPLACE`, or `MAP_TRYFIXED` and a check), never plain hints: FreeBSD's ASLR ignores hints (`realloc_no_clobber` and `realloc_no_canary_leak_grow` failed there until 2026-12-03, and option M broke `realloc_in_place`).
- The replays run under ASan+UBSan (`tests/fuzz_ops`); where that build cannot run at all (FreeBSD's gcc ASan refuses a system with ASLR on) or cannot be linked (DragonFly's gcc has no sanitizer runtime), `tests/replay.sh` says so and uses `tests/fuzz_ops_plain`.
- `make test` runs each suite build once, with its full output in `tests/log-<build>.txt` (shown without the `ok` lines; a failure names its log). Before 2026-12-03 the pattern and hint-only builds ran twice, the second time silently, so a failure there alone left no trace.
- The runner puts each test in its own process group and reads its output with `poll()`: when the test ends, or 30 s after its deadline, it kills the group and notes any process left behind. A stray child holding the pipe open hung obsdmalloc's `make test` on NetBSD for 71 minutes.
- `conf_test` sets each options file's mode itself (0644 by default): with a group-writable umask the file would be ignored (#20).
- There is no mutation driver here (obsdmalloc has `tests/mutate.py`). Mutation-check by hand: undo each part of a fix, confirm a test fails, restore.
- After any malloc.c change, regenerate `openbsd/patches/ottomalloc-fixes.patch`: keep its header (add an entry for the fix), diff the pristine import (`git show 52e1dda:./openbsd/malloc.c`) against `openbsd/malloc.c` with `--label a/malloc.c --label b/malloc.c`, and check that applying the patch to the pristine file reproduces the source.
- `make fuzz CC=clang` runs the op-sequence fuzzer (`tests/fuzz_ops.c`) under ASan+UBSan for every option set.
- `make fuzz-libfuzzer CC=clang` runs the coverage-guided version.
- `make tsan CC=clang` runs the threaded driver under ThreadSanitizer.
- An input that ever found a bug goes into `tests/regressions/`, named `<what>-<options>-j<threads>.bin`.
- Security findings and their status are in `SECURITY_REVIEW.md`.

## Open items
- `make gnu-test` and `make llvm-test` passed on 2026-12-03 in amd64 VMs: FreeBSD 15.1, NetBSD 11.1 and DragonFly 6.4 (gcc 8.3: no pattern init; no sanitizer runtime there or for NetBSD's pkgsrc clang, so the replays run without sanitizers). Not yet run on aarch64, on musl (needs an arc4random in libc), or on 16K/64K-page kernels. clang and llvm are installed on the LMDE VM; it has no aarch64 cross toolchain or qemu-user.
- `tests/suid.c` is manual and needs root.
- A raw `clone(2)` child runs no fork handler, so it still repeats the parent's random choices (#19).
- Each dlopen/dlclose cycle still leaks the pool descriptors (about 56 KB, 3 mappings: with option M each block lies alone); see Unload/exit above. `dlclose_test` allows 3 per cycle plus a fixed slack.
- #22 (PaX) needs a NetBSD run for its red and green.
