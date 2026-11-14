# Idiomatic Python: one comprehension per pass instead of an index loop.
n = 10_000
xs = [float(i % 100) * 0.5 for i in range(n)]
ys = [float(i % 7) for i in range(n)]
a = [i % 1000 for i in range(n)]
b = [(i * 7) % 1000 for i in range(n)]
c = [0] * n
for _ in range(10_000):
    ys = [0.5 * x + y * 0.25 for x, y in zip(xs, ys)]
    c = [p + q * 3 for p, q in zip(a, b)]
print(sum(c), "%.3f" % sum(ys))