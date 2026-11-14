#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
typedef struct { char *key; long count; } Slot;
static Slot table[8192];
static uint64_t hash(const char *s) { uint64_t h = 1469598103934665603ULL; while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; } return h; }
int main(void) {
    char *vocab[2000];
    for (int k = 0; k < 2000; k++) { char buf[32]; snprintf(buf, sizeof buf, "w%dx", k * 7919 % 10007); vocab[k] = strdup(buf); }
    long long seed = 42; int distinct = 0;
    for (int i = 0; i < 3000000; i++) {
        seed = seed * 48271 % 2147483647;
        const char *w = vocab[seed % 2000];
        uint64_t h = hash(w) & 8191;
        while (table[h].key && strcmp(table[h].key, w) != 0) h = (h + 1) & 8191;
        if (!table[h].key) { table[h].key = strdup(w); distinct++; }
        table[h].count++;
    }
    long best = 0;
    for (int i = 0; i < 8192; i++) if (table[i].count > best) best = table[i].count;
    printf("%d %ld\n", distinct, best);
    return 0;
}