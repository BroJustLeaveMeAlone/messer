size = 1200
inside = 0
for py in range(size):
    ci = 2.0 * py / size - 1.0
    for px in range(size):
        cr = 2.0 * px / size - 1.5
        zr = zi = 0.0
        k = 0
        while k < 50 and zr * zr + zi * zi <= 4.0:
            zr, zi = zr * zr - zi * zi + cr, 2.0 * zr * zi + ci
            k += 1
        if k == 50:
            inside += 1
print(inside)