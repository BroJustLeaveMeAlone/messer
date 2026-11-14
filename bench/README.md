# Benchmarks

The same 8 programs in Messer, C, JavaScript and Python, written the same way
(same algorithm, same data, same output). `run.ps1` builds them, checks that
all four print the same result, and reports the best of 3 runs (Python: 1 run).

```
powershell -File bench\run.ps1              # all
powershell -File bench\run.ps1 nbody sieve  # some
```

## Results (2026-11-14)

Windows 10, gcc 15.2 (`-O2`), Messer `--release`, Node 24, CPython 3.12.
Milliseconds, including process start.

| Benchmark | What it stresses | Messer | C | Node | Python | Messer vs C |
|---|---|---:|---:|---:|---:|---:|
| binarytrees | allocating and freeing millions of small objects | 296 | 710 | 403 | 1760 | **0.42×** (faster) |
| fib | recursive calls | 32 | 31 | 324 | 1400 | 1.03× |
| mandelbrot | float arithmetic in tight loops | 116 | 108 | 332 | 8716 | 1.07× |
| nbody | structs in a list, float math | 80 | 69 | 350 | 6608 | 1.16× |
| sieve | indexing and writing a 20M-element list | 127 | 89 | 683 | 3793 | 1.43× |
| sort | 3M integers | 407 | 393 | 614 | 2034 | 1.04× |
| strbuild | building an 8 MB text, then splitting it | 126 | 127 | 478 | 386 | **0.99×** |
| wordfreq | dict with text keys, 3M updates | 150 | 64 | 388 | 1099 | 2.34× |

**Summary:** about 1.08× C on average (geometric mean), faster than or equal
to C on 2 of 8, faster than Node on all 8, and about 15× faster than Python on
average (5×–83×).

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
