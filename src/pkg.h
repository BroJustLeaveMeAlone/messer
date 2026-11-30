#ifndef MESSER_PKG_H
#define MESSER_PKG_H

/*
 * Projects and packages: messer.toml, messer.lock and the packages fetched
 * with git into .messer/packages/<name>/ (see pkg.c).
 */

#include <stdbool.h>

int pkg_cmd_init(const char *dir, bool quiet);
int pkg_cmd_new(const char *name);
int pkg_cmd_add(int argc, char **argv);
int pkg_cmd_install(void);
int pkg_cmd_update(const char *name);
int pkg_cmd_remove(const char *name);

/* Before building path: fetch the packages its project needs that aren't
   there yet. False (after saying why) if that failed. */
bool pkg_ensure(const char *path);

/* messer run / build with no file: the project's main file (messer.toml's
   main, or main.msr), or NULL after saying why. Malloc'd. */
char *pkg_default_main(void);

#endif
