# Benchmarks

The same 8 programs in Messer, C, JavaScript and Python, written the same way
(same algorithm, same data, same output). `run.ps1` builds them, checks that
all four print the same result, and reports the best of 3 runs (Python: 1 run).

```
powershell -File bench\run.ps1              # all
powershell -File bench\run.ps1 nbody sieve  # some
```

## Results (2026-11-14)

Windows 10, gcc 15.2 (C: `-O2`; Messer `--release`: `-O3`), Node 24, CPython 3.12.
Milliseconds, including process start.

| Benchmark | What it stresses | Messer | C | Node | Python | Messer vs C |
|---|---|---:|---:|---:|---:|---:|
| arrays | float and int math over cache-sized lists (SIMD) | 110 | 94 | 491 | 10874 | 1.17× |
| binarytrees | allocating and freeing millions of small objects | 268 | 713 | 407 | 1718 | **0.38×** (faster) |
| fib | recursive calls | 30 | 30 | 318 | 1345 | 1.00× |
| mandelbrot | float arithmetic in tight loops | 115 | 108 | 346 | 9146 | 1.06× |
| nbody | structs in a list, float math (pairs of bodies) | 69 | 73 | 345 | 6499 | 0.95× |
| particles | a list of structs updated field by field | 91 | 130 | 564 | 14876 | **0.70×** (faster) |
| sieve | indexing and writing a 20M-element list | 111 | 102 | 693 | 3689 | 1.09× |
| sort | 3M integers | 408 | 403 | 610 | 2087 | 1.01× |
| strbuild | building an 8 MB text, then splitting it | 128 | 130 | 484 | 404 | **0.98×** |
| wordfreq | dict with text keys, 3M updates | 104 | 63 | 393 | 1061 | 1.65× |

**Summary:** about **0.94× C** over all 10 (geometric mean): faster than C
on allocation-heavy code and on field-by-field struct loops, on par on most
others, still slower on dicts (1.65×). Faster than Node on all 10, and about
25× faster than Python on average (3××). Python's `arrays` uses list
comprehensions per pass (an index loop takes minutes).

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

`--native` generates the machine code itself, with a few optimizations of its
own (fifteenth slice): range loops over lists are versioned (the lists are
checked once before the loop, then each `xs[i]` is a load from a pointer that
moves with `i`), registers are copied with `movapd` so float code doesn't
wait on stale values, and appends skip the runtime when the list has room.
Release builds, best of 7, process start included (2026-11-20):

| Benchmark | `--native` | C backend (`-O3`) | plain C (`-O2`) | native / C |
|---|---:|---:|---:|---:|
| arrays | 160 ms | 110 ms | 93 ms | 1.72 |
| binarytrees | 1029 ms | 258 ms | 689 ms | 1.49 |
| fib | 58 ms | 28 ms | 29 ms | 2.00 |
| mandelbrot | 144 ms | 114 ms | 107 ms | 1.35 |
| nbody | 103 ms | 68 ms | 68 ms | 1.51 |
| particles | 171 ms | 90 ms | 127 ms | 1.35 |
| sieve | 150 ms | 102 ms | 82 ms | 1.83 |
| sort | 425 ms | 396 ms | 388 ms | 1.10 |
| strbuild | 137 ms | 124 ms | 125 ms | 1.10 |
| wordfreq | 187 ms | 99 ms | 62 ms | 3.02 |

Before the optimizations, arrays took 459 ms, nbody 328, particles 610 and
mandelbrot 330. What is left: gcc vectorizes the array loops and inlines
`fib`'s recursion; `sieve`'s inner loop is a `while`, which isn't versioned;
binarytrees makes and frees millions of small lists with `malloc`, where the
C backend gives each loop iteration a memory region; and the native runtime
has one dict for every key type, so each wordfreq lookup goes through a
switch on the key's kind.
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
