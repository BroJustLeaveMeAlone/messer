# Benchmarks

The same 10 programs in Messer, C, JavaScript and Python, written the same way
(same algorithm, same data, same output). `run.ps1` builds them, checks that
all of them print the same result, and reports the best of 3 runs (Python: 1 run)
and each one's peak memory (`peakmem.c`).

```
powershell -File bench\run.ps1              # all
powershell -File bench\run.ps1 nbody sieve  # some
```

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

**Summary:** the C backend is **0.80× C** over all 10 (geometric mean) and the
native backend **0.96× C**. Both are faster than Node on all 10, and about
**28× faster than Python** on average. Since 2026-11-14: binarytrees
268 → 184 ms, strbuild 128 → 53, wordfreq 104 → 80 (dict fast paths, text
views, number formatting). Native's outliers: fib (gcc turns the C version's
recursion partly into a loop) and particles (the C backend's struct-of-arrays
layout lets gcc vectorize; the native backend keeps array-of-structs).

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

### Library benchmarks (`bench\libs\run.ps1`)

Messer's `json` and `csv` are written in Messer (with a few byte-loop helpers
in the runtime); Python's are written in C. Best of 3 for both.

| Benchmark | Messer | Native | Python | Messer vs Python | MB Messer | MB Python |
|---|---:|---:|---:|---:|---:|---:|
| json_parse (1.4 MB, parsed 5×) | 125 | 173 | 222 | **0.56×** (1.8× faster) | 33.2 | 34.2 |
| json_dump (20 000 records, written 5×) | 118 | 174 | 239 | **0.49×** (2× faster) | 38.5 | 28.0 |
| csv_parse (2.5 MB, parsed 5×) | 151 | 210 | 331 | **0.46×** (2.2× faster) | 28.1 | 57.1 |
| regex_search (100 000 emails in 3.8 MB) | 170 | 172 | 210 | **0.81×** | 21.8 | 24.9 |

regex_search's total includes building the text (slow in Python); the
search alone is about 141 ms in Messer and 95 ms in Python: Python's backtracking
engine is quicker on easy patterns, while Messer's never slows down on hard ones
(`(a+)+$` against 20 000 characters: 2 ms in Messer; Python takes over a second
with only 24).

`json.parse` used to turn the text into a list of characters first (305 ms,
69.6 MB on the same data); it now reads the text in place: small runtime
helpers skip spaces, find a string's end, check a number's shape and undo
escapes, and strings without escapes are views that share the text.
**particles:** Messer stores `list[P]` as struct-of-arrays (one array per
field) because its loop goes through the list one index at a time; the C
version is the usual array of structs. Struct-of-arrays written by hand in C
runs in 72 ms at `-O2` (but 110 ms at `-O3`); Messer's own array-of-structs
build of the same program takes 132 ms. nbody, which pairs bodies
(`bs[i].x - bs[j].x`), keeps the ordinary layout: struct-of-arrays made it
slower (71 → 93 ms), and the compiler's choice accounts for that.
Timing noise on this machine is about ±10% between runs (C's own sieve has
measured 88–107 ms), so single numbers are rough; changes were judged with
A/B runs of the same generated C, best of 15.

## Notes

- **binarytrees beats C** because each iteration of the outer loop gets its own
  memory region automatically (allocation is a pointer bump, freeing is one
  step), while the C version calls `malloc`/`free` per node.
- **fib**: gcc rewrites much of this recursion, so it measures what the C
  compiler does with clean code. Messer's output is clean enough to get the
  same treatment.
- **nbody, sieve**: the remaining gap is bounds checks and copy-on-write
  checks on every list access (`xs[i]`). `unsafe:` removes the bounds checks.
- **wordfreq**: the C version is a fixed-size table specialized to this
  program. Messer's dict is general (grows, keeps insertion order, reference-
  counted keys). The common `d[k] = (d.get(k) ?? 0) + 1` costs one hash, not
  two (the dict remembers its last lookup).
- **strbuild in Python** uses `"".join(...)`. Written like the others
  (`s += ...` at the top level), CPython takes **about 26 minutes**: its
  in-place append doesn't apply there, so it's quadratic. Messer's `+=` grows
  in place and is linear.

## Phase 5: loops checked once (measured A/B)

