# Getting started with Messer

This guide takes about 15 minutes. It assumes you've written a little Python
(or any language); everything else is explained here. For the full language on
one page, see the [cheat sheet](CHEATSHEET.md).

## 1. Install

**Windows**: in PowerShell (no administrator rights needed):

```powershell
irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex
```

**Linux / macOS**: Messer compiles your programs through C, so you need a C compiler
(Ubuntu: `sudo apt install build-essential`; macOS: `xcode-select --install`). Then
this downloads the ready-made Messer for your computer into `~/.local`:

```sh
curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh
```

Open a **new** terminal and check:

```sh
messer version
```

## 2. Your first program

Make a file called `hello.msr`:

```msr
name = input("What's your name? ")
print("Hello, {name}!")
```

Run it:

```sh
messer run hello.msr
```

`messer run` compiles the program to a real executable and runs it. To keep the
executable (to share it, or run it without Messer), build it:

```sh
messer build hello.msr --release     # makes hello.exe (Windows) or hello
```

The executable runs on its own: the people you give it to don't need Messer.

## 3. The editor

Install [VS Code](https://code.visualstudio.com). The Windows installer adds the
Messer extension automatically; otherwise install `editors/messer-*.vsix` from the
download (Extensions → `...` → *Install from VSIX*). Open a folder with `.msr`
files and you get:

- colors, and errors underlined as you type;
- hover over any name to see its type and docs;
- **Ctrl+F5** to run the file you're in;
- completion after a `.` (try `"text".` or `json.`);
- **F2** to rename a name everywhere, **F12** to jump to where it's defined;
- the types Messer works out, shown after your variables (`x = 3` shows `x: int`);
- **Ctrl+.** on an error for a quick fix (a misspelled name, a missing import).

If VS Code says *Restricted Mode*, click it and trust the folder.

## 4. The basics

### Variables

```msr
x = 5             # can't be changed later
var count = 0     # var: can be changed
count += 1
pi = 3.14         # the type (float) is inferred
name: txt = "Dana"  # or written out
print(x, count, pi, name)
```

Messer's types are `int`, `float`, `bool`, `txt` (text), lists `list[int]`,
dicts `dict[txt, int]`, and your own structs and enums. Types are worked out for
you and checked before the program runs: a typo or a wrong type is an error at
compile time, not a crash in the middle of the night.

### Text

```msr
import text

name = "Noa"
age = 31
print("{name} is {age}")            # anything in {} is filled in
print("{3.14159:.2}")               # 3.14
print(name.upper(), len(name), name + "!")
words = text.split("a,b,c", ",")    # ["a", "b", "c"]
print(words)
```

### Functions

```msr
fn greet(name: txt, excited: bool = false) -> txt:
    """Says hello. (This docstring shows when you hover over greet.)"""
    if excited:
        return "Hello, {name}!"
    return "Hello, {name}."

print(greet("Dana"))
print(greet("Noa", excited=true))
```

Parameters have types; the return type comes after `->`.

### Lists, dicts and loops

```msr
var nums = [3, 1, 2]
nums.append(10)
nums.sort()
print(nums, len(nums), nums[0], nums[-1])

for n in nums:
    print(n * n)

for i in 0..3:                       # 0, 1, 2
    print(i)

squares = [n * n for n in nums if n > 1]
print(squares)

var ages = {"dana": 31, "noa": 27}
ages["tom"] = 40
for name, age in ages.items():
    print("{name}: {age}")
```

### Structs

```msr
struct Player:
    name: txt
    hp: int = 100

    fn heal(amount: int):
        hp += amount              # fields are used directly inside methods

    fn alive() -> bool:
        return hp > 0

var p = Player("Dana")
p.heal(20)
print(p, p.alive())               # Player(name="Dana", hp=120) true
```

A method that changes its struct (like `heal`) can only be called on a `var`.

### Reading numbers, and errors

Turning text into a number can fail, since the user might type `abc`. Functions
that can fail return a value with `!`, and Messer makes you decide what happens
on failure:

```msr
import text

fn ask_age() -> int:
    answer = input("How old are you? ")
    return text.parse_int(answer) except: 0     # 0 if it isn't a number

age = ask_age()
print("Next year you'll be {age + 1}")
```

Your own functions can fail too: write `-> T!`, `raise "message"` to fail, and
`try f()` to pass a failure on to your caller:

```msr
fn divide(a: int, b: int) -> int!:
    if b == 0:
        raise "can't divide by zero"
    return a // b

fn main() -> !:
    print(try divide(10, 2))
    result = divide(1, 0) except e: -1
    print(result)
```

`fn main()` is optional: a file can also just have code at the top level, like a
Python script.

### Optionals: values that may be missing

```msr
ages = {"dana": 31}
age = ages.get("tom")       # int? (an int or none)
if age:
    print("tom is {age}")   # inside the if, age is a plain int
else:
    print("no tom")
print(ages.get("dana") ?? 0)
```

There's no `null` that can crash your program: a value that may be missing has
a `?` in its type, and you must check it before you use it.

## 5. Modules

Put code in another file next to yours, say `shapes.msr`:

```msr
const PI = 3.14159

fn circle_area(r: float) -> float:
    return PI * r * r

fn _helper():          # names starting with _ stay private
    pass
```

and use it:

```msr
import shapes                                  # shapes.circle_area(...)
from shapes import circle_area, PI             # or pick names
from shapes import circle_area as area         # and rename them
from shapes import *                           # or take every public name

print(shapes.circle_area(1.0), circle_area(2.0), area(3.0), PI)
```

The standard library works the same way: `import json`, `import fs`,
`from math import sqrt`. The [cheat sheet](CHEATSHEET.md) lists every module.
A module file only declares things (`fn`, `struct`, `enum`, `const`); code that
runs goes in the main file.

## 6. Where next

- [examples/](../examples): small programs to read and run (`tour.msr` is a tour
  of the language for Python programmers).
- [The cheat sheet](CHEATSHEET.md): everything, with examples.
- `messer explain app.msr` shows what the compiler did with memory, and
  `messer build app.msr --release` makes your program as fast as it gets.
