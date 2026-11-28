vocab = ["w%dx" % (k * 7919 % 10007) for k in range(2000)]
seed = 42
counts = {}
for _ in range(3_000_000):
    seed = seed * 48271 % 2147483647
    w = vocab[seed % 2000]
    counts[w] = counts.get(w, 0) + 1
print(len(counts), max(counts.values()))