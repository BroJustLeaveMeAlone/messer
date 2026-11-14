seed = 7
xs = []
for _ in range(3_000_000):
    seed = seed * 48271 % 2147483647
    xs.append(seed)
xs.sort()
n = len(xs)
print(xs[0], xs[n // 2], xs[n - 1])