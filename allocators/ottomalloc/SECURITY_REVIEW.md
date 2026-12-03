# ottomalloc security review

**Scope:** the current port. That is OpenBSD `lib/libc/stdlib/malloc.c` rev 1.303 (`openbsd/malloc.c`) plus everything ottomalloc adds: `ottomalloc.c`, `compat/`, the build and the API in `ottomalloc.h`.
**Date:** 2026-11-28; fixes #12 to #21 and the build hardening below added on 2026-11-30, and #22 to #24 on 2026-12-03, ported from obsdmalloc (a sibling port of the same `malloc.c` that replaces the system allocator).
**Tested on:** Linux x86_64 (glibc 2.41, gcc 14, clang 19). FreeBSD and aarch64 have been reviewed for portability but not run.
**Earlier review:** the 2010-based port is covered in this file's version at the `ottomalloc-2010-fixed` tag (`git show ottomalloc-2010-fixed:allocators/ottomalloc/SECURITY_REVIEW.md`).

## Method

| What | How |
|------|-----|
| Unit tests | `tests/ottotest.c`, each test in a fresh process with its own options. `make test` runs them three times: as built; with every uninitialised local filled with a garbage pattern (`-ftrivial-auto-var-init=pattern`); and as if the kernel could not refuse to replace a mapping (`-DOTTO_NO_NOREPLACE`, the NetBSD and Cygwin path). The test programs link objects built with test hooks (`-DOTTO_TEST_HOOKS`) that corrupt internals on purpose; the library has none (`check_build.sh`). Every fix below was written test-first: the test failed before the fix and passes after it. |
| Mutation checks | Protections were broken on purpose to confirm the tests catch it: locks, fork handlers, in-place realloc clobbering, canary-aware usable size, the option variable name, delayed-free checks. Five planted allocator bugs were used to check the fuzzer. Each of #12 to #24 was mutation-checked by hand: every part of each fix was undone in turn, and a test failed each time (where one didn't, a test was added). |
| Fuzzing | `tests/fuzz_ops.c` reads its input as a sequence of allocator operations and checks every result against a shadow model: contents, alignment, overlap, zeroing, usable size. It runs under ASan+UBSan with a built-in random driver (1 and 4 threads, cross-thread hand-off) and with coverage-guided libFuzzer, across option sets. Inputs that found bugs are replayed by `make test` (`tests/regressions/`). |
| Build matrix | gcc and clang at -O0, -O2, -O3 and -Os, plus LTO, all passing `make test`. The unit suite also ran under ASan+UBSan and TSan, and the threaded fuzzer under TSan (`make tsan`). Strict warnings, and `clang --analyze`. |
| Integration | Shared and static linking, a dlopen/dlclose leak budget (`tests/dlclose_test.c`), allocation from destructors after the library's own and exit while threads allocate, LD_PRELOAD of the `.so`, dlopen/dlclose then fork, C++ global `new`/`delete`, 48 threads plus 6000 short-lived ones (10.8M ops), fork, vfork and posix_spawn storms, signals, `ulimit -v` exhaustion, huge and overflowing sizes, RSS and mapping-count leak checks, and option handling. |
| Build | `make gnu-test` (gcc, ar, nm, ld.bfd) and `make llvm-test` (clang, llvm-ar, llvm-nm, lld). `check_build.sh` checks the installed library for test hooks, stack protection and full RELRO. |
| Manual review | The glue code in full. In upstream: the code each fix touches, the size and overflow arithmetic, option parsing and pool limits. |

## Findings

"Upstream" means the bug is in OpenBSD's code. "Port" means it is in what ottomalloc adds. Every fix is marked `OTTO FIX (#n)` in the source, and the upstream ones are in `openbsd/patches/ottomalloc-fixes.patch`.

