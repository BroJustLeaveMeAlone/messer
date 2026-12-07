# How the Messer compiler works

A guide to the compiler's insides: where things are, how a program flows
through it, and how to add to it. For the language itself see
[CHEATSHEET.md](CHEATSHEET.md); for the design and roadmap see
[../DESIGN.md](../DESIGN.md).

---

## 1. The big picture

```
main.msr ──► loader ──► lexer ──► parser ──► checker ──► own ──┬─► codegen ──► gcc ──► executable
             (imports)   tokens    syntax     types,     moves, │   one C file
                                   tree       names      borrows│   (runtime + program)
                                                                │
                                                                └─► hoist ──► native ──► nasm + link ──► executable
                                                                    (loops)   x86-64     (native_rt.o)
```

`messer ide` stops after the checker and reports the checked tree's names
instead (§7d).

The compiler is written in Messer (`compiler/`) and builds itself (§8d). It
writes **one C file** per program: the runtime (`runtime/messer_rt.h`, read
next to `lib/`) followed by the translated program. That file is compiled
with `gcc` (or `$MESSER_CC`) into a native executable that depends only on
the C standard library.

The compiler began in C and was ported file by file, keeping the C's
function names (`codegen_c`, `check`, `load_program`...); the sections below
name the Messer files, and where they still say `parser.c` or `native.c`,
read `compiler/parser.msr` or `compiler/native.msr` (the table in §8d maps
each C file to its port).

| File | Job |
|---|---|
| `compiler/messerc.msr` | The `messer` command: run, build, check, explain, ide, audit, fmt, test, the package commands, lex, parse, emit-c. |
| `compiler/driver.msr` | Source → C → gcc → executable (and NASM for `--native`), the build cache, running programs, `messer test`. |
| `compiler/loader.msr` | Loads the main file and every module it imports (once each), detects cycles. |
| `compiler/lexer.msr` | Text → tokens. Python-style INDENT/DEDENT/NEWLINE, interpolated strings, bracket tracking. |
| `compiler/parser.msr` | Tokens → syntax tree (AST). Recursive descent + precedence climbing, error recovery, hints for Python spellings, docstrings. |
| `compiler/ast.msr` | The tree (one list per kind of node, linked by index); `dump` for `messer parse`. |
| `compiler/check.msr`, `types.msr` | Names, types, inference, generics (functions and structs, made per use), narrowing, mutability, exhaustiveness, warnings. Annotates the tree and rewrites Python habits into plain Messer. |
| `compiler/consteval.msr` | Runs every `const` at compile time (a small interpreter) and stores the result. |
| `compiler/own.msr` | The ownership pass both backends share: moves at last use, borrows, hand-overs to kept parameters (§6g). |
| `compiler/codegen.msr` | Checked tree → C, including every memory retain/release. |
| `compiler/hoist.msr` | Native only, before code is made: tiny loops unrolled, invariant values hoisted, repeated values shared, accessors inlined, long sums accumulated. |
| `compiler/native.msr` | Checked tree → NASM x86-64 assembly (`--native`, phase 6): the whole language. |
| `compiler/ide.msr`, `audit.msr`, `fmt.msr`, `pkg.msr` | `messer ide` (§7d), `messer audit`, `messer fmt`, projects and packages. |
| `compiler/diag.msr` | Sources and diagnostics: errors, notes and warnings with the source line and a caret. |
| `runtime/messer_rt.h` | Code every program needs: text, printing, math, panics, files, time, the OS calls the library uses. |
| `runtime/native_rt.c` | The same runtime as an object file for `--native` programs, plus the `msrn_*` functions their assembly calls. |
| `lib/*.msr` | The standard library, in Messer (C only through `extern` declarations of runtime functions). |
| `compiler/lsp.msr` | `messer lsp`, the language server (§7d2). |
| `editors/vscode/` | The VS Code extension (a plain JavaScript client of `messer lsp`). |

---

## 2. Shared building blocks (`ast.msr`, `diag.msr`)

- **The tree is lists:** one list per kind of node in `ast.Tree` (`exprs`,
  `stmts`, `types`, `blocks`, `fn_decls`...), nodes pointing at each other by
  index (-1 for none). The C version's pointers became these indices, so the
  tree is plain values that Messer's memory rules handle without cycles.
- **Text:** the source is read once as its bytes; token text is cut out with
  `msr_txt_bytes` (a view, no copy) and output is built with `+=`.
- **Diagnostics:** `Diags.error` / `note` / `warning` record messages with a
  line, column and source file; `render()` sorts them by file and position and
  shows the source line with a `^`.

---

## 3. Lexer (`lexer.msr`)

- Produces tokens on demand; tokens point into the source (no copies).
- **Indentation:** a stack of indent widths. Emits `INDENT` / `DEDENT` when a
  line's indentation changes, `NEWLINE` at the end of a logical line. Blank and
  comment-only lines are skipped; newlines inside `()`, `[]`, `{}` are ignored.
- **Interpolated strings:** `"a {x} b"` lexes as `INTERP_START("a ") x INTERP_MID(" b ")...
  INTERP_END`, with a `FORMAT_SPEC` token for `{x:.2}`. A stack of frames
  handles strings nested inside `{...}`.
- **Bracket tracking:** remembers where each `(` `[` `{` opened, so it can report
  `'(' was never closed` at the right place, and recovers when a new statement
  starts at column 1.
- Errors are collected, never fatal.

---

## 4. Parser (`parser.msr`)

- Lexes the whole file into an array first (easy lookahead), then parses.
- Statements by recursive descent; expressions by precedence climbing
  (`infix_prec` has the table; `**` and `??` are right-associative).
- **Error recovery:** the first error in a statement is reported, later ones in
  that statement are suppressed ("panic mode"), then parsing resumes at the next
  line (skipping a block the bad line opened). Syntax planned for later phases
  gives a clear `... is not supported yet (planned for phase N)`.
- Every declaration is stamped with its `ModuleInfo` (which file it came from).
- **Docstrings:** a string first in a function's body is kept in `FnDecl.doc`,
  a string first in a struct's body in `StructDecl.doc`; a string on its own
  line at the top of a file is skipped. The checker turns any string statement
  into a `pass` (it does nothing, as in Python).
- **Raw strings:** `r"..."` / `r"""..."""` are `TOK_RAW_STRING`: the bytes as
  written, no escapes or interpolation.
- Top-level statements of the main file become an implicit `main`.

---

## 5. Loader (`loader.msr`)

- `load_program(path)` parses the main file, then for each `import x` loads
  `x.msr` from the importer's folder, recursively.
- `import x` looks for `x.msr` next to the importer, then in the standard library`lib/` (set by `find_lib_dir` in `main.c`: ``, or `lib/` next to the compiler or one level up).
- Each file is loaded once (shared by all importers); a stack of in-progress
  modules detects cycles (`import cycle: a -> b -> a`).
- All declarations from all files go into one `Module`; each knows its
  `ModuleInfo` (name, C prefix like `geometry__`, source, imports).

---

## 6. Checker (`check.msr`)

Runs in passes over the whole program:

1. **Register names:** a `Type` for every struct, enum and interface; report duplicates
   (per module) and validate imports (exist, public, no clashes).
2. **Signatures:** field types, parameter and return types (`check_signature`
   also creates a `Local` for each parameter; struct and `var` parameters are
   passed by pointer: `by_ref`).
3. **Layouts:** a struct/enum can't contain itself by value; work out which types
   are *managed* (need retain/release).
4. **Constants** (lazily, in dependency order) and **field defaults**.
5. **Bodies:** every function and method.
6. **Mutation:** methods that assign to `self` are mutating; a fixpoint spreads this
   through method calls; then calls on immutable values and interface conversions
   of mutating structs are reported.
7. **Lost changes** (warnings, `lost_fn`): a `var x` declared as a copy of a
   part of another variable (`copies_a_part`: `p.f`, `xs[i]`, `d[k]`, a field
   of self; managed types only) that is changed in place (a field or element
   assigned, a changing method or builtin called on it, passed as a `var`
   argument, matched with `var` names) and never read after the first change
   gets `warning: this changes 'x', a copy of P...` plus a note showing
   `P = x`. Reads and changes are numbered in source order; a change inside a
   loop the declaration is outside of counts from the loop's start, so a read
   earlier in the loop sees it. A lambda capturing x or a `defer` reading it
   counts as a read. Since decision 168 a candidate is any struct or counted
   value copied from a part or a whole other variable (`copies_a_value`),
   `x = <part>` re-points the copy (`src`), and a change after the last read
   warns too, naming what the variable copied then (`last_src`).
   `diag_warning` (common.c) adds a diagnostic that isn't
   an error; the driver prints warnings even when compiling succeeds, and
   `# expect-warning:` checks them in tests.

**Key ideas**

- **Name resolution** (`resolve`): locals (innermost first) → fields and methods
  of `self` → the current module's declarations → `from` imports → module aliases
  → built-in functions → built-in type names. `qualify()` rewrites `geometry.area`
  into the name `area` looked up in `geometry`.
- **Types are unique objects.** Built-ins are globals (`type_i64`...); `list[T]`,
  `T?`, `T!` and `dict[K, V]` come from registries (`list_of`, `option_of`,
  `result_of`, `dict_of`) so the same type is always the same pointer. The
  registries reset for each compilation and also tell codegen which helpers to emit.
- **Literals adapt:** `check_expr(e, expected)` passes the expected type down, and
  `coerce()` retypes untyped literal expressions (`200 + 50` in a `u8` context).
- **`expect_type`** is the single place where a value meets a target type: it
  allows lossless widening (`widens`) and rewrites a struct used as an interface
  into an `EX_BOX` node.
- **Mutability** (`mutability()`): finds what an lvalue is rooted at (a `var`, a
  parameter, `self`, a loop variable, an unwrapped optional...) to explain why it
  can't change.
- **Must-handle errors:** a call returning `T!` is an error unless it is the
  operand of `try` or the value of an `except` statement (`allow_result_for`).
- **Narrowing:** `if p:` on an optional rewrites to `p != none` and introduces a
  shadow local with the inner type for the block (more forms below).
- **Generic functions** (`fn add(a, b)`): a function with an untyped parameter is
  marked `is_generic` and never checked on its own. At each call,
  `check_generic_call` checks the arguments, and `instantiate` finds or makes the
  copy for those types: it deep-copies the body (`clone_block` in `ast.c`), binds
  the parameter types, and checks the copy as a function of its own (saving and
  restoring the caller's checker state). Copies go to `Module.instances` and are
  named `fn_add__1`, `fn_add__2`... in C. If no return type is written, the first
  `return` sets it (`infer_ret`).
- **Generic structs** (`struct Heap[T]:`, `StructDecl.type_params`; decision
  169): a pattern the passes skip. A type `Heap[int]` (`generic_use` in
  `resolve_type`) or a constructor `Heap[int](...)` / `Box(5)` / `Heap()` with
  a `Heap[int]` expected (`infer_instance`: the expected type, else the
  fields' type expressions matched against simple arguments, `unify_te`)
  makes an instance with `instantiate_struct`: a copy of the declaration
  (fields' type expressions and defaults, methods via `clone_method`) with
  `generic_of`, `bindings` and `instance_id`, typed `Heap[int]`. While its
  types, defaults and methods are checked, `c->tbind` makes `T` resolve to
  its binding (and bare `Heap` to itself). The instance catches up with
  the passes already run (`inst_signatures`, `inst_layout`, `inst_defaults`
  under `save_state`/`restore_state`); the pass loops finish the rest from
  `c->insts`, bodies last. After pass 5 the patterns leave `Module.structs`
  and the instances join it, so the backends see ordinary structs (C names
  `S_Heap__g1`). Type arguments in `Pair[int, txt](...)` come from the parser
  as an `EX_LIST` index, so `Heap[(int, txt)]` stays one tuple argument.
- **Tuples** are `TY_TUPLE` types from `tuple_of` (C structs `T2_i64_txt` with fields`f0`,`f1`...). `a, b = v` is `ST_UNPACK`: the value is evaluated (and copied if it could change) before any name is assigned, which makes swaps work. `for a, b in xs` is rewritten to loop over a hidden tuple variable with an `ST_UNPACK` at the top of the body.
- **Lambdas** (`EX_LAMBDA`): `check_lambda` builds a `FnDecl` for the lambda (parameter types from the lambda or the expected `fn(...)` type, result from the body) and checks the body with a `LambdaCtx` marking which locals are outside; `note_capture` records every outside variable used (for each enclosing lambda). In C, a function value is `{ fn, env }`: each lambda becomes `lam<N>(void *envp, ...)` plus a `Lam<N>_env` struct holding copies of the captures (reference counted through `msr_env`); inside the lambda, captured names read `env->cK` (`local_ref`). Lambdas are generated into a separate buffer that's placed before the program's functions. Named functions used as values get a `thunk__` wrapper with the closure signature.
- **Comprehensions** (`EX_COMP`) are rewritten by the checker into an ordinary loop
  (`ST_FOR` / `ST_IF` nested in clause order) around an `ST_COMP_PUSH` statement
  that adds to a hidden `__compN` variable. The result's type comes from the first
  element checked (or the expected type). Codegen declares the variable, registers it
  as an owned temporary, and emits the loop: everything else (scopes, `try`,
  release on failure) is the normal machinery. A list of numbers, bools or
  other unmanaged values made over a range with no filter (`gen_for`,
  `g->fill`) reserves `b - a` elements once and writes `data[k++] = x`
  (the length is set after the loop), which gcc turns into a fill or a
  vector loop.
- **Value blocks** (`EX_COMP` with `is_value`): statements whose last effect
  is a hidden variable, used as an expression. Three makers: `f() except:
  fallback` (one `ST_LET` with an except clause), `sorted(xs, ...)`
  (`rewrite_sorted`: `var __sN = xs` then `__sN.sort(...)`, so own.c moves `xs`
  in when it isn't used again) and `match` as a value (`check_match_value`).
  For a match value the parser keeps the `ST_MATCH` in `comp.match` with one
  expression statement per case (`parse_match_value`; it sets
  `block_ended`, so the statement's line ends there and postfix/binary
  parsing stops). The checker turns each case into `ST_COMP_PUSH` with `set`
  (typed against the hidden `__mN`: the expected type, else the first case,
  floats if untyped ints and floats mix), then into a plain `__mN = value`
  assignment. Backends declare `__mN` empty (C `= {0}`, native zeroed home),
  run `comp.loop`, and take the variable as the value (C: an owned temp;
  native: `value_comp_run` then `value_comp_tv` / `value_comp_scalar`).
- **Rewrites before checking** (Python habits): `range(...)` → `a..b` /
  `(a..b).step(s)` (`rewrite_range`, also in `check_for`); `[x] * n` →
  `[x for _ in 0..n]` (`repeat_list`; `x` must be `repeatable_in`: no calls but
  constructors); `d.get(k, default)` → `d.get(k) ?? default` (after
  `check_call`, so the native `get ??` fast path applies); `assert cond, msg`
  is parsed as the call; `for (a, b) in` accepts the parentheses.
  `xs.sort(key=f, reverse=r)`: the checker puts `xs.map(f)` (a clone of the
  receiver, which must be `repeatable`) in `args[0]` and sets `call.desc`;
  both backends call `msr_sort_keyed` (messer_rt.h: stable merge sort of
  positions by key kind, then the elements are moved as bytes, no counts
  change). A list type sorted by key is never struct-of-arrays.
- **Narrowing beyond `if p:`** (`narrow_rewrite`, run by `check_block` on each
  `if`/`while` before it is checked): `if p == none: <leaves>` followed by more
  statements, `if place != none:` on a field (`p.f`, `self.f`, a bare field),
  and `while p != none:` / `while p:` become a hidden `__nN = place` (own.c
  usually borrows it) narrowed by the ordinary `if __nN != none:`, with the
  rest of the block (or the block, or the loop body) as that `if`'s block.
  Reads of the place are renamed to `__nN` (`narrow_expr`; not `p?.x`, `p ??
  d`, `p == none`, `not p`, lambdas, or comprehensions reusing the name) up to
  the first statement that could change the place's root
  (`narrow_writes_stmt`: assignments into it, methods called on it, arguments
  that might be `var`, methods of self when it lives in self, `defer`); in
  `p = value` there, `value` is still renamed. `Stmt.narrow_done` keeps a
  statement from being rewritten twice.
- **More rewrites (decision 167):** `h[p], h[i] = h[i], h[p]` parses as
  `ST_UNPACK` with `targets` and `unpack_places` (in `check_block`) makes it
  `__upN = (h[i], h[p])` then one assignment per place. Tuple `<`/`<=`/`>`/`>=`
  (`tuple_compare`) becomes element comparisons joined by `or`/`and` (the
  operands must be `plain_read`); `xs.sort()` of a tuple list
  (`sort_tuples`, on the statement before it is checked) becomes stable
  keyed sorts from the last element to the first. `"-" * n` becomes the
  `repeat` call; `max(xs)`/`min(xs)` (`rewrite_minmax`) a value block whose
  result is named by `comp.result_name`. `parse_format_spec` accepts a
  final `f` or `d`. The lexer reads `"{"` and `"{}"` as text.
- **Hints:** `fn_hint` and `txt_hints` add a note pointing Python names at
  Messer's (`args()` → `sys.args()`, `s.split` → `text.split`, `int(s)` →
  `text.parse_int`).

---

## 7. Code generation (`codegen.msr`)

Writes the runtime, then: type declarations, type definitions (in dependency
order), prototypes, per-type helpers, functions, constant setup, and `main`.

A method that changes its receiver gets the receiver's address: `is_lvalue`
places, plus any path through dict elements (`is_mut_place`: `d[k].bump()`
goes through `__at_mut`, which unshares the dict). Before decision 166 a
dict element was copied and the change lost.

**Names in C**

| Messer | C |
|---|---|
| local `x` | `v_x` (non-ASCII bytes become `_xNN`) |
| function `area` / in module geo | `fn_area` / `fn_geo__area` |
| struct `Player`, method `heal` | `S_Player`, `S_Player__heal` |
| field `hp` | `m_hp` |
| enum `Shape` | `E_Shape` (`tag` + union) |
| `list[int]`, `dict[txt, int]` | `L_i64`, `D_txt__i64` |
| `int?`, `int!` | `O_i64`, `R_i64` (a function that can fail and is called by name returns `int64_t`; see below) |
| interface `Shape` | `I_Shape` (`box` + `vt`) |
| temporaries | `_t1`, `_t2`... |

**Expressions** return a `CVal`: the C code, whether it's an *owned* temporary
(+1 reference, registered for release), and whether it's *stable* (can't change
under later code). Anything with an effect (a call) is evaluated into a
temporary in source order; pure arithmetic stays inline. `gen_args` copies a
value first if a later argument contains a call.

**Memory: who frees what**

- Managed values: `txt`, lists, dicts, `Error`, `T!`, interfaces, and anything
  holding them.
- Storing (variable, field, element, return) needs an **owned** value:
  `gen_owned` moves a fresh temporary or retains a borrowed one. A variable read
  at its last use is **moved** instead: `_tN = v_x; v_x = (T){0};` (no retain
  now; the release at the end of the block sees an empty value and does
  nothing).
- **Last-use scan** (`scan_fn` in `own.c`, run by `own_fn` per function before generating it): walks
  the body in source order and records, per `Local`, the last use, the loops
  around it and around the declaration, and how many uses its statement has.
  A use may move when it is the last one, at the same loop depth as the
  declaration (no later iteration reads it), the only use in its statement,
  and the variable owns its value (declared by `=`/`var`/unpacking, not a
  parameter, loop or pattern variable, not captured, not used by a `defer`, not
  unwrapped by `if p:`). `mark_overwrite` adds the other case: a use followed by
  a statement that assigns the variable (`parts.append(cur)` then `cur = ""`)
  moves too, even in a loop. `own_no_move` (shared with the native backend)
  and `no_move_reason` give `--explain` its reasons.
- **Borrowed variables and loops** (`own.c`, §6g): a variable marked
  `borrowed` is declared from `gen_init` with the place's value as is (no
  retain, not added to `locals`, so nothing releases it); storing it later
  retains. A `for` loop marked `borrow_iter` uses the iterated value as is
  instead of a retained snapshot. `d[k] = v` with a key that is neither a
  temporary nor a variable at its last use calls `D__setb`, which takes a
  reference to the key only when it inserts it.
- `s += x` on txt calls `msr_txt_append`, which grows the buffer in place when
  its reference count is 1 (doubling the capacity, stored in the allocation
  header), and builds a new text otherwise.
- Temporaries are released at the end of their statement (`stmt_begin` /
  `stmt_end`); variables when their block ends (`scope_push` / `scope_pop`).
- Leaving scopes goes through `unwind_to`: for each scope left (innermost first)
  it emits that scope's `defer` blocks (newest first), then releases its
  variables. Block ends, `break` / `continue` (down to the loop body), `return`
  and `try`/`raise` (`gen_fail`, after releasing pending temporaries) all use it,
  so deferred code is emitted at every exit of its block.
- `for` and `match` hold their own reference to what they iterate/match, so the
  body can change the original safely.
- Lists and dicts are **copy-on-write**: writes go through `__unique`, which
  copies a shared buffer first.
- **`with arena`** becomes `msr_region_begin(); { ... }` with the block's scope
  marked as an arena scope; `unwind_to` emits `msr_region_end()` after releasing
  that scope's variables, so every exit path (end, `break`, `continue`,
  `return`) closes the region. The checker (`arena_error`, `arenas` stack)
  rejects stores of managed values into anything declared outside the block,
  managed returns, `raise` and `try` inside it.

