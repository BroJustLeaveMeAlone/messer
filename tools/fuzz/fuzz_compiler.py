"""Fuzz the Messer compiler: mutated programs must get error messages, never a
crash or a hang.

    python tools/fuzz/fuzz_compiler.py [count] [seed]

Takes tests/programs/*.msr and examples/*.msr as seeds, mutates them (spans
deleted or repeated, keywords, operators, brackets, quotes, odd characters
and deep nesting inserted, lines swapped, bytes flipped, text cut short) and
runs `messer check` and `messer ide --stdin` on each. Exit codes 0 and 1 are
fine (compiled / reported errors); anything else, or taking longer than the
time limit, is a bug: the input is saved in tools/fuzz/crashes/.
"""
import os
import random
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MESSER = os.path.join(ROOT, "build", "messer.exe" if os.name == "nt" else "messer")
CRASHES = os.path.join(ROOT, "tools", "fuzz", "crashes")
TIMEOUT = 20

PIECES = [
    "fn", "struct", "enum", "match", "if", "elif", "else", "for", "while", "return", "raise", "try", "except",
    "var", "const", "import", "from", "spawn", "defer", "yield", "with arena:", "unsafe:", "interface", "none", "true",
    "(", ")", "[", "]", "{", "}", ":", ",", ".", "..", "..=", "?", "??", "?.", "!", "->", "=>", "=", "==", "+=",
    "+", "-", "*", "**", "/", "//", "%", "+%", "&", "|", "^", "<<", ">>", "~", "not", "and", "or", "in", "is",
    '"', "'", '"""', 'r"', '"{x}"', '"{', "}\"", "\\", "#", "\n", "\n    ", "\n        ", "\t", " ",
    "0", "-1", "9223372036854775807", "9223372036854775808", "1e999", "0.5", "x", "self", "_", "__h1",
    "list[int]", "dict[txt, int]", "int?", "int!", "(int, txt)", "fn(int) -> int", "T", "[T]", "Box[int]",
    "שלום", "é", "​", "\x00", "\x7f", "\xff",
]


def mutate(src, rng):
    s = src
    for _ in range(rng.randint(1, 4)):
        n = len(s)
        op = rng.randrange(9)
        if op == 0 and n:  # delete a span
            a = rng.randrange(n)
            s = s[:a] + s[a + rng.randint(1, 20):]
        elif op == 1 and n:  # repeat a span
            a = rng.randrange(n)
            b = min(n, a + rng.randint(1, 40))
            s = s[:b] + s[a:b] + s[b:]
        elif op == 2:  # insert a piece
            a = rng.randrange(n + 1)
            s = s[:a] + rng.choice(PIECES) + s[a:]
        elif op == 3:  # swap two lines
            lines = s.split("\n")
            if len(lines) > 2:
                i, j = rng.randrange(len(lines)), rng.randrange(len(lines))
                lines[i], lines[j] = lines[j], lines[i]
                s = "\n".join(lines)
        elif op == 4 and n:  # flip a character
            a = rng.randrange(n)
            s = s[:a] + chr(rng.randrange(1, 0x3000)) + s[a + 1:]
        elif op == 5 and n:  # cut short
            s = s[:rng.randrange(n)]
        elif op == 6:  # deep nesting
            a = rng.randrange(n + 1)
            k = rng.choice([50, 300, 3000])
            s = s[:a] + rng.choice(["(", "[", "{", "-", "not "]) * k + "1" + s[a:]
        elif op == 7:  # a long name or number
            a = rng.randrange(n + 1)
            s = s[:a] + rng.choice(["x", "9", "a_"]) * rng.choice([100, 5000]) + s[a:]
        else:  # indent a random line oddly
            lines = s.split("\n")
            if lines:
                i = rng.randrange(len(lines))
                lines[i] = " " * rng.choice([1, 3, 5, 200]) + lines[i]
                s = "\n".join(lines)
    return s


def run(args, data, path):
    try:
        p = subprocess.run([MESSER] + args, input=data, capture_output=True, timeout=TIMEOUT, cwd=os.path.dirname(path))
        return p.returncode
    except subprocess.TimeoutExpired:
        return "timeout"


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 500
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    rng = random.Random(seed)
    seeds = []
    for d in ("tests/programs", "examples"):
        for name in sorted(os.listdir(os.path.join(ROOT, d))):
            if name.endswith(".msr"):
                with open(os.path.join(ROOT, d, name), encoding="utf-8") as f:
                    seeds.append((name, f.read()))
    os.makedirs(CRASHES, exist_ok=True)
    work = tempfile.mkdtemp(prefix="messer-fuzz-")
    bad = 0
    for i in range(count):
        name, src = rng.choice(seeds)
        text = mutate(src, rng)
        path = os.path.join(work, "case.msr")
        with open(path, "w", encoding="utf-8", errors="surrogatepass") as f:
            f.write(text)
        data = text.encode("utf-8", errors="surrogatepass")
        for args in (["check", path], ["ide", path, "--stdin"]):
            code = run(args, data if args[0] == "ide" else None, path)
            if code not in (0, 1):
                bad += 1
                out = os.path.join(CRASHES, f"{args[0]}-{seed}-{i}-{name}")
                with open(out, "wb") as f:
                    f.write(data)
                print(f"BUG ({args[0]} -> {code}) from {name}: saved {out}", flush=True)
        if (i + 1) % 100 == 0:
            print(f"{i + 1} cases, {bad} bugs", flush=True)
    print(f"done: {count} cases (x2 commands), {bad} bugs")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