| # | Where | Severity | Problem | Found by | Status |
|---|-------|----------|---------|----------|--------|
| 1 | upstream | Low | `posix_memalign`/`aligned_alloc` record a size rounded up for alignment, so `recallocarray` rejects the correct old size and aborts. With canaries on, aligned chunks also had no overflow canary. | fuzzing | Fixed |
| 2 | upstream | **Medium** | With default options a double free inside the delayed-free window is caught only 1 time in 16. If the chunk is handed out again in between, it is never caught, and two callers end up owning the same memory. `realloc` of a just-freed chunk can hand it back as live. | 2010 review, then a test | Fixed |
| 3 | port | Low | On Linux, `malloc_conceal` memory appeared in core dumps; OpenBSD's `MAP_CONCEAL` keeps it out. | review | Fixed (`MADV_DONTDUMP`) |
| 4 | port | Low | A FIFO or device at `/etc/ottomalloc.conf` would hang every program that uses the library at startup. Only root can create it. | review | Fixed |
| 5 | upstream | Low | After `realloc` shrinks a large block in place, which keeps the old recorded size, `recallocarray` rejects the new, correct size and aborts. | fuzzing | Fixed |
| 6 | upstream | **Medium** | `unmap()`: with the big page cache shrunk below 4 slots (options `<<<<<` and `<<<<<<`), the slot index is used uninitialised. Freeing a block of 33 to 512 pages then reads and writes `bigcache[]` out of bounds. | gcc warning, then pattern-init build | Fixed |
| 7 | upstream | Info | An `mprotect` failure message printed the wrong pointer, which could be unset. | gcc warning | Fixed |
| 8 | port | Low | Re-entering malloc on the same thread (from a signal handler) deadlocked silently, because the lock is taken before upstream's recursion check. It now aborts with "recursive call". | integration test | Fixed |
| 9 | upstream | Low (compat) | `aligned_alloc` refused sizes that are not a multiple of the alignment. That is C11; C17 and C23 and glibc accept any size. | integration test | Fixed |
| 10 | upstream | Info | `findpool()` reads the caller's pool's `func` field after dropping that pool's lock: a data race. Only the function name in error messages is affected. | TSan on the threaded fuzzer | Fixed |
| 11 | port | **Medium** | `otto_malloc_usable_size` reported more than `realloc` keeps. For large blocks it returned the page-rounded size; for blocks placed at a page's end, the room up to the page's end. But `realloc` copies only the recorded size when it moves a block, so a program that used every usable byte lost the tail. SQLite sizes its arrays this way. In obsdmalloc, which has the same code, it lost its final `OP_Halt` and Firefox crashed. It now reports exactly what `realloc` keeps. | Firefox crash in obsdmalloc; tests `usable_realloc*` | Fixed |
| 12 | upstream | Low | `recallocarray(p, n, n, size)` (old size equal to new size) returned `p` before any check. A freed or never-allocated pointer came back as live, and a freed large block could then be handed out a second time. | obsdmalloc's review (OBM 6) | Fixed (tests `recallocarray_same_*`) |
| 13 | upstream | Low | `realloc()` of a pointer into the middle of a large block was accepted, although `free()` rejects it. The data slid, bytes past the block were read, and the interior pointer could come back as live. | obsdmalloc's review (OBM 8) | Fixed (tests `realloc_large_interior_*`) |
| 14 | upstream | Low | Growing a large block in place maps the pages after it. Where the kernel has no flag that refuses to replace a mapping (NetBSD, Cygwin), the address is only a hint; when something was already mapped there, the kernel put the pages elsewhere and they were never unmapped, leaking address space on every such `realloc`. `make test` now also runs the suite built as if on such a kernel (`tests/ottotest_hintonly`, `-DOTTO_NO_NOREPLACE`). | obsdmalloc's review (OBM 1) | Fixed (test `realloc_hint_no_leak`, in `tests/ottotest_hintonly`) |
| 15 | upstream | Low (hardening) | Each pool's lock index (`d->mutex`) lives in its writable descriptor, and nothing checked it. A corrupted index locked a mutex out of bounds (or crashed), or, if valid but another pool's, made two pools share a lock. It must now be in range and the pool's own, checked against the read-only pool table; the lock function also range-checks. The tests corrupt it through hooks compiled only into the test objects (`-DOTTO_TEST_HOOKS`). | obsdmalloc's review (OBM 3) | Fixed (tests `pool_index_*`, `lock_index_range`) |
| 16 | upstream | **Medium** (hardening) | With canaries (`C`), every canary byte held the same per-process random value. An overflow that writes that value passes the check everywhere: either one blind guess (1 in 256), or canary bytes copied from a neighbouring chunk or read back from memory. Canary bytes now depend on their own address and a secret key kept in the read-only options. The bytes still avoid 0 and the junk values, as upstream does. | obsdmalloc's review (OBM 2) | Fixed (tests `canary_copy_small`, `canary_copy_large`, `canary_uniform_overwrite`) |
| 17 | upstream | Info | With canaries, `realloc` copied the old chunk's canary bytes into the new block, and growing a block in place, within its bucket or within its pages left them readable. Readable canary bytes help forge an overflow that keeps them. Only the requested bytes are copied now, and old canary bytes are overwritten with junk before they could become data. | obsdmalloc's review (OBM 9) | Fixed (tests `realloc_no_canary_leak*`) |
| 18 | upstream | Low | Aligned blocks between half a page and a page, and smaller requests with a page alignment or more, are laid out as a whole page from its start. Only the page was recorded, so with canaries the slack after the request was never checked. Each region entry now records the requested size of such a block. The block gets a canary after the request, and `free`, `freezero`, `realloc`, `recallocarray` and `malloc_usable_size` use the true size. | obsdmalloc's review (OBM 7) | Fixed (tests `aligned_canary_*`, `aligned_sizes_nocanary`) |
| 19 | upstream | **Medium** | **Fork children repeated their parent's random choices.** Each pool keeps a batch of up to 31 unused random bytes in its descriptor, which `fork` copies, so every child began by making its parent's next choices (chunk slots, delayed-free slots, cache picks): sibling children handed out the same first address. The child's fork handler now discards each batch, so its next choice draws on libc's fork-safe `arc4random`. A child made by a raw `clone(2)`, which runs no fork handler, still repeats them. | obsdmalloc's review (OBM 5) | Fixed (test `fork_first_choices`) |
| 20 | port | Low | The options file was trusted whoever owned it: a group- or world-writable `/etc/ottomalloc.conf` would let any local user weaken every program that uses the library, setuid ones included. It must now be owned by root (or by the program's effective user) and not be writable by group or others; otherwise it is ignored. (The owner half cannot be tested unprivileged.) | obsdmalloc's hardening | Fixed (tests `conf_writable_ignored`, `conf_group_writable_ignored`) |
| 21 | port | Low | A thread with a cancellation request pending could be cancelled inside the error report (`dprintf`), with a pool lock held and the error ignored, or while the first allocation set up the pools (reading the options file), leaving the setup lock held so that every later first allocation hung. Cancellation is now off in both. | obsdmalloc's hardening | Fixed (tests `cancel_during_error`, `cancel_during_setup`) |
| 22 | port | Low (portability) | Where a mapping's maximum protection is fixed when it is made (NetBSD's PaX MPROTECT, on for every program by default), the pages malloc.c maps `PROT_NONE` and later makes read/write could never be made writable, and every such `mprotect()` failed. `otto_mmap()` now adds `PROT_MPROTECT(PROT_READ \| PROT_WRITE)` where the headers define it: never execute. | obsdmalloc (OBM 12) | Fixed (NetBSD only; no Linux test can show it) |
| 23 | port | Low (hardening) | OpenBSD's malloc relies on its kernel putting every `mmap()` at a random address. Linux and FreeBSD randomise only where the mapping area starts and then pack mappings together (63 of 64 consecutive large blocks were adjacent): an overflow off the end of one large block ran into the next, and one leaked address gave away the others. Option `M` (on by default; `m` turns it off) places each mapping at a random page in a 64 MiB window, itself at a random place on the free side of the kernel's mappings, never this thread's stack or the data segment's space; the window moves every 256 mappings. It asks the kernel never to replace what is there and falls back to the kernel's choice after 4 tries, so it never fails an allocation. A fork child starts a new window. | obsdmalloc (OBM 15) | Fixed (tests `mmap_scattered*`, `randmap_*`, `fork_new_window`) |
| 24 | port | Low (hardening) | OpenBSD makes the options page, the pool-descriptor block with its guard pages, and the cache arrays immutable (`mimmutable(2)`); here that was a no-op, so code able to call `mprotect()` could make them writable. FreeBSD now fixes their maximum protection (`PROT_MAX`; guard pages read-only at most); Linux 6.10+ seals the pool-descriptor block with `mseal(2)` (the other two must stay unmappable for `dlclose()`). A kernel or sandbox that refuses (ENOSYS, EPERM, EACCES) leaves sealing off rather than aborting; any other failure aborts. A fork child never seals: a sandbox set up after startup may kill on an unknown system call. | obsdmalloc (OBM 16) | Fixed (tests `sealed*`, `seal_refused_*`, `seal_einval_aborts`, `fork_no_seal`) |

