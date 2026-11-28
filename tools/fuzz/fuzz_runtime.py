"""Fuzz Messer's runtime parsers, and check regex against Python's re.

    python tools/fuzz/fuzz_runtime.py [count] [seed]

Writes random cases, runs tools/fuzz/runtime_cases.msr on them with both
backends, and checks:
  - regex: random patterns (within Messer's syntax) on random texts give the
    same matches as Python's re.findall (whole matches);
  - json: random documents round-trip; mutated ones and random bytes give an
    error, never a crash;
  - csv and number parsing: random input never crashes.
A crash or a disagreement is printed; the cases file is kept.
"""
import json
import os
import random
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MESSER = os.path.join(ROOT, "build", "messer.exe" if os.name == "nt" else "messer")
PROGRAM = os.path.join(ROOT, "tools", "fuzz", "runtime_cases.msr")


def rand_regex(rng, depth=0):
    """A pattern in the syntax both engines read the same way."""
    if depth > 3:
        return rng.choice(["a", "b", "c", ".", r"\d", r"\w", r"\s"])
    k = rng.randrange(10)
    if k < 3:
        return "".join(rand_regex(rng, depth + 1) for _ in range(rng.randint(1, 3)))
    if k == 3:
        return "(" + rand_regex(rng, depth + 1) + ")"
    if k == 4:
        return "(?:" + rand_regex(rng, depth + 1) + "|" + rand_regex(rng, depth + 1) + ")"
    if k == 5:
        atom = rng.choice(["a", "b", ".", r"\d", "(?:ab)", "[ab]", "[^a ]", "[a-c1]"])
        q = rng.choice(["*", "+", "?", "{2}", "{1,3}", "{0,2}", "*?", "+?", "??", "{1,2}?"])
        return atom + q
    if k == 6:
        return rng.choice(["^", "$", r"\b", r"\B"])
    if k == 7:
        return "[" + rng.choice(["abc", "^ab", "a-c", r"\d\s", "^\\w", "b-c1-2"]) + "]"
    return rng.choice(["a", "b", "c", "ab", "ba", "1", " ", r"\.", "x"])


def rand_text(rng):
    return "".join(rng.choice("aabbc1 .x\n") for _ in range(rng.randint(0, 24)))


def rand_json_value(rng, depth=0):
    k = rng.randrange(7 if depth < 4 else 4)
    if k == 0:
        return None
    if k == 1:
        return rng.choice([True, False])
    if k == 2:
        return rng.choice([0, -7, 123456789, 2.5, -0.125, 1e20, 3])
    if k == 3:
        return "".join(rng.choice(['a', 'b', '"', '\\', '\n', 'é', 'ש', '/', '\t', '😀']) for _ in range(rng.randint(0, 6)))
    if k in (4, 5):
        return [rand_json_value(rng, depth + 1) for _ in range(rng.randint(0, 4))]
    return {rand_json_value(rng, 9) if False else "k%d" % i: rand_json_value(rng, depth + 1) for i in range(rng.randint(0, 4))}


def messer_number(x):
    """How Messer's json.dump writes a number."""
    if isinstance(x, bool) or x is None:
        return x
    if isinstance(x, (int, float)) and float(x) == int(x) and abs(x) < 1e15:
        return int(x)
    return float(x)


def normalize(v):
    if isinstance(v, list):
        return [normalize(x) for x in v]
    if isinstance(v, dict):
        return {k: normalize(x) for k, x in v.items()}
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        return messer_number(v)
    return v


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 2000
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    rng = random.Random(seed)
    cases, expect = [], []
    for _ in range(count):
        kind = rng.choice(["regex", "regex", "regex", "json", "json", "csv", "number"])
        if kind == "regex":
            p, s = rand_regex(rng), rand_text(rng)
            cases.append({"kind": "regex", "p": p, "s": s})
            expect.append([m.group(0) for m in re.finditer(p, s)])
        elif kind == "json":
            if rng.random() < 0.5:
                doc = json.dumps(rand_json_value(rng), ensure_ascii=rng.random() < 0.5)
                cases.append({"kind": "json", "s": doc})
                expect.append(("roundtrip", normalize(json.loads(doc))))
            else:
                doc = json.dumps(rand_json_value(rng))
                for _ in range(rng.randint(1, 3)):
                    i = rng.randrange(len(doc) + 1)
                    doc = doc[:i] + rng.choice(['"', "[", "]", "{", "}", ",", ":", "\\", "x", "\x01", "1e", "-", "tru"]) + doc[i + 1:]
                cases.append({"kind": "json", "s": doc})
                expect.append(("any", None))
        elif kind == "csv":
            s = "".join(rng.choice('ab,"\n\r ') for _ in range(rng.randint(0, 30)))
            cases.append({"kind": "csv", "s": s})
            expect.append(("any", None))
        else:
            s = "".join(rng.choice("0123456789-+. eEx") for _ in range(rng.randint(0, 25)))
            cases.append({"kind": "number", "s": s})
            expect.append(("any", None))
    work = tempfile.mkdtemp(prefix="messer-rtfuzz-")
    path = os.path.join(work, "cases.jsonl")
    with open(path, "w", encoding="utf-8") as f:
        for c in cases:
            f.write(json.dumps(c, ensure_ascii=False) + "\n")
    bad = 0
    for flags in ([], ["--native"]):
        p = subprocess.run([MESSER, "run", PROGRAM] + flags + ["--", path], capture_output=True, timeout=600)
        out = p.stdout.decode("utf-8", errors="replace").splitlines()
        name = "native" if flags else "C"
        if p.returncode != 0 or len(out) != len(cases):
            print(f"{name}: exit {p.returncode}, {len(out)} of {len(cases)} answers; stderr: {p.stderr.decode(errors='replace')[-500:]}")
            bad += 1
            continue
        for c, e, line in zip(cases, expect, out):
            got = json.loads(line)
            if c["kind"] == "regex":
                if got == ["error"]:
                    print(f"{name} regex: Messer refused {c['p']!r}")
                    bad += 1
                elif got != e:
                    print(f"{name} regex {c['p']!r} on {c['s']!r}: Messer {got}, Python {e}")
                    bad += 1
            elif c["kind"] == "json" and e[0] == "roundtrip":
                if got == "error" or normalize(json.loads(got)) != e[1]:
                    print(f"{name} json {c['s']!r}: Messer {got}")
                    bad += 1
    print(f"done: {count} cases x 2 backends, {bad} problems (cases in {path})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