**`--explain`:** `CodegenOptions.explain` turns on `note()` calls at each
decision (moves and shares, boxing, vtable calls, closures, arenas, generic
copies, folded constants). Notes carry the module's load order and the line;
`write_report` sorts them and adds a summary. Modules from the standard library
(`ModuleInfo.is_std`, set by the loader) are left out.

**Dicts** are insertion-ordered: an array of entries `{key, val, hash, alive}`
plus an open-addressing index (linear probing, at most half full). An index
slot is 0 (empty), 1 (a removed entry) or `(hash tag << 32) | (entry + 2)`: the
tag is the top half of the key's hash, so a probe skips almost every
non-matching slot without touching the entries or the key. Entries keep their
hash, so growing never rehashes. `find` is always inlined, and the dict
remembers its last successful lookup (`last`), so `d[k] = d.get(k) + 1`
hashes once. Text keys are hashed 8 bytes at a time (`msr_hash_txt`): each
step multiplies two 64-bit words into 128 bits and folds the halves
together (as wyhash does), and text of up to 16 bytes is read with two
overlapping loads that stay inside it, so a typical key is one multiply
instead of one per byte. Integer keys go through the splitmix64 finalizer. Both start from a secret
seed (`msr_hash_seed`), made when the first dict is created (`msr_hash_init`:
the CPU's RDRAND, else `rand_s` / `/dev/urandom`; `MESSER_HASH_SEED` fixes
it). `index_put` counts the occupied slots it steps over; past
`MSR_PROBE_LIMIT` (100) the dict calls `__harden`: it sets `strong`, rehashes
every entry with SipHash-1-3 under a random 128-bit key, and rebuilds the
index. `__hash` picks the function per dict; copies keep the flag. The
SipHash code is checked against the official SipHash-2-4 vectors.

**Per-type helpers** (generated only for types the program uses): lists get
`alloc/len/retain/release/unique/push/at/at_mut/pop/insert/slice/concat/sort/repr/eq`;
dicts get an ordered hash table; enums, optionals, results and interfaces get
retain/release/repr/eq as needed.

**Control flow:** `match` becomes an `if`/`else if` chain (so `break` still exits
the loop). Conditions with temporaries are computed into a bool first. Ranges
with a step use an overflow-safe loop.

---

## 6b. Default values and keyword arguments

Parsed into `Param.default_value`. Defaults are checked in phase 4 (after all
types are known, before constants) by `check_defaults`: they must come last,
can't be on `var`, extern or interface parameters, and can't contain lambdas
or comprehensions (their generated code would be emitted twice). At each call,
`arrange_args` puts keyword arguments in parameter order and appends the
missing parameters' default expressions as `Arg`s marked `is_default`; those
are not checked again (they belong to the callee's module), and codegen simply
generates them at the call, so each call evaluates its own default.

## 6c. Speed: sharing checks per loop, fused appends

- **Lists written in a loop** (`nocow_begin`, before each `for`/`while`):
  candidates are the local lists that appear in an assignment target as
  `x[...]`. `lu_stmt` counts every appearance of `x` in the loop against the
  ones that are `x[i]` (not a slice) or `len(x)`; if they match (nothing copies
  `x`, passes it, iterates it, captures it or reassigns it) and the loop
  writes, codegen emits `L__unique(&x)` once before the loop and puts `x` in
  `Gen.nocow`. Inside, `gen_lvalue` uses `L__at_mut_nc` (bounds check, no
  sharing check). `x` can't become shared during the loop, so this is exact.
- **`s += "{...}"` / `s += txt(x)`** on a variable (`gen_append_into`): the
  right side's values are computed first, then `msr_sb_take` turns `s` into a
  text builder (taking its buffer over when `s` is its only owner), the parts
  are formatted into it, and `msr_sb_finish` makes it `s` again. Skipped when
  the right side reads `s`.
- Short `txt` comparisons (16 bytes or less) don't call `memcmp`; list
  helpers are `static inline`; `msr_index` and the sharing check are marked
  unlikely to fail.

## 6d. Loops checked once (loop versioning)

`gen_for` hands `for v in lo..hi` (no step, end excluded) to `gen_for_fast`.
`fs_block` scans the body for `xs[v]`, `xs[v + k]`, `xs[v - k]` (k a literal)
on local lists, recording the smallest and largest k per list; nested loops,
lambdas, comprehensions and `defer` make the loop ineligible (the body is
generated twice). A list qualifies when `lu_stmt` shows it's used only as
`x[i]`/`len(x)` in the loop (so its length can't change) and, if written, it
is in `Gen.nocow` (made unshared before the loop, so writes don't move the
buffer). The output is

```
if (lo + kmin >= 0 && hi <= L__len(xs) - kmax && ...) {
    T *restrict p = xs.b ? xs.b->data : NULL; ...
    for (v = lo; v < hi; v++) { body with xs[v + k] as p[v + k] }
} else {
    for (v = lo; v < hi; v++) { the ordinary body }
}
```

`fast_ptr` maps an index expression to its pointer while `Gen.fast` is set.
`restrict` is exact here: a written list is unshared, so no other list
variable can point at its buffer. The second copy is generated with
`g->notes = NULL` so `--explain` reports the loop once. Release builds use
`-O3`, and `--release` arithmetic is plain wrapping arithmetic (no overflow
builtins), so gcc can vectorize these loops. One known limit: 64-bit integer
multiplication doesn't vectorize on baseline x86-64 (SSE2 has no instruction
for it; it needs AVX2, which Messer doesn't assume).

## 6e. Field order in memory

`emit_fields` lays struct (and enum variant) fields out by alignment, largest
first (`type_align`, a stable insertion sort), which removes padding.
Constructors use designated initializers and repr/eq walk the declared field
list, so programs can't tell. A struct that is the element of some `ptr[T]`
(`keeps_declared_layout`, via `ptr_type_at`) keeps its declared order, because
unsafe code may hand it to C. `--explain` reports structs that got smaller
(`layout_size`, for fields of simple types).

## 6e2. Boxed fields: recursive types (decision 154)

- **Checker:** `fields_managed` (from `check_struct_layout` /
  `check_enum_layout`) marks a field `Field.boxed` when its type is a
  struct or enum whose layout is still being worked out (`in_layout`: the
  field closes a cycle) and the cycle can end there. That means the field
  is `T?`, or it's in an enum's variant, or it holds an enum, so it doesn't
  matter which type is looked at first. Any other self-containment is still
  "infinitely large". A boxed field makes its owner managed.
  - `field_boxed(e)` (`ast.h`) tells every pass when a read goes through
    one; `box_of(f)` gives the boxed type.
  - Such a read is a value, never a place:
    - `own.c`'s `is_place` / `changeable_place` refuse it, so nothing is
      borrowed or taken from it.
    - `mutability` returns `MUT_BOXED` for anything that would write
      through it: `var` arguments, changing methods, compound assignments.
      A plain `p.left = v` is the one exception (`Checker.boxed_store`).
    - `var` match names of a boxed variant field are refused.
- **C backend:** the field is a `BX_<T> *` pointing at
  `struct BX_<T> { int64_t rc; T val; }`, with NULL for none.
  - Helpers come from `emit_bx_helpers`: `__retain`, `__release`,
    `__from` (an owned value moves in), `__from_opt`, `__get` / `__opt`
    (the value copied out, borrowed), `__repr`, `__eq` (by value: none
    only equals none) and `__set` (replaces the box).
  - The boxed types are collected by `collect_boxes`. Each one's `T?` is
    created (`option_of`) before the types are counted, because a read
    gives `T?`.
  - Reads (`EX_FIELD`, a field named alone in a method, `?.`, match names)
    are hoisted into a temporary so they're addressable.
  - `gen_assign` gives `p.left = v` a new box. `gen_field_inits` boxes a
    constructor's value.
  - `emit_fields`, `type_align` and `emit_field_deps` treat the field as an
    8-byte pointer, and `is_lvalue` stops at it.
  - `__release` never recurses into another box of its type: one released
    while another is being released (`__busy`) goes on a list
    (`__pend`, linked through its no-longer-needed count) that the outer
    call works through. A linked list of a million nodes frees in a loop
    (decision 188).
- **Native backend:** the field's kind is `EK_RBOX` (`field_ek`): an `NF`
  box like a function value's.
  - The box holds the field's whole value, a `T?` included. Its descriptor
    is the field type's own `SD`, which is laid out lazily, after the type
    that holds it. NULL means none.
  - The runtime functions are `msrn_rbox_new` (an owned value moves in;
    none makes no box), `msrn_rbox_get` (a copy, retained; zeros for none;
    only for values over 64 bytes now) and `msrn_rbox_set`.
  - Inline since decision 163: `boxed_read` copies the box's words (from
    `+24`) and retains them with the type's own stub; box and closure counts
    (`MK_BOX`/`MK_FN`, the first word, -1 static) change inline in
    `call_retain`/`call_release` and in the `SR`/`SX` stubs (`stub_field`);
    the last reference to a boxed field's box goes to `msrn_rbox_last` with
    the type's `SX` stub, which releases the value and frees the box, no
    descriptor walk. A box let go while another is (`rb_busy`) waits on a
    list (its code word links it, its stub sits in the descriptor word), so a
    chain is freed in a loop; `msrn_fn_release` does the same for the
    descriptor-walking path. Boxed field types are registered before the
    stubs are written.
  - Lent in place: an argument `p.f` (f boxed, p a place `read_place_ok`
    accepts) to a parameter that only reads it is passed as the address
    inside the box (`+24`), or `RBZ`'s zeros for none (`lend_ok`, the box
    step in `read_walk`): no copy, no counts. Also for inlined calls.
  - `ev_eq` compares boxes by value and `ev_repr` prints NULL as `none`.
  - Field reads (`field_tv` → `boxed_slot` + `boxed_read`) give an owned
    temporary. `read_place_ok` and `is_place` refuse boxed fields, and
    `gen_assign` stores through `lvalue_addr` (unsharing lists on the way).
  - A match name of a boxed variant field points into the box (`+24`), or at
    `RBZ`, read-only zeros, for none. `return_variant` leaves variants with
    boxed fields to `gen_variant`.

## 6f. Struct-of-arrays lists

- `choose_soa` (run before any type is emitted) walks every function body.
  A list type qualifies (`soa_candidate`) when its element struct has two or
  more fields, all numbers/bools, and no `ptr[S]` exists. Field uses
  `ps[i].f` count as streaming when `i` is the variable of the innermost
  range loop and that loop indexes `ps` no other way; a loop that also uses
  `ps[j]` (pairs), whole elements `ps[i]`, and uses outside range loops count
  against. Struct-of-arrays is chosen when streaming uses win; `--explain`
  prints both counts. `MESSER_NO_SOA` / `MESSER_SOA_ALL` force a layout.
- Layout: `struct L_buf { rc, len, cap; T0 *f0; T1 *f1; ... }` with the field
  arrays in the same allocation (16-byte aligned). `emit_soa_helpers` gives the
  same API as ordinary lists (`alloc`, `len`, `unique`, `push`, `pop`,
  `insert`, `slice`, `concat`, `reverse`, `repr`, `eq`, `contains`) plus
  `get`/`put` (gather/scatter, unchecked), `get_c`/`set`/`set_nc`/`get_raw`/
  `set_raw`, and per field `__f_<field>` lvalue accessors (`_mut`, `_nc`,
  `_raw`, `_mut_raw` like the element accessors of ordinary lists). Ordinary
  lists got `get`/`put` too, so `for` loops, `map`/`filter`, `enumerate`/`zip`
  and list literals use one code path.
- Codegen: `ps[i].f` reads use `gen_soa_field`; as lvalues `gen_lvalue` returns
  the field accessor; whole-element reads gather into a temporary. A whole
  element as an lvalue (a method that changes it, a `var` argument) is copied
  out and a write-back is queued in `Gen.wbs`; `stmt_end` emits it, and
  `gen_fail` emits pending ones too, so a method that fails after changing its
  element keeps those changes, exactly as with the ordinary layout.
- Loops checked once: a struct-of-arrays list gets one `restrict` pointer per
  field (`<ptr>_<field>`), so `ps[i].x += ps[i].vx * dt` becomes plain array
  code that vectorizes.
- Fixed with it: the checked-once analysis now counts `has_var_arg` calls
  (methods that change `xs[i]`, `var` arguments) as writes.

## 6g. The ownership pass (`own.msr`)

