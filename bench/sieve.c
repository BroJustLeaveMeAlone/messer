#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
int main(void) {
    long n = 20000000;
    bool *p = malloc(n + 1);
    for (long i = 0; i <= n; i++) p[i] = true;
    p[0] = p[1] = false;
    for (long i = 2; i * i <= n; i++)
        if (p[i]) for (long j = i * i; j <= n; j += i) p[j] = false;
    long c = 0;
    for (long i = 0; i <= n; i++) c += p[i];
    printf("%ld\n", c);
    free(p);
    return 0;
}