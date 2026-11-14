#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
typedef struct { double x, y, vx, vy, mass; bool alive; } P;
int main(void) {
    int n = 10000;
    P *ps = malloc(sizeof(P) * n);
    for (int i = 0; i < n; i++) ps[i] = (P){ i % 100, i % 37, (i % 7) * 0.1, (i % 11) * 0.1, 1.0 + i % 3, true };
    for (int s = 0; s < 10000; s++)
        for (int i = 0; i < n; i++) { ps[i].vy -= 0.01; ps[i].x += ps[i].vx * 0.01; ps[i].y += ps[i].vy * 0.01; }
    double cx = 0, cy = 0, m = 0;
    for (int i = 0; i < n; i++) { cx += ps[i].x * ps[i].mass; cy += ps[i].y * ps[i].mass; m += ps[i].mass; }
    printf("%.3f %.3f\n", cx / m, cy / m);
    return 0;
}