| Change | Effect |
|---|---|
| `for i in a..b` with `xs[i ± k]`: one bounds test before the loop, then an unchecked copy of the loop through `restrict` pointers | arrays 164 → 127 ms |
| `--release` builds use `-O3` instead of `-O2` (same generated C, best of 15) | arrays −13%, sieve −9%, binarytrees and fib −3%, nbody +1.5%, the rest equal |

The float loop in `arrays` is vectorized now; the `int64` one isn't,
because baseline x86-64 (SSE2) has no 64-bit vector multiply (gcc vectorizes
it only with `-march=x86-64-v3`, which would break older CPUs). Integer
add/shift loops and 32-bit multiplies do vectorize.

## Dict redesign (measured A/B, same programs before and after)

| Program | Before | After |
|---|---:|---:|
| wordfreq (text keys, counting) | 146 ms | 101 ms (−31%) |
| integer keys, counting | 74 ms | 62 ms (−16%) |
| lookups that miss | 99 ms | 41 ms (−59%) |
| insert/remove churn | 80 ms | 78 ms (−3%) |

What did it: index slots carry a tag from the key's hash (probes skip
non-matching slots without reading entries), entries store their hash (growing
doesn't rehash), the lookup is always inlined, and text keys use a lighter hash
finish. Checked against Python: 200,000 random dict operations give identical
results (`tests/programs/dict_stress.msr`).

## Native backend (phase 6)

`--native` generates the machine code itself, with optimizations of its own:
range loops and counting `while` loops over lists are versioned (the lists
are checked once before the loop, then each `xs[i]` is a load from a pointer
that moves with the index), loops get a memory region per iteration like the
C backend's, retain and release of text and lists are inline, registers are
copied with `movapd` so float code doesn't wait on stale values, and appends
skip the runtime when the list has room. Release builds, best of 5, process
start included (2026-11-20, sixteenth slice; this machine was about 1.5×
slower that day than for the fifteenth slice's table, so compare ratios):

| Benchmark | `--native` | C backend (`-O3`) | plain C (`-O2`) | native / C |
|---|---:|---:|---:|---:|
| arrays | 250 ms | 195 ms | 183 ms | 1.37 |
| binarytrees | 518 ms | 348 ms | 786 ms | 0.66 |
| fib | 140 ms | 107 ms | 109 ms | 1.28 |
| mandelbrot | 238 ms | 198 ms | 190 ms | 1.25 |
| nbody | 207 ms | 153 ms | 158 ms | 1.31 |
| particles | 326 ms | 175 ms | 212 ms | 1.54 |
| sieve | 224 ms | 217 ms | 167 ms | 1.34 |
| sort | 570 ms | 716 ms | 474 ms | 1.20 |
| strbuild | 218 ms | 212 ms | 206 ms | 1.06 |
| wordfreq | 254 ms | 187 ms | 151 ms | 1.68 |

Before the sixteenth slice, binarytrees was 1.49× plain C (and 4× the C
backend), sieve 1.83× and wordfreq 3.02×; before the fifteenth, arrays took
459 ms, nbody 328, particles 610 and mandelbrot 330. What is left: gcc
vectorizes the array loops and inlines `fib`'s recursion; the native runtime
has one dict for every key type.

## Reference counts

Programs built from `--emit-c` output with `-DMSR_COUNT_RC` print how many
reference count changes they made (a retain, or a release that leaves the
value alive), and, separately, how many values they freed that nobody else
held (what C's `free` does too). The ownership pass (`src/own.c`: borrowing,
moves, kept parameters, take and put back, text on the stack, constant lists)
and `text.split` counting its pieces once brought the changes down to what is
really shared:

| Program | Before the pass | First pass | Count changes now | Frees now |
|---|---:|---:|---:|---:|
| binarytrees | 22,347,786 | 7,449,262 | **0** | 7,449,262 |
| wordfreq | 12,002,004 | 6,002 | 4,000 | 2,002 |
| strbuild | 2,000,006 | 2,000,004 | **6** | 2 |
| the test programs that run to the end (55) | 1,021,930 | 822,522 | 29,619 | 245,314 |

The first two columns counted frees as changes too, so binarytrees' 7.4 M
were all frees, and wordfreq's 6,002 are now 4,000 changes and 2,002 frees.

Where it shows in time (release builds, best of 5, old = before these steps):

| Program | C backend | `--native` |
|---|---:|---:|
| 3 M lookups `"{x},{y}" in d` in a loop that also appends to a list (no region) | 645 → 501 ms | 2,101 → 574 ms |
| 5 M passes of `for d in [-1, 0, 1, 2]` | 102 → 26 ms | 374 → 74 ms |
| 3 M passes of `near = [i - 1, i, i + 1]`, a loop over it, and `txt(i % 100) + "x" == ...` (seventh step: lists of numbers, `+` and `txt(x)` on the stack) | 1,096 → 199 ms | 911 → 420 ms |

Loops whose iterations keep nothing already allocate from a region (a pointer
bump), so text built there costs about the same either way; the benchmarks
above (strbuild, wordfreq, binarytrees) didn't change in time.

The others make almost none. Grouping 300,000 numbers into 100 lists with
`var l = d.get(k) ?? []; l.append(x); d[k] = l` went from 231 ms to 100 ms
(the list is changed in place instead of copied on each append).

## A real program: examples/tiny

An interpreter for a small language, written the natural way, running
`examples/tiny/bench.tiny` (recursion, a sieve, sorting, text). Release
builds, best of 5-7:

| Step | C backend | `--native` | Count changes (C) |
|---|---:|---:|---:|
| first version (lists inside variables copied on every change) | 7,417 ms | (didn't compile) | - |
| `var` names in patterns: lists changed in place | 262 ms | - | 14.1 M |
| matches in place, fixed names, enumerate, `try` hands its value on | 105 ms | 232 ms | 1.25 M |
| native: retain/release per type, places by address | 105 ms | ~240 ms (−23% on a 4× longer run) | 1.25 M |

Against a hand-written C version of the same interpreter
(`examples/tiny/tiny_ref.c`), CPU time on a 4× longer run (wall time on this
machine varies too much):

| | C (`-O2`) | Messer C backend | Messer `--native` |
|---|---:|---:|---:|
| before | 109 ms | 250 ms (2.3×) | 438 ms (4.0×) |
| one allocation per dict, smaller results, borrowed lookups, native by address | 109 ms | 188 ms (1.7×) | 297 ms (2.7×) |

A 16× longer run (the timer here ticks every 15.6 ms), CPU time, best of 5:

| | C (`-O2`) | Messer C backend | Messer `--native` |
|---|---:|---:|---:|
| before | 563 ms | 1,203 ms (2.1×) | 1,797 ms (3.2×) |
| `try` hands results on, `return try f()` whole, inline enum counting | 563 ms | 1,030 ms | 1,797 ms |
| native: enum tag tested before calling, at exits too | 563 ms | | 1,469 ms |
| native: slots of such enums start with only the tag zeroed | 563 ms | | 1,297 ms |
| dict `get` inlined (C); `frames[i].get(k)` in place (native) | 563 ms | ~960 ms (1.7×) | 1,250 ms (2.2×) |
| native: a borrowed `x = d.get(k)` holds the value without a count | 563 ms | | 1,164 ms (2.1×) |
| own free lists for blocks up to 512 bytes | 563 ms | ~900 ms (1.6×) | ~1,100 ms (1.95×) |
| C: failures through a per-thread flag, values returned directly | 563 ms | 766 ms (1.36×) | |
| native: jump peephole | 563 ms | | ~1,085 ms (1.93×) |
| native: inliner (decisions 140, 145) | 563 ms | | ~990 ms (1.76×) |
| native: locals set up and released by their own case (decision 146) | 563 ms | | ~870 ms (1.55×) |
| native: registers saved by the case that uses them (decision 147) | 563 ms | | ~830 ms (1.47×) |
| native: temporaries zeroed by the case that makes them (decision 148) | 563 ms | | ~839 ms (1.49×)¹ |
| native: `return f(...)` writes into the caller's result (decision 149) | 563 ms | | ~801 ms (1.42×) |
| native: lean text-key dict lookups in the runtime (decision 150) | 563 ms | | ~773 ms (1.37×) |
| native: `if x:` on an optional is a compare and a jump (decision 151) | 563 ms | | ~776 ms (1.38×)² |
| native: cheaper variable reads (decision 152) | 563 ms | | ~760 ms (1.35×)³ |

³ The build before it measured ~766 ms in the same session, so the gain is
under 1%. The timer steps by 15.6 ms.

² Measured against a rerun of the build before it (~786 ms) in the same
session: about 1% faster.

¹ Measured in the same session as a rerun of the build before it (~859 ms
there): about 2% faster. The two rows above came from different sessions.

The free lists, on the other benchmarks (CPU time, best of 5; the timer
ticks every 15.6 ms, so a change of one tick is noise): binarytrees C
266 → 141 ms and native 375 → 266 ms; fib native 47 → 31 ms; the rest
unchanged.

Tried and dropped: passing read-only text, enum and optional parameters by
address (3% slower: gcc reloads through the pointer).

Programs that spawn, run single-threaded: atomic counts only while a second
thread runs took the cost from 16% to 1-3% (C) and 4% (native). Four 4×
programs at once: 368 ms (C backend), 481 ms (native), against 682 ms for
the C version run 4 times.

With threads (`tiny_par.msr`), 4 programs at once take 336 ms of wall time,
against 1,068 ms for Messer one after another and 595 ms for the C version
run 4 times.

What's left of the count changes is real sharing (a variable's value read
into an expression, keys stored in new scopes). Native's remaining gap is
the optimizer it doesn't have yet (no inlining; `match` and method calls
cost a call each).

## Speed round (what helped, measured A/B)

| Change | Effect |
|---|---|
| A list used in a loop only as `x[i]`/`len(x)` is checked for sharing once, before the loop | nbody 102 → 77 ms, sieve 124 → 118 ms |
| `s += "{...}"` / `s += txt(x)` format straight into `s` | strbuild 174 → 127 ms (matches C) |
| Short text comparisons without a `memcmp` call | dict lookups ~4% faster |

Tried and **rejected** because they didn't measure faster: an inlined
fast path for `append` (list building got slower: 37 → 46 ms), and dict
updates that skip reference counting on borrowed keys (no difference).

## Found and fixed while benchmarking

| Problem | Before | After |
|---|---|---|
| `text.split` on a large text was quadratic (UTF-8 character positions re-walked the text) | over 10 minutes | 174 ms |
| `xs[i].f -= v` looked the element up twice, with bounds and copy-on-write checks each time | nbody 316 ms | 102 ms |
| List helpers weren't inlined, error paths weren't marked unlikely | sieve 166 ms | 125 ms |
| A dict `get` followed by a `set` on the same key hashed twice | wordfreq 178 ms | 145 ms |

## Against C, longer runs (2026-11-22)

Each benchmark scaled 8-10× (the timer ticks every 15.6 ms), CPU time,
best of 3-5. Hand-written C is `gcc -O2`.

| Benchmark | C | C backend before → after | native before → after |
|---|---:|---:|---:|
| arrays (80,000 rounds) | 641 ms | 766 → 672 | 1,156 → ~1,125 |
| sieve (160 M) | 1,109 ms | 1,297 → 1,063 | 1,531 → 1,188 |
| mandelbrot (4000²) | 1,047 ms | 1,109 → 1,125 | 1,453 → 1,234 |
| nbody (8 M steps) | 438 ms | 438 | 703 → 688 |
| interpreter (16×) | 563 ms | 766 → 750 | ~1,050 → 1,047 |

What did it:
- **arrays:** lists grown to the same capacity sat 0x20020 bytes apart, so
  `c[i] = a[i] + b[i] * 3` stalled on false store-to-load matches (the
  processor compares the low 12 address bits). Hand C forced into the same
  layout slowed from 656 to 781 ms. Big blocks now start at staggered
  offsets within a page.
- **sieve:** `[true for _ in 0..n + 1]` pushed 160 M bools one at a time;
  now it reserves once (C backend: a plain store loop gcc turns into a
  fill; native: one `msrn_list_fill`).
- **native:** locals of loops that follow one another share registers
  (sieve's count no longer lives on the stack); loop heads are 16-byte
  aligned (arrays swung ~8% with where the code landed); float and int
  operations with no calls compute the right side first, saving two moves
  (mandelbrot).
- **nbody:** the C backend's loop matches gcc's. Native's gap is register
  allocation over a real IR. (A later check, decision 142, found gcc gains
  nothing from knowing there are 5 bodies: a runtime count ran as fast.)

### Native: computing into registers (decision 135)

Arithmetic used to land in `rax` / `xmm0` and get copied to the variable's
register; now it is computed in the target register, partial results in
free scratch registers. Inner loops' locals no longer hold registers across
the outer loop, and constant stores to list elements are one instruction.

| Benchmark | C | native before → after |
|---|---:|---:|
| arrays | 641 ms | 1,125 → 922 |
| sieve | 1,109 ms | 1,188 → 1,141 |
| mandelbrot | 1,047 ms | 1,234 → 1,156-1,188 |
| nbody | 438 ms | 688 → 625-641 |
| interpreter (16×) | 563 ms | 1,047 → 1,047 |

nbody's inner loop went from 75 to 54 instructions. What's left there is
gcc unrolling a fixed 5-body array; arrays' is gcc vectorizing two doubles
at a time.

### Native: borrowed values in registers, results built in place (decision 136)

Text, lists and structs stay in memory (the runtime takes their address),
but a borrowed one only holds an address, and that now gets a register like
an int: `self`, managed parameters, `for x in xs` elements, matched values.
Enum results are written straight into the caller's result
(`return Value.Num(x)` is four stores instead of building, copying and
clearing a temporary), and `x = f(...)` has `f` write into `x` directly.

| Benchmark | C | native before → after |
|---|---:|---:|
| interpreter (16×) | 563 ms | 1,047-1,078 → 984-1,016 |
| the ten benchmarks above | | unchanged within the 15.6 ms timer |

What's left in the interpreter is mostly the runtime: text-keyed dict
lookups (17% of samples) and counting references on the values it passes
around.

### Text keys: hashing 8 bytes at a time (decision 137)

wordfreq's lookups were a quarter hashing: FNV-1a does a multiply per byte,
one after another. Text is now hashed 8 bytes per step (a 128-bit multiply
with its halves folded; short keys with two overlapping loads), in both
backends. Natively, the "same key as last time" check now compares hashes
before text, and entries lost their `alive` word. 10× run, CPU time:

| wordfreq (10×) | before | after |
|---|---:|---:|
| hand C | 484 ms | 484 ms |
| C backend | 641 ms | 531 ms |
| native | 813 ms | 672 ms |

Probe lengths on six key families match ideal linear probing. What's left
natively is the call into the runtime (the C backend inlines the lookup) and
the extra index step an insertion-ordered dict takes.

### Native text-key stores on a lean path (decision 138)

The profile said 85% of native wordfreq was inside the runtime's `nd_put`,
and most of that was not the lookup: saving eight registers, reading the
entry size from the header to multiply by it, calling out to hash. Counting
updates with a text key now call a short function that knows an entry is 32
bytes, and `d[k] = v` finds the key itself before calling out to insert. 10×
run, CPU time:

| wordfreq (10×) | before | after |
|---|---:|---:|
| hand C | ~480 ms | ~480 ms |
| C backend | 531 ms | 531 ms |
| native | 672 ms | ~550 ms |

Building a 400,000-key dict and reading it back measured the same as before.
The rest of the gap to hand C is the insertion-ordered dict's extra index
step.

### Two elements at a time (decision 139)

gcc pairs up arrays' element loops with SSE2 instructions; the native
backend now does too, for `for i in a..b` loops that only set float elements
(or, without overflow checks, int elements) from elements at `i`, constants
and unchanged variables. The results are the same bits. 10× run, CPU time:

| arrays (10×) | before | after |
|---|---:|---:|
| hand C | ~655 ms | ~655 ms |
| native | 938 ms | ~670 ms |

nbody (10×) stays at ~600 ms against 438. Its inner loop is not held up by
checks (removing them by hand gained nothing) but by instruction count: gcc
inlines `advance` into its caller (no registers saved per call) and pairs
the x and y parts of each body. Both are bigger changes (an inliner, pairing
struct fields).

### Inlining (decision 140)

The native backend now generates a small function's body in place of a
call made inside a loop, so nbody's `advance` no longer saves and restores
fourteen registers 8 million times. 10× run: ~610 → ~595 ms (hand C 438).
What's left is gcc handling the x and y parts of a body in one instruction
(~510 instructions per `advance` against ~700 here); both run at about two
instructions per cycle. The other benchmarks didn't change: tiny's hot
functions are methods or return text, which this first inliner leaves alone.

### Field pairs (decision 141)

Two statements in a row that change neighbouring float fields the same way
(`bs[i].vx -= dx * mj` then `bs[i].vy -= dy * mj`) now run as one SSE2
statement, and `dx`, `dy` made from `bs[i].x - bs[j].x` and the `y` line are
computed together and kept together. The inner `j` loop, nested in the `i`
loop over the same list with the same end, also stopped repeating the list's
checks once per `i`. The inner loop went from 54 to 49 instructions.
A first version made particles 3.5× slower (156 → 547 ms): it stores `vy`
alone and then loaded `vx` and `vy` as one 16-byte pair, and a load that
overlaps a smaller store still on its way to the cache waits for it. Pairs
whose loads overlap a field stored on its own in the same block are now
left as two statements; particles is unchanged and the rest within noise.

| nbody (10×) | before | after |
|---|---:|---:|
| hand C | 438 ms | 438 ms |
| native | ~595 ms | ~515 ms |

### Loop entries (decision 142)

Where the rest of nbody's gap was, found by splicing gcc's code into
Messer's binary (32M steps, each figure the mean of four code offsets,
since single builds swung up to 5% with where the code landed):

| Variant | time |
|---|---:|
| hand C (fixed 5 bodies, or a runtime count: the same) | ~1,750 ms |
| Messer with gcc's whole `advance` spliced in | ~1,800 ms |
| Messer with gcc's inner loop only | ~1,950 ms |
| Messer before | ~2,050 ms |

So it was the ~90 extra instructions per step around the inner loop, not
the loop itself. Now an inner loop starting at `i + 1` over the outer
loop's list gets its address from the outer element's (one `lea`), a loop
ending at `n` compares with `n`'s register, an empty loop jumps straight
out, and each loop's ordinary form (run only when a check fails) sits at
the end of the function instead of being jumped over. Tried and dropped,
both within noise or worse: keeping the outer body's x, y, z and mass in
registers across the inner loop (2% slower alone), and evaluating
`dx*dx + dy*dy + dz*dz` left to right.

| nbody (32M steps) | before | after |
|---|---:|---:|
| hand C | ~1,750 ms | ~1,750 ms |
| native | ~2,050 ms | ~1,910 ms |

The other benchmarks are unchanged within the timer tick.

### Floats in place (decision 143)

A second look, after decision 142, put the rest of the gap back inside the
inner loop. Each variant below changes Messer's own assembly by hand (32M
steps, mean of four code offsets):

