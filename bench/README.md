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
| arrays | float and int math over cache-sized lists (SIMD) | 113 | 96 | 489 | 10880 | 1.18× |
| binarytrees | allocating and freeing millions of small objects | 266 | 708 | 424 | 1765 | **0.38×** (faster) |
| fib | recursive calls | 30 | 33 | 322 | 1368 | 0.91× |
| mandelbrot | float arithmetic in tight loops | 116 | 109 | 335 | 9198 | 1.06× |
| nbody | structs in a list, float math | 69 | 68 | 349 | 6644 | 1.01× |
| sieve | indexing and writing a 20M-element list | 107 | 94 | 690 | 3748 | 1.14× |
| sort | 3M integers | 402 | 396 | 614 | 2090 | 1.02× |
| strbuild | building an 8 MB text, then splitting it | 127 | 131 | 479 | 438 | **0.97×** |
| wordfreq | dict with text keys, 3M updates | 103 | 63 | 386 | 1035 | 1.63× |

**Summary:** about **0.95× C** on the original 8 and **0.98×** with `arrays`
(geometric mean): on par with C overall, faster on allocation-heavy code,
still slower on dicts (1.6×). Faster than Node on all 9, and about 20× faster
than Python on average (3×–96×). Python's `arrays` uses list comprehensions
per pass (an index loop takes minutes).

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
