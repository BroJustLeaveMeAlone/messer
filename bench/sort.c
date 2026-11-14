#include <stdio.h>
#include <stdlib.h>
static int cmp(const void *a, const void *b) { long long x = *(const long long *)a, y = *(const long long *)b; return (x > y) - (x < y); }
int main(void) {
    long n = 3000000; long long seed = 7;
    long long *xs = malloc(sizeof(long long) * n);
    for (long i = 0; i < n; i++) { seed = seed * 48271 % 2147483647; xs[i] = seed; }
    qsort(xs, n, sizeof(long long), cmp);
    printf("%lld %lld %lld\n", xs[0], xs[n / 2], xs[n - 1]);
    return 0;
}