| Variant | time |
|---|---:|
| Messer after decision 142 | ~1,910 ms |
| per-step setup trimmed (argument copies, second list check) | ~1,880 ms |
| trimmed, plus body `i`'s loads hoisted out of Messer's inner loop | ~1,930 ms |
| trimmed, plus gcc's inner loop spliced in (its loads hoisted) | ~1,800 ms |
| the same with gcc's loads left in the loop | ~1,790 ms |
| trimmed, plus Messer's loop minus four copies (below) | ~1,820 ms |

The loop is limited by how many instructions it issues, not by the divider,
so each copy counts. gcc's body was 40 instructions against Messer's 46; the
four that could go without SSE3 were copies made just before a variable's
last use. Now a float variable read for the last time can lend its register:
`mj = bs[j].mass * mag` is computed in `mag`'s register, `bs[i].vz -= dz * mj`
multiplies in `mj`'s, and `bs[j].vz += dz * mi` adds and stores from `dz`'s.
`dx, dy` made together go straight into `dx`'s register. The other two
copies are gcc's `movddup`, which SSE2 doesn't have.

| | before | after |
|---|---:|---:|
| nbody, 32M steps (hand C ~1,750) | ~1,910 ms | ~1,820 ms |
| nbody, 8M steps (hand C 438) | 469 ms | 453 ms |

