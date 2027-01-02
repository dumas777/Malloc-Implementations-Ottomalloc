# ottomalloc tests

Run everything with `make test` from `allocators/ottomalloc`.

| Program | What it covers |
|---------|----------------|
| `ottotest.c` | The main suite: the whole `otto_*` API, error detection (double free, bad pointers, canaries, use after free, guard pages), option handling, threads, `fork()`, and signal re-entry. `release_ways*` release and resize every kind of block in every way, and then look for canaries and data left in its memory. The runner re-executes itself for each test, because options are read once per process. Every test lists the outcome it expects: a clean exit, `SIGABRT` with a given message, or `SIGSEGV`. `make test` also runs the suite a second time against a build that fills every uninitialised local with a garbage pattern (`ottotest_pattern`). `./tests/ottotest -l` lists the tests, `./tests/ottotest -t <name> ...` runs some of them and checks their outcome, and `./tests/ottotest <name>` runs one directly. Tests for `OTTO FIX (#n)` say so in a comment. |
| `fork_handler_control.c` | What does the C library's own `fork()` do when it is called inside `fork()`: by a signal handler, the same with a second thread, or by a fork handler? And does the inner one then run a "parent" handler without its "prepare" (musl's does)? `ottotest` asks it when one of its tests of that hangs or fails, and then reports the test as skipped (NetBSD hangs; so does musl in a program with more than one thread; Solaris refuses the last one). It also tells whether signals are held back while fork handlers run (`held`), whether a `fork()` in a signal handler runs any handlers (`alone`), and whether `exit()` returns while another thread is inside `fork()` (`exit`): Solaris holds them back, runs none, and hangs. |
| `opts_global.c` | A program that defines `otto_malloc_options` gets those options. |
| `conf_test.c` | The system-wide options file, including a FIFO or a file that cannot be read in its place, and what a set-ID program does that cannot read it. It links a copy of the library built to read `tests/ottotest.conf` instead of `/etc/ottomalloc.conf`. |
| `own_names.c` | A program with functions of its own called `poll()` and `send()`: an error in the library must not call them, and must end the program. |
| `check_pagesize.sh`, `pagesize_test.c` | A build for the wrong page size refuses to start and says why. |
| `check_exports.sh` | The shared library exports `otto_*` and nothing else. It reads the dynamic symbols (`nm -D`) on ELF systems and the external ones in Mach-O libraries (macOS). |
| `check_install.sh` | `make install` puts a new library in place of the old one: it never writes into the file that running programs use, and a copy that fails half way leaves the old library. |
| `check_no_static.sh`, `why_no_static.sh` | The fully static test is skipped only where the system is the reason (no static C library, or static programs do not run); any other failed build fails `make test`. |
| `check_noconf.sh` | The test programs and fuzzers are built not to read `/etc/ottomalloc.conf`, whose options would be added to every set being tested. |
| `noaslr.sh` | Runs a program without address randomisation; `make test` repeats two tests of option `M` that way. |
| `no_core.h` | Keeps the tests' expected aborts from producing core dumps, or starting the program that handles them. |
| `raw_fork.h` | A child made past the C library's `fork()`, in which no fork handler runs, on every system that has a way. From obsdmalloc. |
| `dlclose_test.c`, `dlclose_control.c` | `libottomalloc.so` stays loaded after `dlclose()`: its blocks can still be used, and a thread that is inside `fork()` at that moment gets its cancellation state back. Where the system does not keep such a library, a small one without ottomalloc shows that, and the two tests are skipped. A plugin with the static library linked in, which does go away, can be loaded and unloaded 100 times within a budget of 3 mappings and 64 KB per cycle (Linux, via `/proc`; skipped with musl, whose `dlclose()` takes no library away). |
| `dlopen_fork_test.c` | `fork()` calls the system's malloc no more often after `libottomalloc.so` was loaded with `dlopen()` than before. The program has a malloc of its own, which counts. |
| `static_test.c`, `static_open_probe.c` | In a fully static program: allocation from an early constructor, then threads, and fork while another thread allocates (the child frees that thread's block). The probe drops the early allocation where `open()` crashes that early whatever the malloc (DragonFly). Skipped where the compiler cannot link a static program, or where a trivial static program from it does not run (GNU/Hurd with clang). |
| `fuzz_ops.c` | An op-sequence fuzzer: its input is a list of allocator calls, and every result is checked against a shadow model. It runs under ASan+UBSan with the built-in driver (`make fuzz`, 1 and 4 threads), under libFuzzer (`make fuzz-libfuzzer CC=clang`), under TSan (`make tsan`), and under MemorySanitizer (`make msan CC=clang`; `msan.h` tells it about the random bytes). `make fuzz-nomem` is `make fuzz` with the kernel's mapping calls failing now and then, as they do when memory or the limit on mappings runs out; `make test` runs that for a few seconds too. libFuzzer and TSan run part of their time with option `M` and the rest under `m`: the sanitizers' shadow of scattered mappings never merges. Replay one input with `OTTO_MALLOC_OPTIONS=<opts> ./tests/fuzz_ops <file>`. |
| `regressions/`, `replay.sh` | Inputs that once found a bug, replayed by `make test`. Names end in `-<options>-j<threads>.bin`. |
| `suid.c`, `check_suid.sh` | `OTTO_MALLOC_OPTIONS` is ignored in set-ID programs, and not passed on. `make test` runs a copy that is set-group-ID to another of your groups; if you are in one group only, that is skipped. As a set-user-ID program it needs root and is run by hand: instructions are in the file. (`ottotest.c` and `conf_test.c` also test what such programs do: their copy of the library takes the variable `OTTO_TEST_SETID` for the system's answer.) |

Mutation testing showed that the tests catch real bugs: when a protection is broken on purpose, the matching test fails. That was checked for:
- in-place realloc clobbering a neighbouring mapping;
- missing locks and missing fork handlers;
- usable size with canaries;
- the option variable name;
- the freed-pointer check in `usable_size`.

The fuzzer caught five bugs planted in malloc.c:
- a dropped byte in realloc's copy;
- a chunk handed out twice;
- calloc not zeroing;
- misaligned posix_memalign;
- recallocarray not zeroing.

The 2010-based tests (`poc*.c`, `guard.c`, `nullpage.c`, `stress.c`) are in git under the tag `ottomalloc-2010-fixed`.
