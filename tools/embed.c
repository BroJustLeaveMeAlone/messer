/* embed: turn a file into a C array, so the compiler can carry the runtime
   inside its own executable.  usage: embed <input> <output.c> <symbol> */

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: embed <input> <output.c> <symbol>\n");
        return 1;
    }
    FILE *in = fopen(argv[1], "rb");
    if (!in) {
        fprintf(stderr, "embed: cannot read %s\n", argv[1]);
        return 1;
    }
    FILE *out = fopen(argv[2], "wb");
    if (!out) {
        fprintf(stderr, "embed: cannot write %s\n", argv[2]);
        return 1;
    }
    fprintf(out, "/* generated from %s by tools/embed.c -- do not edit */\n", argv[1]);
    fprintf(out, "const char %s[] = {\n", argv[3]);
    int c;
    unsigned long n = 0;
    while ((c = fgetc(in)) != EOF) {
        if (c == '\r') continue; /* normalize line endings */
        fprintf(out, "%d,", c);
        if (++n % 24 == 0) fputc('\n', out);
    }
    fprintf(out, "0};\nconst unsigned long %s_len = %lu;\n", argv[3], n);
    fclose(in);
    fclose(out);
    return 0;
}