Decisions about reference counts that both backends share, made per
function (and lambda) by `own_fn` before code is generated. Messer has no
references, so a variable changes only through statements that name it:
the pass answers "does anything write y here?" by walking the text
(`Writes`: assignments to y or a part of it, unpacking into it, a
comprehension pushing into it, and calls with `has_var_arg` whose receiver
or an argument is rooted at y; `self` in a method that changes it).

1. **Last uses** (`scan_fn`), as described in §7 "Memory: who frees what".
2. **Borrowed locals** (`try_borrow`): `x = place` where x is immutable and
   managed, the place is y, y.f, y[i], y.f[i].g... (struct and tuple fields,
   list, dict and tuple elements, of the same type as x), y is not a match
   binding or an except name, and x isn't used by a `defer` or captured by a
   lambda. The range is from the declaration to the statement of x's block
   holding x's last use. x is `borrowed` when nothing in the range writes y,
   and no use of y there may move it (`Uses.moves`: y's last use or a use the
   next statement overwrites; `q = p` at p's last use stays a move, which is
   free). A borrowed x is never moved; storing it retains.
3. **Loops without a snapshot**: `for x in place` gets `borrow_iter` when the
   body never writes the place's variable, or when every write leaves the loop
   at once (`leaves_after_change`: paths are walked as unchanged / changed /
   gone; after a change only `break`, `return` or `raise` may follow, with no
   read of the element or of a managed variable declared in the body, since
   those may point into what changed; `continue`, the end of the body, or a
   change inside an inner loop or `defer` keeps the snapshot). For loops,
   `Writes.place` narrows writes to the looped-over place: `self.evicted`
   doesn't touch `self.data` (`disjoint`: they part at a field step; two
   index steps may be the same element). Self in a changing method qualifies
   too (every write to it is in the text).
4. **Kept parameters** (`own_module`, once per program): a parameter of a
   plain function (not a lambda, a generic template, or a method whose name
   an interface declares, since a vtable call can't pass owned:
   `iface_method`) is `sink` when its last use is at
   the function's top loop level, alone in its statement, and stores it:
   `return p`, `x = p`, a list, tuple or dict literal, a constructor or
   variant, `append`/`insert`, or a call passing it to another kept
   parameter (repeated until nothing changes). Callers pass it owned (C:
   `gen_args` with `owned[i]` uses `gen_owned`; native: `pass_args` owns the
   value and `gen_fn_call` empties it right after the call, before the
   failure check). The callee owns it like a variable: C adds it to the
   body's scope, native gives it a home of its own (copied in on entry, not
   zeroed), so it moves on at its last use and is released on other paths.
   A function used as a value is called through a wrapper that lends: C's
   `thunk__<name>` retains each kept argument before the call; native's
   static closure `FV<n>` points at a thunk `FT<n>` that saves the argument
   registers, retains each kept argument (by address, from its register or
   stack slot) and jumps to the function.
5. **Take and put back** (`take_block` / `try_take`): `var l = P` where P is
   a changeable place (`changeable_place`: a `var` local or `var` parameter,
   then struct fields and list or dict elements whose keys are literals or
   variables), or `d.get(k) ?? <[], {} or a text literal>`, followed in the
   same block by `P = l` at l's last use (a move), where no statement in
   between mentions P's variable, writes a key's variable, or leaves early
   (`Exits`: return, raise, try, except, break/continue of an outer loop).
   l gets `take`: the C backend's `gen_take` copies the value out through
   `gen_lvalue` (lists on the way made unshared) and zeroes the place (for
   `get`, `D__unique` then `D__find`, the default when missing); native's
   `store_taken` does the same through `lvalue_addr` or
   `msrn_dict_take_at`. Changing l then finds it unshared.
   Any default of the right type (`?? Stats()`) works: both backends make it
   only when the key is missing (C: an `if`/`else` with the default's
   temporaries released inside).
