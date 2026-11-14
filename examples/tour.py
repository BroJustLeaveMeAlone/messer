# tour.py: the Python version of examples/tour.msr.
# Run both and compare: every line is the same except one, on purpose (part 3:
# in Python `copy = nums` shares the list, in Messer it's a separate copy).
#   python examples/tour.py
#   build/messer run examples/tour.msr

from dataclasses import dataclass

# ---- 1. Variables ----------------------------------------------------------
name = "Dana"           # Python: every variable can be changed later
age = 30
age = age + 1
print(name, age)

# ---- 2. Text ---------------------------------------------------------------
greeting = f"hi {name}, you are {age}"     # f-string
print(greeting, len(greeting), name.upper())
print(f"price: {3.14159:.2f}")             # two decimals

# ---- 3. Lists ----------------------------------------------------------------
nums = [5, 3, 8]
nums.append(1)
nums.sort()
print(nums, nums[0], nums[-1], nums[1:3])
copy = nums             # Python: the SAME list under two names
copy.append(100)
print(nums)             # nums changed too!

# ---- 4. Dicts ----------------------------------------------------------------
ages = {"amos": 30, "dana": 28}
ages["noa"] = 5
print(ages["dana"], ages.get("zoe", 0), len(ages))
for person, years in ages.items():
    print(f"{person} is {years}")

# ---- 5. Loops and conditions ---------------------------------------------------
total = 0
for i in range(1, 6):   # 1, 2, 3, 4, 5
    if i % 2 == 0:
        continue
    total += i
print("odd sum:", total)

# ---- 6. Functions (with a default value) -----------------------------------
def area(w: float, h: float = 1.0) -> float:
    return w * h

print(area(3.0, 2.0), area(4.0))

# ---- 7. A class with data (Python: a dataclass) ----------------------------
@dataclass
class Player:
    name: str
    hp: int = 100

    def heal(self, amount: int):
        self.hp += amount

p = Player("Amos")
p.heal(20)
print(p.name, p.hp)

# ---- 8. "Maybe no value" (Python: None) -------------------------------------
def find(players: list, wanted: str):
    for pl in players:
        if pl.name == wanted:
            return pl
    return None          # nothing stops a caller from forgetting this

found = find([p], "Amos")
if found is not None:
    print("found", found.hp)
print("no Zoe" if find([p], "Zoe") is None else "Zoe")

# ---- 9. Errors (Python: exceptions) -----------------------------------------
def parse_age(text: str) -> int:
    if not text.isdigit():
        raise ValueError(f"not a number: {text}")
    return int(text)

try:
    print(parse_age("42"))
    print(parse_age("x1"))
except ValueError as e:
    print("failed:", e)

# ---- 10. Enums with data + match (Python 3.10+) -----------------------------
@dataclass
class Circle:
    r: float

@dataclass
class Rect:
    w: float
    h: float

def shape_area(s) -> float:
    match s:
        case Circle(r):
            return 3.0 * r * r
        case Rect(w, h):
            return w * h

print(shape_area(Circle(2.0)), shape_area(Rect(2.0, 5.0)))

# ---- 11. Lambdas and comprehensions ---------------------------------------
double = lambda x: x * 2
squares = [x * x for x in range(5)]
evens = [x for x in squares if x % 2 == 0]
print(double(21), squares, evens)

# ---- 12. Constants ------------------------------------------------------------
LIMIT = 10              # Python: just a naming convention
print(LIMIT * 2)