The other benchmarks are unchanged within the timer tick.

### Broadcasts in one instruction (decision 144)

After decision 143 the inner loop differed from gcc's only in gcc's two
`movddup`s, each of which Messer did as `movapd` + `unpcklpd`. SSE2's
`pshufd` copies and shuffles in one instruction, so the two broadcasts and
the `movapd` + `unpckhpd` that takes `dy` out of the `dx, dy` pair are now
one instruction each (42 → 39 in the loop body; gcc's is 40, since it does
`dy` the long way). 32M steps, mean of four code offsets, two rounds of five
runs each:

| | before | after |
|---|---:|---:|
| nbody, 32M steps (hand C ~1,750) | 1,832 / 1,856 ms | 1,813 / 1,821 ms |

About 1%; only nbody's code changed among the benchmarks. What is left of
the gap is not in instruction count: the loop now issues fewer instructions
than gcc's. gcc knows the five bodies at compile time and keeps them in a
global array.

### A wider inliner (decision 145)

tiny's hot calls were methods, functions that can fail, and functions
returning its `Value` enum, none of which decision 140's inliner took. A
per-instruction profile put their call overhead (setup, register saves,
restores) at 3-5% of the run. Now the inliner takes methods called on
`self`, failing bodies (`raise` and `try`) and counted results. tiny 16×
workload, mean of four code offsets, two rounds:

