# Benchmarks

The same 10 programs in Messer, C, JavaScript and Python, written the same way
(same algorithm, same data, same output). `run.ps1` builds them, checks that
all of them print the same result, and reports the best of 3 runs (Python: 1 run)
and each one's peak memory (`peakmem.c`).

```
powershell -File bench\run.ps1              # all
powershell -File bench\run.ps1 nbody sieve  # some
powershell -File bench\libs\run.ps1         # json, csv and regex against Python
```

It needs `build\messer.exe` (`mingw32-make`), gcc, Node and Python on PATH.
The scripts are for Windows (peak memory comes from the Windows process API).

## Results (2026-11-28)

Windows 10, gcc 15.2 (C: `-O2`; Messer `--release`: `-O3`), Node 24, CPython 3.12.
Milliseconds, including process start, best of 3 (Python: 1 run). "Messer" is
the default C backend, "Native" the `--native` x86-64 backend. All five print
the same output on every benchmark.

| Benchmark | What it stresses | Messer | Native | C | Node | Python | Messer vs C | Native vs C |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| arrays | float and int math over cache-sized lists (SIMD) | 110 | 113 | 106 | 496 | 11118 | 1.04× | 1.07× |
| binarytrees | allocating and freeing millions of small objects | 184 | 259 | 707 | 418 | 1713 | **0.26×** | **0.37×** |
| fib | recursive calls | 41 | 75 | 42 | 331 | 1349 | 0.98× | 1.79× |
| mandelbrot | float arithmetic in tight loops | 128 | 134 | 121 | 341 | 8030 | 1.06× | 1.11× |
| nbody | structs in a list, float math (pairs of bodies) | 86 | 83 | 82 | 358 | 6201 | 1.05× | 1.01× |
| particles | a list of structs updated field by field | 105 | 186 | 141 | 562 | 14337 | **0.74×** | 1.32× |
| sieve | indexing and writing a 20M-element list | 114 | 113 | 97 | 694 | 3662 | 1.18× | 1.16× |
| sort | 3M integers | 413 | 412 | 404 | 622 | 2019 | 1.02× | 1.02× |
| strbuild | building an 8 MB text, then splitting it | 53 | 66 | 140 | 495 | 392 | **0.38×** | **0.47×** |
| wordfreq | dict with text keys, 3M updates | 80 | 83 | 76 | 398 | 1071 | 1.05× | 1.09× |

**Summary:** the C backend takes **0.80×** C's time over all 10 (geometric mean),
the native backend **0.96×**. Both are faster than Node on all 10, and about
**28× faster than Python** on average. Timing noise on this machine is about
±10% between runs, so single numbers are rough.

Where Messer beats C, the C version is the plain, usual way to write it:

- **binarytrees:** each pass of the outer loop gets its own memory region
  automatically (allocating is a pointer bump, freeing is one step), while the
  C version calls `malloc`/`free` per node.
- **strbuild:** Messer's `+=` on text grows in place, and `split` gives views
  into the text instead of copies.
- **particles:** Messer stores this `list[P]` as one array per field, because
  the loop goes through it one index at a time; the C version is the usual
  array of structs. Written that way by hand, C takes 72 ms.

Where C is ahead, it's mostly the checks Messer keeps: bounds checks and
copy-on-write checks on list accesses (sieve, nbody). `unsafe:` removes the
bounds checks. In fib, gcc turns much of the C version's recursion into a loop;
the native backend doesn't do that yet.

### Peak memory (MB, working set)

| Benchmark | Messer | Native | C | Node | Python |
|---|---:|---:|---:|---:|---:|
| arrays | 5.7 | 5.7 | 6.1 | 41.3 | 14.3 |
| binarytrees | 15.1 | 15.1 | 13.1 | 88.1 | 19.5 |
| fib | 5.7 | 5.7 | 5.6 | 38.3 | 11.4 |
| mandelbrot | 5.7 | 5.7 | 5.6 | 40.7 | 11.5 |
| nbody | 5.7 | 5.7 | 5.7 | 41.7 | 12.0 |
| particles | 6.2 | 6.4 | 6.1 | 45.0 | 14.2 |
| sieve | 24.0 | 24.0 | 23.9 | 196.0 | 164.1 |
| sort | 37.9 | 37.9 | 28.5 | 62.1 | 138.5 |
| strbuild | 29.3 | 29.3 | 36.3 | 227.2 | 139.7 |
| wordfreq | 6.0 | 6.0 | 5.8 | 40.3 | 11.7 |

Messer uses about what C uses (a ~5.7 MB floor is the process itself), 2–8×
less than Python and 4–8× less than Node. The one gap is sort (+33% over C:
the merge sort's scratch buffer; C sorts in place).

### Library benchmarks (`libs/run.ps1`)

Messer's `json` and `csv` are written in Messer (with a few byte-loop helpers
in the runtime); Python's are written in C. Best of 3 for both.

| Benchmark | Messer | Native | Python | Messer vs Python |
|---|---:|---:|---:|---:|
| json_parse (1.4 MB, parsed 5×) | 125 | 173 | 222 | **0.56×** |
| json_dump (20 000 records, written 5×) | 118 | 174 | 239 | **0.49×** |
| csv_parse (2.5 MB, parsed 5×) | 151 | 210 | 331 | **0.46×** |
| regex_search (100 000 emails in 3.8 MB) | 170 | 172 | 210 | **0.81×** |

regex_search's total includes building the text (slow in Python); the search
alone is about 141 ms in Messer and 95 ms in Python. Python's backtracking
engine is quicker on easy patterns, while Messer's never slows down on hard
ones: `(a+)+$` against 20 000 characters takes 2 ms in Messer, and Python takes
over a second with only 24.

## Notes

- **fib** measures what the C compiler does with clean code: gcc rewrites
  much of this recursion, and Messer's output is clean enough to get the same
  treatment.
- **wordfreq:** the C version is a fixed-size table made for this program.
  Messer's dict is general (grows, keeps insertion order, counts references to
  its keys).
- **strbuild in Python** uses `"".join(...)`. Written like the others
  (`s += ...` at the top level), CPython takes about 26 minutes: its in-place
  append doesn't apply there, so it's quadratic.
