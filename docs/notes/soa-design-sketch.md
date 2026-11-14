# Struct-of-arrays (phase 5, last item) — design sketch

Status when written: phase 5 steps done and merged on main:
- 2197b76 loops checked once (gen_for_fast, restrict pointers), --release = -O3, bench/arrays
- 24e0ea8 field reordering (emit_fields by alignment; ptr[T] structs keep layout)
86→87 tests pass; debug and release outputs identical for all 37 runnable tests.

## Why it's a separate task
Today `list[S]` is `L_S { L_S_buf *b }` with `S data[]` (array of structs). SoA would store
one array per field. Everything that treats an element as an addressable `S` must change:
- `&l.b->data[i]` is passed to methods (self) and to struct params (by_ref) and to `var` args
- for-each borrows `&data[i]`; repr/eq/sort/slice/concat/copy/push/pop/insert work on whole `S`
- interfaces box a copy of an element; tuples/optionals holding S

## Suggested approach (keeps semantics, limits blast radius)
1. Decide per list type (not per variable): SoA only for `list[S]` where S has only
   non-managed scalar fields (numbers, bools) — no txt/lists, so no per-field refcounting —
   and the program never needs an element's address (no method calls on `xs[i]`, no
   `var`/struct param passing of `xs[i]`, no `ptr[S]`). Checker can collect this per type.
2. Representation: one buffer `{rc, len, cap, f0[], f1[], ...}` (fields at offsets cap-sized)
   or one array per field. Element read `xs[i]` -> build an `S` value on demand;
   `xs[i].f` -> `xs.b->f[i]` directly (the hot path that benefits).
3. Whole-element ops (push, pop, sort, repr, eq, slice) gather/scatter through `S`.
4. Combine with gen_for_fast: `restrict` pointers per field array -> vectorizable
   `ps[i].x += ps[i].vx * dt` loops (the nbody/particles shape).
5. Measure with a particles benchmark (e.g. 100k particles, x/y/vx/vy/mass update loop)
   in Messer and C (AoS and SoA C versions), A/B best of 15 like before.
6. --explain: "list[Particle] stored as struct-of-arrays (field loops vectorize)".

## Gotchas found so far (from phase 5 work)
- int64 multiply doesn't vectorize at baseline SSE2; f64 and int add/shift do.
- Bench noise ~±10%: judge only by A/B on the same generated C, best of 15.
- Use single-quoted PowerShell here-strings for doc text (double quotes eat backticks).
