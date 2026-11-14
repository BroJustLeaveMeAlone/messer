def make(d):
    return (make(d - 1), make(d - 1)) if d > 0 else None
def check(n):
    return 1 if n is None else 1 + check(n[0]) + check(n[1])
mx = 16
total = check(make(mx + 1))
ll = make(mx)
for d in range(4, mx + 1, 2):
    iters = 1 << (mx - d + 4)
    total += sum(check(make(d)) for _ in range(iters))
print(total + check(ll))