6. **Text on the stack** (`stack_text`; `reads_only_params` in
   `own_module`): an interpolation whose value is only read gets
   `interp.stack`. Reading (`reads_child`) means: an argument of `print` or
   `len`, either side of `contains`/`starts_with`/`ends_with`, the key of
   `d.get(k)` or of `d[k]` when that isn't an assignment target, a side of
   `== != < <= > >= in`, a part of another interpolation, or an argument for
   a `reads_only` parameter. A temporary in such a place qualifies directly; a
   variable `k = "..."` (immutable, a declaring assignment or a `let`)
   qualifies when every use of it reads (`only_read`: uses counted by
   `count_uses` equal the reading ones, not captured, not in a `defer`). A
   txt parameter is `reads_only` by the same test (defers allowed: the
   caller's frame outlives them), repeated until nothing changes. The C
   backend builds such text with `msr_sb_on` in a `char[sizeof(msr_strbuf) +
   OWN_STACK_TXT]` declared where the text is made (same C block as the
   variable) and finishes it with `msr_sb_finish_on`; native numbers the
   sites per function (`own_stack_slots`, lambdas excluded), reserves
   `OWN_STACK_TXT` bytes each below the saved registers (`stk_base`) and calls
   `msrn_finish_on`, which copies the shared text buffer into the area and
   keeps the buffer's memory. Either way the txt has `buf == NULL`, so
   retain and release do nothing; text that doesn't fit goes to the heap as
   usual. Soundness rests on `reads_child`: nothing listed there keeps its
   operand or returns a view of it.
   Beyond interpolations (`stack_candidate`): `a + b` of text (reading its
   parts when the `+` is itself on the stack), `txt(x)` of a non-text, and
   non-constant list literals of `int`, `float` or `bool` (`num_list`), for
   which reading also means `for x in xs`, `xs[i]` (not a slice, not a target),
   `sum`, and either side of a list `+`; txt and number-list parameters can
   be `reads_only`. A stack list is a buffer `{rc = OWN_STATIC_RC, len, cap,
   data[n]}` in the frame (C: a block-scope struct; native: `32 + 8n` bytes),
   never freed and copied by any change. Native areas have their sizes from
   `stack_size` and offsets from `own_stack_layout` (`Expr.slot`, the end of
   the area below `stk_base`); `finish_txt` finishes text into one.
7. **Constant lists** (`own_const_list`): a non-empty list literal whose
   items are literals of the element type itself (`int`, `float`, `bool`,
   `txt`; a leading minus allowed) is emitted once as static data with a
   count of `OWN_STATIC_RC` (2^62), which never comes down to 1: it's never
   freed, and changing a holder copies it (`__unique` sees it shared). C: a
   block-scope `static struct { rc, len, cap, data[n] }` cast to the list's
   buffer type; native: a `KL<n>` buffer in `.data` (writable: its count
   moves). The temporary takes its reference with one uncounted increment,
   like a fresh list's count of 1.

8. **Moves on a branch's last use** (`mark_path_last`, during `scan_fn`):
   the scan records every use with the if/match arms around it (`Arm`
   path). A use is `path_last` when every later use of the variable is in a
   different arm of an if or match that also holds this one (`exclusive`),
   it is in the declaration's loops, and it is alone in its statement,
   except that `d[k] = v` may read k in v first (`dict_key_target`: v is
   computed before the key is stored; the C backend hoists v when k is a
   variable). `own_no_move` treats it like the last use, so
   `if key in d: ... else: d[key] = v` hands key to the dict.
9. **Arguments read in place around calls** (C backend, `fixed_name` /
   `guard`): an argument, receiver or index that later code in the
   statement could change is copied first (`materialize`), unless it is a
   name nothing can change: an immutable local, or a parameter outside a
   method that changes self. Such a name is recorded in `fixed_now` until
   its statement ends, and `no_move_reason` refuses to move it meanwhile (a
   comprehension later in the same statement can't take it away).

`--explain` says why a variable kept a reference of its own (`Local.why`,
set by `try_borrow` and `only_read`; printed by `explain_why` in
codegen.c): its source changes or may be moved at a given line, a defer or
lambda uses it, or a given line keeps it (so it couldn't go on the stack).

10. **Matches in place** (`ST_MATCH`, `match.in_place`): a match whose
    subject is a place no case writes or may move (`Writes`, `Uses.moves`,
    as for borrowing) reads it where it is. The C backend takes the place's
    address once (`gen_match`), native keeps it in the subject's home (a ptr
    home, `store_address`); a parameter or another fixed name needs no
    analysis. Pattern names borrow from the subject. A match with `var`
    names (checker: `match.by_ref`, `Pattern.var_binds`) works on the
    subject through `gen_lvalue` / `lvalue_addr`, which unshare it; its
    names are by_ref locals pointing at the payload, and the checker refuses
    any other use of the subject's variable inside such a case
    (`own_mentions`). `Writes` counts it as a write.
11. **Fixed names** (C, `fixed_name`): an immutable local, a parameter,
    self or its fields in a method that doesn't change self, and struct
    fields, tuple parts and list elements of those. Callers protect what
    they pass to a method that changes its receiver (`has_var_arg`:
    anything not fixed is copied first), so a parameter's value is out of
    the callee's reach. `guard` copies an operand around later code only
    when it isn't fixed; `has_call` doesn't count `len`, `abs`, `min`,
    `max`, `contains`, `starts_with`, `ends_with` and `get` (they change
    nothing and can't panic).
12. `try f()` passed on owned (`gen_owned`) moves the value out of the
    call's result instead of retaining it. `EX_TRY` takes the call's result
    temporary off the release list: on failure its error moves out (no
    retain, no release of the result), on success `(r).val` becomes the
    statement's temporary. `return try f()` whose result type is the
    function's returns f's result whole (`ST_RETURN`). A managed enum where
    only some variants hold counted data gets `__retain` / `__release` as
    inline tag tests (`enum_rc_mask`) calling `__retain_slow` /
    `__release_slow`; result retain/release are inline; a dict's `get` is
    always inlined (the optional is built in place). `for i, x in enumerate(xs)` (xs a
    list variable or field; checker `check_for`) loops over xs and sets
    `for_.index` from the loop's counter, with no list of pairs.
13. **Trees of boxed fields** (decision 164), three moves that work together
    on `n.left = insert(n.left, k)` code:
    - Inside `if p:`, uses of the unwrapped p count as uses of p (`scan_use`
      records `base(l)`), so p's last use may be one through the unwrapped
      name; there the value moves out of the optional (C: `(p).val` then
      `p = {0}`; native: `gen_as_mk` takes `p`'s words from offset 8). A
      parameter stored that way (`var n = node`) becomes kept (`kept_at`
      looks through `base`).
    - `x = f(..., x, ...)` (`mark_self_replace`): the one read of x in the
      value may move x, even in a loop (`root = insert(root, k)`), unless a
      `try` or `except` could leave the statement early.
    - `p.f = g(p.f)` with f a boxed field, the read going to a kept parameter
      of g, nothing else in the statement mentioning p, and g unable to fail
      (`box_take_block`, sets `Expr.take`): the value moves out of its box
      (C `BX__take` / `BX__take_opt`; native inline, `msrn_rbox_free` for an
      unshared box, `msrn_rbox_unshare` for a shared one, which retains the
      value before giving up the box's reference). The slot is left empty
      until the assignment replaces it.

Two runtime changes go with these. `text.split` makes its pieces with
`msr_txt_view` (a view not yet counted) and counts all of them at the end
with `msr_txt_share(s, len(parts))`. Lists of txt retain and release their
items with `msr_txt_retain_n` / `msr_txt_release_n`, which change each run
of items sharing a buffer (split's pieces) once. And releases are written
`if (rc > 1) { rc--; } else free`, so freeing a value nobody else holds
doesn't write its count first.

Measured with `-DMSR_COUNT_RC` (§8): binarytrees 22.3 M reference count
changes → 7.4 M, wordfreq 12.0 M → 6 thousand; over the test programs that
run to the end, 1.02 M → 0.82 M, with no program doing more. With steps 6 and 7, split
counting once, and frees counted apart (§8): binarytrees 0 changes (7.4 M
frees), strbuild 6, the test programs 173 thousand changes and 245 thousand
frees.

## 7a1. Threads (`spawn`, `wait()`)

- Checker: `EX_SPAWN` takes a `CALL_FN` of a non-extern function without
  var arguments; its type is `task_of(R)` (`TY_TASK`, R = the call's type,
  possibly `R!` or void). It spoils every enclosing loop region, is refused
  in arenas and defers, and sets `Module.uses_threads`. `t.wait()` is
  `BI_WAIT`, typed R, so an `R!` must be handled like any failing call.
  `t.done()` is `BI_DONE`, a bool that never waits (`msr_task_finished`:
  a zero-timeout wait on the thread on Windows, a flag the thread sets as
  its last step elsewhere, in the padding after `joined`, so the task
  header keeps its size). A `spawn` statement on its own is an error.
- A lambda whose body is `try ...` (or one checked against an `R!`
  function type) gets an `R!` result: `check_lambda` gives `fn->ret` a
  result type before checking the body, so the `try` is allowed, and its
  one statement is a `return` of the body's R (an expression statement
  for `!`).
- One extern may return a managed value: `msr_net_keeper`, a `channel[int]`
  the runtime makes with the socket handle queued and a drop that closes
  it; `net`'s `Conn`, `Listener` and `Udp` hold one each (decision 187).
- C backend: the program gets `#define MSR_THREADS 1` before the runtime.
  Per R, `task_struct` emits `TK_<R> { msr_task h; R res; }` and its drop;
  per site, `gen_spawn` emits `SP<n> { TK k; args... }` and `SP<n>__run`
  (calls the function, stores the result, releases the arguments that
  aren't kept parameters), then at the site allocates the block, stores
  the arguments owned, and `msr_task_start`s it. A task value is
  `msr_taskp` (a counted pointer). `wait` joins and retains a copy of the
  result.
- Runtime (`MSR_THREADS`): `MSR_RC_INC` / `MSR_RC_ADD` / `MSR_RC_DROP` /
  `MSR_RC_DROPN` are atomic while another thread runs (`msr_mt` counts the
  started threads that haven't finished: up before `msr_task_start`
  creates the thread, down as the thread's last step; at 0 the counts are
  plain), and a count of 1 is still freed without a write;
  `MSR_LIVE` too; `MSR_TLS` makes regions, chunk pools, a C call's error and
  the random state per thread; `MSR_SET_LAST` writes a dict's lookup cache
  only while unshared; the hash seed is made in `msr_rt_init`. Generated
  helpers always go through these macros (plain when not threaded);
  copy on write releases the old buffer through the type's release.
- Native: a task is `MK_TASK` / `EK_TASK` (a counted pointer to the
  runtime's `NTask` block: task header, result kind, failure and error, 64
  bytes, then the result and the arguments). `gen_spawn` hands the
  arguments to the block (`give`, owned) and starts it; each site gets an
  `SP<n>` routine (in `g->spawns`) that the thread runs with the block in
  rcx: arguments as `gen_fn_call` passes them, the result stored, then
  `msrn_task_done` (a failure moves into the block) and the release of the
  arguments that aren't kept parameters. `wait` calls `msrn_task_wait`,
  which copies the result out (+1) or makes the task's error this thread's,
  then `fail_check`s like any failing call. In a program that spawns
  (`g->threads`; the assembly says `; messer: threads`, and the compiler
  then links `native_rt_mt*.o`, built with `MSR_THREADS`): inline counts
  test `msr_mt` (the runtime's count of running threads) and use `lock inc` /
  `lock dec` out of line only when it isn't 0 (`emit_inc`, `dec_or_last`,
  `txt_inc` / `txt_dec` in stubs; a locked decrement that reaches 0 sets the
  count back to 1 and takes the freeing path), and the error state is per thread,
  found at `gs:[0x1480 + 8 * msrn_tls_slot]` (a Windows TLS slot each thread
  points at its own `{failing, err}` block).

- **Channels** (`channel[T]`, `TY_CHAN` via `chan_of`). The parser reads
  `channel[T](` as a call with `call.type_arg` (the brackets hold a type
  when a call follows them); the checker makes it `BI_CHAN_NEW`, and
  `send` / `recv` / `close` are `BI_SEND` / `BI_RECV` (gives `T?`) /
  `BI_CLOSE`. A `send` spoils every open region candidate (the value leaves
  for another thread). `for v in ch` is rewritten by `for_channel` into
  `while true: v = ch.recv(); if v: body else: break` (ch must be a name or
  field). Runtime: `msr_chan` (counted, a lock and a condition variable, a
  ring of esz-byte elements in plain malloc memory, `drop(chan, elem)` for
  what's left); `msr_chan_recv` waits in 50 ms steps and panics when
  nothing is queued, it isn't closed and `msr_mt` is 0 (no other thread can
  send). C: `msr_chanp`, `CH_<T>__drop` per channel type of counted values,
  `send` passes a temporary owned by address. Native: `MK_CHAN` / `EK_CHAN`
  (a counted pointer, handled where tasks are: `gen_task` serves both),
  `msrn_chan_new(kind)` (elements at least a word, so numbers keep their
  64-bit form), `chan_send` hands an owned value from a temporary that is
  then zeroed, `recv` writes into an optional temporary at +8 and stores
  the flag.

## 7a0. Regions for loops (inferred)

- Checker: every `for`/`while` body (not the hidden loops of comprehensions)
  opens a `RegionCand` on `Checker.regions`, remembering `locals.len` at the
  start of the body. `region_escape` runs at the same places as the
  `with arena` checks (assignments and unpacking into existing variables,
  `var` arguments, mutating built-in methods, user methods on a receiver or on
  `self`): a write rooted at a managed variable declared before the body (or at
  `self` of a managed struct) clears `ok` for that candidate. User methods are
  only known to mutate at the end, so their candidates are recorded in
  `Deferred.spoil` and cleared then. `raise`, `try` and returning a managed
  value clear all open candidates (`region_spoil_all`). So does a call of the
  program's own code handed a channel (an argument, the receiver or `self`
  whose type holds one, `holds_chan`): the callee can send loop memory to
  it, and that outlives the iteration (decision 153). A call that might
  reach one unseen (a function value, which may have captured a channel; an
  interface method; an argument holding either) records its loops in
  `Checker.chan_spoil`, cleared at the end of checking only if the program
  makes a channel type at all (`chan_types`). When the body is done,
  `Stmt.region = ok`. Lambdas, generic copies and constants get their own
  empty candidate list.
- Codegen: `gen_loop_body` emits `msr_region_begin_budget(262144)` at the top
  of the body when `Stmt.region` is set and the body can allocate
  (`block_allocates`), and marks the body scope as an arena scope, so
  `unwind_to` ends the region on every exit (end of iteration, `continue`,
  `break`, `return`).
- Runtime: regions have a budget (0 = unlimited for `with arena`); past it,
  allocations come from the heap with `in_region = 0` and are freed by
  reference counting as usual. Ended regions keep their 64 KB chunks (up to 16)
  and region structs in pools, so starting a region per iteration costs a
  couple of pointer moves. `msr_native_fail` builds its error text outside any
  region, because it outlives the call.
- Refcounting still runs inside regions; `msr_free` ignores region memory.
  That's why a missed escape would be a bug: the checker rules above are what
  keep values from outliving their iteration.

## 7a. `unsafe`

- Parser: `unsafe:` → `ST_UNSAFE` with a block. Types: `ptr[T]` is `TY_PTR`
  (interned by `ptr_of`), C type `T *`. `alloc[T](n)` is parsed as a call whose
  callee is the index expression `alloc[T]`; `check_call` spots it
  (`check_alloc`) and turns it into `BI_ALLOC` with the element type in
  `call.conv`. `free` is an ordinary built-in name (`BI_FREE`).
- Checker: `unsafe_depth` counts open blocks and is reset to 0 for every
  function body, generic instance and lambda (unsafe is lexical). One wrapper
  around `check_expr` enforces the containment rules for every expression: a
  `ptr` value outside unsafe, or a type with a pointer inside it
  (`ptr_nested`: lists, dicts, optionals, results, tuples, function types), is
  an error. Signatures (only `extern fn` may take or return pointers), struct
  and enum fields, and generic arguments are checked where they're declared.
  `mutability` treats `p[i] = v` as a write through the pointer (allowed even
  if `p` itself is immutable). `stmt_returns` / `has_break` look inside
  `unsafe` and `with arena` blocks.
- Codegen: `Gen.unsafe` is on while generating the block (and for its
  `defer`s, which remember it in `DeferEntry`). Then `binop` emits
  `(T)((uint64_t)a OP (uint64_t)b)` for `+ - *` (wrapping, no UB), unary minus
  likewise, list reads use `L__at_raw` and writes `L__at_mut_raw` (copy on
  write kept, bounds check dropped). `p[i]` is plain C indexing. `alloc` calls
  `msr_raw_alloc` (calloc, panics on a negative count or out of memory) and
  `free` calls `msr_raw_free`: raw memory is outside regions, reference
  counting and the leak counter.
- Wrapping operators `+%` `-%` `*%` reuse this for one operator: the lexer
  has `TOK_PLUS_WRAP` etc., the parser turns them into the plain operator with
  `binary.wrap` set, and the checker allows only integers (and skips the
  `[x] * n` / `"-" * n` / `s = s + x` rewrites for them). The C backend turns
  `Gen.unsafe` on just around that `binop` (operands were generated before, so
  they keep their checks); native's `gen_int_binary` uses `ck = checks(g) &&
  !wrap`, and `int_tree` leaves a wrapping node to it when checks are on.
  consteval computes them in `uint64_t` and `v_int` cuts to the type. hoist.c's
  `same_expr` tells `a +% b` from `a + b`.

## 7b. Compile-time constants (`consteval.msr`)

After a successful check, `eval_consts` runs each constant's expression with a
tree-walking interpreter and stores the result as a literal expression in
`ConstDecl.folded` (`EX_INT`/`EX_FLOAT`/`EX_BOOL`/`EX_STRING`, or `EX_LIST` of
them). Codegen then emits numbers and bools as `static const` C initializers,
txt as a static literal (no allocation), and lists as a literal built before
`main`.

- Values: `Value` (int bits + type, double, bool, txt in the arena, `VList`).
  Lists are copied when stored, so changing one in place is always safe.
- Frames are `(Local *, Value)` slots; calls get a fresh frame. Supported:
  numbers, bools, txt, lists; `if`/`while`/`for` (ranges, lists, txt), `break`,
  `continue`, `return`; user functions with plain parameters; comprehensions;
  `len`, `abs`, `min`, `max`, `sum`, `append`, `contains`, `repeat`,
  conversions; interpolation of ints, bools and txt.
- Arithmetic follows the runtime exactly (checked overflow per integer type via
  128-bit math, Python-style `//` and `%`, `/` gives a float).
- Anything else, a panic, more than 50 million steps, recursion deeper than
  1000 calls, or a constant that depends on itself through a function is a
  compile error naming the constant and where it failed. The checker no
  longer limits what a constant's expression may contain (only lambdas and
  struct constructors are rejected); a constant is checked with the
  surrounding function's variables hidden.

---

## 7c. The native backend (`native.msr`, phase 6)

`messer build --native` replaces the last two steps of the pipeline:

```
checker ──► native.c ──► file.asm ──► nasm -f win64 ──► .obj ──► link with build/native_rt.o ──► executable
```

On Linux and Intel Macs it's the same code with `nasm -f elf64` or
`-f macho64`: the runtime's functions take the Windows x64 calling
convention there too (`__attribute__((ms_abi))`), and C functions a program
calls get small wrappers in C that the driver compiles alongside
(decision 185). `MESSER_NATIVE_TARGET=windows|linux|macos` with
`--emit-asm` writes another system's assembly, to check it there with NASM.

The runtime isn't rewritten: `runtime/native_rt.c` includes `messer_rt.h`
and adds small exported functions (`msrn_panic`, `msrn_put_i64`,
`msrn_println`, `msrn_pow_i64`, ...). `make` compiles it twice, with and
without overflow checks (`build/native_rt.o`, `build/native_rt_release.o`).
So `--native` programs print floats, pad formatted values and word panics
exactly like C-backend programs. gcc is still used as the linker for now.

**Scope.** `codegen_native` returns NULL with a reason (`"values of type txt
yet (tour.msr:10)"`) the first time it meets something outside the slice
(`unsupported()`), so a program is never half-compiled. Only functions
reachable from `main` are generated, so an unused standard-library function
that uses text doesn't block a program.

**Loop clean-up first (`hoist.c`, decisions 162, 166).** Before `own_module`,
`hoist_module` rewrites the checked AST (native only; gcc does the same for
the C backend; `MESSER_NO_HOIST=1` turns it off for A/B):
- `idx_block`: `a[f(x)][g(y)] op= v` with a call-free v gets each calling
  index in a hidden let first (native reads the target twice).
- `acc_block`: an accessor method (one `return <number>` or one assignment
  into self, plain, each parameter used once) called on a variable or field
  path with call-free arguments becomes its body, with the receiver and
  arguments put in (`m.get(r, c)` -> `m.data[r * m.n + c]`).
- `unroll`: a `for` over constant bounds with at most 4 rounds and a body
  of assignments and `if`s that declares nothing, calls nothing but
  `len`/`abs`/`min`/`max` and doesn't jump becomes one copy per value
  (`dup_block`, a deep copy keeping the checker's types; the loop variable
  replaced by the number, `subst_*`).
- `share_body` (loop, `while` and function bodies): a costly value (`*`,
  `/`, `//`, `%`, `**`, an element read, `len`) written twice or more, whose
  variables the body never changes, becomes a hidden `__hN` let at the top.
- `hoist_loop` (range loops known to run at least once: constant bounds):
  costly values whose variables the loop doesn't change (`Writes`: assigned,
  declared, `var` arguments, receivers of changing methods, self) become
  `__hN` lets before the loop; identical ones share one.
- Both only take values from places evaluated every round (not after
  `and`/`or`/`??`, not in `if` branches), in statements preceded only by
  quiet ones (no calls but those four, no jumps, no loops): so no panic or
  output moves or appears. Element reads may hoist a whole row
  (`g[r]` of a `list[list[int]]`); own.c then usually reads it in place.

**Calling convention.** Windows x64 everywhere, also between Messer
functions: the first four arguments in `rcx, rdx, r8, r9` / `xmm0-xmm3` by
position, the rest on the stack above 32 bytes of shadow space; results in
`rax` / `xmm0`. Extern C functions (`math.sin`) are called directly; `sqrt`,
`isnan` and `isinf` become instructions.

**Per function** (`gen_function`):
1. `scan_block` finds every scalar local, including hidden ones (a `for`
   loop's end and step), and weighs each use by 8 per enclosing loop. It
   also gives each a live range in statement positions (`Home.first` /
   `last`): from its first mention to the end of the last statement that
   mentions it; through the whole of any loop it's mentioned in, unless the
   loop made it (locals are block-scoped, so a body's local or an inner
   loop's end is set again before each read and needn't cross the back
   edge: the inner loops of one outer loop share registers); to the end
   of the compound statement that made it (a loop's end, a match's subject);
   parameters, self and captures for the whole function. A `spawn`'s
   arguments count as mentions (they're read on this thread); the spawned
   call itself is never looked at for inlining.
2. The heaviest get callee-saved registers: `rbx rsi rdi r12-r15` for ints and
   bools, `xmm6-xmm15` for floats, each the first register held by no
   heavier local whose range meets its own (so the locals of loops that
   follow one another take turns). A function with `defer` gives every local
   a register of its own (a deferred block runs at the way out). The rest
   get stack slots `[rbp-n]`. Managed values (text, lists, structs) stay in
   memory, since the runtime takes their address, but a *borrowed* one
   (`Home.ptr`: a managed parameter, `self`, a `for x in xs` element, a
   match subject or binding read in place) only holds an address, and that
   competes for an integer register like any int (`home_tv` then gives a
   `TV_PARAM` with `off = -(reg + 1)`). Uses of `self` count toward its
   weight (fields, calls of its own methods), and so do a match's arms
   toward its subject's.
3. The body is generated into a buffer; then the frame size is known
   (saved registers, slots, temporaries, outgoing arguments, 16-byte aligned,
   pages touched in order when it's over 4 KB) and the prologue is written.
   The prologue saves only the callee-saved registers the function body
   itself uses; a register used only inside branches or cases is saved by
   those scopes (decision 147, under scoped locals below). It zeroes only
   the temporaries the body itself makes (decision 148, under temporaries).

**Expressions** leave their value in `rax` or `xmm0`. Literals and locals
are used in place as operands (`add rax, rbx`, `mulsd xmm0, [rel F3]`).
Another intermediate value waits in a scratch register (`r10-r11`,
`xmm2-xmm4`) when the other operand can't call a function (`calls()`), else
in a stack slot. When neither side calls, the right side is computed first
and waits in the scratch register while the left is computed in `rax` /
`xmm0`, so `a*a - b*b` is two multiplies, a subtract and one move.
Expressions built only of operands, `+ - * /` (ints: `+ - * & | ^`, shifts
by a constant) and unary minus, and for floats `sqrt`, are computed
straight into whichever register wants them (`flt_tree`/`flt_into`,
`int_tree`/`int_into`): a variable's own register on assignment, a scratch
register for a value kept aside, with partial results in `xmm2-xmm5` /
`r10-r11`. `dx = a.x - b.x` is one load and one subtract into `dx`'s
register, and `x = x * k + c` works on `x`'s register in place; anything
else that reads the target register is computed in `xmm0` / `rax` first.
A constant stored to `xs[i]` in a versioned loop is one `mov` with an
immediate. Conditions compile to compare-and-jump (`cond_jump`), with
`and`/`or` short-circuiting and nan comparisons false (`ucomisd` + parity).
`x == none` / `x != none` (so `if x:` on an optional) compare x's first
word with 0 and jump (decision 151), instead of making a 0 or 1 in `rax`
and testing that. Right after `x = d.get(k)` (`store_bits`), which stores
the flag as 1 on one way and 0 on the other, `if x:` adds no compare at
all: each way jumps (or falls through) to where the test would have sent
it, the stores kept for later reads of `x` (decision 152; `store_bits`
records where its two ways meet, and the test checks that nothing was
emitted since).

**Text (`txt`).** A txt is the runtime's 16-byte `{ptr, int32 len, uint32
back}` and never lives in a register itself (a borrowed one's address may):
locals have 16-byte slots, literals are static structs in `.rdata`
(`TS<n>`), and expressions return a `TV` that says where the value is (a
local, a borrowed parameter, a literal, or a temporary). Values travel by
address to `msrn_txt_*` wrappers, which write owned results to an `out`
address. A function returning a managed value gets the caller's (empty)
result temporary as `out`; `return E.V(a, b)` whose field values call
nothing is written there directly, tag and fields, with the words the
variant doesn't fill zeroed (`return_variant`), instead of through a
temporary that's copied and then emptied. Likewise `x = f(...)` declaring
`x` (`store_call_into`) releases and empties `x`'s slot and passes it as
`f`'s `out` (`g->out_into`), so the result lands in place; declarations
only, since then nothing else holds the slot's address and the call can't
read it. `return f(...)` and `return try f(...)` of the same kind
(decision 149) do the same with the function's own `out`: `gen_return`
sets `g->out_into` with `g->out_tv` the caller's temporary (a `TV_PARAM`
at `out_off`), so `f`, called or inlined, writes there itself; the caller's
temporary is empty and only this function fills it, and a failing call
leaves it empty. tiny's `eval` returned `binop`, `call` and the inlined
`lookup` through a temporary copied over and emptied (six stores and three
loads per node). The peephole pass turns a load from a slot that the previous
instruction stored from a register into a register move.
- Every txt local owns one reference. `store_txt` makes the new value owned
  (+1 if borrowed), releases the old one, then copies 24 bytes, so `s = s`
  and `s = s + "x"` are safe. Locals start empty and are released in the
  epilogue (keeping `rax`/`xmm0`). **Scoped locals** (decision 146): the
  scan also records, for each local, the innermost *scope* that holds every
  mention of it. Scopes are the function body (0) and, outside loops,
  arenas and inlined bodies, each `if` branch and `match` case
  (`scan_scoped`; `g->scopes` is a tree with parent and depth, and
  `scope_meet` widens a local's scope on each `use`). A counted local
  of its own (not a parameter, not borrowed, not `bits`) whose scope isn't
  0 has `h->sc` set. Its scope's `gen_block` empties it on the way in
  (`scope_enter`, `put_empty`) and releases it at the block's end
  (`scope_leave`, `put_release_home`); the prologue and epilogue skip it. A
  `return` or fail stub inside leaves through `exit_label`: the innermost
  entered scope's way out, in the cold section, which keeps `rax`/`xmm0` in
  the save slot (label x), releases that scope's locals (label y) and jumps
  to the enclosing scope's y, ending at `ret_y`. That's the epilogue's label
  past its own keeping (`g->ret_kept` makes the epilogue restore them).
  Var parameters go back to the caller after all of it. A function with a
  `defer` keeps one scope (a deferred block runs at the way out and may read
  any local). tiny's `eval` had ten such locals across its cases; every call
  emptied and checked all ten.
  **Scoped register saves** (decision 147): the same scopes save the
  callee-saved registers. After allocation, each register gets the list of
  scopes it's used in: a local's scope, or for an inlined function's local
  (`Home.inl`) each scope it is inlined in, recorded per mention in
  `g->inl_at` (each inlined copy sets its locals before reading them, so
  nothing flows between copies). Those whose scope has an enclosing scope
  in the list are dropped, and the rest save it (`g->sc_isave` /
  `sc_fsave`, bit per register). Scope 0 is the prologue and epilogue.
  `scope_enter` keeps them in their usual slots (`g->isave` / `fsave`), and
  `scope_leave` and the scope's way out put them back (`put_saves`). A match
  case's bound names belong to its scope (`scan_bound` in the pushed scope),
  so `gen_arm` enters the scope before binding them (`g->scope_pre` tells
  `gen_block` it's done). Two scopes one after another may each save the
  same register; neither is in a loop. tiny's `eval` now saves `self` and
  the node's address on entry, and each case saves the registers it uses.
- Parameters are borrowed: the callee gets the caller's address. A function
  returning txt receives the address of the caller's temporary as a hidden
  first argument (the other arguments move one position).
- Temporaries (`new_temp`) live in a per-function area: temporary `k` is at
  `[rbp-TQ<n>_<k>]`, an `equ` written after the function, once the number of
  temporaries and the largest kind among them (a struct can be bigger than a
  txt's 24 bytes) are known. `gen_stmt` releases a statement's temporaries
  when it ends; a released or moved slot is zeroed, and all of them start
  zeroed, so releasing one again (or one a skipped branch never filled) does
  nothing, whatever kind it held before. **Scoped temporary zeroing**
  (decision 148): `new_temp` records each slot with the scope it's made in
  (`g->tuse`, the scope being generated is `g->gsc`, set by `gscope_begin`
  in `gen_block` and `gen_arm`), and each scope where its code begins
  (`g->sentry`, a body offset). After the body, `put_temp_zeroing` zeroes
  each slot where the outermost scopes making it begin, like the register
  saves: the function's start (16 bytes at a time through `xmm5`) when the
  body itself makes it, else each such branch or case on its way in (a word
  at a time, since nothing there says `xmm5` is free). That's enough because
  every use leaves the slot empty again, and scopes aren't in loops. tiny's
  `eval` zeroed 13 words on every call; now each case zeroes its own few. `if`/`while`
  conditions that make temporaries are decided first and release them before
  jumping (`cond_stmt`), and `return` releases every live one, so no jump
  skips a release.
- `s += "{...}"` / `s += txt(x)` that don't read `s` format straight into
  `s`'s buffer (`msrn_take` + `msrn_finish`), like the C backend.
- `messer test` runs every program with the leak check, which proves the
  counting: a missed release fails the test with exit code 102.

**Lists.** A list variable holds a pointer to a runtime buffer
`{rc, len, cap, kind, data[]}` (NULL when empty). `kind` names the element
type (int, float, bool, txt, list), so one set of runtime functions
(`msrn_list_*` in `runtime/native_rt.c`) releases, copies, compares, sorts
and prints every list type, nested lists included. Lists follow the same
ownership rules as text (they are "managed": `MK_LIST` beside `MK_TXT`).
- **Reading `xs[i]`** (`elem_read_addr` → `elem_at`) checks inline that the
  list isn't empty and `0 <= i < len`, then addresses `data + i * size`.
  Anything else (a negative index, out of range) goes to an out-of-line slow
  path that calls `msrn_list_at`, which handles negatives and panics with the
  C backend's message. A computed index (`xs[len(xs) - 1]`) goes straight
  into `r8`, where `elem_at` wants it, rather than through a stack slot:
  finding the list only touches `r9` (decision 152).
- **Writing** adds a test that the buffer isn't shared (`rc == 1`); otherwise
  `msrn_list_at_mut` copies it first (copy on write). `lvalue_indices`
  computes every index of `grid[i][j]` first (innermost first, like the C
  backend), then the value is computed, then `lvalue_walk` finds the element.
  A txt or list element's old value is released before the new one is stored.
- **Elements read as txt or lists** (`names[i]`, `grid[i]`) are copied into a
  temporary with +1, so changing the list later in the statement can't pull
  the value away.
- **Borrowed operands are read before later calls** (`stable()`): in
  `print(m, m.pop())` or `f(xs, g())`, a borrowed list or text gets its own
  reference when something after it can call a function, as in the C backend.
- **Comprehensions:** the checker already turned them into a loop that pushes
  into a hidden local; `gen_list` empties that local, runs the loop, and moves
  the result into a temporary. Over a range without a filter, `gen_for` first
  makes room for `b - a` elements (`msrn_list_reserve`); when the element is
  a constant number or bool, one `msrn_list_fill` writes them all and the
  loop is skipped.
- **Loop alignment:** each loop's first instruction is on a 16-byte
  boundary (`put_loop_label`: `align 16` with NASM's `smartalign` long
  NOPs), so a loop's speed doesn't depend on where the code before it ends.
- **`for x in xs`** loops over its own reference (a snapshot), so changing
  `xs` inside the loop copies the list instead of disturbing the loop.
- `var` list and txt parameters get the address of the caller's variable,
  which is how managed parameters are passed anyway.

**Structs.** A struct value is its fields in memory, in declaration order,
each at a multiple of 8 (a bool uses the first byte of its 8; nested structs
sit inline). Structs are managed values too (`MK_STRUCT + i`, `i` its number
in the per-program registry `sts`, laid out by `struct_id`), so locals,
temporaries, parameters (borrowed, by address), `var` parameters and results
(the hidden out address) follow the txt rules unchanged; copying one copies
its words and retains what's inside. A struct with a field the backend can't
handle yet (`u8`, an optional...) makes the whole struct unsupported.
- **Descriptors.** For each struct the program's read-only data gets
  `SD<i>`: size, field count, whether any field holds references, the name,
  and per field its offset, kind and name. A field's kind is an element-kind
  number or another descriptor's address, which is also what a list of
  structs stores as its element kind. The runtime's `ev_retain`,
  `ev_release`, `ev_eq` and `ev_repr` recurse through descriptors, so
  retain, release, `==` and printing work for any struct, nested lists and
  structs included (`msrn_val_*`, `msrn_put_val`). Two stubs per struct,
  `SR<i>` / `SX<i>`, load the descriptor and jump to the runtime, so generated
  code retains or releases any managed value with `rcx` = its address. A
  struct of plain numbers needs no stubs and no calls at all. For an enum
  where only some variants hold counted data (`enum_rc_mask`), call sites
  and the epilogue test the tag (`bt` against the mask) and skip the call,
  the stub returns before making a frame, and a home of it starts with only
  its tag zeroed when variant 0 holds nothing counted; an optional skips
  the call when empty. `frames[i].get(k)` and `k in frames[i]` look the
  dict up where it is when the key runs no code (`dict_in_place`). A
  borrowed `x = d.get(k)` (own.c) of counted values gets a `bits` home:
  `store_bits` copies the found value's bytes into the optional without a
  count, and the home is never zeroed, released or emptied by a region (a
  copy out of it, like `return x`, retains as usual).
- **Division by a constant** (`int_div` → `div_by_const`): `x // c` and
  `x % c` for a literal c > 0 use no divide instruction. A power of two is
  `sar` (floor division) or `and` (the floored remainder); any other c a
  multiply by a magic number (`magic_s64`, Hacker's Delight 10-1) giving
  the truncated quotient, then the remainder `n - q * c`, then the
  Python-style fix-up (a negative remainder: add c, or take one from q).
- **Jump tables** (`gen_match`): a match on an enum of four or more
  variants whose patterns are all variants or `_` jumps through a table
  of arm labels (`JT<n>`, in the data section) indexed by the tag.
- **`d[k] = f(d.get(k) ?? x)`** for a dict of numbers or bools (`gen_upsert`,
  both backends; k and d variables or fields, no other calls in f): one
  lookup. C: `__unique`, `__find_h` with the hash (skipping the last-key
  cache), the old value or x, then the value stored in place or `__setb`.
  Native: `msrn_dict_upsert` gives the value's slot (inserting the key)
  and whether it was there (`msrn_dict_upsert_t8` for a text key: a short
  path with 32-byte entries, falling back to `nd_put` for an empty or
  shared dict); the `get` node reads the old value through
  `g->subst` while f is computed.
- **Rows read in place:** `t[i][j]` reads the row `t[i]` where it is when it is a
  place and the index calls nothing (`elem_read_addr`); a counted copy of
  the row made `t[i][j] = t[i][j - 1] + 1` copy the row on every write.
- **Runtime shortcuts** (decision 165 and after): `msrn_dict_put` and
  `msrn_dict_remove` hash and compare int keys inline on an unshared dict
  (remove walks the index once); new entries are cleared and keys copied
  word by word (`nd_wzero`/`nd_wcopy`), releases only for kinds that
  count (`ek_rc`); `msrn_list_release` of a list of structs collects the
  counted fields once and releases them per element; `len(s)` and `s[i]`
  are generated inline for a buffer whose `ascii` flag is 1 (else
  `msrn_txt_len` / `msrn_txt_char_at`); `<`/`<=`/`>`/`>=` against a
  one-character literal compare the first byte inline. Small fixed copies
  avoid `memcpy`: on Windows it is a call into ucrtbase.dll.
- **Peephole** (`peephole`, run on the finished text by `codegen_native`):
  exact whole-line rewrites only: `jcc A / jmp B / A:` becomes `jncc B / A:`,
  `jmp A / A:` loses the jump, a `jmp` right after a `jmp` goes (it can't be
  reached), and `mov r1, r2 / mov r2, r1` keeps the first.
- **Fields.** `field_root` follows a chain like `a.b.c` (or a field of self
  named alone) to the value it starts from and the total offset. Rooted at a
  local, the field is read in place: an int or float field of a struct local
  is an ordinary operand (`qword [rbp-n]`, `local_field_op`), and assigning to
  it goes through the same code as a scalar variable. Rooted at a parameter
  or self, the address is loaded and offset. Rooted at a list element
  (`ps[i].x`), the element's address is found as for `ps[i]`, and a txt,
  list or struct field is copied out (+1) before anything can change the
  list. Assigning to a field extends `lvalue_indices` / `lvalue_walk` with a
  field step, so `bag.items[0].tags[1] = t` makes each list on the way
  unshared and releases the old value.
- **Constructors** fill a new temporary field by field in declaration order
  (missing fields take their defaults), like the C backend's initializers.
- **Methods** are functions with a hidden `self` argument (after the result
  address, if any): the address of the receiver. A method that changes the
  struct gets it through `lvalue_addr` (lists on the way made unshared); a
  read-only one on a variable or element gets the place's address; any other
  receiver is computed into a temporary first. As in the C backend, a
  receiver that names a place is found after the arguments.

**Dicts.** A dict variable holds a pointer to a runtime buffer (NULL when
empty) with `rc` and `len` at the same offsets as a list's, so `len()` and
the ownership rules are shared (`MK_DICT`, element kind `EK_DICT`). The
buffer is the C backend's design, written once for every key and value
kind in `runtime/native_rt.c`: entries `{hash, key, value}` in insertion
order (a live entry's hash has its top bit set, a removed one's is 0; the
header is 128 bytes, so a big dict's 32-byte text-to-number entries never
straddle a cache line), an open-addressing index whose slots carry the top
half of the hash, the last-found entry tried first but only when its stored
hash equals the key's (a miss costs one compare, not a text comparison),
copy on write, and a switch to SipHash when a probe runs past
`MSR_PROBE_LIMIT`. Keys (`int`, `bool`, `txt`) go to
the runtime by address (`key_src`: a txt where it is, a number in a stack
slot).
- `d[k]` calls `msrn_dict_at`, which returns the value's address or panics
  with the key (`key not found: "bob"`). As a step inside a target
  (`d[k][i] = v`, `d[k].x += 1`), `lvalue_indices` computes the key with the
  list indices and `lvalue_walk` calls `msrn_dict_at_mut`, which makes the
  dict unshared. `is_elem_index` covers list and dict elements alike, so
  field chains and places rooted at either work the same way.
- `d[k] = v` computes the value, then the key, then finds the dict, as the C
  backend does; `msrn_dict_put` releases an old value or copies in a new key
  and returns the slot to fill. With a text key and an unshared dict it
  finds the key itself; only a new key calls `nd_insert` (given the hash,
  so it isn't computed twice), and `nd_put` handles the rest. Dict literals compute each key, then its
  value. Dict comprehensions put into the checker's hidden local.
- `for k in d` loops over a snapshot; `msrn_dict_next` skips removed entries
  and hands back the key's address. It starts at `ND.first`: no live entry
  is before it (removing the entry at `first` moves it on; `nd_rebuild` resets
  it), so evicting the oldest entry again and again doesn't rescan the removed
  ones. The C backend's dicts keep the same `first`. The loop's own reference
  ends with the loop (`end_snapshot`), not with the block around it, so
  `d.remove(k)` just after the loop doesn't copy the dict.
- `d.get(k) ?? x` is compiled as one lookup (`msrn_dict_find`, NULL when
  missing) and `x` only when needed; `d.get(k)` alone fills an optional.
- **Lean text lookups** (decision 150): `msrn_dict_find`, `msrn_dict_contains`,
  `msrn_dict_at` and `msrn_dict_at_mut` (an unshared dict) handle a text key
  in a dict on the fast hash (`nd_lean`) with `nd_find_lean`, which calls
  nothing: the hash is inlined, and long keys are compared 8 bytes at a time
  (`nd_txt_eq_lean`) instead of through `memcmp`. Anything else (other key
  kinds, the strong hash, an empty dict) goes to `nd_val_any` /
  `nd_find_any`, separate functions reached by a tail call where possible.
  GCC still saves 7 registers for the probe loop, but the frame, the
  generic key kinds and the C library call are gone from the common path.

**Enums and optionals** share the struct registry (`struct_id`, `MK_STRUCT +
i`, `EK_STRUCT + i`), so copying, retaining, releasing, comparing and
printing them, and keeping them in lists, dicts and fields, is the struct
code. `SInfo.form` says which layout an entry has:
- an enum (`FORM_ENUM`) is the variant's number in the first 8 bytes, then
  that variant's fields from byte 8 (`voff[v][f]`); variants overlap, the
  size is the largest. Its descriptor's "fields" are the variants, each
  pointing at a descriptor of its own (`SD<i>_<v>`, form `FORM_VARIANT`,
  named `Shape.Circle`, field offsets counted from the enum's start), so the
  runtime retains, compares or prints the variant the first word names.
- an optional `T?` (`FORM_OPT`) is 1 or 0 in the first 8 bytes, then the
  `T` at 8. All zero is `none`, so `none` is just an empty temporary.

Descriptors start `size, form, nfields, managed, name, name_len`; the
runtime's `ev_retain` / `ev_release` / `ev_eq` / `ev_repr` switch on the form.
`msrn_put_val` prints an optional's text unquoted at the top level, as the C
backend does.
- **Wrapping.** A `T` where a `T?` is wanted gets no node from the checker;
  `gen_as_mk` wraps it (a new temporary: the value at 8, then 1) wherever a
  value meets its destination's type: `elem_value` (list elements, fields,
  dict values, constructor and variant fields), stores to locals, arguments,
  returns, both branches of `a if c else b`, the right side of `??`, and the
  other side of `opt == v`.
- **`x == none`** compares x's first word; other comparisons go to
  `msrn_val_eq` with the type's descriptor.
- **`a ?? b`** (`gen_coalesce`, `gen_coalesce_scalar`) tests a's first word,
  copies the value at 8 (or all of `a` when the result is optional too), and
  computes `b` only when needed. **`p?.f`** gives none or the field, wrapped
  unless the field is optional already.
- **`if p:`** gives the narrowed local the checker made a home of its own,
  filled after the test (`bind_value`): a number is copied, anything else is
  borrowed (the home holds the address of p's value; p can't change inside).
- **`match`** copies the subject into a home of the statement's own
  (`&s->as.match.subject`), since an arm may assign to the matched variable,
  then tests each arm's patterns in order: a variant compares the first
  word, a literal compares like `==`. Pattern names are bound like `if p:`,
  to fields of that copy, which is released when the match ends (a `break`
  or `return` inside leaves it to the next store or the function's end).

**Errors** (`T!`, `!`). A function that can fail returns its `T` exactly as
a function returning `T` would (`ret_of`); the failure travels separately,
in two runtime globals: `msrn_err` (the error, an owned txt; an `Error` is
handled as its message everywhere, `is_txt`) and the byte `msrn_failing`.
Nothing runs between a failure and the code that deals with it except
releases, so one slot is enough, like `errno`.
- **`raise v`** moves `v` into `msrn_err`, sets `msrn_failing`, and jumps to
  a fail stub.
- **After every call of a function that can fail** (`fail_check`):
  `cmp byte [rel msrn_failing], 0` / `jne`. The target is the except block
  handling this call, or else a fail stub.
- **A fail stub** (`fail_stub`, in the cold section) releases the
  temporaries holding a reference at that point and jumps to the function's
  return label (or the way out of the scope it's in: see scoped locals),
  whose epilogue releases the locals: the same way out as `return`, with the
  error still pending for the caller. In a function that
  can't fail (top-level code, `main` without `!`), the stub calls
  `msrn_fail_exit` (`error: ...` on stderr, exit 1). `fn main() -> !` checks
  the flag after main returns.
- **`try f()`** is just the call with its result typed as `T` (the type is
  swapped while it's generated); the call checks for failure itself.
- **`(f() except e: v)` inside an expression** is parsed (`parse_except_expr`,
  wherever `p->nest > 0`: brackets, call arguments, list items, a lambda
  body, a `return` value, after `+=`) as an `EX_COMP` with `is_value`, the
  value and the clause; the checker gives it a block of one statement,
  `__exN = f() except e: v`, and its result is `__exN`. Every pass already
  walks a comprehension's block, so nothing else needed teaching: the C
  backend runs `gen_except_stmt` in place and hands `__exN` to the
  statement as a temporary; native runs the statement and takes the
  variable (`value_comp_scalar` / `value_comp_tv`).
- **`x = f() except e: ...`** (`gen_except`) generates the statement as
  usual with `f()` typed `T`, recording `f()` as the call to watch
  (`g->except_call`). At that call, `fail_check` records which temporaries
  are alive; the except block first releases exactly those (later ones are
  still empty on that path), moves the error into `e` (`msrn_err_take`,
  which releases `e`'s previous error) or drops it (`msrn_err_clear`), runs
  the block, and stores the fallback with a generated `x = fallback`. The
  place is found again for that store, so a target whose indices call a
  function is refused.

**Tuples** are one more registry form (`FORM_TUPLE`): laid out like a struct
whose fields are the elements, with a descriptor of their own that prints as
`(a, b)`. So `t[1]` with its constant index is a field access
(`is_tuple_part` in `is_field` / `field_root`), and copying, comparing and
storing tuples anywhere is the struct code.
- **`(a, b)`** (`gen_tuple`) fills a new temporary element by element, left
  to right.
- **`a, b = v`** (`gen_unpack`) computes `v`, copies it into a temporary of
  its own when it is a variable (the names may be parts of it), then stores
  each element into its name: numbers are loaded, anything else replaces the
  old value (release, copy, retain). `a, b = b, a` works because the tuple
  on the right is complete before the first store.
- **`enumerate`, `zip`, `d.items()`** are one runtime function,
  `msrn_tuple_list`, that builds the list of 2-tuples from the tuple's
  descriptor. `for a, b in ...` needs nothing: the checker already turned it
  into a loop over a hidden tuple variable followed by an unpacking.

**Function values** are one more managed kind (`MK_FN` / `EK_FN`): an 8-byte
pointer to a closure in the runtime, `{rc, captures descriptor, code,
captured values...}`, retained and released like a list.
- **Calling one** (`gen_value_call`) computes the function value first,
  passes the arguments exactly as for a named function (results through the
  hidden out address, `fail_check` for `T!`), then `mov r10, closure` /
  `call [r10+16]`. r10 is not an argument register in the Windows x64
  convention, so the code of a closure is an ordinary function that also
  receives its closure, and a named function's own code works unchanged.
- **A named function as a value**, and a lambda that captures nothing, is a
  static closure `FV<n>: dq -1, 0, f<n>` in read-only data (rc -1: retain
  and release skip it).
- **A capturing lambda** calls `msrn_fn_new(code, SD<k>)`, where `SD<k>`
  describes the captured values as a tuple (`caps_id`), then copies each
  variable in (managed ones retained). Its body is generated as a function
  of its own (`f<n>_lambda`, queued like any called function): the prologue
  saves r10, copies captured numbers into their homes and points captured
  managed variables at the closure (like borrowed parameters). The runtime
  releases the captured values through the descriptor when the closure dies.
- **`map`, `filter`, `any`, `all`** (`gen_map`) are a loop in the generated
  code that reads each element in place and calls the function value.

**`defer`** generates nothing where it stands: it adds its block to a list
of pending deferred blocks (`g->defers`), and every way out of the
enclosing blocks generates the pending ones, newest first (`run_defers`).
Locals live for the whole native function (they are released in the
epilogue), so a deferred block always sees its variables' latest values.
- **The end of a block** (`gen_block`) runs the ones registered inside it,
  then forgets them.
- **`break` / `continue`** run the ones registered since the loop body began
  (`g->loop_defers`).
- **`return`** computes the result (into rax / xmm0, kept in the save slot
  meanwhile, or into the caller's result temporary), releases the
  statement's temporaries, then runs all of them.
- **A failure leaving the function**: when deferred blocks are pending, the
  fail stub is generated inline (jumped over) instead of in the cold
  section. It releases the live temporaries, moves the pending error into a
  temporary (`msrn_err_stash`), runs the deferred blocks, which may call
  failing functions with `except`, puts the error back
  (`msrn_err_unstash`), and leaves (or exits, where nothing can fail).
While a deferred block is generated, only older ones are pending, and an
enclosing `except`'s state is put back afterwards.

**Interface values** (`MK_BOX` / `EK_BOX`) are an 8-byte pointer to a
counted box with a closure's header: `{rc, the struct's descriptor, the
vtable, a copy of the struct}`, so retain and release are the closure's.
- **Boxing** (`gen_box`, for the checker's `EX_BOX`) calls
  `msrn_box_new(vtable, SD<struct>, &value)`, which copies the struct and
  retains what it holds.
- **The vtable** `VT<n>` (one per struct and interface, `vtable()`) lists
  the struct's own method symbols in the interface's order. A native method
  already takes `self` as an address, and `self` is the box + 24, so the
  methods need no thunks.
- **A call** `s.area()` (`gen_iface_call`) passes the struct inside the box
  as `self` (`RECV_BOX`) and the arguments as for any method, then
  `mov r10, [self-8]` / `call [r10+8k]`; a method that can fail is followed
  by the usual `fail_check`.
- **Printing** goes through the descriptor in the box, so it prints the
  struct (`Circle(r=1.0)`), as in C.

**Sized numbers.** Every integer type is held in a 64-bit register,
sign-extended (`i8`-`i32`) or zero-extended (`u8`-`u32`); `u64` is its bits.
- **After an operation** on a narrower type (`fit`), the result is extended
  again from its low bits; with checks on, a value that changed panics
  (`integer overflow in +`, as in C), otherwise it wraps. Narrow operands
  can't overflow 64 bits (`u32 * u32` past 2^63 is out of range too), so `jo`
  is only needed for `int`. `u64` uses the unsigned forms: `jc` after
  `add`/`sub`, `mul`, `div`, unsigned condition codes and `cmova`/`cmovb`.
- **Shifts** check the amount against the type's width; `<<` wraps, `>>` is
  `shr` for unsigned types.
- **The rare operations** (`**`, conversions that can fail such as
  `u8(300)`, `u64` to float, sums of sized lists) call runtime wrappers
  around the C runtime's own `msr_*_T` functions, so results and messages
  are the C backend's.
- **`f32`** is held as the double with the same value and rounded to `f32`
  after `+ - * /` (`round32`), which gives exactly `f32` arithmetic;
  `//`, `%` and `**` go through runtime functions doing the `f32` operation.
  Converting an integer to `f32` rounds once (`cvtsi2ss`).
- **In memory** a sized value has its own width in lists (element kinds
  `EK_I8`...`EK_F32`, which the runtime prints, compares and sorts) and a
  word of its own in structs; every read and write goes through `load_ek` /
  `store_ek` at the value's width. Only 8-byte fields are used in place as
  operands.

**`var` numbers.** A number, bool or float passed to a `var` parameter
goes as the address of a word slot (`pass_args` reserves two temporaries
per such argument before the others: the slot and, for a field or element,
the place's address; `VarWB` in `g->wbs` remembers them).
- **The callee** copies the number into its home on entry and keeps the
  address in a frame slot; the epilogue at `ret_label` writes the home back
  through it. Every way out (`return`, falling off the end, a failure)
  passes there, so changes made before a `raise` reach the caller, as in C.
- **The caller** (`write_back`, right after the call, before `fail_check`)
  stores the slot back: into the local's home, or with `store_ek` at the
  place's own width. `rax` and `xmm0` (the result) are kept.

**Raw pointers.** A `ptr[T]` is held like an int (an address).
`alloc[T](n)` and `free(p)` call `msrn_raw_alloc` / `msrn_raw_free`
(around the C runtime's, so a negative count panics with its message).
`p[i]` is one more kind of element (`is_ptr_index`): its address is the
pointer plus `i` times the element's size (`ptr_scale`), with no checks, and
reading, assigning, `+=`, fields of struct elements and `var` arguments go
through the same element code as lists. An element has its list width
(a struct is laid out as everywhere in this backend: a word per field), so a
`ptr[S]` passed to or returned by a C function is refused unless every
field is a word (`c_layout`), where C's layout is the same.

**Loop versioning** (the first optimizations). `plan_versions`, called
from the scan for each `for i in a..b` (no step, an `int` variable), walks
the body (`la_block` / `la_expr`): the lists it indexes with `xs[i]`
(`cands`), then for each whether it is only ever indexed or passed to
`len` (anything else, including a lambda in the body or an assignment to
`i`, rules the list or the loop out) and whether an element may change
(assignment, `var` argument, mutating method). Each surviving list gets a
`VList` and a home of its own (weighted like a loop variable, so usually a
register). `gen_for` emits the checks, then the fast copy of the loop with
the entries on `fast_on`, then the ordinary loop for when a check fails.
While an entry is on `fast_on`, `fast_of` recognizes `xs[i]`: `calls()`
says it calls nothing (so operands wait in scratch registers),
`fast_op` / `fast_mem` give `[reg+disp]` operands for it and its fields,
and assignments store into it directly.
**Pairs.** Before the fast loop, `vec_body` asks whether every statement of
the body is `xs[i] = e` or `xs[i] op= e` on versioned float lists (or int
lists when `checks()` is off), with e built (`vec_ok`) from elements at `i`,
literals, locals other than `i` (the body sets none) and `+ - * /`, unary
minus and `sqrt` (floats) or `+ - & | ^`, `<<` by a constant and `*` by a
constant of one or two set bits (ints). If so, a loop that runs while two
elements are left computes each statement with `vec_into` in xmm0-5
(`movupd` loads and stores, packed constants `VC<n>`, `NEG2` for negation,
a variable broadcast with `unpcklpd` / `punpcklqdq`) and moves `i` and the
element homes on by two; the fast loop then does the odd last element.
Every access is at index `i` and each lane runs the same operations in the
same order, so the results equal the one-at-a-time loop's.
**Inlining.** `scan_expr` asks `inline_target` about each call: a function
(no lambda, extern or generic; a method only when called on self from a
method of the same struct, and a mutating one only from a mutating one;
void, a scalar or a value result; it may fail) not already inlined in this
caller, not inside a raise's message (`g->cold_calls`), whose body passes
`inl_block_ok` (at most `INLINE_MAX_STMTS` statements in a loop, by the
scan's weight, and `INLINE_MAX_COLD` outside one; no defer, unsafe, arena,
except, lambdas, comprehensions or spawn; only range `for` loops and no loop
regions; locals that are scalars or borrowed; a match only on a number or
on an enum parameter, which is matched where it is) and that has no stack
areas. The call goes on `g->inl`, the callee's parameters get homes
(managed ones hold the caller's address), and its body is scanned in place,
so its locals are weighed and get registers in the caller. Self is keyed by
`g->fn` throughout, so an inlined method reads the caller's self.
`gen_fn_call` makes the call's result (a temporary, or `out_into`'s home)
as for a call and calls `gen_inline`: `pass_args` as for a call (or
`inline_args_direct`), each argument register (or outgoing stack slot)
moved into the parameter's home as the prologue would, then
`gen_inline_body` runs `gen_block` on the callee's body with `g->inl_fn` /
`inl_end` / `inl_tt` / `inl_out` set (`inl_out` only once the arguments are
done, since an argument can be an inlined call too). `gen_return` there goes
to `gen_inline_return`: a number into `rax` / `xmm0`, or a counted value
given to `inl_out` (`return_variant` and the others reach it through
`out_addr`); the temporaries made since the body began are released and
emptied (the caller's frame goes on), then a jump to the end label. In an
inlined body `fail_stub` releases and empties those temporaries and jumps
to the end label with the error still set; after the body `gen_fn_call`
runs the same `fail_check` as after a call.
**Field pairs.** While a loop is in its fast form, `gen_block` asks
`pair_plan` which statements start a pair: only blocks of plain assignments
and `x = e` lines (`plain_reads`: no calls but `sqrt`) are tried, each
statement with the next through `gen_pair(..., false)`, and then a pair is
dropped while one of its 16-byte loads (`ploads`) overlaps an element field
the block stores on its own, or that a pair stores from another offset (the
load would wait for the store instead of taking its value). Two assignments to fields of the same
versioned element 8 bytes apart (`pfield`), with the same operator, whose
values `pair_ok` accepts, become one statement: `pair_into` computes lane 0
from the first value and lane 1 from the second in xmm0-5 (neighbouring
fields with one `movupd`, two variables with `movapd`/`movsd` then
`unpcklpd`/`movhpd`, one variable in both lanes, constant pairs `VC<n>` or
`VP<n>`, unary minus, `sqrt`, `+ - * /`), then one `movupd` store (after an
`op` with the old pair for `op=`). The second value may not read a field at
the first target's offset. Two `x = e` lines making immutable float
variables, the first in a register, pair the same way when the first value
reads a field pair; the first variable's register is left holding both
(`ptags`), and `ptag_reg` / `pair_operand` use that register as an operand
until the block ends. In `gen_for`, `checked_outside` skips a versioned
list's null, length and sharing checks when an enclosing fast loop over the
same list (writing it if this one does) has the same end (`same_bound`).
**Loop entries.** When such a loop starts at `x + c` or `x` (`starts_after`:
`x` the index of an enclosing fast loop over the same list, `c` a literal
>= 0), its element address is `lea` from the outer loop's element address
plus `c` elements, with no load of the list; a start that is a literal >= 0
or such an `x + c` skips the `< 0` test, and a literal start's address is a
constant offset. A range whose end is an immutable local of the index's type
(`hi_local`) compares with that local's home instead of a copy (no home is
made for the end). An empty versioned loop jumps straight to its `done`
label, and the ordinary (slow) form, everything from its label to its end,
is cut from `g->body` and appended to `g->cold` with a `jmp` back to `done`
(`slow_to_cold`), so the fast form falls through on its way out.
**Dying floats.** The scan records in `Home.dies` the statement each live
range ends with (its last reader, or a loop it lives through). For
`x = v op y` making a new float `x` (`v` on the left, or either side of `+`
and `*`, and `y` not reading `v`), `note_coal` notes the pair; if `v` dies
there, `x`'s home gets `co = v`, and allocation lets the two share a
register (trying the partner's first), so `flt_to` works on it in place.
While a plain statement is generated (`g->cur`), `dying_reg` names a float
variable in a register that the statement reads exactly once (`reads_of`)
and that dies with it. `flt_some` computes like `flt_into` but may use such
a register for the result instead of copying the variable out first (for
`+` and `*` it swaps the dying side to the left), and says which register
holds the result; `flt_into` copies it to `xmm<d>` if needed, and the fast
field store and `flt_to`'s in-place path use it where it is. `gen_pair`
builds two new variables straight in the first one's register (`pair_to`
with a destination) unless that register is shared through `co`.
`inline_args_direct` stores an inlined call's arguments straight into the
parameters' homes when each is a number of the parameter's type or a local
passed to a `var` parameter, and (decision 152) when a text, list or enum
lent to a function that changes nothing is a place `read_place_ok` accepts:
its address goes into the parameter's home, as a call passes it, provided
no argument calls anything. `cmp_end` compares a range's index with a
constant end that fits in 32 bits as an immediate.
**Broadcasts.** SSE2 has no `movddup`, so a float in a register spread across
both lanes (`vec_into` on a name, `pair_to` with the same variable on both
sides) is `pshufd d, s, 0x44`: copy and broadcast in one instruction instead
of `movapd` + `unpcklpd`. `gen_pair` takes the second variable out of the pair
with `pshufd d, x, 0xEE` instead of `movapd` + `unpckhpd`. These are
integer-domain shuffles on float data; on the i7-10700 the bypass costs less
than the instruction saved.
Two peepholes live in `emit`: a register-to-register `movsd` becomes
`movapd` (no dependency on the destination's old value), and `cvtsi2sd`
is preceded by `xorps` on its destination. `push_slot` appends inline when
the list is unshared and has room ({rc, len, cap, kind}), calling
`msrn_list_push` otherwise. The last argument of a call, when it goes in a
register and no receiver follows, stays in `rax` / `xmm0` and is moved first.

**`while` versioning.** `plan_while` (from the scan, before the body is
scanned) accepts `while v < hi:` / `<=` with `v` an `int` local, a body of at
least two statements ending in `v += step` (no `except`), no top-level
`defer` in the rest, a step that is a positive literal or a steady local, a
steady `hi` (`steady`: an int literal or an `int` local that `unchanged_in`
the body), and `v` unchanged in the rest. It then plans the lists like
`plan_versions`. `gen_while_fast` (skipped for loops with a region) emits
the checks (`v >= 0`, a variable step > 0, each list non-null, `hi` within
its length, unshared if written), sets each pointer to `&xs[v]`, and runs
the rest of the body with `fast_on`, then the increment and a pointer step
of `step * size`; `continue` goes to the increment. A failed check falls
into the ordinary loop.

**Regions per iteration.** `scan_body` records, for a loop with
`loop->region` whose body allocates (`block_allocates_with(b, fn_quiet)`:
calls to functions that allocate nothing, memoized in `quiets` and optimistic
for recursion, don't count), the homes its body declares (`NRegion`).
`gen_loop_body` calls `msrn_region_begin` at the top of an iteration; at its
end (after a `continue` label of its own) `region_leave` releases and zeroes
each recorded home that is managed and owned, then calls `msrn_region_end`.
`break` and `continue` first release the live temporaries of the loop body
(`loop_tt` remembers where they start), then its deferred blocks, then (for
`break`) the region. `gen_return` keeps the result in its save slot and
leaves every open region, innermost first, after that loop's deferred
blocks.

**Ownership** (`own.c`, §6g, run first in `gen_function`). A variable at its
last use (`own_no_move`) read by `gen_as_mk` gets `TV.mv`: `own` then adds no
reference and `moved` empties its home, so `give`, `store_managed` and
`put_elem` take it over. A borrowed local (`scan_borrow`, when
`read_place_ok`) and a `borrow_iter` loop's value get `ptr` homes holding the
place's address: `store_address` computes it with `read_indices` /
`read_walk` (like `lvalue_walk`, but nothing is made unshared: `elem_at` for
reading, `msrn_dict_at`), and every release already skips `ptr` homes.

**Cheaper reference counts.** `call_retain` / `call_release` are inline for
lists and text (`+16` for a txt's buffer): a null test and an `inc`, or a
`dec` with the free on a cold path when the count is 1. Struct retain and
release stubs (`SR`/`SX`) of a struct with one counted field go straight to
that field's code. A `for x in xs` variable of a managed type borrows its
element (its home holds the element's address; the loop's snapshot keeps the
list alive). A list literal calls `msrn_list_new` with its exact length.

**The standard library.** Its functions written in C are `extern "msr_..."`
declarations in `lib/`. `lib_fn` lists them; a call goes to the runtime's
`msrn_lib_<name>` (runtime/native_rt.c), a one-line wrapper around the C
function that takes `txt` by address and writes a `txt` result to the
address passed first, so the call is made exactly like a Messer function's
(`pass_args` with the result temporary as `out`). (hoist.c, also native only:
`chain_block` turns `n = a[i] + b[j] + c[k] + ...`, four or more terms with
two or more reads, into a hidden `var` accumulator and `+=`/`-=` steps, so the
running total stays in a register instead of a stack slot between terms.)
The library only reads its
arguments, so they are lent in place (`borrow_args`), never copied and
counted around the call. `msr_txt_byte_len` and `msr_txt_view` (the pieces
of `text.split`) are inlined: a length read, and a clamped view built in
registers whose length and `back` go out in one 8-byte store. The runtime
writes every `txt` result the same way (`put_t` in native_rt.c): native code
copies text as two words, and reading `len`+`back` as one word right after
two 4-byte stores stalls the processor (the stores can't forward to the
wider load). Other `extern` functions
are plain C calls (numbers, bools, pointers); a `txt` parameter or result on
one is refused.

**Compound assignment to an element or field** (`xs[i] += v`) reads the
target again for the old value; when `v` contains a call, it is computed
first into a short-lived home (`g->extra`), so its output comes before a
missing-key or bounds panic, as with the C backend.

**Checks.** `jo` after `add`/`sub`/`imul`/`neg` (unless `--release` or
`unsafe`), division and shift checks, and `range step can't be 0` jump to
stubs at the end of the function (`panic_label`) that call `msrn_panic` with
the C backend's message and the source line. `//` and `%` round toward minus
infinity inline (`idiv` plus a sign fix-up; a positive constant divisor skips
the zero and -1 tests). Range loops stop cleanly at the type's limits, like
the C backend's.

**Testing.** `messer test tests/programs --native` (`make test-native`, part
of `make test`) runs every test it can compile and skips the rest.
`tests/programs/native_scalars.msr`, `native_text.msr`, `native_lists.msr`,
`native_structs.msr`, `native_dicts.msr`, `native_enums.msr`, `native_errors.msr`,
`native_error_main.msr`, `native_tuples.msr`, `native_lambdas.msr`, `native_defer.msr`, `native_defer_exit.msr`, `native_interfaces.msr`, `native_sized.msr`, `native_var_params.msr`, `native_pointers.msr`, `native_library.msr` and `native_fast_loops.msr` exercise the corners and give the same output with
both backends, in debug and release.

---

## 7c2. Type parameters and the JSON built-ins

- `fn f[T](...)`: the parser keeps `FnDecl.type_params`; `check_signature` marks the
  function generic (every parameter must have a type). A call `f[int](...)` (an
  `EX_INDEX` callee) goes to `check_typed_call`, which resolves the types and
  `instantiate_typed` makes or reuses the copy for them (`FnDecl.tbindings`), checked
  with `Checker.fbind` set so `T` resolves to its type. `TypeExpr.resolved` (and the
  expression name `__resolved` carrying a type) lets checker-written code name a type
  directly, even one the current module can't see.
- `json.encode` / `json.decode` are Messer code in `lib/json.msr` over four built-ins
  the checker accepts only in standard-library modules (`jx_intrinsic`):
  `__json_encode(v)` and `__json_decode[T](j, path)` become calls of json.msr helpers
  chosen by the type (`of_num(float(v))`, `_dec_list[E](j, path)`, ...; a struct:
  `object_of({"f": encode(v.f), ...})`); `__json_new[S](j, path)` becomes a constructor
  call with the fields that have no default; the statement `__json_patch[S](o, j, path)`
  becomes `if j.has("f"): o.f = try _decode_at[F](...)` for those that do. The rewritten
  code is then checked like any other, so both backends need nothing new.

## 7d. Editor support (`ide.msr`, `messer ide`)

`messer ide file.msr [--stdin]` loads and checks the program like `check`
(errors go to stderr in the usual format), then `ide_report` walks the checked
tree of the main file and prints a JSON object: `symbols` (one entry per name,
below), `types` (each struct's fields and methods and each enum's variants, for
completion after a dot) and `modules` (each imported module's public names). A
symbol entry:

```
{"l":12,"c":4,"n":5,"k":"function","name":"greet","sig":"fn greet(p: Player) -> txt",
 "doc":"Says hello to a player.","df":"path/to/file.msr","dl":12,"dc":4,"decl":true}
```

- `l`/`c`/`n`: where the name is and how long; `k`: its kind (`variable`,
  `var`, `parameter`, `field`, `function`, `method`, `struct`, `enum`,
  `variant`, `interface`, `constant`, `module`, `builtin`, `type`, `self`);
  `t`: its type as the checker inferred it (narrowed optionals show the
  narrowed type); `sig`: a function's signature; `df`/`dl`/`dc`: where it is
  defined (also in other files, the standard library included); `decl`: this
  is the declaration itself.
- What it walks: constants, enums and their variants, interfaces, structs
  with fields and methods, functions (generic ones through their instances,
  which hold the types), and the script `main`. Also the names in written
  types (`p: Point`, `-> list[shapes.Circle]`, looked up as the checker
  would: this module, `from` imports, `module.Type`), the names in
  `from m import a, b` (as what they are in m), and keyword arguments: the
  checker puts them in parameter order and clears `Arg.name`, keeping it in
  `Arg.kw`, so `f(amount=3)` is reported as the parameter and `Point(x=1)`
  as the field. That way every place a name is written is in the report,
  which renaming relies on. Names the checker made up
  (`__h1`, `__n2`) are left out; positions come from the tokens, lengths from
  the source text.
- Docs: the run of `#` lines right above a declaration, a `#` comment at the
  end of its line, and `FnDecl.doc` / `StructDecl.doc` (docstrings, with
  their indentation taken off as Python's `inspect.cleandoc` does).
- `--stdin`: the editor's unsaved text stands in for the file
  (`loader_set_override`), so analysis runs as you type.
- Lines are found through a table of where each line starts, made once per
  module (`Ide.starts`): looking each name's line up from the top made the
  report quadratic, 8.4 s for the compiler's own source instead of 0.5 s.
- The language server (§7d2) uses the same report, in-process.

## 7d2. The language server (`lsp.msr`, `messer lsp`)

`messer lsp` speaks the Language Server Protocol on stdin/stdout (JSON-RPC
messages with a `Content-Length` header), so any editor that has an LSP
client gets what VS Code gets. It is written in Messer and runs the checker
in the same process: the compiler keeps no state between runs (no
module-level globals), so checking again and again is safe, and nothing is
started per check.

- Reading: the runtime's own stdin functions (`msr_io_stdin_line`,
  `_bytes`, `_ended`, `_waiting`: a 64 KB buffer over fd 0, `ReadFile` and
  `PeekNamedPipe` on Windows), so a message is read whole and the loop can
  ask whether more input is coming.
- Open files: the editor sends their whole text (`textDocumentSync` 1). A
  file is checked when it opens, when it is saved, and after an edit once
  the input has been quiet for 250 ms (`SETTLE_MS`), so a burst of typing
  costs one check. `initializationOptions.checkAsYouType: false` keeps only
  the open and save checks.
- A check (`analyze`) does what `messer ide --stdin` does: load the program
  with the editor's text standing in for the file, check it, and keep
  `ide_report`'s names (`info_of_report`, first entry per position) and the
  problems, sorted as `diag.render` sorts them, each note attached to the
  error before it. Problems are published per file (an error in an imported
  module goes to that module's URI) and files that had problems and now
  have none get an empty list. When the parse fails the last good names
  stay, so hover keeps working while a line is half typed.
- Positions: the compiler counts bytes from 1; LSP counts UTF-16 units from
  0. `u16_col` and `byte_col` convert on each line (`Lines` keeps the line
  starts of a text, per message).
- Files that aren't open (references, rename, workspace symbols) are read
  from disk and checked once, kept until their modification time changes.
  The folder walk skips `build`, `.messer`, `node_modules`, `.git` and
  `dist`, and stops at 5000 files.
- The answers, from the names: hover, definition, document highlights,
  references and rename (across the folder, matched by definition place; a
  local stays in its own file; names from the standard library can't be
  renamed), document and workspace symbols, semantic tokens (legend:
  `TOKEN_TYPES`/`TOKEN_MODS`), completion (after a dot: a module's names,
  a struct's fields and methods, an enum's variants, the methods of text,
  lists and dicts; elsewhere: names in scope, modules, built-ins, keywords),
  signature help (from the text being typed: the open call, the argument
  the cursor is in, keyword arguments), inlay type hints, quick fixes (from
  the error text and its notes) and formatting (`fmt.format_text`, applied
  only if `fmt.same_program` says the program didn't change). When the
  editor supports it, the server asks it to refresh colors and hints after a
  check.
- Speed: the compiler's own source (37,000 lines in 21 modules) checks in
  about 0.3 s, so an edit shows its problems about 0.75 s after typing stops;
  hover and colors answer in under a millisecond.
- Tests: `editors/vscode/test/test.js` (`make test-vscode`) runs the VS Code
  extension, a small LSP client in plain JavaScript (`extension.js`), under
  Node against the real server: every provider, the problems, and the
  server coming back after it is killed.

Other editors start it the same way. Neovim (0.11):

```lua
vim.filetype.add({ extension = { msr = "messer" } })
vim.lsp.config("messer", { cmd = { "messer", "lsp" }, filetypes = { "messer" }, root_markers = { "messer.toml", ".git" } })
vim.lsp.enable("messer")
```

Helix (`languages.toml`):

```toml
[language-server.messer]
command = "messer"
args = ["lsp"]

[[language]]
name = "messer"
scope = "source.messer"
file-types = ["msr"]
roots = ["messer.toml"]
comment-token = "#"
indent = { tab-width = 4, unit = "    " }
language-servers = ["messer"]
```

Emacs (eglot): `(add-to-list 'eglot-server-programs '(messer-mode "messer" "lsp"))`
with a `messer-mode` for `.msr` files (a `python-mode` derivative works).
Sublime Text (LSP package): a client with `"command": ["messer", "lsp"]` and
`"selector": "source.messer"`.
## 8. Runtime (`runtime/messer_rt.h`)

- Failures (C backend): a function that can fail (`T!`) and is called by
  name (`flagged`: not a lambda or a C function) returns `T` (`void` for
  `!`); `raise` and a passed-on failure (`gen_fail`) run the cleanup and
  deferred blocks, then `msr_fail(err)` and `return (T){0}`. The caller
  checks `MSR_FAILING()` after the call: `try` takes the error
  (`msr_take_err`) and fails in turn, `except` takes it into its name (or
  releases it). `return try f()` with the same type returns f's value with
  the error left in the block (not when a deferred block is pending). The
  block (`msr_errblk {failing, err}`) is `msr_eb` without threads; with
  threads on Windows each thread's own, found through a TLS slot read
  from the TEB (`gs:[0x1480 + 8 * slot]`, `msr_eb_get`), set up by
  `msr_eb_init` / `MSR_THREAD_INIT`; elsewhere a `__thread` block. Results
  (`R_T`) remain the values of lambdas, C functions, function values,
  interface methods and tasks: `thunk__` wrappers, vtable thunks, spawn's
  `SP<n>__run` and `main` build one from the flag (`flag_to_result`).
- Memory: `msr_alloc` gives every block a 16-byte header `{size,
  in_region}`. Region blocks (`in_region` 1) come from the open region's
  chunks. Other blocks of at most 512 bytes (header included) belong to a
  size class `k` (16-byte steps, `in_region` = 2 + k) and are recycled
  through `msr_pool[k]` (a free list, at most `MSR_POOL_MAX` bytes per
  class); bigger ones are plain malloc (`in_region` 0), and from `MSR_BIG`
  (60 KB) up `msr_alloc_big` starts the block at the next of 64 cache-line
  offsets within a 4 KB page (steps of 39 lines; the pad before the header
  is kept as `in_region` = `MSR_BIG_TAG` + pad). Without it, lists grown to
  the same capacity sit a near multiple of 4 KB apart, and a loop writing
  `c[i]` while reading `a[i]` and `b[i]` stalls on false store-to-load
  matches (the processor compares only the low 12 address bits).
  `msr_realloc` keeps a pooled block while the new size still fits its
  class, and a big block's pad. In a program that
  spawns, `MSR_POOL()` picks the shared lists while `msr_mt` is 0 and the
  thread's own (`msr_tpool`, thread-local) otherwise; a thread empties its
  lists (`msr_pool_drain`) before it stops counting itself. A pooled block
  is a malloc block, so `free()` is always a valid way out.
- `msr_txt`: a 16-byte view `{ptr, int32 len, uint32 back}` into a
  reference-counted buffer, found at `ptr - back` (`MSR_TXT_BUF`; `back` 0:
  a literal or stack text, no buffer; all zero is the empty text); views
  can share a buffer (`trim`, slices: `back` grows with the offset). Texts
  are at most 2 GB (`msr_txt_make` panics). Native reads the count through
  `load_rc_ptr` (`mov eax, dword [rcx+12]` / `neg rax` / `add rax, [rcx]`). A buffer
  (`msr_strbuf`) knows its byte length and an `ascii` flag (-1 until first
  needed): for ASCII text, character positions are byte positions, so
  `msr_txt_len`, `msr_char_offset` and `msr_txt_find` are O(1)/direct. The
  text library uses byte-position natives (`msr_txt_find_byte`,
  `msr_txt_bytes`, `msr_txt_byte_len`) so split/count are linear on any text.
- Numbers to text without the C library (decision 161): integers by
  `msr_u64_digits` (two digits per step from `msr_digit_pairs`). Floats keep
  the old rule (the first of 15, 16, 17 significant digits that reads back,
  `%g` layout, `.0` added), but each try is exact integer arithmetic:
  `msr_f64_parts` gives `|v| = M * 2^-s`, so `v * 10^j = M * 10^j / 2^s` in
  128 bits (`msr_f64_digits`), rounded half to even on the exact value, and
  the remainder says exactly whether the digits read back (half the gap to
  the next double; a quarter below a power of two). Covers `1e-5 <= |v| <
  1e15`; outside that, and for `f32`, `snprintf` as before. `{x:.N}`
  (`msr_sb_fixed`) is the same exact rounding (an exact tie still goes to
  `snprintf`). A 10-million-value comparison with the old code found no
  difference (scratchpad `fmtcheck.c`).
- Crashes: `msr_install_crash_handler` (a vectored exception handler with a
  reserved stack on Windows, `sigaltstack` + `SIGSEGV`/`SIGBUS` elsewhere)
  turns a stack overflow or a bad pointer into a panic that first flushes
  stdout. The main thread gets 64 MB of stack: a linker option on Windows
  and macOS, a raised `RLIMIT_STACK` on Linux (`msr_rt_init`; Linux grows
  the main stack up to the limit in force when it grows).
- Stack traces (decision 189): unless built with `--release`, every Messer
  function and lambda keeps a frame `msr_frame {up, fn, line}` in its own
  stack memory, `fn` pointing at a constant `{name, file}`. The C backend
  declares it first in the function (`MSR_FRAME`), linked into the thread's
  error block (`msr_errblk.top`) and unlinked by a `cleanup` attribute
  however the function returns; each statement stores its line
  (`msr_fr.line = N;`). The native backend does the same in the prologue and
  at the function's one exit (`tr_off`, the native error block's word at
  24 or `msrn_top`), and gives an inlined call a frame of its own
  (`tri_off`). `msr_panicf` and `msr_crash` walk the chain
  (`msr_print_trace`): where it happened, then `called from` each caller; a
  call repeated in place (recursion) prints once with a count, and past 30
  callers only the outermost is shown. A thread's chain starts at the
  function it runs.
- Measuring reference counting: compiled with `-DMSR_COUNT_RC` (keep the C
  with `--emit-c` and compile it by hand), a program counts every change of a
  reference count (`MSR_RC_TICK`, in the txt, list, dict and closure retain
  and release code) and prints `rc ops: N` to stderr at exit, then `frees: M`:
  releases that freed a value nobody else held (`MSR_FREE_TICK`; what C's
  `free` does too, so not counted as reference counting). Normal builds
  compile the counters away. With `-DMSR_COUNT_RC_SITES` as well (and
  `-O0 -fno-inline -g -Wl,--disable-dynamicbase`), each change is recorded
  by the address it was called from and the 40 busiest are printed as
  `site <count> <function> <address>`; `addr2line` maps an address to a line
  of the generated C. This is how the remaining changes were found; the
  caller's caller is printed too, so a change inside a type's retain
  helper is pinned on the code that copied the value.
- Profiling native programs: with `MESSER_PROFILE=1`, a native program
  samples where it is about every 0.1 ms (a thread that pauses the main
  one, `native_rt.c`) and prints the busiest addresses at exit, relative
  to where the program was loaded; `nm` names them.
- `msr_sb`: the text builder behind `print`, interpolation and `txt(x)`.
  `msr_sb_on(area, size)` starts it in a stack area (`stack`): it moves to
  the heap if the text outgrows the area, and `msr_sb_finish_on` returns a
  txt pointing into the area, with no counted buffer, when it didn't.
- Checked arithmetic per integer type (`msr_add_i64`...), Python-style `//` and `%`.
- Shortest round-trip float printing, format-spec padding.
- `msr_panicf` (exit 101), `msr_fail_exit` (unhandled error, exit 1),
  `msr_live_bufs` (leak counter, checked at exit when `MESSER_CHECK_LEAKS` is set).
- **Allocator:** every allocation goes through `msr_alloc`/`msr_realloc`/`msr_free`
  and carries a 16-byte header `{size, in_region}`. While a region is open
  (`msr_region_begin`, nestable), `msr_alloc` bump-allocates from the region's
  chunks and `msr_free` ignores region memory; `msr_region_end` frees all chunks
  at once. Refcounting still runs inside a region, it just never calls `free`.

---

- **Natives for the standard library:** text search/parsing, files, time,
  random numbers (xoshiro256**), arguments and environment. A native that can
  fail sets `msr_native_failed`; the Messer wrapper in `lib/` checks
  `msr_native_ok()` and raises `msr_native_error()`.

- Parts compiled only into programs that use them, decided by the names of
  the program's `extern` functions: `MSR_NET` (`msr_net_*`: sockets),
  `MSR_CRYPTO` (`msr_crypto_*`: hash and crypto through mbedTLS),
  `MSR_SQLITE` (`msr_sqlite_*`), `MSR_ZIP` (`msr_z_*`: DEFLATE). The first
  three link libraries built with the compiler (`build/messer_tls.o` and
  `libmesser_mbedtls.a`; `build/messer_sqlite.o` and `sqlite3.o`), which fill
  in hook tables (`msr_tls_hook`, `msr_crypto_hook`, `msr_sqlite_hook`) as
  they load, so the runtime never names a vendored library. The native
  runtime has all of them, with an `msrn_lib_` wrapper per function.

## 8b. `extern fn` and the standard library

`extern fn name(...) -> T` (or `extern "c_name" fn ...`) declares a function with
no body: calls go straight to that C symbol (`fn_name` returns `c_name`) and
no prototype is emitted, so it must be declared by a header the runtime includes
or by the runtime itself. Only numbers, bool and txt cross the boundary.

The library in `lib/` is ordinary Messer: `math.msr` maps straight onto the C
math library; `text`, `fs`, `time`, `random` and `sys` wrap the runtime's
`msr_*` natives and turn their failures into `T!` errors.

## 8b2. Projects and packages (`pkg.msr`, `loader.msr`)

`pkg.c` reads `messer.toml` / `messer.lock` with a small TOML reader (tables,
`[[arrays]]`, strings, bare values, inline tables), runs git through
`run_process` with `protocol.ext` and `protocol.fd` turned off, and
implements `new`, `init`, `add`, `install`, `update`, `remove`, `pkg_ensure`
(called by `run`, `build` and `test` to fetch missing packages) and
`pkg_default_main`. `resolve` walks the dependencies breadth first, reuses a
locked commit when the lock's `from` (tag, branch, rev or default) still
matches, fetches the rest, rewrites the lock and deletes packages nothing
needs. The loader's `candidate` gives the places a dotted import can be
(next to the importer, `loader_project_root`, the packages, `lib/`); loaded
modules are compared by absolute path and get a unique C prefix
(`a__b__`, then `a__b_2__`).

## 8b3. `messer fmt` (`fmt.msr`)

`make_atoms` lexes the file and turns tokens into atoms: one per token, but a
string with its interpolations (from the opening quote, found from the
token's line and column, to the closing one) is a single atom copied
verbatim. Each atom knows its block depth (INDENT/DEDENT), whether it starts
a logical line, the bracket around it (`(` with whether it's a parameter
list, `[` a list, `i` an index, `{`) and whether it's a prefix operator.
`format_text` walks the atoms: a new source line gets `4 * depth` spaces
(continuation lines: the statement's indent plus their old offset), atoms on
one line get `space(prev, cur)`, comments are found after the last atom of
their line, and blank lines are capped. `same_program` lexes both texts and
compares the tokens (NEWLINE/INDENT/DEDENT by kind); a mismatch leaves the
file unchanged. `make test-fmt` formats `tests/fmt/messy.txt` and the
expected `tidy.txt` (which must stay as it is).

## 8c. `messer test` and test functions

`compile_to_c` with `CompileOpts.tests` collects the main file's test
functions (`is_test_fn`: top level, no parameters, named `test_...`,
returning nothing or `!`) into `Module.tests`; both backends then make a
`main` that runs the one `argv[1]` names (`msr_test_is`, otherwise
`msr_test_missing`, exit 2). `run_test_fns` builds such a file once and runs
the executable once per test. The parser rewrites `assert l op r` without a
message (`assert_compare`): `if true:` holding `__assert_left = l` for a side
that isn't a literal or a plain name or field, then `assert` of the
comparison with an interpolated message built only when it fails.

## 8d. The compiler in Messer (`compiler/`, phase 7)

The compiler was first written in C (`src/`, now retired; see the git
history before decision 202) and then ported to Messer, checked stage by
stage: a stage was done when it printed exactly what the C stage printed on
every `.msr` file in the repository (decision 194, DESIGN.md §9.8). The C
names below are the files each port came from.

| File | Port of | What it does |
|---|---|---|
| `token.msr` | `token.h` | token kinds (the same numbers), their names, the keywords, `Token` (kind, byte offset, length, line, column) |
| `diag.msr` | `common.c` (diagnostics) | `Source` (path, text, its bytes), `Diags` with `error` / `note` / `warning` and `render()`, which sorts and prints like `diags_print`, source line and caret included |
| `lexer.msr` | `lexer.c` | `Lexer.next()`, the same state machine: indentation stack, bracket and interpolation stacks, the same error messages (cut at 159 bytes like the C buffer) |
| `ast.msr` | `ast.h`, `ast.c` | the tree: one list per kind of node (`exprs`, `stmts`, `types`, `blocks`...), nodes pointing at each other by index (-1 for none); `dump()` prints it like `ast_dump` |
| `parser.msr` | `parser.c` | `parse_module`: the same recursive descent, precedence climbing, panic-mode recovery and messages, the same rewrites (`assert a == b`, `fn f() -> T: ...`) |
| `loader.msr` | `loader.c` | `load_program`: the main file and its imports, the same search order, cycle and missing-module errors, and module prefixes |
| `types.msr` | `check.c` (types) | the type table (`Tree.tys`, the built-in types at fixed places, each made type made once), the type predicates, the built-in names, format specs |
| `check.msr` | `check.c` | `check`: the six passes, every error message, every rewrite; the checker's annotations live in the same node lists (`Expr.type`, `Expr.ref`, `Stmt.local`...) and locals in `Tree.locals` |
| `consteval.msr` | `consteval.c` | runs constants at compile time (128-bit arithmetic for the overflow checks, as C's `__int128`), keeps the value in `ConstDecl.folded` |
| `own.msr` | `own.c` | the ownership pass: last uses (moves), borrowed parameters and loop variables, kept parameters, `take`, in-place updates, text on the stack |
| `codegen.msr` | `codegen.c` | `codegen_c`: the C program, the same text: names, temporaries, retain/release, struct-of-arrays, list/dict/box/interface helpers, `main`; with `explain`, the `--explain` report |
| `driver.msr` | `main.c` (build, run, test, explain), `process.c` | source → C → the C compiler → an executable: the flags, the TLS and SQLite libraries, the build cache, the `extern` failure messages, and `messer test` with its `# expect` comments and test functions |
| `hoist.msr` | `hoist.c` | the loop clean-up before the native backend: tiny loops unrolled, invariant values hoisted, repeated values shared, accessors inlined |
| `native.msr` | `native.c` | `codegen_native`: the NASM x86-64 assembly, the same text: homes and registers, temporaries, retain/release stubs, versioned and vector loops, inlining, the descriptors, the peephole pass |
| `fmt.msr` | `fmt.c` | `messer fmt`: the same spacing rules, the token-for-token safety check, `--check`, `--stdout`, `--stdin` (raw streams through `msr_io_read_stdin` / `msr_io_write_raw`) |
| `audit.msr` | `audit.c` | `messer audit`: shell commands, SQL and paths built from data, secrets in the source, `unsafe:` and `extern`, certificate checks off, servers |
| `ide.msr` | `ide.c` | `messer ide`: every name in the main file with its kind, type, signature, documentation and where it's defined, as JSON; `--stdin` reads the editor's text (`loader.load_program_text`) |
| `lsp.msr` | (none: written in Messer) | `messer lsp`: the language server, JSON-RPC on stdin/stdout, checking in-process with `ide.msr`'s report |
| `pkg.msr` | `pkg.c` | projects and packages: `messer.toml` and `messer.lock` (a small TOML reader), fetching with git, `new`, `init`, `add`, `install`, `update`, `remove`, the packages a build needs, a project's main file |
| `messerc.msr` | `main.c` | the command line: `messerc lex`, `parse`, `check [--dump]`, `emit-c [--release] [--native] [-o file]`, `explain`, `build`, `run`, `test`, `fmt`, `audit`, `ide`, `lsp`, the package commands, `version` and `help`, like the same `messer` commands, with the same messages |

- The source is a `list[int]` of its bytes, read once; positions are byte
  offsets, so columns and token text match the C lexer on any UTF-8 input.
  Token text is cut out with `msr_txt_bytes` (a view, no copy).
- `tools/selfhost.msr <cmd> <old> <new> <folders...>` runs both compilers on
  every `.msr` file and compares stdout, stderr and the exit code.
  `make test-selfhost` runs it for each stage; `tests/selfhost/lex_*.msr` are
  broken inputs that go through every lexer error.
- A node's fields depend on its kind (`Expr.a`, `b`, `c`, `items`...); the
  comment on each struct in `ast.msr` says which is which.
- What the C compiler takes from C, the Messer one takes from the runtime:
  `msr_c_strtod` and `msr_c_fmt_g` (`%.*g`) for float literals,
  `msr_os_abs` (`_fullpath` / `realpath`) and `msr_os_exe` for the loader.
- `messer check file.msr --dump` prints the tree after checking, each
  expression followed by `:its type` and each constant by `= its value`: the
  checker stage is compared with it, so a rewrite or an inferred type that
  differs shows up even when both compilers find no errors.
- `messer emit-c file.msr [--release]` prints the generated C (the runtime
  included) without running a C compiler; the C backend stage is compared
  with it. `messerc emit-c` reads the runtime from `runtime/messer_rt.h`
  next to `lib/` (decision 196). `MESSER_NO_SOA` and `MESSER_SOA_ALL`
  change the list layout in both, and are compared too.
- Each new stage adds its command to `messerc` and to `test-selfhost`;
  `tests/selfhost/parse_*.msr` go through the parser's error paths.
- The driver runs programs through `msr_os_run_to` (output and errors into
  files, as `run_process` does), `msr_os_setenv`, `msr_os_temp_path` and
  `msr_os_make_exe` (decision 197).
- `native.msr` keeps `native.c`'s state in one struct, `N`; a pointer in
  the C is an index in the port (a home: an index into `homes`, found by a
  key made of a kind and an index, `hkey(K_LOCAL, l)`, `hkey(K_STEP, s)`...).
  `messer emit-c --native` prints the assembly (`MESSER_NATIVE_TARGET`
  picks the system), and `test-selfhost-native` compares it on every file
  and runs `messerc test tests/programs --native`.
- Every command is ported. `tools/selfhost.msr` compares any of them on every
  file (`{}` marks where the file goes: `"audit {} --all"`).
- The bootstrap (decision 201): `make bootstrap` runs
  `messerc emit-c compiler/messerc.msr -o build/messer-bootstrap.c`, the
  compiler's own C with the runtime inside, the same on every system. Any C
  compiler builds `messer` from it (`gcc -std=gnu11 -O2 -w messer-bootstrap.c
  -lm`; on Windows add `-Wl,--stack,67108864`). Releases carry it;
  `make test-bootstrap` builds a compiler from it and checks that it writes
  the same file again.
- How `make` builds `messer` (decision 202): `build/stage0.c` is the last
  release's `messer-bootstrap.c` (fetched once, checked against the SHA-256
  in the Makefile); gcc turns it into `build/stage0`, which writes
  `compiler/` as C (`build/messer.c`), and gcc turns that into
  `build/messer`. So a change to the compiler only needs the last release's
  compiler to understand the code it is written in. `make test` then builds
  `build/boot0` from `messer`'s own C and runs `tools/selfhost.msr` with
  `build/messer` and `build/boot0` on every command and file: the compiler
  that the last release built and the one it built itself must do exactly the
  same.

## 9. Tests

```bash
mingw32-make test        # or: make test
```

- `tests/programs/*.msr`: whole programs checked by `messer test` against their
  `# expect...` comments (see the cheat sheet §19). Every program is leak-checked.
  Helper modules for import tests are named `mod_*.msr`.

---

## 10. Recipes

All in `compiler/` (the C names below are the functions' names there too).

**Add a built-in function** (e.g. `round`)
1. `ast.msr`: add `BI_ROUND` to the built-ins.
2. `types.msr` / `check.msr`: add it to the built-in names and type it in `check_builtin`.
3. `codegen.msr`: emit it in `gen_builtin` (add a runtime helper if needed).
4. `native.msr`: generate it in the builtin switch of its result kind (numbers
   next to `BI_ABS`, text next to `BI_INPUT`), calling an `msrn_` wrapper in
   `runtime/native_rt.c` (text results through `put_t`) that is listed in the
   externs table. `ord` / `chr` are a small example of both.
5. `consteval.msr`: compute it for constants, or fail with a reason.
6. Add a test program, and a row in the cheat sheet §17.

**Add a runtime function `--native` programs can call through `extern`:**
declare it in `runtime/messer_rt.h`, wrap it as `msrn_lib_<name>` in
`runtime/native_rt.c`, and add it to `lib_fn` in `compiler/native.msr`.

**Change the compiler:** edit `compiler/`, then `make` (stage 0, the last
release's compiler, builds the new one) and `make test`. Code in `compiler/`
can use only what the last release understands; a new language feature
reaches the compiler's own code after the next release.

**Add a library function:** if it can be written in Messer, add it to the
module in `lib/`. If it needs C, add a `MSR_FN` native to the runtime (take
and return only numbers, bool and `msr_txt`; report failure with
`msr_native_fail`), declare it with `extern "msr_name" fn` in the module, and
wrap it in a Messer function. Add a test and a row in the cheat sheet §17b.

**Add a method on txt / list / dict:** same, using `txt_methods[]`,
`list_methods[]` or `dict_methods[]` (mark list/dict methods that change the
value as mutating).

**Add a new kind of type:** add a `TY_` kind, a registry if it has parameters,
`type_is_managed` / `type_is_comparable` / `is_printable` rules, `type_tag` and
`ctype` in codegen, retain/release/repr/eq helpers, and type emission order.

**Debug generated code:** `messer build file.msr --emit-c` keeps `file.c`;
compile it with `gcc -Wall` to see warnings in context.
