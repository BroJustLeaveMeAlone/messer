#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void) {
    size_t cap = 16, len = 0;
    char *s = malloc(cap);
    for (long i = 0; i < 1000000; i++) {
        char buf[32];
        int n = snprintf(buf, sizeof buf, "%ld,", i * 7);
        if (len + n + 1 > cap) { while (len + n + 1 > cap) cap *= 2; s = realloc(s, cap); }
        memcpy(s + len, buf, n); len += n;
    }
    s[len] = 0;
    long parts = 1, total = 0, start = 0;
    char **list = malloc(sizeof(char *) * 1000002);
    for (size_t i = 0; i <= len; i++)
        if (i == len || s[i] == ',') {
            char *p = malloc(i - start + 1); memcpy(p, s + start, i - start); p[i - start] = 0;
            list[parts - 1] = p; total += (long)(i - start);
            if (i < len) parts++;
            start = (long)i + 1;
        }
    printf("%zu %ld %ld\n", len, parts, total);
    return 0;
}