class P:
    __slots__ = ("x", "y", "vx", "vy", "mass", "alive")
    def __init__(self, x, y, vx, vy, mass, alive):
        self.x, self.y, self.vx, self.vy, self.mass, self.alive = x, y, vx, vy, mass, alive

n = 10_000
ps = [P(float(i % 100), float(i % 37), (i % 7) * 0.1, (i % 11) * 0.1, 1.0 + i % 3, True) for i in range(n)]
for step in range(10_000):
    for p in ps:
        p.vy -= 0.01
        p.x += p.vx * 0.01
        p.y += p.vy * 0.01
cx = cy = m = 0.0
for p in ps:
    cx += p.x * p.mass
    cy += p.y * p.mass
    m += p.mass
print("%.3f %.3f" % (cx / m, cy / m))