### Severity notes
- **#2** is a classic exploitation primitive. A double free that goes unnoticed lets two parts of a program share one chunk. Upstream accepted the gap by default and left the full check to the `F` option. The fix is the same 16-pointer comparison `F` already does, without `F`'s more expensive junk validation.
- **#6** corrupts allocator metadata, but only when a program runs with a shrunken cache. The environment variable is ignored in setuid programs, and `/etc/ottomalloc.conf` is root's, so an attacker would need to control a normal program's environment.
- **#1, #5 and #9** are false aborts (denial of service), not memory corruption. Since every error is fatal, a false abort is still a crash.

### Build hardening

| Problem | Now | Check |
|---------|-----|-------|
| No compiler hardening. | Built with `-fstack-protector-strong`, `-fstack-clash-protection` and `-D_FORTIFY_SOURCE=2` (`HARDEN_CFLAGS`, which can be overridden), and the shared library is linked with `-z relro -z now`. The sanitizer builds leave FORTIFY out. | `check_stack_protector`, `check_relro_now` |
| No install target, so installs used whatever modes the installer's umask gave. | `make install` (`PREFIX`, `DESTDIR`): header and archive 644, shared library 755. | |
| The Makefile hard-coded `ar`, and the export check `nm`. | `AR` and `NM` can be overridden, as `gnu-test` and `llvm-test` do. | |