| build | time |
|---|---:|
| before | 1,008 / 1,012 ms |
| only `lookup` inlined | 984 / 992 ms |
| all of decision 145 | 988 / 1,000 ms |

Inlining `lookup` (every variable read) is the gain. Taking `truthy`,
`index` and `kind` as well came out within the noise, so the wider rules
stay for programs that call such helpers in loops. Calls in a `raise`
message are left out: they only run on failure. What tiny still pays for
is `eval`'s own entry: seven saved registers, two float registers and
sixteen cleared slots per call, whichever arm runs. Hand C is 563 ms.

### Locals scoped to their case (decision 146)

Ten of those cleared slots were `eval`'s own counted locals (`vals`,
`obj`, `idx`, `x`, `a`, `b`, ...), each used in one case of its `match`.
Every call emptied all ten on the way in and tested all ten on the way out,
about 70 instructions whichever case ran (a number literal's case needs
none). Now a local used only inside one `if` branch or `match` case (not in
a loop) is emptied when that block begins and released when it's left; a
`return` or failure from inside goes through that block's own way out. tiny
16× workload, mean of four code offsets, two rounds:

| build | time |
|---|---:|
| before | 992 / 988 ms |
| scoped locals | 863 / 879 ms |

About 12%. `eval`'s entry is now the seven saved registers, two float
registers and 13 words of temporaries; the other benchmarks' functions
have no such cases and didn't change.

