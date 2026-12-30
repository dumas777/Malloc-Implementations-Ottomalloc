# ottomalloc tests

Run everything with `make test` from `allocators/ottomalloc`.

| Program | What it covers |
|---------|----------------|
| `ottotest.c` | The main suite: the whole `otto_*` API, error detection (double free, bad pointers, canaries, use after free, guard pages), option handling, threads, `fork()`, and signal re-entry. The runner re-executes itself for each test, because options are read once per process. Every test lists the outcome it expects: a clean exit, `SIGABRT` with a given message, or `SIGSEGV`. `make test` also runs the suite a second time against a build that fills every uninitialised local with a garbage pattern (`ottotest_pattern`). `./tests/ottotest -l` lists the tests, `./tests/ottotest -t <name> ...` runs some of them and checks their outcome, and `./tests/ottotest <name>` runs one directly. Tests for `OTTO FIX (#n)` say so in a comment. |
| `opts_global.c` | A program that defines `otto_malloc_options` gets those options. |
| `conf_test.c` | The system-wide options file, including a FIFO in its place. It links a copy of the library built to read `tests/ottotest.conf` instead of `/etc/ottomalloc.conf`. |
| `check_pagesize.sh`, `pagesize_test.c` | A build for the wrong page size refuses to start and says why. |
| `check_exports.sh` | The shared library exports `otto_*` and nothing else. It reads the dynamic symbols (`nm -D`) on ELF systems and the external ones in Mach-O libraries (macOS). |
| `check_install.sh` | `make install` puts a new library in place of the old one: it never writes into the file that running programs use, and a copy that fails half way leaves the old library. |
| `check_noconf.sh` | The test programs and fuzzers are built not to read `/etc/ottomalloc.conf`, whose options would be added to every set being tested. |
| `noaslr.sh` | Runs a program without address randomisation; `make test` repeats two tests of option `M` that way. |
| `no_core.h` | Keeps the tests' expected aborts from producing core dumps, or starting the program that handles them. |
| `dlclose_test.c` | Loading and unloading `libottomalloc.so` 100 times stays within a budget of 3 mappings and 64 KB per cycle (Linux, via `/proc`). |
| `static_test.c`, `static_open_probe.c` | In a fully static program: allocation from an early constructor, then threads, and fork while another thread allocates (the child frees that thread's block). The probe drops the early allocation where `open()` crashes that early whatever the malloc (DragonFly). Skipped where the compiler cannot link a static program, or where a trivial static program from it does not run (GNU/Hurd with clang). |
| `fuzz_ops.c` | An op-sequence fuzzer: its input is a list of allocator calls, and every result is checked against a shadow model. It runs under ASan+UBSan with the built-in driver (`make fuzz`, 1 and 4 threads), under libFuzzer (`make fuzz-libfuzzer CC=clang`), and under TSan (`make tsan`). `make fuzz-nomem` is `make fuzz` with the kernel's mapping calls failing now and then, as they do when memory or the limit on mappings runs out; `make test` runs that for a few seconds too. libFuzzer and TSan run part of their time with option `M` and the rest under `m`: the sanitizers' shadow of scattered mappings never merges. Replay one input with `OTTO_MALLOC_OPTIONS=<opts> ./tests/fuzz_ops <file>`. |
| `regressions/`, `replay.sh` | Inputs that once found a bug, replayed by `make test`. Names end in `-<options>-j<threads>.bin`. |
| `suid.c` | Manual, because it needs root. `OTTO_MALLOC_OPTIONS` is ignored in set-user-ID programs. Instructions are in the file. |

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
