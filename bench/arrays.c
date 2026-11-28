#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
int main(void) {
    long n = 10000;
    double *xs = malloc(n * sizeof(double)), *ys = malloc(n * sizeof(double));
    int64_t *a = malloc(n * 8), *b = malloc(n * 8), *c = malloc(n * 8);
    for (long i = 0; i < n; i++) { xs[i] = (double)(i % 100) * 0.5; ys[i] = (double)(i % 7); a[i] = i % 1000; b[i] = (i * 7) % 1000; c[i] = 0; }
    for (int r = 0; r < 10000; r++) {
        for (long i = 0; i < n; i++) ys[i] = 0.5 * xs[i] + ys[i] * 0.25;
        for (long i = 0; i < n; i++) c[i] = a[i] + b[i] * 3;
    }
    int64_t isum = 0; double fsum = 0;
    for (long i = 0; i < n; i++) isum += c[i];
    for (long i = 0; i < n; i++) fsum += ys[i];
    printf("%lld %.3f\n", (long long)isum, fsum);
    return 0;
}