### Registers saved by their case (decision 147)

Of those nine registers, `eval` itself needs two on every call (`self` and
the node's address); the rest hold the locals of one case, or of helpers
inlined into a case (`lookup`, `truthy`). Now each register is saved by the
outermost branches or cases that use it, and only the function's own
are saved on entry. tiny 16× workload, mean of four code offsets, five
runs each, three rounds:

| build | time |
|---|---:|
| before | 859 / 859 / 852 ms |
| scoped saves | 836 / 828 / 828 ms |

About 3%. Left on `eval`'s entry: the 13 words of temporaries it zeroes.

### Temporaries zeroed by their case (decision 148)

A temporary slot must be all zero before its first use, and every use
leaves it zero again, so one zeroing per call was enough, at the
function's start. `eval`'s slots are all made inside its cases, so now each
slot is zeroed where the outermost cases making it begin, and `eval`'s
entry zeroes nothing. tiny 16× workload, mean of four code offsets, three
runs each, five rounds:

| build | time |
|---|---:|
| before | 856 / 848 / 867 / 859 / 867 ms |
| scoped zeroing | 832 / 852 / 832 / 844 / 836 ms |

About 2% (four rounds of five). The other ten benchmarks' assembly is
byte-for-byte unchanged.

### Results passed through (decision 149)

A fresh profile of tiny (native, 16× workload): `eval` 25%, the runtime's
`msrn_dict_find` 17% (variable lookups: hashing the name, comparing keys,
and saving eight registers on each call), `exec` 10%, `binop` 5%,
`num_op` 4%, other dict calls about 8%. Inside `eval`, every node that ends
in `return try binop(...)`, `return try call(...)` or the inlined `lookup`
got the value in a temporary, then copied its three words into the
caller's result and zeroed the temporary. Now the call writes into the
caller's result itself. tiny 16× workload, mean of four code offsets,
three runs each, three rounds:

| build | time |
|---|---:|
| before | 840 / 832 / 836 ms |
| results passed through | 797 / 805 / 801 ms |

About 4%. 245 fewer lines of assembly in tiny; the other ten benchmarks
are byte-for-byte unchanged.

### Lean dict lookups (decision 150)

`msrn_dict_find` (17% of tiny) handled every key kind in one function, with
the generic comparison and a `memcmp` call for long keys inlined into it,
so every call saved eight registers and set up a frame. Text keys on the
fast hash now take a path that calls nothing; the rest is a separate
function (reached by a tail call). GCC still saves seven registers for the
probe loop. The same program linked against the old and the new runtime,
tiny 16× workload, mean of four code offsets, three rounds:

| runtime | time |
|---|---:|
| before | 797 / 801 / 797 ms |
| lean lookups | 774 / 774 / 770 ms |

About 3%. wordfreq (dict updates, which take `msrn_dict_upsert_t8`) is
unchanged.

### Optional tests (decision 151)

Profile after decision 150 (native, 16× workload): `eval` 24%,
`msrn_dict_find` 15%, `exec` 12%, `binop` 4%, `num_op` 4%, `msrn_dict_put`
3%. In `eval`'s variable case (the inlined `lookup`), `if v:` on the
optional from `frames[top].get(vname)` was `lea`, `cmp`, `setne`, `movzx`,
`test`, `jz`; now it's `cmp qword [v], 0` and `je`. tiny 16× workload,
mean of four code offsets, three rounds:

| build | time |
|---|---:|
| before | 785 / 789 / 785 ms |
| optional tests | 777 / 774 / 777 ms |

About 1%. The other ten benchmarks' assembly is unchanged. Next in that
case: the flag is stored as 1 or 0 and read straight back; jumping from
each store to its target would save two more instructions per lookup.

### Cheaper variable reads (decision 152)

Three more cuts to the inlined `lookup`, which runs on every variable read:

- **The flag:** `v = frames[top].get(vname)` then `if v:` no longer stores
  the found flag and reads it straight back. The found way jumps on into the
  body, and the missing way jumps past it.
- **The arguments:** `lookup(vname, line)` passed `vname` (a match binding)
  through two stack slots. A lent text that is a readable place now goes
  straight into the parameter's register.
- **The index:** `frames[len(frames) - 1]` computed its index into a stack
  slot and loaded it back into `r8`. It now goes into `r8` directly.

tiny 16× workload, mean of four code offsets, five rounds:

| build | time |
|---|---:|
| before | 774 / 774 / 774 / 766 / 766 ms |
| cheaper reads | 762 / 766 / 774 / 762 / 758 ms |

Under 1%, and the timer steps by 15.6 ms. The new build was never slower.
tiny's assembly is 71 lines shorter. In sort, two computed indexes no
longer go through a stack slot. The other nine benchmarks are unchanged.

What's left in a read is `return v`: it adds a reference to the value and
copies its three words out of `v` into the result. Copying straight from
the dict's slot would need a different way of returning a borrowed
optional.

## Speed gaps from testing (2026-11-26, decisions 161-163)

**Numbers to text** (both backends, `runtime/messer_rt.h`): integers two
digits at a time from a table; floats with exact 128-bit integer arithmetic
on the float's bits instead of up to three `snprintf` + `strtod` rounds. The
text is the same bit for bit (10 M values compared with the old code).
2 M conversions, C backend `--release`:

| what | before | after |
|---|---:|---:|
| `"{i * 7919}"` | 246 ms | 33 ms |
| `"{i * 0.25}"` | 680 ms | 104 ms |
| `txt(i / 7.0)` (17 digits) | 2,138 ms | 164 ms |
| `"{x:.2}"` | 430 ms | 32 ms |

**Native loops** (`src/hoist.c`): tiny constant loops unrolled, values a loop
doesn't change computed before it, repeated values computed once. The
testers' grid programs, native `--release` (C backend for comparison):

| program | before | after | C |
|---|---:|---:|---:|
| p6_loops (`(r + dr) % 400` in 3x3 loops) | 161 ms | 56 ms | 23 ms |
| p6_nb2 nested (`g[(r + dr) % 400][(c + dc) % 400]`) | 318 ms | 199 ms | 113 ms |
| p6_nb2 flat | 215 ms | 142 ms | 45 ms |

The ten benchmarks above run in the same time with and without it (best of 5,
within the 15.6 ms timer step; wordfreq's assembly is identical).

**Native boxed fields:** counts of boxes and closures change inline, a boxed
field is read by copying its words and the type's own retain stub, and a box
freed with the type's own release stub. The testers' binary search tree
(`left: Node?`): 469 -> 328 ms natively (C backend 172 ms). The rest is
`n.left = insert(n.left, k)` copying the child out (one reference more for
each grandchild) and boxing the result again.

**Trees, moved instead of copied** (decision 164): in
`n.left = insert(n.left, k)` the child moves out of its box, `var n = node`
inside `if node:` moves the value out at node's last use, and
`root = insert(root, k)` moves root in, so a tree update counts nothing.
Natively, the box copies no longer call the C library's `memcpy`. The
testers' binary search tree (200,000 inserts, 100,000 deletes):

| build | before | after |
|---|---:|---:|
| native | 328 ms | 219 ms |
| C backend | 172 ms | 156 ms |