## Residual risks and limitations

- **Raw `clone(2)` children repeat the parent's random choices (#19).** The fix runs in the fork handler, which a child made without libc's `fork` never runs. obsdmalloc closes this with per-pool generators in memory wiped on fork; ottomalloc, which is never the system allocator, does not.
- **Sealing (#24) is partial on Linux:** `mseal` also forbids `munmap`, so the options page (in the library's data, unmapped by `dlclose()`) and the cache arrays (released on unload) stay unsealed there. NetBSD, DragonFly, Solaris and macOS seal nothing.
- **Random placement (#23)** costs page tables: scattered mappings share fewer of them. Each kept pool-descriptor block (see dlopen/dlclose below) now takes 3 mappings of its own instead of merging its guard pages with a neighbour's.
- **The options file's owner check (#20) is untested:** a test can only create files it owns itself. The mode check is tested.

- **Not run on FreeBSD or aarch64.** The code has no architecture-specific paths besides page size, which is detected at build time and checked at startup. The FreeBSD paths (`MAP_EXCL`, `MAP_NOCORE`, `issetugid`, `getprogname`) are reviewed but untested.
- **The setuid path is untested:** it needs root (`tests/suid.c`).
- **A double free after the chunk was handed out again is undetectable by design.** The second free looks like the new owner's legitimate free. `F` and `C` narrow other windows.
- **dlopen/dlclose (mitigated):** each load/unload cycle leaked all allocator memory, about 57 mappings and 17 MB with full caches. The library now sets up its pools on first use. On unload and at exit, if nothing is allocated, it releases the region tables, cached pages, cache arrays and chunk bookkeeping. It deliberately keeps the pool descriptors: one mapping with guard pages, about 56 KB for 8 pools. At exit a still-running thread may hold a pointer to its pool, and there is no portable way to tell dlclose() from exit. If anything is still allocated at unload, nothing is released.
- **Initialisation (fixed):** pools are now set up on the first allocation instead of at load, so a program that never calls `otto_*` can't be aborted by the library under a tight address-space limit. A pool-setup failure on first use still aborts, by design.
- **macOS:** `MAP_CONCEAL` is only a hint (`MAP_NOCACHE`), so concealed memory can appear in core dumps.
- **Fuzzing covers the API, not the option parser or the startup path.** Those are covered by unit tests, and invalid pointers by the abort tests.
- **Cosmetic:** the unknown-option warning still says `MALLOC_OPTIONS` and doesn't name the letter.

## Fuzzing record

All runs used ASan+UBSan (clang 19) on Linux x86_64, with `tests/fuzz_ops.c`.

| Campaign | Option sets | Result |
|----------|-------------|--------|
| First built-in run, 1 and 4 threads, 40 s each | none, C, F, … (stopped about a third of the way in) | Found #1 (zero-size gap) and #5: five crashes, all false aborts in `recallocarray`. The inputs are kept in `tests/regressions/`. |
| Built-in rerun after the fixes | none, C, F, G, J, JJ, S, R, U, CFGJ | Clean. |
| libFuzzer A, 2 workers, 4 min each | none, C, F, G, CFGJ | Clean: about 935k executions, coverage leveling off at 530–560 edges, 3,099-input corpus. Found two harness weaknesses (fixed). |
| libFuzzer B, 2 workers, 3 min each | J, JJ, S, R, U, `<<<<<<`, `>>>>` | Clean. |
| Built-in, 2 threads, 60 s each | `<<<<<<`, `>>>>`, `++++`, `--`, CFGJ, none | Clean. The TSan build of the same driver found #10. |
| Final built-in run, 4 threads, 30 s each | none, C, F, G, J, JJ, S, R, U, CFGJ, `<<<<<<`, `<<<<<`, `>>>>`, `++++`, `--` | Clean. |
| Final libFuzzer, 4 workers, 90 s each, seeded | none, C, F, G, CFGJ, U, `<<<<<`, `++++` | Clean: coverage about 1,330–1,420 edges and 9,000–9,800 features, corpus 4,070 inputs. |
| After lazy init and dlclose release, built-in 15 s (4 threads) and libFuzzer 60 s (4 workers) | all 15 / none, C, U, CFGJ | Clean: libFuzzer coverage about 1,470–1,555 edges and 9,400–10,100 features, corpus 4,382 inputs. |

#6 escaped fuzzing: in normal builds the uninitialised index happened to hold a harmless value. It was found through a gcc warning and confirmed with `-ftrivial-auto-var-init=pattern`, which `make test` now uses for a second run of the unit suite.
