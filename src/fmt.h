#ifndef MESSER_FMT_H
#define MESSER_FMT_H

/* messer fmt [files or folders] [--check]: one layout for Messer code (fmt.c).
   With no files: every .msr file of the project (or this folder). --check
   changes nothing and exits 1 if a file would change; --stdout prints the
   formatted text instead of writing it; --stdin formats the text it's given
   (for editors: unsaved changes). */
int fmt_cmd(int argc, char **argv);

#endif
