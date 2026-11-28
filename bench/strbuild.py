# Idiomatic Python: build with a list and join (s += ... at module level is
# quadratic in CPython: about 26 minutes for this size).
pieces = []
for i in range(1_000_000):
    pieces.append(str(i * 7))
    pieces.append(",")
s = "".join(pieces)
parts = s.split(",")
print(len(s), len(parts), sum(len(p) for p in parts))